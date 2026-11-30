# Finding: the controller under test differs on QNX aarch64 (found 2026-11-29, logs re-recorded 2026-11-30 with the frozen build)

Controller under test: `examples/thermal/thermal.c` (battery cooling fan, NTC thermistor converted with `log()` on every 10 ms step, first-order filter `t_filt += alpha * (t_meas - t_filt)`).
Both builds use the compiler's default floating-point flags for the controller (`-std=gnu11 -O2` and no floating-point option), as a product build easily is. Only qsil's own harness code is built with `-ffp-contract=off`.

| Target (as reported by the bus) | Functional checks | Back-to-back against the Windows host build (bit-exact) |
|---|---|---|
| `QNX 8.0.0 ... x86pc x86_64` (QEMU) | 2/2 scenarios pass | EQUIVALENT, bit-identical (`thermal-qnx-x86_64-vs-host.log`) |
| `QNX 8.0.0 ... QEMU_virt aarch64le` (QEMU virt) | 2/2 scenarios pass | **DIFFERENT**: `t_est` differs from step 1 or 3, up to 12 ulp (`thermal-qnx-aarch64-vs-host.log`) |
| same, controller rebuilt with `-ffp-contract=off` | 2/2 pass | EQUIVALENT, bit-identical (`thermal-qnx-aarch64-ctrl-nofma-vs-host.log`) |

## Cause
The aarch64 controller object contains two fused multiply-adds under default flags. Built again with `-g` and disassembled with line numbers (`thermal-fmadd-source-map.txt`), both come from the same source line, the filter update on line 95 (the compiler duplicated it into two code paths):

```c
t_filt += alpha * (t_meas - t_filt);      /* thermal.c:95 */
```
```
 41c:	1f412d8b 	fmadd	d11, d12, d1, d11
 434:	1f412d8b 	fmadd	d11, d12, d1, d11
```
`alpha * (...) + t_filt` is computed with one rounding instead of two. GCC in GNU C mode defaults to `-ffp-contract=fast` and uses FMA where the ISA has it. The x86_64 QNX object of the same controller contains no FMA instruction (`ntox86_64-objdump -d`, 0 `vfmadd`/`vfmsub`/`vfnm`), because the default x86-64 target has none (an x86_64 build with `-mfma` or `-march=native` on a CPU with FMA would contract too, and then differ from this host build). Rebuilding only the controller with `-ffp-contract=off` makes the aarch64 run bit-identical, so the difference is fully explained by contraction. The cruise controller contains no FMA under default flags (`thermal-fmadd-source-map.txt` also lists its count) and is bit-identical on both architectures.

## Is it acceptable?
That is an engineering decision, and qsil gives the numbers. A value pair passes if it is within **either** tolerance that is set, and this controller needs both kinds (`thermal-aarch64-b2b-with-tolerance.log`):

| Tolerance | heat step | wire break | Why |
|---|---|---|---|
| `--ulp 32` alone | DIFFERENT | DIFFERENT | `fan_duty` is near zero at times (values such as 2.2e-6), where a difference of about 1.8e-15 is already 4,197,660 ulp (wire break; the largest absolute differences are 2.53e-14 in heat step and 1.6e-14 in wire break) |
| `--tol 1e-12` alone | DIFFERENT | DIFFERENT | `ntc_r` (as seen by the controller) is about 6,400 ohm, where 26 ulp is 2.4e-11 |
| `--tol 1e-12 --ulp 32` | EQUIVALENT | EQUIVALENT | each value is accepted by one of the two |
| `--tol 1e-10` alone | EQUIVALENT | EQUIVALENT | a looser absolute bound also covers it |

The thermistor input as seen by the controller differs because the closed loop feeds the controller's tiny difference back through the plant.

## C library
`libm-probe-summary.txt` (program: `tools/probes/libmprobe.c`, 20,000 inputs) shows that QNX 8.0's libm and the Windows host's libm return different results for `log`, `exp`, `sin`, `atan2` and `pow` on 1.5% to 10% of inputs, on both QNX architectures; `sqrt` (correctly rounded by IEEE 754) is identical. With the controller built with `-ffp-contract=off`, the aarch64 run is bit-identical in every output and every input the controller saw, so no difference attributable to `log()` reached the controller's outputs in these scenarios. qsil did not record the `log()` results themselves, and a last-bit difference in `log(rr / R0) / BETA` could be absorbed when it is added to the much larger `1 / T0`; we do not claim that `log()` returned identical bits.

## Earlier, in qsil itself
The same mechanism first showed up in qsil's own noise injector (`aarch64-fma-finding.md`). That was a harness bug; it is fixed by building all harness code with `-ffp-contract=off`, so the harness's own arithmetic does not add contraction differences.
