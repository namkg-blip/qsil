/*
 * thermal.c - example controller for qsil: battery-pack cooling fan with an
 * NTC thermistor input, over-temperature derating and a sensor monitor.
 *
 * It uses libm on every step (log() in the thermistor conversion), so its
 * results depend on the C library of the platform it runs on. That makes it
 * a good subject for back-to-back between a host build and a QNX build.
 *
 * Inputs
 *   ntc_r        thermistor resistance [ohm]
 *   t_set        coolant temperature target [degC]
 *   enable       1 = thermal management active
 * Outputs
 *   fan_duty     fan command 0..1
 *   t_est        temperature estimate [degC]
 *   derate       1 = request power derating (over-temperature or sensor fault)
 *   sensor_fault 1 once the thermistor reading has been out of range for 100 ms
 *
 * NTC model (beta equation): 1/T = 1/T0 + ln(R/R0)/B, T in kelvin.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>

#include "qsil.h"

#define R0 10000.0          /* ohm at T0                      */
#define T0_K 298.15         /* 25 degC                        */
#define BETA 3950.0         /* K                              */
#define R_MIN 100.0         /* below: short circuit           */
#define R_MAX 500000.0      /* above: open circuit            */
#define FAULT_DEBOUNCE_S 0.1
#define TAU_FILTER_S 0.5    /* measurement low-pass           */
#define KP 0.25             /* duty per degC                  */
#define KI 0.02             /* duty per degC*s                */
#define DERATE_ON_C 55.0
#define DERATE_OFF_C 50.0

static double clamp(double x, double lo, double hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

int main(void)
{
    qsil_sig in_r, in_set, in_en, out_duty, out_t, out_derate, out_fault;
    double t_filt = 25.0, integ = 0.0, alpha = 0.0, fault_since = -1.0;
    int have_t = 0, latched = 0, derate = 0, r;

    if (qsil_init("thermal") != 0) {
        fprintf(stderr, "thermal: qsil_init failed\n");
        return 1;
    }
    in_r = qsil_input("ntc_r");
    in_set = qsil_input("t_set");
    in_en = qsil_input("enable");
    out_duty = qsil_output("fan_duty");
    out_t = qsil_output("t_est");
    out_derate = qsil_output("derate");
    out_fault = qsil_output("sensor_fault");

    while ((r = qsil_step()) == 1) {
        const double dt = qsil_dt();
        const double t = (double)qsil_time_ns() * 1e-9;
        const double rr = qsil_get(in_r);
        const int valid = isfinite(rr) && rr >= R_MIN && rr <= R_MAX;
        double duty;

        if (alpha == 0.0) {
            alpha = 1.0 - exp(-dt / TAU_FILTER_S);
        }

        /* sensor monitor: out of range for FAULT_DEBOUNCE_S latches */
        if (!latched) {
            if (valid) {
                fault_since = -1.0;
            } else {
                if (fault_since < 0.0) {
                    fault_since = t;
                }
                if (t - fault_since >= FAULT_DEBOUNCE_S - 1e-9) {
                    latched = 1;
                }
            }
        }

        if (valid) {
            /* beta equation: libm log() on every step */
            const double t_meas = 1.0 / (1.0 / T0_K + log(rr / R0) / BETA) - 273.15;
            if (!have_t) {
                t_filt = t_meas;
                have_t = 1;
            } else {
                t_filt += alpha * (t_meas - t_filt);
            }
        }

        if (latched) {
            duty = 1.0;             /* safe state: full cooling */
            integ = 0.0;
        } else if (qsil_get(in_en) > 0.5) {
            const double err = t_filt - qsil_get(in_set);
            const double u = KP * err + integ + KI * err * dt;
            if (u > 0.0 && u < 1.0) {
                integ += KI * err * dt; /* integrate only when not saturated */
            }
            duty = clamp(KP * err + integ, 0.0, 1.0);
        } else {
            duty = 0.0;
            integ = 0.0;
        }

        if (t_filt >= DERATE_ON_C) {
            derate = 1;
        } else if (t_filt <= DERATE_OFF_C) {
            derate = 0;
        }

        qsil_set(out_duty, duty);
        qsil_set(out_t, t_filt);
        qsil_set(out_derate, (derate || latched) ? 1.0 : 0.0);
        qsil_set(out_fault, latched ? 1.0 : 0.0);
    }
    qsil_close();
    return r < 0 ? 1 : 0;
}
