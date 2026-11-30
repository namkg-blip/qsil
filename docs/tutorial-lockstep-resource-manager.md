# Codelab: drive a QNX process in lockstep with a resource manager and a deferred MsgReply

**Time:** about 45 minutes once you have a QNX 8.0 target you can ssh into as root. Setting up QNX SDP 8.0 and a QEMU image the first time takes longer; see "Before you start".

## What you will build

Simulation and test tools often need to run a program **one step at a time**: let it compute one control cycle, stop it, change its inputs, let it run the next cycle. On QNX 8.0 you can do this with two native features and about 300 lines of C:

- a **resource manager** that owns a path, here `/dev/stepper`, and
- **message passing** where the server keeps a client blocked by simply **not replying yet**.

At the end, a client process runs exactly as many steps as you grant from the shell:

```
# echo 3 > /dev/stepper
# cat /tmp/client.out
step 1 (waited 1120.595 ms)
step 2 (waited 0.154 ms)
step 3 (waited 0.130 ms)
```

On the way you will meet three mistakes that are easy to make with deferred replies. We made all three while writing this codelab; the logs are in [`evidence/`](../evidence/).

This is the mechanism behind qsil, the lockstep test harness in this repository, but the codelab code stands alone. Code: [`examples/tutorial/`](../examples/tutorial/).

## Before you start

- QNX SDP 8.0 installed through the QNX Software Center (free license for personal, non-commercial use from [QNX Everywhere](https://www.qnx.com/getqnx)).
- A QNX 8.0 target with ssh as root. A QEMU image from `mkqnximage` works; the README section "Running on QNX 8.0 (QEMU)" shows how this repository builds and boots one on Windows (`tools/run-qemu.ps1` forwards ssh to `localhost:2222`). On a board, replace `-P 2222 root@127.0.0.1` with your target's address. The `-c aes128-ctr -o MACs=hmac-sha2-256` options work around a "Corrupted MAC on input" error of Windows' bundled OpenSSH against QEMU user networking.
- A shell with the SDP environment loaded (`qnxsdp-env.bat` or `source qnxsdp-env.sh`).

If you already followed the README, `qsil demo --key vm_key` checks the whole setup in one command. If you have no target yet, this gets a QEMU one on Windows from the repository root (about 10 minutes; details and the aarch64 variant are in the README):

```bat
C:\Users\<you>\qnx800\qnxsdp-env.bat
ssh-keygen -t ed25519 -N "" -f vm_key
mkdir qnx-vm && cd qnx-vm
mkqnximage --type=qemu --arch=x86_64 --root=yes --hostname=qsil-target --ssh-ident=../vm_key.pub
cd ..
powershell -File tools\run-qemu.ps1 -VmDir qnx-vm
```

Check: `ssh -i vm_key -c aes128-ctr -o MACs=hmac-sha2-256 -p 2222 root@127.0.0.1 uname -a` prints `QNX qsil-target 8.0.0 ... x86_64`.

## Step 1: the idea in one picture

```
 stepclient                       stepper (resource manager)            shell
 ----------                       ---------------------------           -----
 MsgSend(fd, "next step?") ---->  io_msg(): remember rcvid,
         (blocked)                return _RESMGR_NOREPLY
                                                                 <----  echo 3 > /dev/stepper
                                  io_write(): granted += 3
 <----------------------------    release(): MsgReply(rcvid, step=1)
 runs step 1
 MsgSend(...) ----------------->  io_msg(): granted > 0, reply at once
 ...
```

QNX message passing is synchronous: `MsgSend()` blocks until the receiver calls `MsgReply()` (the client is REPLY-blocked). Nothing forces the receiver to reply inside the handler. If the handler stores the receive ID and returns `_RESMGR_NOREPLY`, the client stays blocked, using no CPU, until the server decides to answer. That is the whole trick.

## Step 2: a message both sides agree on

[`stepper_msg.h`](../examples/tutorial/stepper_msg.h) defines a private manager ID so the resource manager can recognise our message among all the I/O messages it receives:

```c
#define STEPPER_MGRID (_IOMGR_PRIVATE_BASE + 0x52)

typedef struct {
    uint32_t step;
} stepper_reply_t;
```

The request is just the standard `struct _io_msg` header with `type = _IO_MSG` and our `mgrid`.

## Step 3: the resource manager

[`stepper.c`](../examples/tutorial/stepper.c) attaches `/dev/stepper` and installs five handlers. The core is `io_msg` and `release`:

```c
static unsigned granted;      /* steps granted but not yet handed out */
static unsigned step;         /* steps handed out so far              */
static rcvid_t waiting = -1;  /* client blocked in MsgSend()          */
static void *waiting_ocb;     /* the open file that client is using   */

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

static int io_msg(resmgr_context_t *ctp, io_msg_t *msg, RESMGR_OCB_T *ocb)
{
    if (msg->i.mgrid != STEPPER_MGRID) {
        return ENOSYS;
    }
    if (!(((iofunc_ocb_t *)ocb)->ioflag & _IO_FLAG_WR)) {
        return EBADF;         /* asking for steps needs a descriptor opened for writing */
    }
    if (waiting != -1) {
        return EBUSY;
    }
    waiting = ctp->rcvid;
    waiting_ocb = ocb;
    release();
    return _RESMGR_NOREPLY;   /* do not reply now */
}
```

`io_write` turns `echo N > /dev/stepper` into `granted += N` and calls `release()`. It checks that the whole input is a small non-negative number, so `-1` and `3abc` are refused with `EINVAL`. `io_read` lets `cat /dev/stepper` print the state. It does not call `MsgReply()` itself: it tells the resource manager library what to send (`_IO_SET_READ_NBYTES()`, `SETIOV()`, `return _RESMGR_NPARTS(1)`), as in QNX's own `io_read` sample, and the library sends the reply. The deferred reply is only for `io_msg`, where it is the point. Registration is the usual resource manager boilerplate:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
io_funcs.msg = io_msg;
io_funcs.write = io_write;
io_funcs.read = io_read;
io_funcs.unblock = io_unblock;
io_funcs.close_ocb = io_close_ocb;
iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);
resmgr_attach(dpp, &rattr, "/dev/stepper", _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr);
```

## Step 4: the client

[`stepclient.c`](../examples/tutorial/stepclient.c) opens the path and sends the request in a loop. A file descriptor on QNX is also a connection ID, so `MsgSend()` goes straight to the resource manager:

```c
int fd = open("/dev/stepper", O_RDWR);
req.type = _IO_MSG;
req.combine_len = sizeof req;
req.mgrid = STEPPER_MGRID;
req.subtype = 0;

for (;;) {
    uint64_t t0 = ClockCycles();
    if (MsgSend(fd, &req, sizeof req, &rep, sizeof rep) == -1) {   /* blocks until granted */
        perror("MsgSend");   /* an interrupted client ends here (Steps 6 and 7) */
        return 1;
    }
    uint64_t t1 = ClockCycles();
    printf("step %u (waited %.3f ms)\n", rep.step,
           (double)(t1 > t0 ? t1 - t0 : 0) * 1000.0 / (double)cps);
    fflush(stdout);   /* the output goes to a file in Step 8 */
    /* ... one control step would run here ... */
}
```

**Checkpoint.** The three files in [`examples/tutorial/`](../examples/tutorial/) (`stepper.c`, `stepclient.c`, `stepper_msg.h`) are complete at this point; you can build and run them now with Step 8: the first `cat` prints `client waiting`, and after the first `echo` the client's output file starts with `step 1`. Steps 5 to 7 explain three details of `stepper.c` (two handlers and one type) that each fix a real failure, and show how to bring each failure back.

`ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` measure how long the client was held.

## Step 5: pitfall 1, forgetting the client on the wrong close

A client can close its file or exit while it waits. The server must then forget its receive ID. A first attempt does this in `io_close_ocb`:

```c
/* WRONG */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    waiting = -1;
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}
```

On QNX 8.0 this loses steps ([`evidence/tutorial-closeocb-bug.txt`](../evidence/tutorial-closeocb-bug.txt)):

```
$ echo 3 > /dev/stepper
$ cat /dev/stepper
step 0, granted 3, client running or none
```

Try it: build `stepper.c` with `-DPITFALL_1` and run the check at the end of Step 8 ("Bring a pitfall back"); the second `cat` prints this line instead of `client waiting`.

`cat /dev/stepper` and `echo 3 > /dev/stepper` open and close **their own** OCB on the same path, and every close cleared the waiting client. Remember which OCB the client uses and only forget it when that one closes:

```c
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if (ocb == waiting_ocb) {
        if (waiting != -1) {
            MsgError(waiting, EBADF); /* another thread of the client may still wait */
        }
        waiting = -1;
        waiting_ocb = NULL;
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}
```

## Step 6: pitfall 2, a client that cannot be interrupted

Press Ctrl-C on a waiting client, or send it SIGINT. Without more code it does not die ([`evidence/tutorial-unblock-before.txt`](../evidence/tutorial-unblock-before.txt)):

```
$ slay -s INT stepclient
$ pidin -p stepclient     (2 s after SIGINT)
     pid tid name                         prio STATE          Blocked
 5308441   1 ./stepclient                  10r REPLY          5296152
```

It stays REPLY-blocked until the next step is granted. Try it with `-DPITFALL_2`, which leaves `io_funcs.unblock` unset ("Bring a pitfall back" in Step 8). The resource manager library creates its channel with `_NTO_CHF_UNBLOCK`, so the kernel does not release a REPLY-blocked client on a signal by itself: it tells the server with an unblock pulse, which the library turns into a call to the `io_unblock` handler, and waits for the server to reply. Following the QNX documentation ("Handling client unblocking due to signals or timeouts"), let the default handler process the generic cases first, confirm with `MsgInfo()` that the client really asked to be unblocked, then answer it with an error:

```c
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    struct _msg_info info;
    int status;

    if ((status = iofunc_unblock_default(ctp, msg, (iofunc_ocb_t *)ocb)) != _RESMGR_DEFAULT) {
        return status;
    }
    if (ctp->rcvid == waiting && MsgInfo(ctp->rcvid, &info) != -1 &&
        (info.flags & _NTO_MI_UNBLOCK_REQ)) {
        MsgError(waiting, EINTR);
        waiting = -1;
        waiting_ocb = NULL;
    }
    return _RESMGR_NOREPLY;
}
```
## Step 7: pitfall 3, a receive ID is not an int

Our first `io_unblock` matched the receive ID the same way, and the client still hung. The receive ID had been stored in an `int`:

```c
static int waiting = -1;   /* WRONG on QNX 8 */
```

On QNX 8.0 `rcvid_t` is a 64-bit signed type, where earlier releases used `int`; the [QNX 8.0 migration guide](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxsdp.migration/topic/kernel.html) warns about exactly this comparison in unblock handlers. Storing it in an `int` cuts off the upper bits, after which `ctp->rcvid == waiting` does not match and the unblock request goes unanswered. The `-DPITFALL_3` build prints both values: a receive ID of `0x4009000100000001` was stored as `0x1`, and the handler saw `equal 0` ([`evidence/tutorial-int-rcvid-values.txt`](../evidence/tutorial-int-rcvid-values.txt)). In that run `MsgReply()` with the truncated value still reached the client, which is why only the unblock path broke; that is an observation, not documented behaviour. Try it with `-DPITFALL_3`, which declares `waiting` as an `int` ("Bring a pitfall back" in Step 8): the client again ignores SIGINT, and `qcc -Wall` compiles that line without a warning ([`evidence/tutorial-int-rcvid-bug.txt`](../evidence/tutorial-int-rcvid-bug.txt)). Use the type the API gives you:

```c
static rcvid_t waiting = -1;
```

With both fixes the interrupted client exits at once ([`evidence/tutorial-unblock-after.txt`](../evidence/tutorial-unblock-after.txt)):

```
$ slay -s INT stepclient
$ pidin -p stepclient     (1 s after SIGINT)
     pid tid name                         prio STATE          Blocked
$ cat /dev/stepper
step 5, granted 0, client running or none
```

## Step 8: build and run

On the host, from the repository root (where the README's QEMU steps created `vm_key`):

```bat
qcc -Vgcc_ntox86_64 -Wall -O2 -o examples\tutorial\stepper examples\tutorial\stepper.c
qcc -Vgcc_ntox86_64 -Wall -O2 -o examples\tutorial\stepclient examples\tutorial\stepclient.c
scp -i vm_key -c aes128-ctr -o MACs=hmac-sha2-256 -P 2222 examples\tutorial\stepper examples\tutorial\stepclient root@127.0.0.1:/tmp/
```

For aarch64 targets use `-Vgcc_ntoaarch64le`.

On the target:

```sh
cd /tmp; chmod +x stepper stepclient
./stepper & sleep 1
./stepclient > /tmp/client.out & sleep 1
cat /dev/stepper
echo 3 > /dev/stepper
cat /dev/stepper
echo 2 > /dev/stepper
cat /dev/stepper
cat /tmp/client.out
echo -1 > /dev/stepper; echo "exit status $?"
echo 3abc > /dev/stepper; echo "exit status $?"
```

Output recorded on QNX 8.0 x86_64 under QEMU ([`evidence/tutorial-run-qemu.txt`](../evidence/tutorial-run-qemu.txt)):

```
step 0, granted 0, client waiting
step 3, granted 0, client waiting
step 5, granted 0, client waiting
step 1 (waited 1120.595 ms)
step 2 (waited 0.154 ms)
step 3 (waited 0.130 ms)
step 4 (waited 3071.189 ms)
step 5 (waited 0.407 ms)
exit status 1
exit status 1
```

Steps 1 and 4 waited about one and three seconds because they were held until the next `echo`. The others were already granted and came back in well under a millisecond. Invalid input is refused. (Times under QEMU without hardware acceleration are only indicative.)

### Bring a pitfall back

First stop the running programs on the target (`slay -f stepclient stepper`: a running binary cannot be overwritten). Then build the resource manager with one of the switches over the normal binary, copy it, and on the target run the same steps plus a SIGINT to the waiting client:

```bat
qcc -Vgcc_ntox86_64 -Wall -O2 -DPITFALL_2 -o examples\tutorial\stepper examples\tutorial\stepper.c
scp -i vm_key -c aes128-ctr -o MACs=hmac-sha2-256 -P 2222 examples\tutorial\stepper root@127.0.0.1:/tmp/
```

```sh
cd /tmp; chmod +x stepper
./stepper & sleep 1
./stepclient > /tmp/client.out & sleep 1
cat /dev/stepper; echo 3 > /dev/stepper; cat /dev/stepper
slay -s INT stepclient; sleep 2; pidin -p stepclient
```

With the fixed build `pidin` lists no process; with `-DPITFALL_1`, `-DPITFALL_2` or `-DPITFALL_3` the client is still `REPLY`-blocked, and with `-DPITFALL_1` the second `cat` also shows `granted 3, client running or none`. Rebuild without a switch afterwards.

**Checkpoint for the pitfalls.** One recording of the fixed build and of the three `-DPITFALL_n` builds, each doing `cat`, `echo 3`, `cat`, then SIGINT to the waiting client, is in [`evidence/tutorial-pitfall-flags.txt`](../evidence/tutorial-pitfall-flags.txt) together with the script. Only the fixed build lets the client exit; `PITFALL_1` also loses the granted steps.

## Clean up

```sh
slay -f stepclient stepper
rm /tmp/stepper /tmp/stepclient /tmp/client.out
```

## Troubleshooting

- `resmgr_attach: Operation not permitted`: attaching a path needs root (or the `PROCMGR_AID_PATHSPACE` ability).
- `open /dev/stepper: No such file or directory`: start `stepper` first and wait a moment.
- `cannot execute - Permission denied` after `scp`: `chmod +x` the binaries.
- The client ignores Ctrl-C: check that `io_funcs.unblock` is set and that the receive ID is stored as `rcvid_t`.
- `scp` cannot find `vm_key`: run it from the folder that holds the key (the repository root if you followed the README), or give the key's full path.

## Where to go next

- Put inputs in the reply and outputs in the request, and you have a lockstep simulation bus. That is what [`target/qnx/qsil_bus.c`](../target/qnx/qsil_bus.c) does, with a TCP link to a plant model on the host.
- Release steps from a periodic timer pulse (`timer_create()` with `SIGEV_PULSE`, received through `pulse_attach()`) instead of `echo`, and the same structure becomes a paced loop that can count missed deadlines. qsil's paced mode does exactly that (`qsil-bus -P`, see the README).
- QNX documentation: "Handling client unblocking due to signals or timeouts" and "Handling _IO_MSG messages" in the Writing a Resource Manager guide, and the `MsgReply()` entry in the C Library Reference.
