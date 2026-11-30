/*
 * stepper.c - tutorial resource manager: /dev/stepper hands out "steps".
 *
 * A client opens /dev/stepper and calls MsgSend() to ask for the next step.
 * The resource manager does not answer right away: it keeps the client's
 * receive ID and replies only when someone grants steps by writing a number
 * to /dev/stepper. This deferred MsgReply() is all it takes to drive another
 * process in lockstep.
 *
 *   stepper &                  # start the resource manager
 *   stepclient &               # client blocks waiting for its first step
 *   echo 3 > /dev/stepper      # grant three steps
 *   cat /dev/stepper           # show state
 *
 * Build with -DPITFALL_1, -DPITFALL_2 or -DPITFALL_3 to bring back the
 * mistake of codelab step 5, 6 or 7 and watch it fail.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>

#include "stepper_msg.h"

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t attr;

static unsigned granted;   /* steps granted but not yet handed out   */
static unsigned step;      /* steps handed out so far                */
#ifdef PITFALL_3
static int waiting = -1;     /* WRONG on QNX 8: rcvid_t is 64-bit (codelab step 7) */
#else
static rcvid_t waiting = -1; /* rcvid of a client blocked in MsgSend() (64-bit in QNX 8) */
#endif
static void *waiting_ocb;  /* the open file that client is using     */

/* Hand one step to the blocked client, if there is one and a step is granted. */
static void release(void)
{
    stepper_reply_t r;
    if (waiting == -1 || granted == 0) {
        return;
    }
    r.step = step + 1;
    /* count the step only if it was delivered (the client may have died) */
    if (MsgReply(waiting, EOK, &r, sizeof r) != -1) {
        granted--;
        step++;
    }
    waiting = -1;
    waiting_ocb = NULL;
}

/* Client asks for its next step: remember who asked, reply later. */
static int io_msg(resmgr_context_t *ctp, io_msg_t *msg, RESMGR_OCB_T *ocb)
{
    if (msg->i.mgrid != STEPPER_MGRID) {
        return ENOSYS;
    }
    if (!(((iofunc_ocb_t *)ocb)->ioflag & _IO_FLAG_WR)) {
        return EBADF; /* asking for steps needs a descriptor opened for writing */
    }
    if (waiting != -1) {
        return EBUSY; /* this tutorial serves one client at a time */
    }
    waiting = ctp->rcvid;
#ifdef PITFALL_3
    fprintf(stderr, "io_msg: ctp->rcvid %#llx stored as int %#x\n", (unsigned long long)ctp->rcvid, (unsigned)waiting);
#endif
    waiting_ocb = ocb;
    release();
    return _RESMGR_NOREPLY;
}

/* `echo N > /dev/stepper` grants N more steps. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char buf[32];
    size_t n;
    int status = iofunc_write_verify(ctp, msg, (iofunc_ocb_t *)ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    n = _IO_WRITE_GET_NBYTES(msg);
    if (n >= sizeof buf) {
        return E2BIG;
    }
    if (resmgr_msgread(ctp, buf, n, sizeof(msg->i)) != (int)n) {
        return EIO;
    }
    buf[n] = '\0';
    {
        char *end;
        long add = strtol(buf, &end, 10);
        if (end == buf) {
            return EINVAL; /* no number at all (also an empty line) */
        }
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
            end++; /* echo adds a newline */
        }
        if (end == buf || *end != '\0' || add < 0 || add > 1000000 ||
            (unsigned long)granted + (unsigned long)add > 1000000UL) {
            return EINVAL; /* "abc", "3abc", "-1" or absurd values are rejected */
        }
        granted += (unsigned)add;
    }
    release();
    _IO_SET_WRITE_NBYTES(ctp, n);
    return _RESMGR_NPARTS(0);
}

/* `cat /dev/stepper` prints the current state. */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    static char buf[128]; /* must outlive this call: the library sends it after we return */
    iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
    int len, status = iofunc_read_verify(ctp, msg, o, NULL);
    size_t n;
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    len = snprintf(buf, sizeof buf, "step %u, granted %u, client %s\n", step, granted,
                   waiting != -1 ? "waiting" : "running or none");
    if (o->offset < 0) {
        return EINVAL;
    }
    if (o->offset >= len) {
        _IO_SET_READ_NBYTES(ctp, 0); /* end of file */
        return _RESMGR_NPARTS(0);
    }
    n = (size_t)len - (size_t)o->offset;
    if (n > msg->i.nbytes) {
        n = msg->i.nbytes;
    }
    /* let the resmgr library send the reply (also correct for combine messages) */
    _IO_SET_READ_NBYTES(ctp, n);
    SETIOV(ctp->iov, buf + o->offset, n);
    o->offset += (off_t)n;
    return _RESMGR_NPARTS(1);
}

/*
 * The client is REPLY-blocked on us. If it gets a signal (Ctrl-C, kill), the
 * kernel does not unblock it by itself: resource managers create their
 * channel with _NTO_CHF_UNBLOCK, so the kernel sends us an unblock pulse and
 * the client stays blocked until we reply. Reply with EINTR right away.
 */
#ifndef PITFALL_2
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    struct _msg_info info;
    int status;

    /* let the default handler process the generic cases first */
    if ((status = iofunc_unblock_default(ctp, msg, (iofunc_ocb_t *)ocb)) != _RESMGR_DEFAULT) {
        return status;
    }
#ifdef PITFALL_3
    /* show why the match fails: the receive ID does not fit in an int */
    fprintf(stderr, "io_unblock: ctp->rcvid %#llx, waiting (int) %#x, equal %d\n",
            (unsigned long long)ctp->rcvid, (unsigned)waiting, ctp->rcvid == waiting);
#endif
    /* is it our waiting client, and does it still want to be unblocked? */
    if (ctp->rcvid == waiting && MsgInfo(ctp->rcvid, &info) != -1 &&
        (info.flags & _NTO_MI_UNBLOCK_REQ)) {
        MsgError(waiting, EINTR);
        waiting = -1;
        waiting_ocb = NULL;
    }
    return _RESMGR_NOREPLY;
}
#endif

/*
 * A client that disappears must not leave a stale receive ID behind.
 * Only forget it when *its* open file closes: `cat /dev/stepper` opens and
 * closes its own OCB too, and must not cancel the waiting client.
 */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
#ifdef PITFALL_1
    /* WRONG: every close forgets the client, also cat's and echo's (codelab step 5) */
    waiting = -1;
#else
    if (ocb == waiting_ocb) {
        if (waiting != -1) {
            MsgError(waiting, EBADF); /* another thread of the client may still wait */
        }
        waiting = -1;
        waiting_ocb = NULL;
    }
#endif
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

int main(void)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    resmgr_attr_t rattr;

    if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return 1;
    }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 512;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.msg = io_msg;
    io_funcs.write = io_write;
    io_funcs.read = io_read;
#ifndef PITFALL_2
    io_funcs.unblock = io_unblock; /* without it a waiting client ignores Ctrl-C (codelab step 6) */
#endif
    io_funcs.close_ocb = io_close_ocb;
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, "/dev/stepper", _FTYPE_ANY, 0, &connect_funcs, &io_funcs,
                      &attr) == -1) {
        perror("resmgr_attach");
        return 1;
    }
    if ((ctp = dispatch_context_alloc(dpp)) == NULL) {
        perror("dispatch_context_alloc");
        return 1;
    }
    for (;;) {
        /* keep our context if dispatch_block() fails: it returns NULL then */
        dispatch_context_t *next = dispatch_block(ctp);
        if (next == NULL) {
            if (errno == EINTR) {
                continue;
            }
            perror("dispatch_block");
            return 1;
        }
        ctp = next;
        dispatch_handler(ctp);
    }
}
