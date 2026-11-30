/*
 * cruise.c - example controller for qsil: an electric-vehicle cruise
 * control with a wheel-speed plausibility monitor.
 *
 * The same file is built for QNX 8.0 (linked with libqsil) and for the
 * development host (linked with qsil_host.c).
 *
 * Inputs
 *   v_set          requested speed [m/s]
 *   cc_enable      driver switch, 1 = cruise requested
 *   brake          brake pedal, 1 = pressed (cancels cruise)
 *   wheel_speed_l  left wheel speed sensor [m/s]
 *   wheel_speed_r  right wheel speed sensor [m/s]
 * Outputs
 *   torque_cmd     motor torque request [N m]
 *   cc_active      1 while cruise is controlling torque
 *   sensor_fault   1 once the plausibility monitor has latched a fault
 *   v_est          speed estimate used by the controller [m/s]
 *
 * Safety mechanism: the two wheel speeds must agree within SPD_TOL and be
 * finite. A disagreement that persists for FAULT_DEBOUNCE_S latches
 * sensor_fault, drops cruise, and ramps torque to zero (safe state).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>

#include "qsil.h"

#define KP 400.0              /* N m per (m/s)              */
#define KI 60.0               /* N m per (m/s * s)          */
#define T_MAX 300.0           /* motor torque limit [N m]   */
#define T_RAMP 1500.0         /* torque slew limit [N m/s]  */
#define SPD_TOL 1.0           /* allowed L/R mismatch [m/s] */
#define FAULT_DEBOUNCE_S 0.05 /* mismatch time to latch [s] */

/*
 * Build with -DCRUISE_FLOAT to keep the integrator in single precision:
 * a typical "memory optimisation" that back-to-back comparison exposes.
 */
#ifdef CRUISE_FLOAT
typedef float integ_t;
#else
typedef double integ_t;
#endif

static double clamp(double x, double lo, double hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

int main(void)
{
    qsil_sig in_vset, in_en, in_brake, in_wl, in_wr;
    qsil_sig out_t, out_act, out_fault, out_vest;
    integ_t integ = 0.0;
    double torque = 0.0, mismatch_since = -1.0, v_est = 0.0;
    int latched = 0, active = 0, r;

    if (qsil_init("cruise") != 0) {
        fprintf(stderr, "cruise: qsil_init failed\n");
        return 1;
    }
    in_vset = qsil_input("v_set");
    in_en = qsil_input("cc_enable");
    in_brake = qsil_input("brake");
    in_wl = qsil_input("wheel_speed_l");
    in_wr = qsil_input("wheel_speed_r");
    out_t = qsil_output("torque_cmd");
    out_act = qsil_output("cc_active");
    out_fault = qsil_output("sensor_fault");
    out_vest = qsil_output("v_est");

    while ((r = qsil_step()) == 1) {
        const double dt = qsil_dt();
        const double wl = qsil_get(in_wl);
        const double wr = qsil_get(in_wr);
        const int plausible = isfinite(wl) && isfinite(wr) && fabs(wl - wr) <= SPD_TOL;
        double target;

        /*
         * Plausibility monitor with debounce, latched until restart.
         * Time convention: each step samples inputs at t, computes, and
         * publishes outputs for t. A disagreement first seen at t0 latches
         * at the first step with t - t0 >= FAULT_DEBOUNCE_S, i.e. after the
         * disagreement has lasted the full debounce time.
         */
        if (!latched) {
            const double t = (double)qsil_time_ns() * 1e-9;
            if (plausible) {
                mismatch_since = -1.0;
            } else {
                if (mismatch_since < 0.0) {
                    mismatch_since = t;
                }
                if (t - mismatch_since >= FAULT_DEBOUNCE_S - 1e-9) {
                    latched = 1;
                }
            }
        }
        if (plausible) {
            v_est = 0.5 * (wl + wr);
        }

        active = !latched && qsil_get(in_en) > 0.5 && qsil_get(in_brake) < 0.5;

        if (active) {
            const double err = qsil_get(in_vset) - v_est;
            const double p = KP * err;
            double t_unsat;
            integ += KI * err * dt;
            t_unsat = p + integ;
            /* conditional integration anti-windup */
            if (t_unsat > T_MAX || t_unsat < -T_MAX) {
                integ -= KI * err * dt;
            }
            target = clamp(p + integ, -T_MAX, T_MAX);
        } else {
            integ = 0.0;
            target = 0.0;
        }

        /* slew limit: also gives the ramp-to-zero safe state */
        torque += clamp(target - torque, -T_RAMP * dt, T_RAMP * dt);

        qsil_set(out_t, torque);
        qsil_set(out_act, active ? 1.0 : 0.0);
        qsil_set(out_fault, latched ? 1.0 : 0.0);
        qsil_set(out_vest, v_est);
    }
    qsil_close();
    return r < 0 ? 1 : 0;
}
