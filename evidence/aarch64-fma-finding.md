# Finding: back-to-back caught FMA contraction on aarch64 (2026-11-29)

Target: QNX 8.0.0 (`uname`: `QNX 8.0.0 2026/10/30-09:09:47EDT QEMU_virt`; the CPU architecture `aarch64le` comes from `confstr(_CS_ARCHITECTURE)`, which the bus added to its handshake later), QEMU 11.1.0 `virt` machine, Cortex-A57.
Reference: the same sources built for the Windows host (MinGW-w64 GCC 16.2, x86_64).
QNX toolchain: `qcc -Vgcc_ntoaarch64le -std=gnu11 -O2` (QNX SDP 8.0, see `sdp-package-versions.txt`).

1. Default flags. Scenario `03_sensor_noise_robust` passes every functional check, but back-to-back reports DIFFERENT:
   ```
   [DIFFERENT] back-to-back 'Wheel-speed noise does not trip the monitor' (tolerance 0)
     ! torque_cmd             first differs at step 5025 (t=5.025 s): 10.426547489382301 vs 10.42654748938088, max diff 7.15e-12
     ! v_est                  first differs at step 5005 (t=5.005 s): 24.81207770188338 vs 24.812077701883375, max diff 2.13e-14
     ! wheel_speed_l@seen     first differs at step 5347 (t=5.347 s): 24.973305922774276 vs 24.973305922774273, max diff 1.78e-14
     ! wheel_speed_r@seen     first differs at step 5005 (t=5.005 s): 24.64422408523475 vs 24.644224085234747, max diff 2.13e-14
   ```
   The noise fault starts at 5.000 s. The first divergence is in an *input as seen by the controller* (`wheel_speed_r@seen`) at step 5005, the first step where the two roundings give different last bits. The noise injector computes `*v += (2.0 * u - 1.0) * q->param;` (`target/common/qsil_link.c`). Of the two fused operations, `2.0 * u - 1.0` cannot differ: multiplying by 2.0 is exact, so fusing it with the subtraction removes no rounding. The difference comes from the second one, `(...) * q->param + *v`.
   Full log: `evidence/suite-qnx-aarch64-vs-host-default-fma.log`, run data: `runs/aarch64-fma-default/`.

2. Cause. GCC in GNU C mode defaults to `-ffp-contract=fast` and fuses multiply-add into one `fmadd` instruction on aarch64 (one rounding instead of two). x86_64 without `-mfma` keeps separate multiply and add. Disassembly of `qsil_link.c` built for aarch64:
   ```
   default build:          2 fmadd/fmsub instructions, e.g.
        8e8:	1f450800 	fmadd	d0, d0, d5, d2
        8ec:	1f440400 	fmadd	d0, d0, d4, d1
   -ffp-contract=off:      0 fmadd/fmsub instructions
   ```

3. Fix. Rebuilt with `-ffp-contract=off`, same scenario:
   ```
   [EQUIVALENT] back-to-back 'Wheel-speed noise does not trip the monitor' (tolerance 0)
     A: Windows host-reference-build (host (cruise.exe))  (pass)
     B: QNX 8.0.0 2026/10/30-09:09:47EDT QEMU_virt (qsil-bus @ 127.0.0.1:7701)  (pass)
     = torque_cmd             bit-identical
     ...
   ```
   Log: `evidence/b2b-aarch64-fpcontract-off.log`.

Current state: `tools/build.py` builds all **harness** code (link, fault injection, bus, libqsil, host shim) with `-ffp-contract=off`, on host and QNX; the **controller** is built with exactly the flags given in `--ctrl-cflags`. `python tools/build.py qnx --arch aarch64le --harness-allow-fma` reproduces the harness behaviour described here.
