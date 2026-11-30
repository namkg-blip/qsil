# qsil: open target-in-the-loop testing for QNX 8.0

qsil runs controller C code **as a real QNX 8.0 process** and closes the loop with a plant model on your development PC, one fixed time step at a time (lockstep). It is the processor-in-the-loop (PIL) idea known from automotive model-based tools, built from QNX's own primitives and released as open source:

- the controller talks to a **QNX resource manager** (`/dev/qsil`) with **native message passing**; the bus holds each `MsgSend()` without replying until the next step is due, so the controller advances exactly one step at a time;
- every run is judged against the **requirements written in the scenario file**;
- **sensor faults** (stuck, offset, noise, delay, NaN, hold) are injected deterministically from the scenario, or live from the QNX shell with `echo "fault ..." > /dev/qsil`;
- the same scenario runs on the QNX build and on a host build of **the same controller source**, and qsil compares every value **bit for bit** (back-to-back), or within a tolerance you set in absolute terms or in ulp;
- the controller's step time is measured on the target with `ClockCycles()` (elapsed time from when the controller resumes after its step is released to its next request, so it includes preemption during the step; in paced mode the bus also measures the full response time from the release);
- each run produces one self-contained HTML report.

Built for the QNX Global Hackathon (Developer Tooling & Host Tools). Tested on QNX 8.0 under QEMU for **x86_64 and aarch64le**, with a Windows 11 host.

## What it found

Two example controllers, six requirement scenarios, two QNX architectures. Every functional check passed everywhere (timing checks are reported, not judged, under QEMU). Back-to-back still found something:

- **In the code under test.** The thermal controller (`examples/thermal`), built with `-std=gnu11 -O2` and no floating-point option, as a product build easily is, gives a different temperature estimate on QNX aarch64 than on the host from step 1 or 3: up to 12 ulp in the temperature estimate; the fan duty differs by at most 2.53e-14 absolute (heat-step scenario), and in the wire-break scenario, where the duty is near zero, at most 1.6e-14 absolute but up to 4,197,660 ulp. The aarch64 object contains two `fmadd` instructions, both from the filter update `t_filt += alpha * (t_meas - t_filt)` (line 95); the x86_64 object has none. GCC in GNU C mode defaults to `-ffp-contract=fast` and fuses `a*b+c` where the ISA has FMA. Rebuilding only the controller with `-ffp-contract=off` makes the runs bit-identical. To accept the difference with a tight bound instead, give both tolerances, `--tol 1e-12 --ulp 32`: the near-zero fan duty needs the absolute bound, the 6 kOhm thermistor value needs the ulp bound, and either of these two alone still reports DIFFERENT (a looser absolute bound such as `--tol 1e-10` alone also accepts it). Whether that is acceptable is an engineering decision; qsil gives the numbers. [`evidence/aarch64-controller-fma-finding.md`](evidence/aarch64-controller-fma-finding.md)
- **In qsil itself, first.** The same mechanism had shown up in qsil's own noise injector. That was a harness bug; all harness code is now built with `-ffp-contract=off` so the harness's own arithmetic does not add contraction differences, while the controller is built with exactly the flags you choose. [`evidence/aarch64-fma-finding.md`](evidence/aarch64-fma-finding.md)
- **In the C library.** A probe of 20,000 inputs shows QNX 8.0's libm and the Windows host's libm returning different results for `log`, `exp`, `sin`, `atan2` and `pow` on 1.5% to 10% of inputs (`sqrt` is identical). In the thermal scenarios no difference attributable to `log()` reached the controller's outputs (with the controller built without contraction, the aarch64 run is bit-identical); qsil did not record the `log()` results themselves; a one-ulp difference in `log(rr / R0) / BETA` (about 3e-20 at 6 kOhm) is far below one ulp of the sum it is added to (about 4e-19), so it is usually rounded away. [`evidence/libm-probe-summary.txt`](evidence/libm-probe-summary.txt)

These are measured with the toolchain, C library and OS a QNX product would use (here under QEMU, not on hardware): the SDP's `qcc` 12.2 output for aarch64, QNX 8.0's libm, QNX 8.0 itself. FMA contraction as such is not QNX-specific; the point is that a target-in-the-loop run on the product's own OS and CPU shows it before hardware does, without a failing test to hint at it.

## How it works

```
 development PC (Windows; Linux in CI)                               QNX 8.0 target (QEMU or board)
 +-------------------------------+   TCP 7700   +-------------------------------------+
 | qsil runner (Python)          | <----------> | qsil-bus  (resource manager)        |
 |  - scenario.toml              |  STEP / OUT  |   /dev/qsil  <-- cat / echo from    |
 |  - plant model                |  hex floats  |                  the target shell   |
 |  - checks, report, b2b        |              |   faults applied here               |
 +-------------------------------+              |        ^  MsgSend / MsgReply        |
                                                |        v  (one round trip per step) |
                                                | controller process (your C code     |
                                                |   + libqsil)                        |
                                                +-------------------------------------+
```

1. The controller declares its signals with `qsil_input()` / `qsil_output()` and loops on `qsil_step()` (see [`target/include/qsil.h`](target/include/qsil.h)). Existing code needs this thin wrapper; after that the controller source is identical for the host and the QNX build.
2. On QNX, after the first call registers the controller, each `qsil_step()` is one `MsgSend()` on the `/dev/qsil` file descriptor with an `_IO_MSG` header. The message carries the outputs of the finished step. The bus returns `_RESMGR_NOREPLY`, and its link thread answers with `MsgReply()` when the runner delivers the next inputs.
3. Values cross the TCP link as C99 hex floats, so they are exact (NaN is sent as plain `nan`).
4. Fault injection is shared C code ([`target/common/qsil_link.c`](target/common/qsil_link.c)) used by the QNX bus and the host reference build, so a fault reaches the controller the same way in both.
5. The bus reports the target's identity in the handshake: `uname()` (OS, release, build, board) plus the CPU architecture from `confstr(_CS_ARCHITECTURE)`, for example `QNX 8.0.0 2026/10/30-09:09:47EDT QEMU_virt aarch64le`. Reports and logs record that string, not a label chosen by the runner.
6. If the host link fails in the middle of a run, the bus answers the waiting controller with an error (`EPIPE`), so it exits instead of finishing "cleanly" or carrying its state into the next run; `qsil-serve.sh` starts a fresh one ([`evidence/link-drop-mid-run.txt`](evidence/link-drop-mid-run.txt)).

### What lockstep tests, and what it does not

Lockstep makes runs reproducible: inputs and step order are fixed by the harness, so for a controller that computes each step from its inputs and state (as control code usually does), the result depends on the code, the compiler and its flags, the C library and the CPU architecture, not on scheduling. That is what back-to-back compares. Scheduling, preemption and jitter do not affect a lockstep run by design. qsil measures the controller's step time on the target, but under QEMU those numbers are not hardware timing (see below). Scheduling is what paced mode (next section) is for.

Lockstep is also slow on QEMU: the committed recorded runs reach 780 to 1,190 steps per second on QNX, against 11,600 to 22,000 for the host build, likely because every step is a TCP round trip through QEMU's user-mode network into an emulated CPU (the recorded suites ran on both VMs at once). A 35-second cruise scenario takes 34 to 44 seconds.

### Paced mode: the same controller under a real-time schedule

Lockstep answers "does it compute the same?". Paced mode asks "does it meet its deadlines on QNX, and what does that depend on?". `qsil-bus -P <period_us>` creates a periodic QNX timer (`timer_create()` with a `SIGEV_PULSE` sigevent) that delivers a pulse to the bus's own channel (`pulse_attach()` on the same dispatch structure that serves the path). Each pulse releases the controller's next step if the controller is waiting for it. The bus measures each step's **response time**, from the release (`MsgReply()`) to the controller's next request, so it includes any time the controller waited for a CPU; a step whose response time exceeds the period is a **deadline miss**. In paced mode the bus uses a fixed-priority channel (`_NTO_CHF_FIXED_PRIORITY`): by default a QNX server thread takes the priority of the client it is serving, which would pull the bus down to the controller's priority, where it would compete with the load in round robin. The bus also sets its own thread to the pulse priority (`-q`) explicitly: the QNX documentation describes the flag for messages only, so the code does not rely on pulses raising the thread. Inputs are constants (`-i name=value`) and there is no plant: this mode measures scheduling, not control. The controller binary is the same one used in lockstep.

`qsil paced` runs `target/qnx/qsil-paced.sh` on the target over ssh and writes `run.json` and an HTML report with one check per run (deadline misses at most 1% by default; the command exits with 1 if a judged run fails). The script runs the controller (priority 10, round robin) four times: idle, for reference; then with one CPU-bound job per CPU at a lower priority (5r), at the controller's own priority (10r), and at 10r again with only the controller raised to priority 20 FIFO. QNX 8.0 under QEMU, 2 ms period, 5,000 steps ([`runs/paced-qnx-x86_64/report.html`](runs/paced-qnx-x86_64/report.html), [`runs/paced-qnx-aarch64le/report.html`](runs/paced-qnx-aarch64le/report.html), logs in [`evidence/paced-qnx-x86_64.txt`](evidence/paced-qnx-x86_64.txt) and [`evidence/paced-qnx-aarch64le.txt`](evidence/paced-qnx-aarch64le.txt)):

| Run (controller priority, load) | Target | Deadline misses | Response time median / p99 | Releases vs nominal | Check |
|---|---|---|---|---|---|
| 10r, load at 5r | x86_64 | 5 of 5,000 (0.10%) | 87 / 439 us | 91.3% | pass |
|  | aarch64le | 7 of 5,000 (0.14%) | 116 / 632 us | 91.0% | pass |
| 10r, load at 10r | x86_64 | 3,165 of 5,000 (63.30%) | 2,108 / 5,528 us | 48.4% | fail |
|  | aarch64le | 3,230 of 5,000 (64.60%) | 2,170 / 5,602 us | 48.4% | fail |
| 20f, load at 10r | x86_64 | 4 of 5,000 (0.08%) | 83 / 317 us | 91.1% | pass |
|  | aarch64le | 9 of 5,000 (0.18%) | 103 / 568 us | 91.4% | pass |

With the load at the controller's own priority, most steps miss their deadline, the median response time grows from about 0.1 ms to more than 2 ms, and only about half of the nominal periods get a release at all; the QNX documentation gives the round-robin timeslice as four times the clock period (about 4 ms with the usual 1 ms tick), longer than the 2 ms period. Raising only the controller to priority 20 FIFO, with the same load still running, brings it back to the level of the run where the load had a lower priority. The controller's own step time (from when it resumed) has a median of 4 to 7 us in every run; the difference is the waiting.

These are QEMU numbers: read them as a comparison of runs on the same emulator, not as hardware timing. The emulated timer delivered pulses about every 2.2 ms on average instead of 2 ms, with bursts, which is why about 90% of the nominal periods get a release even in the passing runs. Each paced run had the PC to itself (the other VM idle). On a Windows host, `qsil paced` asks Windows for 1 ms timer resolution (`timeBeginPeriod`) while it runs. In an earlier recording without it, with the other VM idle, the emulated 2 ms timer averaged 4.8 to 15.8 ms between pulses across the two targets ([`evidence/paced-before-host-timer-x86_64.txt`](evidence/paced-before-host-timer-x86_64.txt), [`evidence/paced-before-host-timer-aarch64le.txt`](evidence/paced-before-host-timer-aarch64le.txt)); with it, about 2.2 ms. Since Windows 10 version 2004 the setting applies per process and Windows does not guarantee it for others, so treat this as an observed effect on this PC, not a guarantee. An idle reference run is also in the logs and reports, shown but not judged.
For finding out *why* a thread was late, QNX's System Profiler (kernel event traces) is the tool; paced mode is narrower: a deadline count for one controller under a chosen priority and load, from the same harness and binary as the lockstep tests.

To reproduce, after `deploy.py`: `qsil paced --key vm_key` (first VM) or `qsil paced --key vm_key --ssh-port 2223` (second VM).
## Quick start on the host (no QNX needed)

One command, from the repository root (Python 3.11+ and gcc on the PATH):

```sh
python -m pip install -e .
qsil demo                       # build the host reference controllers, run the cruise suite, open the report
qsil demo --key vm_key          # the same on a QNX 8.0 target (SDP environment loaded, target booted: see below)
```

The rest of this section does the same steps by hand.

Requirements: Python 3.11+, a C compiler (gcc or clang; on Windows, MinGW-w64).

The runner is a plain package in `host/` with no third-party runtime dependencies (installing it needs only setuptools). Either install it, which gives a `qsil` command (`qsil suite ...` instead of `python -m qsil suite ...`):

```sh
python -m pip install -e .
```

or put it on the Python path once per shell:

```sh
export PYTHONPATH=host                 # Linux / macOS shell (Linux runs in CI; macOS untested)
$env:PYTHONPATH="host"                 # Windows PowerShell
set PYTHONPATH=host                    # Windows cmd
```

Then, from the repository root:

```sh
python tools/build.py host
python -m qsil suite --scenarios scenarios/cruise --target "host:build/host/{controller}" --port 7790
```

`{controller}` is replaced by the controller named in each scenario, and `.exe` may be given or left out on any OS. Use a port that QEMU is not forwarding. All `python -m qsil` commands below assume `PYTHONPATH=host` (or use `qsil` after `pip install -e .`).

Tests: `python -m unittest discover -s tests -v` runs unit tests of the comparison, checks and protocol, re-checks the aarch64 finding from the committed `02_ntc_open` trace pair (different bit-exact and with either tolerance alone, equivalent with both), and runs both host suites (after `tools/build.py host`). `.github/workflows/ci.yml` runs the same on Linux and Windows runners on every push, plus the quick start (`pip install -e .`, `qsil demo --no-open`); the QNX side cannot run there (the SDP needs a license), so its runs are in `evidence/`.

## Examples

| Controller | What it is | Scenarios |
|---|---|---|
| [`examples/cruise/cruise.c`](examples/cruise/cruise.c) | EV cruise control (PI, anti-windup, torque slew limit) with a wheel-speed plausibility monitor | `scenarios/cruise/`: hill hold, stuck wheel sensor, noise robustness, brake cancel |
| [`examples/thermal/thermal.c`](examples/thermal/thermal.c) | battery cooling fan with an NTC thermistor (`log()` every step), derating and an open/short monitor | `scenarios/thermal/`: heat step, wire break with a 40 ms glitch that must not latch |

Both are deliberately small. On QNX-based vehicle computers the same pattern applies to supervisory functions such as ADAS or vehicle-motion monitors.

Time convention: each step samples inputs at t, computes, and publishes outputs for t. A monitor latches at the first step where the condition has lasted its debounce time (50 ms for the wheel speeds, 100 ms for the thermistor).

### Back-to-back catches a silent change

Build a variant of the cruise controller that keeps the integrator in `float` and compare it with the reference build:

```sh
python tools/build.py host --ctrl-cflags=-DCRUISE_FLOAT --suffix _float
python -m qsil run --scenario scenarios/cruise/01_hill_hold.toml --target host:build/host/cruise --port 7790 --out runs/a
python -m qsil run --scenario scenarios/cruise/01_hill_hold.toml --target host:build/host/cruise_float --port 7790 --out runs/b
python -m qsil compare runs/a runs/b
```

Both builds pass every functional check; back-to-back reports that `torque_cmd` first differs at step 1. The same holds when the float variant runs on QNX ([`evidence/b2b-float-variant-on-qnx.log`](evidence/b2b-float-variant-on-qnx.log)).

## Scenario files

```toml
[scenario]
controller = "cruise"
name = "Left wheel-speed sensor sticks at zero"
requirement = "SM-1: ... within 60 ms ..."
dt = 0.001
duration = 16.0

[plant]
model = "vehicle"          # vehicle | battery_thermal | yourpkg.module:YourPlant

[[drive]]                  # driver inputs, piecewise constant
t = 0.0
v_set = 25.0
cc_enable = 1
brake = 0

[[fault]]                  # stuck | offset | noise | delay | nan | hold
signal = "wheel_speed_l"
type = "stuck"
start = 12.0
value = 0.0

[[check]]                  # track | within | reaches | exec_time
id = "SM-1b"
name = "fault latched within 60 ms"
type = "reaches"
signal = "sensor_fault"
value = 1
after = 12.0
within = 0.060
```

`exec_time` checks use the worst case unless a `percentile` is given. With `--emulated` they are reported as information only. Back-to-back tolerances: `--tol <abs>` and/or `--ulp <n>` on `compare` and `suite`.

## Build flags

`tools/build.py` builds two kinds of code differently on purpose:

- **harness code** (link, fault injection, bus, libqsil, host shim) always with `-ffp-contract=off`, so qsil computes the same bits on every target;
- **controller code** (the code under test) with the common flags `-std=gnu11 -Wall -O2` plus exactly the flags in `--ctrl-cflags`, the same on host and QNX, so back-to-back compares what you would ship. GNU C mode matters here: it is what lets GCC contract `a*b+c` by default (ISO C mode such as `-std=c11` turns contraction off).

`--harness-allow-fma` reproduces the harness bug described above.

## Running on QNX 8.0 (QEMU)

Tested with **QNX SDP 8.0** (Software Center lists 8.0.6; package versions in [`evidence/sdp-package-versions.txt`](evidence/sdp-package-versions.txt)), QNX OS 8.0.0, **qcc 12.2.0** (`gcc_ntox86_64`, `gcc_ntoaarch64le`), **QEMU 11.1.0**, host **Windows 11**. QNX documents its QEMU images for Ubuntu hosts; that path (mkqnximage's own `--run`, bridge networking) has not been tested with qsil. With bridge networking, point `deploy.py --host` and `--target qnx:<ip>:7700` at the target's IP.

1. Get QNX SDP 8.0 through [QNX Everywhere](https://www.qnx.com/getqnx) (free for personal, non-commercial use) and install it with the QNX Software Center. For aarch64 images also install "QEMU Virtualization Drivers (Startup)" and the four "Virtualization Drivers" packages.
2. Build for QNX, and the host reference build that back-to-back compares against:
   ```bat
   C:\Users\<you>\qnx800\qnxsdp-env.bat
   python tools\build.py qnx                      :: x86_64
   python tools\build.py qnx --arch aarch64le     :: aarch64 (QEMU virt; Raspberry Pi 5 untested)
   python tools\build.py host
   ```
3. Build a QEMU image with root ssh access (qsil-bus attaches `/dev/qsil` in the path space). Use forward slashes in paths given to mkqnximage:
   ```bat
   ssh-keygen -t ed25519 -N "" -f vm_key
   mkdir qnx-vm && cd qnx-vm
   mkqnximage --type=qemu --arch=x86_64 --root=yes --hostname=qsil-target --ssh-ident=../vm_key.pub
   cd ..
   :: second VM for aarch64:
   mkdir qnx-vm-arm && cd qnx-vm-arm
   mkqnximage --type=qemu --arch=aarch64le --root=yes --hostname=qsil-arm --ssh-ident=../vm_key.pub
   cd ..
   ```
4. Boot it. On Windows, `tools/run-qemu.ps1` starts QEMU with user networking and forwards `localhost:2222 -> 22` and `localhost:7700 -> 7700`:
   ```powershell
   powershell -File tools\run-qemu.ps1 -VmDir qnx-vm
   ```
   For a second (aarch64) VM: `-VmDir qnx-vm-arm -SshPort 2223 -QsilPort 7701`. Inside every VM the bus listens on 7700; `-QsilPort` only chooses the port on your PC that forwards to it. QEMU 11 no longer has the versioned `virt-4.2` machine; the script uses `virt` with the same CPU.
5. Deploy and start the bus with a controller:
   ```sh
   python tools/deploy.py --key vm_key                       # cruise, first VM
   python tools/deploy.py --key vm_key --controller thermal
   python tools/deploy.py --key vm_key --port 2223 --arch aarch64le --controller thermal   # second VM
   ```
   ```
   qsil-bus: now running as qnxuser (uid 1000), path attach ability denied and locked
   qsil-bus: /dev/qsil ready on QNX 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64, host link on 0.0.0.0:7700
   qsil-serve: controller 'cruise' on /dev/qsil, host runner port 7700
   ```
6. Run the scenarios on QNX and compare against the host build (from the repository root, with `PYTHONPATH=host` as above):
   ```sh
   python -m qsil suite --scenarios scenarios/cruise --target qnx:127.0.0.1:7700 --ref "host:build/host/{controller}" --port 7710 --emulated
   ```
   ```
   SUITE SUMMARY
     PASS  Cruise holds speed over a 6% hill  b2b equivalent
     PASS  Left wheel-speed sensor sticks at zero  b2b equivalent
     PASS  Wheel-speed noise does not trip the monitor  b2b equivalent
     PASS  Brake pedal cancels cruise  b2b equivalent
   ```
   For the second VM use `--target qnx:127.0.0.1:7701` and another `--port` for the reference build. The runner refuses to run a scenario if the target runs a different controller than the scenario names.

To log in yourself: `ssh -i vm_key -p 2222 root@127.0.0.1`. Windows' bundled OpenSSH can fail against QEMU user networking with "Corrupted MAC on input"; add `-c aes128-ctr -o MACs=hmac-sha2-256` (deploy.py does).

### Poke the bus from the target shell

`/dev/qsil` is an ordinary QNX resource manager, so standard tools work on it while a run is in progress:

```sh
cat /dev/qsil                                   # live step, signals, faults, step time
echo "fault wheel_speed_r stuck 0" > /dev/qsil  # inject a fault into the running loop
echo "clear" > /dev/qsil                        # remove faults injected from the shell
```

Commands are only accepted while a run is in progress. The bus rejects the whole write with `EINVAL` (the shell shows exit status 1) for an unknown fault type or signal, a parameter or duration that is not a finite number, a fractional delay, extra words, or a full fault table, so a typo fails visibly. Six of these cases, including a non-finite duration, are logged on QNX in [`evidence/live-fault-from-shell.txt`](evidence/live-fault-from-shell.txt); the full-table case is checked by the same code path but not logged. Shell faults start at the next or the following step after you type them (`cat /dev/qsil` shows the start time), so such a run is not reproducible; the report labels altered intervals that no scenario fault explains as "live fault".

If the controller gets a signal while it waits for a step (Ctrl-C, `slay`), the bus's `io_unblock` handler (default handler first, then `MsgInfo()` to confirm the unblock request) answers the pending `MsgSend()` with `EINTR`, so the controller is released at once and closes the device ([`evidence/bus-unblock.txt`](evidence/bus-unblock.txt)).

### A note on timing numbers

Step times come from `ClockCycles()`, a free-running counter, read by the controller: they are the elapsed time from when it resumed to its next request, including any preemption or interrupt during the step, but not the time it waited for a CPU before resuming (paced mode's response time, measured by the bus from the release, includes that). Under QEMU the guest runs without hardware acceleration. The numbers show that the measurement works; they are not the performance of real hardware, and a measured maximum is not a worst-case execution time. Use `--emulated` on QEMU so timing checks are reported, not judged.

### Security

The bus starts as root, because attaching `/dev/qsil` in the path space needs the `PROCMGR_AID_PATHSPACE` ability. Right after attaching, `qsil-bus -U <user>` denies itself that ability and locks it (`procmgr_ability()`), then switches to that user (`setgroups()`, `setgid()`, `setuid()`); `qsil-serve.sh` and `qsil-paced.sh` do this with `qnxuser` when it exists ([`evidence/target-transcript-x86_64.txt`](evidence/target-transcript-x86_64.txt) shows the uid, the paced logs show the bus's own message). The controller under test still runs as root in these scripts. The device is `root:root`, mode 0660 (`crw-rw----`), so only root and members of group root can open it. It listens without authentication on all interfaces by default (`-b <address>` restricts it). That is fine for a QEMU guest behind user networking; on a board on a shared network, bind it to a private interface. The host reference build listens on 127.0.0.1 only.

## Tutorial

[Codelab: drive a QNX process in lockstep with a resource manager and a deferred MsgReply](docs/tutorial-lockstep-resource-manager.md) walks through the mechanism qsil is built on, with a standalone example of about 300 lines (`examples/tutorial/`), three pitfalls we actually hit, each reproduced on QNX with its log and a compile switch that brings it back, and output recorded on QNX 8.0.

## Where QNX is used (for reviewers)

| What | Where |
|---|---|
| Resource manager owning `/dev/qsil`: `resmgr_attach`, `iofunc_*`, custom `io_read` (per-open snapshot OCB), `io_write`, `io_msg`, `io_unblock`, `io_close_ocb` | [`target/qnx/qsil_bus.c`](target/qnx/qsil_bus.c) |
| Lockstep with native message passing: `MsgSend()` + `_IO_MSG` on the fd, deferred `MsgReply()` from the link thread, `MsgError(EINTR)` on unblock | [`target/qnx/qsil_qnx.c`](target/qnx/qsil_qnx.c) `qsil_step()`, [`target/qnx/qsil_bus.c`](target/qnx/qsil_bus.c) `io_msg()`, `io_unblock()`, `link_thread()` |
| `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` for step timing | [`target/qnx/qsil_qnx.c`](target/qnx/qsil_qnx.c) |
| Paced mode: periodic `timer_create()` with a `SIGEV_PULSE` sigevent, `pulse_attach()` on the resource manager's dispatch, `message_connect()`; priorities set with `on -p` | [`target/qnx/qsil_bus.c`](target/qnx/qsil_bus.c) `paced_start()`, `paced_pulse()`; [`target/qnx/qsil-paced.sh`](target/qnx/qsil-paced.sh) |
| Least privilege: `procmgr_ability()` denies and locks `PROCMGR_AID_PATHSPACE` after the attach, then `setuid()` to an ordinary user | [`target/qnx/qsil_bus.c`](target/qnx/qsil_bus.c) `drop_privileges()` |
| Target identity from `uname()` and `confstr(_CS_ARCHITECTURE)` in the handshake | [`target/qnx/qsil_bus.c`](target/qnx/qsil_bus.c) `main()` |
| QNX builds with `qcc -Vgcc_ntox86_64` and `-Vgcc_ntoaarch64le` | [`tools/build.py`](tools/build.py), [`evidence/build-qnx-*.log`](evidence/) |
| QEMU images from `mkqnximage`, boot on Windows | [`tools/run-qemu.ps1`](tools/run-qemu.ps1), [`evidence/mkqnximage-*.log`](evidence/), [`evidence/qemu-serial-*.log`](evidence/) |
| Runs on QNX 8.0 x86_64 and aarch64le | [`evidence/target-transcript-*.txt`](evidence/), [`evidence/`](evidence/README.md) logs |

## Related tools

- Processor-in-the-loop testing, where target-compiled code runs on the target in lockstep with a host model and is compared with a host build, is established practice in commercial model-based tools such as MathWorks Embedded Coder PIL.
- Commercial tools such as dSPACE TargetLink, Synopsys TPT and BTC EmbeddedPlatform automate MIL/SIL/PIL back-to-back testing; dSPACE VEOS, Vector vVIRTUALtarget and Synopsys Silver run virtual ECUs on the PC; MathWorks Simulink Real-Time uses QNX Neutrino as its real-time target OS for HIL and rapid prototyping.
- Open SIL frameworks such as Vector/Synopsys SIL Kit (which can be cross-built for QNX) and Eclipse OpenXilEnv connect simulation participants.
- QNX's own open-source [POSIX Publish Subscribe](https://github.com/qnx/qnx-posix-publish-subscribe) project is a resource-manager-based signal bus that works with `cat`/`echo` and offers simulation and playback; it does not drive a controller in virtual-time lockstep, judge requirements or compare host and target builds.

qsil's contribution is narrower: an open, dependency-free target-in-the-loop harness made of QNX's own primitives (a resource manager as the signal bus, deferred `MsgReply()` as the clock), with a closed-loop plant, requirement checks, shell-level fault injection and bit-exact back-to-back between host and QNX builds.

## Repository layout

```
target/include/qsil.h        controller API (same for QNX and host)
target/common/qsil_link.*    wire protocol + deterministic fault injection
target/qnx/qsil_bus.c        QNX resource manager /dev/qsil + host link thread
target/qnx/qsil_msg.h        _IO_MSG message layout shared by bus and libqsil
target/qnx/qsil_qnx.c        libqsil: MsgSend-based controller side
target/qnx/qsil-serve.sh     start the bus and keep a controller ready
target/qnx/qsil-paced.sh     paced (timer pulse) runs at chosen priorities and load
target/host/qsil_host.c      host reference build of the API
examples/cruise/, thermal/   example controllers
examples/tutorial/           codelab example (stepper resource manager + client)
host/qsil/                   Python runner: plants, scenarios, checks, report, compare
scenarios/cruise/, thermal/  example scenarios
tools/build.py               build for host or QNX (qcc)
tools/run-qemu.ps1           boot a mkqnximage QEMU image on Windows
tools/deploy.py              copy the QNX build to a target and start the bus
tools/probes/libmprobe.c     libm comparison program
tests/                       unit tests and host suites (CI: .github/workflows/ci.yml)
evidence/                    logs and transcripts from the runs described here
runs/                        recorded runs with HTML reports
docs/                        codelab
```

## How it was built

Built by one person for the QNX Global Hackathon, with an AI coding assistant (Claude) writing most of the code and documentation under the author's direction. See the Devpost entry for details.

## License

Apache License 2.0, see `LICENSE`.
