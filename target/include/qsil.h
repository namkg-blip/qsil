/*
 * qsil.h - controller-side API of the qsil lockstep SIL harness.
 *
 * A controller written against this API runs unchanged in two places:
 *   - on QNX 8.0, linked with libqsil (qsil_qnx.c), talking to the
 *     qsil-bus resource manager through QNX message passing;
 *   - on the development host, linked with qsil_host.c, as the
 *     back-to-back reference build.
 *
 * Typical controller:
 *
 *     qsil_init("cruise");
 *     qsil_sig v = qsil_input("wheel_speed_l");
 *     qsil_sig t = qsil_output("torque_cmd");
 *     while (qsil_step() == 1) {
 *         qsil_set(t, compute(qsil_get(v), qsil_dt()));
 *     }
 *     qsil_close();
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef QSIL_H
#define QSIL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int qsil_sig;

/* Name the controller. Call once, before declaring signals. 0 on success. */
int qsil_init(const char *controller_name);

/* Declare an input or output signal. Returns a handle >= 0, or -1. */
qsil_sig qsil_input(const char *name);
qsil_sig qsil_output(const char *name);

/*
 * Publish the outputs computed for the previous step and block until the
 * harness delivers the next step.
 * Returns 1 when a new step is ready, 0 when the run has ended, -1 on error.
 */
int qsil_step(void);

double qsil_get(qsil_sig s);
void qsil_set(qsil_sig s, double value);

/* Virtual time of the current step and the fixed step size. */
uint64_t qsil_time_ns(void);
double qsil_dt(void);
uint32_t qsil_step_index(void);

void qsil_close(void);

#ifdef __cplusplus
}
#endif

#endif /* QSIL_H */
