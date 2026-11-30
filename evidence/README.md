# Evidence

Logs and transcripts from the runs described in the README, recorded on 2026-11-30 with the frozen build (suites, thermal, float variant, live fault, link drop, paced runs and the codelab; the target transcripts, readme-repro, SDP package list and the paced runs before the host timer fix are from 2026-11-29) on a Windows 11 host with QNX SDP 8.0 (Software Center lists 8.0.6; `sdp-package-versions.txt`), qcc 12.2.0 and QEMU 11.1.0. Local user paths are replaced by `<you>`. The bus's target string includes the CPU architecture (`x86_64`, `aarch64le`) from the third inspection round on; logs and runs recorded earlier (`aarch64-fma-finding.md`, `suite-qnx-aarch64-vs-host-default-fma.log`, `../runs/aarch64-fma-default/`) show only the board (`x86pc`, `QEMU_virt`).

## Findings
| File | What it shows |
|---|---|
| `aarch64-controller-fma-finding.md` | **The controller under test** (`thermal`) differs on QNX aarch64 because of FMA contraction under default flags; explained down to the source line, with the tolerance decision |
| `thermal-fmadd-source-map.txt` | each aarch64 `fmadd` mapped to its source line (both `thermal.c:95`); 0 FMA instructions in the x86_64 object |
| `thermal-qnx-x86_64-vs-host.log`, `thermal-qnx-aarch64-vs-host.log`, `thermal-qnx-aarch64-ctrl-nofma-vs-host.log`, `thermal-aarch64-b2b-with-tolerance.log` | the runs behind that finding |
| `libm-probe-summary.txt` | QNX 8.0 libm vs the Windows host libm: last-bit differences for log/exp/sin/atan2/pow (program: `tools/probes/libmprobe.c`) |
| `aarch64-fma-finding.md`, `suite-qnx-aarch64-vs-host-default-fma.log`, `b2b-aarch64-fpcontract-off.log` | the same mechanism first found in qsil's own noise injector (a harness bug, now prevented by building harness code with `-ffp-contract=off`); recorded with an earlier version of qsil |
| `b2b-float-variant-on-qnx.log` | a `float` integrator variant of the cruise controller passes every check on QNX and is caught at step 1 |

## Builds, images, targets
| File | What it shows |
|---|---|
| `build-host.log`, `build-qnx-x86_64.log`, `build-qnx-aarch64le.log` | host and `qcc` builds (with `gcc --version` and `qcc -V`) |
| `mkqnximage-x86_64.log`, `mkqnximage-aarch64le.log`, `readme-repro.txt` | QEMU image builds; README steps re-run from an empty folder |
| `qemu-serial-x86_64.log`, `qemu-serial-aarch64le.log` | boot logs ending in `QNX ... 8.0.0` |
| `qemu11-virt-4.2-error.txt` | QEMU 11 rejects the versioned `virt-4.2` machine |
| `target-transcript-x86_64.txt`, `target-transcript-aarch64le.txt` | `uname -a`, running processes, `ls -l /dev/qsil`, `cat /dev/qsil` on each target |

## Runs
| File | What it shows |
|---|---|
| `suite-qnx-x86_64-vs-host.log`, `suite-qnx-aarch64-vs-host.log` | cruise scenarios on QNX, back-to-back against the host build (current code) |
| `link-drop-mid-run.txt` | the host runner is killed mid-run: the controller is released with an error (`Broken pipe`) and a fresh controller serves the next run, which passes |
| `paced-qnx-x86_64.txt`, `paced-qnx-aarch64le.txt` | paced mode (timer pulse, 2 ms, 5,000 steps, `qsil paced`): four runs, 0 idle for reference, then with one CPU-bound job per CPU at 5r, at 10r, and at 10r with the controller at FIFO 20; deadline misses by response time, response and step times, timer statistics. Reports: `../runs/paced-qnx-*/report.html` |
| `paced-before-host-timer-x86_64.txt`, `paced-before-host-timer-aarch64le.txt` | earlier paced runs before `qsil paced` raised the Windows timer resolution: the emulated 2 ms timer averaged 4.8 to 15.8 ms between pulses. Kept to show the emulator effect, not used for the results |
| `live-fault-from-shell.txt` | faults typed into `/dev/qsil` during a run: six malformed commands rejected, a valid one accepted; the run fails on purpose |
| `bus-unblock.txt` | controller interrupted while REPLY-blocked on the bus: unblock handled |

## Codelab
| File | What it shows |
|---|---|
| `tutorial-run-qemu.txt` | example output (`-1` and `3abc` refused) |
| `tutorial-closeocb-bug.txt` | pitfall 1 reproduced |
| `tutorial-unblock-before.txt`, `tutorial-unblock-after.txt` | pitfall 2: REPLY-blocked after SIGINT without an unblock handler; exits at once with it (`pidin` shows no process) |
| `tutorial-int-rcvid-bug.txt` | pitfall 3 reproduced: receive ID stored in an `int`, the client stays blocked, no warning with `-Wall` |
| `tutorial-int-rcvid-values.txt` | pitfall 3: the receive IDs printed by the `-DPITFALL_3` build (`0x4009000100000001` stored in an int as `0x1`, unblock match fails) |
| `tutorial-pitfall-flags.txt` | the codelab's three pitfalls brought back with `-DPITFALL_1/2/3` and the fixed build, on QNX 8.0 x86_64, with the script |

Recorded runs with HTML reports and `run.json` are in `../runs/`, with `b2b.json` wherever a suite or `compare` wrote one (the earlier `aarch64-fma-default` run predates that and also the move of scenarios into `scenarios/cruise/`, so its `run.json` names the old paths; its comparison is in `suite-qnx-aarch64-vs-host-default-fma.log`) (full traces are not committed, except one pair, `thermal-qnx-aarch64-vs-host/02_ntc_open`, so `qsil compare` can be re-run on committed data).
