/*
 * qsil_bus.c - the qsil signal bus for QNX 8.0.
 *
 * A resource manager that owns /dev/qsil:
 *   - controllers open it and exchange lockstep steps with QNX message
 *     passing (_IO_MSG, see qsil_msg.h). The bus holds each controller's
 *     MsgSend() without replying until the host runner delivers the next
 *     step, then answers with MsgReply() from the link thread;
 *   - `cat /dev/qsil` prints live bus state: run, step, signals, faults,
 *     controller timing;
 *   - `echo "fault wheel_speed_l stuck 0" > /dev/qsil` injects a fault into
 *     the running loop from the target shell, `echo clear` removes them.
 * A second thread serves the host runner over TCP (default port 7700),
 * using the same link code and fault injection as the host reference
 * build.
 *
 * Usage: qsil-bus [-p port] [-b bind-address] [-d path] [-v]
 *        qsil-bus -P period_us [-n steps] [-q pulse-priority] [-i name=value ...] [-d path]
 *        (paced mode, see below)
 *        -U user: after attaching the path, give up the path-attach ability
 *        and run as that user (QNX procmgr_ability() + setuid())
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <grp.h>
#include <pwd.h>
#include <sys/procmgr.h>
#include <sys/syspage.h>
#include <sys/utsname.h>
#include <time.h>

#include "qsil_link.h"
#include "qsil_msg.h"

#define LIVE_MAX 8

typedef struct {
    char sig[QSIL_NAME_MAX];
    char type[16];
    double param;
    double dur_s;
} live_fault;

static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t g_io_funcs;
static iofunc_attr_t g_attr;

/* Everything below is protected by g_mtx unless noted. */
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static qsil_frame g_sig;        /* signal table declared by the controller  */
static unsigned g_gen;          /* bumped on every controller registration  */
static int g_registered;        /* a controller has declared its signals    */
static void *g_ctrl_ocb;        /* open file of the registered controller   */
static rcvid_t g_pending = -1;  /* rcvid of controller blocked in STEP (64-bit) */
static int g_have_output;       /* controller finished current step         */
static double g_out[QSIL_MAX_SIG];
static uint64_t g_exec_ns;      /* compute time reported for last step      */
static int g_running;           /* host runner connected and stepping       */
static unsigned g_runs;
static uint64_t g_exec_max, g_exec_sum, g_exec_n;
static live_fault g_live[LIVE_MAX];
static int g_nlive;
static int g_clear_req;
static qsil_frame g_snap;       /* copy of the run frame for `cat`          */
static char g_target[160];

/* Owned by the link thread only. */
static qsil_frame g_f;

static int g_verbose;
static uint16_t g_port = QSIL_DEFAULT_PORT;
static const char *g_bind = "0.0.0.0";

/*
 * Paced mode (-P period_us -n steps): no host runner and no plant. A QNX
 * periodic timer delivers a pulse to the bus's own channel every period; each
 * pulse releases the controller's next step, if the controller is ready for
 * it. A controller that has not asked for its next step when the pulse arrives
 * may miss that deadline; a step whose response time (release to the next request,
 * measured here) exceeds the period is counted as a deadline miss. This measures scheduling (priorities, load), which
 * lockstep removes by design. Inputs are constants given with -i name=value.
 */
#define PACED_MAX_INPUTS 16
static unsigned g_paced_period_us;      /* 0: lockstep mode */
static unsigned g_paced_steps = 5000;
static int g_paced_prio = 30;            /* priority of the timer pulse and of the bus thread */
static struct {
    char name[QSIL_NAME_MAX];
    double value;
} g_paced_in[PACED_MAX_INPUTS];
static int g_paced_nin;
static unsigned g_paced_k;               /* steps released so far */
static unsigned g_paced_pulses;          /* pulses since the first release */
static unsigned g_paced_stall;           /* pulses in a row that found the controller not ready */
static unsigned g_paced_late;            /* steps so far whose response time exceeded the period */
static unsigned g_paced_misses;
static uint64_t g_paced_c0;              /* ClockCycles() of the first release */
static uint64_t g_paced_cps;
static uint64_t g_paced_last;            /* ClockCycles() of the previous pulse */
static uint64_t g_paced_ival_sum, g_paced_ival_min = UINT64_MAX, g_paced_ival_max;
static uint64_t *g_paced_exec;           /* controller step time per step, ns */
static uint64_t *g_paced_resp;           /* response time per step: release to next request, ns */
static uint64_t g_paced_release;          /* ClockCycles() at the last release (MsgReply) */
static uint64_t g_step_arrival;           /* ClockCycles() when the last STEP request arrived */
static unsigned g_paced_nexec;
static timer_t g_paced_timer;
static unsigned g_paced_wait;            /* pulses seen before the first release */

static void logf_(const char *fmt, ...)
{
    va_list ap;
    if (!g_verbose) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* resource manager handlers                                          */

static int io_msg(resmgr_context_t *ctp, io_msg_t *msg, RESMGR_OCB_T *ocb)
{
    union {
        struct _io_msg hdr;
        qsil_msg_register_t reg;
        qsil_msg_step_t step;
    } m;
    int n, i;

    if (msg->i.mgrid != QSIL_MGRID) {
        return ENOSYS;
    }
    /* driving the bus needs a descriptor opened for writing */
    if (!(((iofunc_ocb_t *)ocb)->ioflag & _IO_FLAG_WR)) {
        return EBADF;
    }
    n = resmgr_msgread(ctp, &m, sizeof m, 0);
    if (n < (int)sizeof(struct _io_msg)) {
        return EBADMSG;
    }

    switch (m.hdr.subtype) {
    case QSIL_OP_REGISTER:
        if (n < (int)sizeof m.reg || m.reg.nin < 0 || m.reg.nin > QSIL_MAX_SIG ||
            m.reg.nout < 0 || m.reg.nout > QSIL_MAX_SIG) {
            return EINVAL;
        }
        pthread_mutex_lock(&g_mtx);
        if (g_registered) {
            pthread_mutex_unlock(&g_mtx);
            return EBUSY; /* one controller per bus */
        }
        /* only the signal table is written here; the link thread copies it
           into its own frame when the next run starts */
        memset(&g_sig, 0, sizeof g_sig);
        m.reg.name[QSIL_NAME_MAX - 1] = '\0';
        if (!qlink_valid_name(m.reg.name)) {
            pthread_mutex_unlock(&g_mtx);
            return EINVAL; /* the name goes into the handshake line */
        }
        strcpy(g_sig.name, m.reg.name);
        /* every signal must be accepted, or the indices of the controller and
           the bus would no longer match */
        for (i = 0; i < m.reg.nin; i++) {
            m.reg.in_names[i][QSIL_NAME_MAX - 1] = '\0';
            if (qlink_add_signal(&g_sig, 1, m.reg.in_names[i]) != i) {
                memset(&g_sig, 0, sizeof g_sig);
                pthread_mutex_unlock(&g_mtx);
                return EINVAL;
            }
        }
        for (i = 0; i < m.reg.nout; i++) {
            m.reg.out_names[i][QSIL_NAME_MAX - 1] = '\0';
            if (qlink_add_signal(&g_sig, 0, m.reg.out_names[i]) != i) {
                memset(&g_sig, 0, sizeof g_sig);
                pthread_mutex_unlock(&g_mtx);
                return EINVAL;
            }
        }
        g_gen++;
        memset(&g_snap, 0, sizeof g_snap); /* no status left over from the previous controller */
        g_registered = 1;
        g_ctrl_ocb = ocb;
        g_pending = -1;
        g_have_output = 0;
        pthread_cond_broadcast(&g_cond);
        logf_("qsil-bus: controller '%s' registered %d in / %d out\n", g_sig.name, g_sig.nin,
              g_sig.nout);
        pthread_mutex_unlock(&g_mtx);
        return EOK; /* the resmgr library sends the reply */

    case QSIL_OP_STEP:
        if (n < (int)sizeof m.step) {
            return EBADMSG;
        }
        pthread_mutex_lock(&g_mtx);
        if (!g_registered || ocb != g_ctrl_ocb) {
            pthread_mutex_unlock(&g_mtx);
            return EPERM;
        }
        if (g_pending != -1) {
            pthread_mutex_unlock(&g_mtx);
            return EBUSY; /* one outstanding step per controller */
        }
        if (!m.step.first) {
            memcpy(g_out, m.step.out, sizeof(double) * (size_t)g_sig.nout);
            g_exec_ns = m.step.exec_ns;
            g_have_output = 1;
        }
        g_pending = ctp->rcvid; /* reply when the next step arrives */
        g_step_arrival = ClockCycles();
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_mtx);
        return _RESMGR_NOREPLY;

    default:
        return ENOSYS;
    }
}

/*
 * The controller is REPLY-blocked on us between steps. If it gets a signal
 * (Ctrl-C, slay) the kernel only tells us through an unblock pulse, because
 * resource managers create their channel with _NTO_CHF_UNBLOCK. Without this
 * handler the controller would stay blocked until the next step arrives.
 */
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    struct _msg_info info;
    rcvid_t rcvid = ctp->rcvid;
    int status;

    /* QNX docs: let the default handler process the generic cases first */
    if ((status = iofunc_unblock_default(ctp, msg, (iofunc_ocb_t *)ocb)) != _RESMGR_DEFAULT) {
        return status;
    }
    /* only answer if the client really asked to be unblocked (avoids a race
       with a MsgReply the link thread may have sent in the meantime) */
    if (MsgInfo(rcvid, &info) == -1 || !(info.flags & _NTO_MI_UNBLOCK_REQ)) {
        return _RESMGR_NOREPLY;
    }
    pthread_mutex_lock(&g_mtx);
    if (rcvid == g_pending) {
        g_pending = -1;
        g_have_output = 0;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_mtx);
        logf_("qsil-bus: controller unblocked by a signal\n");
        MsgError(rcvid, EINTR);
        return _RESMGR_NOREPLY;
    }
    pthread_mutex_unlock(&g_mtx);
    return _RESMGR_NOREPLY;
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&g_mtx);
    if (ocb == g_ctrl_ocb) {
        g_registered = 0;
        g_ctrl_ocb = NULL;
        g_have_output = 0;
        if (g_pending != -1) {
            /* another thread of the controller may still be waiting in STEP */
            MsgError(g_pending, EBADF);
            g_pending = -1;
        }
        pthread_cond_broadcast(&g_cond);
        logf_("qsil-bus: controller closed /dev/qsil\n");
    }
    pthread_mutex_unlock(&g_mtx);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static int render_status(char *b, size_t cap)
{
    size_t n = 0;
    int i;
    const qsil_frame *s = &g_snap;
#define PUT(...) do { if (n < cap) { int w_ = snprintf(b + n, cap - n, __VA_ARGS__); \
                      if (w_ > 0) n += (size_t)w_; } } while (0)
    pthread_mutex_lock(&g_mtx);
    if (g_paced_period_us > 0) {
        PUT("qsil-bus  %s  paced mode, period %u us\n", g_target, g_paced_period_us);
        PUT("controller: %s\n", g_registered ? g_sig.name : "none");
        {
            unsigned late = g_paced_late; /* kept by paced_pulse(): no scan on the dispatch thread */
            PUT("steps released %u of %u, deadline misses so far %u (response time > period)\n", g_paced_k,
                g_paced_steps, late);
            PUT("timer: %u pulses, %u found the controller not ready\n", g_paced_pulses, g_paced_misses);
        }
        pthread_mutex_unlock(&g_mtx);
        return (int)(n < cap ? n : cap - 1);
    }
    PUT("qsil-bus  %s  port %u  runs %u\n", g_target, (unsigned)g_port, g_runs);
    if (!g_registered) {
        PUT("controller: none (waiting for a controller to open /dev/qsil)\n");
    } else {
        PUT("controller: %s  state: %s\n", g_sig.name, g_running ? "RUNNING" : "waiting for host runner");
    }
    if (g_running || s->k > 0) {
        PUT("step %u  t = %.3f s  dt = %.3f ms\n", (unsigned)s->k, (double)s->t_ns * 1e-9,
            (double)s->dt_ns * 1e-6);
        if (g_exec_n > 0) {
            PUT("controller step time: mean %.2f us  max %.2f us  (%" PRIu64 " steps)\n",
                (double)g_exec_sum / (double)g_exec_n / 1000.0, (double)g_exec_max / 1000.0, g_exec_n);
        }
        PUT("inputs (sent -> seen by controller):\n");
        for (i = 0; i < s->nin; i++) {
            PUT("  %-20s %12.4f -> %12.4f\n", s->in_names[i], s->in_raw[i], s->in[i]);
        }
        PUT("outputs:\n");
        for (i = 0; i < s->nout; i++) {
            PUT("  %-20s %12.4f\n", s->out_names[i], s->out[i]);
        }
        PUT("faults:\n");
        if (s->nfaults == 0 && g_nlive == 0) {
            PUT("  none\n");
        }
        for (i = 0; i < s->nfaults; i++) {
            const qsil_fault *q = &s->faults[i];
            int act = s->t_ns >= q->t0_ns && s->t_ns < q->t1_ns;
            PUT("  %-20s %-7s %8.3f s .. %8.3f s  param %g  %s%s\n", s->in_names[q->sig],
                qlink_fault_name(q->type), (double)q->t0_ns * 1e-9,
                q->t1_ns > (uint64_t)1e17 ? INFINITY : (double)q->t1_ns * 1e-9, q->param,
                q->live ? "shell" : "scenario", act ? "  ACTIVE" : "");
        }
        for (i = 0; i < g_nlive; i++) {
            PUT("  %-20s %-7s (queued from shell)\n", g_live[i].sig, g_live[i].type);
        }
    }
    pthread_mutex_unlock(&g_mtx);
#undef PUT
    return (int)(n < cap ? n : cap - 1);
}

/* One snapshot per open: a reader that reads in several chunks gets one
   consistent picture, not pieces of different steps. */
typedef struct {
    iofunc_ocb_t ocb;
    char buf[8192];
    int len;
} status_ocb_t;

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    return calloc(1, sizeof(status_ocb_t));
}

static void ocb_free(IOFUNC_OCB_T *ocb)
{
    free(ocb);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    status_ocb_t *o = (status_ocb_t *)ocb;
    int status;
    size_t nbytes;
    if ((status = iofunc_read_verify(ctp, msg, &o->ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    if (o->ocb.offset < 0) {
        return EINVAL;
    }
    if (o->ocb.offset == 0 || o->len == 0) {
        o->len = render_status(o->buf, sizeof o->buf); /* also after an lseek */
    }
    if (o->ocb.offset >= o->len) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    nbytes = (size_t)o->len - (size_t)o->ocb.offset;
    if (nbytes > msg->i.nbytes) {
        nbytes = msg->i.nbytes;
    }
    /* reply through the resmgr library (works for combine messages too) */
    _IO_SET_READ_NBYTES(ctp, nbytes);
    SETIOV(ctp->iov, o->buf + o->ocb.offset, nbytes);
    o->ocb.offset += (off_t)nbytes;
    return _RESMGR_NPARTS(1);
}

/*
 * Commands written to /dev/qsil, one per line:
 *   fault <signal> <stuck|offset|noise|delay|nan|hold> [param] [duration_s]
 *   clear                       (removes faults injected from the shell)
 * Faults are only accepted while a run is in progress. The link thread merges
 * queued faults just before it waits for the next STEP, so a fault starts at the
 * next or the following step (cat /dev/qsil shows its start time); it lasts
 * duration_s (default: until the end of the run). Shell faults are therefore
 * not reproducible step for step; scenario faults are.
 * Every line is validated before any is applied.
 */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    char buf[512];
    char *line, *save = NULL;
    live_fault add[LIVE_MAX];
    int nadd = 0, clear = 0, status;
    size_t nbytes;

    if ((status = iofunc_write_verify(ctp, msg, (iofunc_ocb_t *)ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes >= sizeof buf) {
        return E2BIG;
    }
    if (resmgr_msgread(ctp, buf, nbytes, sizeof(msg->i)) != (int)nbytes) {
        return EIO;
    }
    buf[nbytes] = '\0';

    pthread_mutex_lock(&g_mtx);
    if (!g_running) {
        pthread_mutex_unlock(&g_mtx);
        return EAGAIN; /* no run in progress: nothing may leak into the next one */
    }
    for (line = strtok_r(buf, "\r\n", &save); line != NULL; line = strtok_r(NULL, "\r\n", &save)) {
        live_fault lf;
        char *tok[6], *ts = NULL, *t;
        int nt = 0;
        for (t = strtok_r(line, " \t", &ts); t != NULL && nt < 6; t = strtok_r(NULL, " \t", &ts)) {
            tok[nt++] = t;
        }
        if (nt == 0) {
            continue; /* blank line */
        }
        if (strcmp(tok[0], "clear") == 0 && nt == 1) {
            /* lines are applied in order: a clear also drops faults written before it */
            clear = 1;
            nadd = 0;
            continue;
        }
        /* fault <signal> <type> [param] [duration_s]: every token must parse */
        memset(&lf, 0, sizeof lf);
        lf.dur_s = -1.0;
        if (strcmp(tok[0], "fault") != 0 || nt < 3 || nt > 5 || strlen(tok[1]) >= sizeof lf.sig ||
            strlen(tok[2]) >= sizeof lf.type || (nt >= 4 && qlink_parse_num(tok[3], &lf.param) != 0) ||
            (nt == 5 && (qlink_parse_num(tok[4], &lf.dur_s) != 0 || !(lf.dur_s >= 1e-9 && lf.dur_s <= 1e6)))) {
            pthread_mutex_unlock(&g_mtx);
            return EINVAL;
        }
        strcpy(lf.sig, tok[1]);
        strcpy(lf.type, tok[2]);
        if (qlink_check_fault(&g_sig, lf.sig, lf.type, lf.param) != 0) {
            pthread_mutex_unlock(&g_mtx);
            return EINVAL;
        }
        if (nadd >= LIVE_MAX) {
            pthread_mutex_unlock(&g_mtx);
            return EINVAL;
        }
        add[nadd++] = lf;
    }
    /* Capacity, after the whole write is parsed. g_snap is refreshed together
       with every merge of queued faults, so it and g_nlive never disagree. */
    {
        int scenario = 0, shell = 0, i;
        for (i = 0; i < g_snap.nfaults; i++) {
            if (g_snap.faults[i].live) {
                shell++;
            } else {
                scenario++;
            }
        }
        if (clear || g_clear_req) {
            shell = 0; /* a pending clear (this write or an earlier one) removes them */
        }
        if (!clear) {
            shell += g_nlive;
        }
        if ((clear ? 0 : g_nlive) + nadd > LIVE_MAX || scenario + shell + nadd > QSIL_MAX_FAULTS) {
            pthread_mutex_unlock(&g_mtx);
            return EINVAL; /* fault table full */
        }
    }
    if (clear) {
        g_clear_req = 1;
        g_nlive = 0;
    }
    if (nadd > 0) {
        memcpy(&g_live[g_nlive], add, sizeof(live_fault) * (size_t)nadd);
        g_nlive += nadd;
    }
    pthread_mutex_unlock(&g_mtx);
    logf_("qsil-bus: shell queued %d fault(s)%s\n", nadd, clear ? ", clear" : "");
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

/* ------------------------------------------------------------------ */
/* host link thread                                                   */

static void snapshot(void)
{
    /* hist is large and not needed for status */
    memcpy(&g_snap, &g_f, offsetof(qsil_frame, hist));
}

/* Called with g_mtx held. io_write checked capacity and values, so every
   queued fault fits (dur_s is at most 1e6 s, so the ns value cannot overflow). */
static void merge_live_faults(void)
{
    int i;
    if (g_clear_req) {
        qlink_clear_live_faults(&g_f);
        g_clear_req = 0;
    }
    for (i = 0; i < g_nlive; i++) {
        /* before the first STEP the next step is step 0 */
        uint64_t t0 = g_f.started ? g_f.t_ns + g_f.dt_ns : 0;
        uint64_t t1 = g_live[i].dur_s > 0 ? t0 + (uint64_t)(g_live[i].dur_s * 1e9) : UINT64_MAX / 2;
        int idx = qlink_add_fault(&g_f, g_live[i].sig, g_live[i].type, t0, t1, g_live[i].param);
        if (idx >= 0) {
            g_f.faults[idx].live = 1;
        } else {
            fprintf(stderr, "qsil-bus: shell fault on %s could not be added\n", g_live[i].sig);
        }
    }
    g_nlive = 0;
    snapshot(); /* keep the capacity view of io_write in step with the frame */
}

static void *link_thread(void *arg)
{
    qsil_sock_t lfd = *(qsil_sock_t *)arg;
    qsil_conn c;

    for (;;) {
        int r;
        unsigned gen;
        /* a run needs a registered controller that is blocked in its first STEP */
        pthread_mutex_lock(&g_mtx);
        while (!g_registered || g_pending == -1) {
            pthread_cond_wait(&g_cond, &g_mtx);
        }
        pthread_mutex_unlock(&g_mtx);

        logf_("qsil-bus: waiting for host runner on port %u\n", (unsigned)g_port);
        if (qlink_accept(lfd, &c) != 0) {
            continue;
        }
        pthread_mutex_lock(&g_mtx);
        /* the controller may have exited while we waited in accept() */
        if (!g_registered || g_pending == -1) {
            pthread_mutex_unlock(&g_mtx);
            fprintf(stderr, "qsil-bus: runner connected but no controller is waiting; closing\n");
            qlink_close(&c);
            continue;
        }
        gen = g_gen;
        memcpy(&g_f, &g_sig, sizeof g_f); /* fresh frame: no state from earlier runs */
        snprintf(g_f.target, sizeof g_f.target, "%s", g_target);
        g_nlive = 0;
        g_clear_req = 0;
        g_exec_max = g_exec_sum = g_exec_n = 0;
        pthread_mutex_unlock(&g_mtx);

        if (qlink_handshake(&c, &g_f) != 0) {
            fprintf(stderr, "qsil-bus: handshake failed\n");
            qlink_close(&c);
            continue;
        }
        pthread_mutex_lock(&g_mtx);
        /* the controller may have gone during the handshake (TCP, unlocked) */
        if (!g_registered || g_pending == -1 || g_gen != gen) {
            pthread_mutex_unlock(&g_mtx);
            fprintf(stderr, "qsil-bus: controller went away during the handshake\n");
            qlink_close(&c);
            continue;
        }
        g_running = 1;
        g_runs++;
        snapshot();
        pthread_mutex_unlock(&g_mtx);
        logf_("qsil-bus: run %u started, dt %.3f ms, %d scenario faults\n", g_runs,
              (double)g_f.dt_ns * 1e-6, g_f.nfaults);

        for (;;) {
            qsil_reply_step_t rep;

            pthread_mutex_lock(&g_mtx);
            if (g_nlive > 0 || g_clear_req) {
                merge_live_faults();
            }
            pthread_mutex_unlock(&g_mtx);

            r = qlink_next(&c, &g_f); /* blocks on the socket; g_f is ours */

            pthread_mutex_lock(&g_mtx);
            if (!g_registered || g_pending == -1 || g_gen != gen) {
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: controller went away mid-run\n");
                r = -1;
                break;
            }
            if (r < 0) {
                /* link error or bad frame: not an END. The controller is
                   answered with an error below, so it exits instead of
                   reporting a clean finish or carrying state into the next run. */
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: host link failed mid-run\n");
                break;
            }
            memset(&rep, 0, sizeof rep);
            rep.status = r == 1 ? 1 : 0;
            rep.k = g_f.k;
            rep.t_ns = g_f.t_ns;
            rep.dt_ns = g_f.dt_ns;
            memcpy(rep.in, g_f.in, sizeof(double) * (size_t)g_f.nin);
            g_have_output = 0;
            if (MsgReply(g_pending, EOK, &rep, sizeof rep) == -1) {
                /* the controller died between its request and our reply */
                g_pending = -1;
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: reply to controller failed: %s\n", strerror(errno));
                r = -1;
                break;
            }
            g_pending = -1;
            if (r != 1) {
                pthread_mutex_unlock(&g_mtx);
                break;
            }
            /* wait for the controller to finish this step */
            while (g_registered && g_gen == gen && !(g_have_output && g_pending != -1)) {
                pthread_cond_wait(&g_cond, &g_mtx);
            }
            if (!g_registered || g_gen != gen) {
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: controller exited mid-run\n");
                r = -1;
                break;
            }
            memcpy(g_f.out, g_out, sizeof(double) * (size_t)g_f.nout);
            {
                uint64_t ex = g_exec_ns;
                g_exec_sum += ex;
                g_exec_n++;
                if (ex > g_exec_max) {
                    g_exec_max = ex;
                }
                snapshot();
                pthread_mutex_unlock(&g_mtx);
                if (qlink_send_out(&c, &g_f, ex) != 0) {
                    r = -1;
                    break;
                }
            }
        }
        if (r == 0) {
            qlink_send_bye(&c);
        }
        qlink_close(&c);
        pthread_mutex_lock(&g_mtx);
        if (r != 0 && g_gen == gen && g_pending != -1) {
            /* aborted run: release the waiting controller with an error, never
               with a next step, so a fresh controller serves the next run */
            MsgError(g_pending, EPIPE);
            g_pending = -1;
            g_have_output = 0;
        }
        g_running = 0;
        g_nlive = 0;
        g_clear_req = 0;
        pthread_mutex_unlock(&g_mtx);
        logf_("qsil-bus: run %u finished (%s)\n", g_runs, r == 0 ? "ok" : "aborted");
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* paced mode                                                         */

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint64_t pct(const uint64_t *v, unsigned n, unsigned per_mille)
{
    return n ? v[((uint64_t)n * per_mille) / 1000 < n ? ((uint64_t)n * per_mille) / 1000 : n - 1] : 0;
}

static void paced_report(void)
{
    double us = 1e-3;
    uint64_t period_ns = (uint64_t)g_paced_period_us * 1000u;
    unsigned late = 0, i;
    double elapsed_us = g_paced_last > g_paced_c0 ? (double)(g_paced_last - g_paced_c0) * 1e6 / (double)g_paced_cps : 0.0;
    double nominal = elapsed_us / (double)g_paced_period_us;

    /* the deadline is the end of the period: a step whose response time
       (release to the controller's next request) exceeds the period is late */
    for (i = 0; i < g_paced_nexec; i++) {
        if (g_paced_resp[i] > period_ns) {
            late++;
        }
    }
    qsort(g_paced_exec, g_paced_nexec, sizeof *g_paced_exec, cmp_u64);
    qsort(g_paced_resp, g_paced_nexec, sizeof *g_paced_resp, cmp_u64);

    printf("paced: target %s\n", g_target);
    printf("paced: controller '%s', period %u us, %u steps released\n", g_sig.name, g_paced_period_us, g_paced_k);
    printf("paced: deadline misses (response time > period): %u of %u steps (%.2f%%)\n", late, g_paced_nexec,
           g_paced_nexec ? 100.0 * late / g_paced_nexec : 0.0);
    printf("paced: response time (release to next request, measured by the bus) median %.1f us, p99 %.1f us, max %.1f us\n",
           pct(g_paced_resp, g_paced_nexec, 500) * us, pct(g_paced_resp, g_paced_nexec, 990) * us,
           pct(g_paced_resp, g_paced_nexec, 1000) * us);
    printf("paced: controller step time (its own measure, from when it resumed) median %.1f us, p99 %.1f us, max %.1f us\n",
           pct(g_paced_exec, g_paced_nexec, 500) * us, pct(g_paced_exec, g_paced_nexec, 990) * us,
           pct(g_paced_exec, g_paced_nexec, 1000) * us);
    printf("paced: timer: %u pulses delivered, %u of them found the controller not ready (%.2f%%); "
           "interval mean %.1f us, min %.1f us, max %.1f us; %.1f%% of the nominal %.0f periods released\n",
           g_paced_pulses, g_paced_misses, g_paced_pulses ? 100.0 * g_paced_misses / g_paced_pulses : 0.0,
           g_paced_pulses ? (double)g_paced_ival_sum / g_paced_pulses * us : 0.0,
           g_paced_pulses ? (double)g_paced_ival_min * us : 0.0, (double)g_paced_ival_max * us,
           nominal > 0 ? 100.0 * g_paced_k / nominal : 0.0, nominal);
    /* one machine-readable line for the host runner (qsil paced) */
    printf("paced-json: {\"controller\": \"%s\", \"period_us\": %u, \"steps\": %u, \"late\": %u, "
           "\"resp_us\": {\"p50\": %.1f, \"p90\": %.1f, \"p99\": %.1f, \"p999\": %.1f, \"max\": %.1f}, "
           "\"step_us\": {\"p50\": %.1f, \"p99\": %.1f, \"max\": %.1f}, "
           "\"pulses\": %u, \"not_ready\": %u, \"interval_us\": {\"mean\": %.1f, \"min\": %.1f, \"max\": %.1f}, "
           "\"nominal_periods\": %.1f, \"released\": %u, \"target\": \"%s\"}\n",
           g_sig.name, g_paced_period_us, g_paced_nexec, late, pct(g_paced_resp, g_paced_nexec, 500) * us,
           pct(g_paced_resp, g_paced_nexec, 900) * us, pct(g_paced_resp, g_paced_nexec, 990) * us,
           pct(g_paced_resp, g_paced_nexec, 999) * us, pct(g_paced_resp, g_paced_nexec, 1000) * us,
           pct(g_paced_exec, g_paced_nexec, 500) * us, pct(g_paced_exec, g_paced_nexec, 990) * us,
           pct(g_paced_exec, g_paced_nexec, 1000) * us, g_paced_pulses, g_paced_misses,
           g_paced_pulses ? (double)g_paced_ival_sum / g_paced_pulses * us : 0.0,
           g_paced_pulses ? (double)g_paced_ival_min * us : 0.0, (double)g_paced_ival_max * us, nominal, g_paced_k, g_target);
    fflush(stdout);
}
/* Runs on the dispatch thread (at the bus's own priority, -q: fixed-priority channel). */
static int paced_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    uint64_t now = ClockCycles();
    qsil_reply_step_t rep;
    int i, ready;

    pthread_mutex_lock(&g_mtx);
    if (g_paced_k > 0 && !g_registered) {
        /* the controller exited or was killed mid-run: end with what we have
           (before this pulse is counted, so the statistics are not skewed) */
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "qsil-bus: paced: controller went away after %u steps\n", g_paced_k);
        paced_report();
        exit(1);
    }
    if (g_paced_k == 0 && ++g_paced_wait > 10000000u / g_paced_period_us) {
        /* no controller ready within about 10 s of the first pulse */
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "qsil-bus: paced: no controller asked for a step within 10 s\n");
        exit(1);
    }
    if (g_paced_k > 0) {
        /* interval since the previous pulse: the release period actually achieved
           (ClockCycles() is synchronized across CPUs on QNX; guard anyway) */
        uint64_t ival = now > g_paced_last ? (uint64_t)((double)(now - g_paced_last) * 1e9 / (double)g_paced_cps) : 0;
        g_paced_pulses++;
        g_paced_ival_sum += ival;
        if (ival < g_paced_ival_min) {
            g_paced_ival_min = ival;
        }
        if (ival > g_paced_ival_max) {
            g_paced_ival_max = ival;
        }
    }
    g_paced_last = now;
    /* ready: blocked in STEP, and (except before the first step) with the
       outputs of the step it was given */
    ready = g_registered && g_pending != -1 && (g_paced_k == 0 || g_have_output);
    if (!ready) {
        if (g_paced_k > 0) {
            g_paced_misses++; /* still computing (or preempted) when the period ended */
            if (++g_paced_stall > 10000000u / g_paced_period_us) {
                /* registered but no next request for about 10 s: hung, not just late */
                unsigned k = g_paced_k;
                if (g_paced_nexec < g_paced_steps) {
                    /* count the hung step as a miss, so the report does not read 0% */
                    g_paced_resp[g_paced_nexec] = now > g_paced_release
                        ? (uint64_t)((double)(now - g_paced_release) * 1e9 / (double)g_paced_cps) : 0;
                    g_paced_exec[g_paced_nexec++] = 0;
                    g_paced_late++;
                }
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: paced: controller made no progress for 10 s after step %u\n", k);
                paced_report();
                exit(1);
            }
        }
        pthread_mutex_unlock(&g_mtx);
        return 0;
    }
    if (g_paced_k > 0 && g_paced_nexec < g_paced_steps) {
        /* response time is measured here, on the bus: from the release to the
           controller's next request, so it includes any time the controller
           waited for a CPU; the step time is the controller's own measure from
           when it resumed */
        g_paced_resp[g_paced_nexec] = g_step_arrival > g_paced_release
            ? (uint64_t)((double)(g_step_arrival - g_paced_release) * 1e9 / (double)g_paced_cps) : 0;
        g_paced_late += g_paced_resp[g_paced_nexec] > (uint64_t)g_paced_period_us * 1000u;
        g_paced_exec[g_paced_nexec++] = g_exec_ns;
    }
    memset(&rep, 0, sizeof rep);
    rep.status = g_paced_k < g_paced_steps ? 1 : 0;
    rep.k = g_paced_k;
    rep.dt_ns = (uint64_t)g_paced_period_us * 1000u;
    rep.t_ns = (uint64_t)g_paced_k * rep.dt_ns;
    for (i = 0; i < g_sig.nin; i++) {
        int j;
        for (j = 0; j < g_paced_nin; j++) {
            if (strcmp(g_sig.in_names[i], g_paced_in[j].name) == 0) {
                rep.in[i] = g_paced_in[j].value;
            }
        }
    }
    if (g_paced_k == 0) {
        /* every -i name must be an input of this controller: a typo would silently stay 0 */
        for (i = 0; i < g_paced_nin; i++) {
            int j, found = 0;
            for (j = 0; j < g_sig.nin; j++) {
                found |= strcmp(g_sig.in_names[j], g_paced_in[i].name) == 0;
            }
            if (!found) {
                pthread_mutex_unlock(&g_mtx);
                fprintf(stderr, "qsil-bus: paced: controller '%s' has no input '%s' (-i)\n", g_sig.name,
                        g_paced_in[i].name);
                exit(1);
            }
        }
        g_paced_c0 = now;
    }
    g_have_output = 0;
    g_paced_stall = 0;
    g_paced_release = ClockCycles();
    if (MsgReply(g_pending, EOK, &rep, sizeof rep) == -1) {
        g_pending = -1;
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "qsil-bus: paced: reply to the controller failed: %s\n", strerror(errno));
        paced_report();
        exit(1);
    }
    g_pending = -1;
    if (rep.status == 0) {
        struct itimerspec off;
        memset(&off, 0, sizeof off);
        timer_settime(g_paced_timer, 0, &off, NULL);
        pthread_mutex_unlock(&g_mtx);
        paced_report();
        exit(0);
    }
    g_paced_k++;
    pthread_mutex_unlock(&g_mtx);
    return 0;
}

static int paced_start(dispatch_t *dpp)
{
    struct sigevent ev;
    struct itimerspec its;
    int code, coid;

    g_paced_exec = calloc((size_t)g_paced_steps + 1, sizeof *g_paced_exec);
    g_paced_resp = calloc((size_t)g_paced_steps + 1, sizeof *g_paced_resp);
    g_paced_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (g_paced_exec == NULL || g_paced_resp == NULL || g_paced_cps == 0) {
        return -1;
    }
    if ((code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, paced_pulse, NULL)) == -1) {
        perror("pulse_attach");
        return -1;
    }
    if ((coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL)) == -1) {
        perror("message_connect");
        return -1;
    }
    SIGEV_PULSE_INIT(&ev, coid, g_paced_prio, code, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &g_paced_timer) == -1) {
        perror("timer_create");
        return -1;
    }
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = g_paced_period_us / 1000000u;
    its.it_value.tv_nsec = (long)(g_paced_period_us % 1000000u) * 1000;
    its.it_interval = its.it_value;
    if (timer_settime(g_paced_timer, 0, &its, NULL) == -1) {
        perror("timer_settime");
        return -1;
    }
    return 0;
}

/*
 * Attaching a path in the QNX path space needs root (PROCMGR_AID_PATHSPACE).
 * Once /dev/qsil is attached the bus needs none of root's abilities, so it
 * denies itself further path attachment, locks that, and becomes `user`.
 */
static int drop_privileges(const char *user)
{
    struct passwd *pw = getpwnam(user);
    int err;
    if (pw == NULL) {
        fprintf(stderr, "qsil-bus: no user '%s'\n", user);
        return -1;
    }
    err = procmgr_ability(0, PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK |
                                 PROCMGR_AID_PATHSPACE,
                          PROCMGR_AID_EOL);
    if (err != EOK) {
        fprintf(stderr, "qsil-bus: procmgr_ability: %s\n", strerror(err));
        return -1;
    }
    if (setgroups(0, NULL) != 0 || setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0) {
        perror("qsil-bus: setuid");
        return -1;
    }
    fprintf(stderr, "qsil-bus: now running as %s (uid %d), path attach ability denied and locked\n", user,
            (int)getuid());
    return 0;
}

static int listen_on(const char *addr, uint16_t port, qsil_sock_t *out)
{
    struct sockaddr_in a;
    int one = 1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return -1;
    }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, addr, &a.sin_addr) != 1) {
        fprintf(stderr, "qsil-bus: '%s' is not an IPv4 address\n", addr);
        close(s);
        return -1;
    }
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 1) != 0) {
        fprintf(stderr, "qsil-bus: cannot listen on %s:%u: %s\n", addr, (unsigned)port, strerror(errno));
        close(s);
        return -1;
    }
    *out = s;
    return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    const char *path = "/dev/qsil";
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    resmgr_attr_t rattr;
    static iofunc_funcs_t ocb_funcs = { _IOFUNC_NFUNCS, ocb_calloc, ocb_free };
    static iofunc_mount_t mount;
    pthread_t tid;
    static qsil_sock_t lfd;
    struct utsname u;
    int opt;

    const char *run_as = NULL;

    while ((opt = getopt(argc, argv, "p:b:d:vP:n:q:i:U:")) != -1) {
        switch (opt) {
        case 'p':
            {
                char *end;
                unsigned long v = strtoul(optarg, &end, 10);
                if (end == optarg || *end != '\0' || !isdigit((unsigned char)optarg[0]) || v < 1 || v > 65535) {
                    fprintf(stderr, "qsil-bus: bad -p %s\n", optarg);
                    return 1;
                }
                g_port = (uint16_t)v;
            }
            break;
        case 'b':
            g_bind = optarg;
            break;
        case 'd':
            path = optarg;
            break;
        case 'v':
            g_verbose = 1;
            break;
        case 'U':
            run_as = optarg;
            break;
        case 'P':
        case 'n':
        case 'q': {
            char *end;
            unsigned long v = strtoul(optarg, &end, 10);
            /* whole numbers in a sane range only */
            if (end == optarg || *end != '\0' || !isdigit((unsigned char)optarg[0]) || (opt == 'P' && (v < 100 || v > 10000000)) ||
                (opt == 'n' && (v < 1 || v > 10000000)) || (opt == 'q' && (v < 1 || v > 63))) {
                fprintf(stderr, "qsil-bus: bad -%c %s\n", opt, optarg);
                return 1;
            }
            if (opt == 'P') {
                g_paced_period_us = (unsigned)v;
            } else if (opt == 'n') {
                g_paced_steps = (unsigned)v;
            } else {
                g_paced_prio = (int)v;
            }
            break;
        }
        case 'i': {
            char *eq = strchr(optarg, '=');
            double v;
            if (eq == NULL || eq == optarg || g_paced_nin >= PACED_MAX_INPUTS || (size_t)(eq - optarg) >= QSIL_NAME_MAX ||
                qlink_parse_num(eq + 1, &v) != 0) {
                fprintf(stderr, "qsil-bus: bad -i %s (want name=value)\n", optarg);
                return 1;
            }
            memcpy(g_paced_in[g_paced_nin].name, optarg, (size_t)(eq - optarg));
            g_paced_in[g_paced_nin].value = v;
            g_paced_nin++;
            break;
        }
        default:
            fprintf(stderr, "usage: %s [-p port] [-b bind-address] [-d path] [-U user] [-v]\n"
                            "       %s -P period_us [-n steps] [-q priority] [-i name=value ...] [-d path] [-U user]\n",
                    argv[0], argv[0]);
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    if (uname(&u) == 0) {
        /* on QNX, uname's machine field is the board (x86pc, QEMU_virt); the
           CPU architecture comes from confstr(_CS_ARCHITECTURE) */
        char arch[32] = "unknown-arch";
        if (confstr(_CS_ARCHITECTURE, arch, sizeof arch) == 0) {
            snprintf(arch, sizeof arch, "unknown-arch");
        }
        snprintf(g_target, sizeof g_target, "%.32s %.32s %.40s %.24s %.24s", u.sysname, u.release,
                 u.version, u.machine, arch);
    } else {
        snprintf(g_target, sizeof g_target, "QNX (uname failed)");
    }

    if (g_paced_period_us > 0) {
        /* Paced mode: a fixed-priority channel. By default a server thread takes
           the priority of the client whose message it receives (priority
           inheritance), so a controller at priority 10 would pull the bus down to
           10, below the load, and delay the next timer pulse. With
           _NTO_CHF_FIXED_PRIORITY the bus keeps the priority it was started with. */
        int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK);
        if (chid == -1 || (dpp = dispatch_create_channel(chid, 0)) == NULL) {
            perror("dispatch_create_channel");
            return 1;
        }
    } else if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return 1;
    }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 4096;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs, _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read = io_read;
    g_io_funcs.write = io_write;
    g_io_funcs.msg = io_msg;
    g_io_funcs.unblock = io_unblock;
    g_io_funcs.close_ocb = io_close_ocb;
    /* owner and group of the bus process (root:root when started as root),
       read/write; nobody else */
    iofunc_attr_init(&g_attr, S_IFCHR | 0660, NULL, NULL);
    mount.funcs = &ocb_funcs;
    g_attr.mount = &mount;

    if (g_paced_period_us > 0) {
        if (g_paced_period_us < 100 || g_paced_steps == 0) {
            fprintf(stderr, "qsil-bus: paced mode needs -P >= 100 us and -n > 0\n");
            return 1;
        }
        /* Run the dispatch thread at the pulse priority explicitly: the QNX docs
           describe _NTO_CHF_FIXED_PRIORITY for messages only, so do not rely on
           pulses raising the thread. */
        {
            struct sched_param sp;
            memset(&sp, 0, sizeof sp);
            sp.sched_priority = g_paced_prio;
            if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != EOK) {
                fprintf(stderr, "qsil-bus: cannot run at priority %d\n", g_paced_prio);
                return 1;
            }
        }
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect_funcs, &g_io_funcs, &g_attr) == -1) {
            perror("resmgr_attach");
            return 1;
        }
        /* give up root before anything runs: the timer starts below */
        if (run_as != NULL && drop_privileges(run_as) != 0) {
            return 1;
        }
        if (paced_start(dpp) != 0) {
            return 1;
        }
        fprintf(stderr, "qsil-bus: %s paced mode on %s, period %u us, %u steps, bus and pulse priority %d\n", path,
                g_target, g_paced_period_us, g_paced_steps, g_paced_prio);
    } else {
        /* bind the TCP port first: /dev/qsil must only appear once the bus can serve runs */
        if (listen_on(g_bind, g_port, &lfd) != 0) {
            return 1; /* listen_on() printed the reason */
        }
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect_funcs, &g_io_funcs, &g_attr) == -1) {
            perror("resmgr_attach");
            return 1;
        }
        /* give up root before the host link starts accepting connections */
        if (run_as != NULL && drop_privileges(run_as) != 0) {
            return 1;
        }
        if (pthread_create(&tid, NULL, link_thread, &lfd) != 0) {
            perror("pthread_create");
            return 1;
        }
        pthread_setname_np(tid, "qsil-link");
        fprintf(stderr, "qsil-bus: %s ready on %s, host link on %s:%u\n", path, g_target, g_bind,
                (unsigned)g_port);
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
