/*
 * qsil_qnx.c - QNX 8.0 implementation of qsil.h (libqsil).
 *
 * The controller is an ordinary QNX process. It opens the qsil-bus
 * resource manager (/dev/qsil by default, QSIL_DEV to override) and
 * exchanges one MsgSend() per step with it. Step time is measured with
 * ClockCycles(), the free-running CPU cycle counter: it is the elapsed
 * (wall-clock) time from when this process resumed after MsgSend() returned to
 * its next MsgSend(), so it includes preemption during the step but not the
 * time spent waiting for a CPU before resuming.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "qsil.h"
#include "qsil_msg.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

static int g_fd = -1;
static qsil_msg_register_t g_reg;
static qsil_msg_step_t g_step;
static qsil_reply_step_t g_rep;
static int g_started;
static int g_ended;
static uint64_t g_c0;
static uint64_t g_cps;

/* Same rule as the bus and the host build: printable ASCII, no spaces, short. */
static int printable_name(const char *name)
{
    size_t i, len = strlen(name);
    if (len == 0 || len >= QSIL_NAME_MAX) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (name[i] <= ' ' || name[i] > '~' || name[i] == '"' || name[i] == '\\') {
            return 0;
        }
    }
    return 1;
}

static qsil_sig add(int is_input, const char *name)
{
    int32_t *n = is_input ? &g_reg.nin : &g_reg.nout;
    char (*names)[QSIL_NAME_MAX] = is_input ? g_reg.in_names : g_reg.out_names;
    int i;
    /* same rules as the bus and the host build (qlink_add_signal) */
    if (g_fd == -1 || g_started || name == NULL || *n >= QSIL_MAX_SIG || !printable_name(name)) {
        return -1;
    }
    for (i = 0; i < *n; i++) {
        if (strcmp(names[i], name) == 0) {
            return -1;
        }
    }
    strcpy(names[*n], name);
    return (*n)++;
}

int qsil_init(const char *name)
{
    const char *dev = getenv("QSIL_DEV");
    if (dev != NULL && dev[0] == '\0') {
        dev = NULL; /* set but empty: the default path */
    }
    if (name == NULL || !printable_name(name)) {
        fprintf(stderr, "qsil: invalid controller name\n");
        return -1;
    }
    qsil_close(); /* allow init again after a finished run */
    memset(&g_reg, 0, sizeof g_reg);
    memset(&g_step, 0, sizeof g_step);
    memset(&g_rep, 0, sizeof g_rep);
    g_started = g_ended = 0;
    g_c0 = 0;
    strcpy(g_reg.name, name);
    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (g_cps == 0) {
        fprintf(stderr, "qsil: system page reports no cycle rate\n");
        return -1;
    }
    g_fd = open(dev ? dev : "/dev/qsil", O_RDWR | O_CLOEXEC);
    if (g_fd == -1) {
        fprintf(stderr, "qsil: cannot open %s: %s (is qsil-bus running?)\n",
                dev ? dev : "/dev/qsil", strerror(errno));
        return -1;
    }
    return 0;
}

qsil_sig qsil_input(const char *name)
{
    return add(1, name);
}

qsil_sig qsil_output(const char *name)
{
    return add(0, name);
}

int qsil_step(void)
{
    if (g_ended || g_fd == -1) {
        return g_ended ? 0 : -1;
    }
    g_step.hdr.type = _IO_MSG;
    g_step.hdr.combine_len = sizeof g_step;
    g_step.hdr.mgrid = QSIL_MGRID;
    g_step.hdr.subtype = QSIL_OP_STEP;
    if (!g_started) {
        g_reg.hdr.type = _IO_MSG;
        g_reg.hdr.combine_len = sizeof g_reg;
        g_reg.hdr.mgrid = QSIL_MGRID;
        g_reg.hdr.subtype = QSIL_OP_REGISTER;
        if (MsgSend(g_fd, &g_reg, sizeof g_reg, NULL, 0) == -1) {
            fprintf(stderr, "qsil: register failed: %s\n", strerror(errno));
            return -1;
        }
        g_started = 1;
        g_step.first = 1;
        g_step.exec_ns = 0;
    } else if (g_c0 == 0) {
        /* the first STEP failed (e.g. interrupted): this is still the first one */
        g_step.first = 1;
        g_step.exec_ns = 0;
    } else {
        uint64_t now = ClockCycles();
        uint64_t dc = now > g_c0 ? now - g_c0 : 0;
        g_step.first = 0;
        g_step.exec_ns = (uint64_t)((double)dc * 1e9 / (double)g_cps);
    }
    if (MsgSend(g_fd, &g_step, sizeof g_step, &g_rep, sizeof g_rep) == -1) {
        /* EPIPE: the host link failed mid-run; EINTR: a signal; both are errors, not END */
        fprintf(stderr, "qsil: step failed: %s\n", strerror(errno));
        return -1;
    }
    g_c0 = ClockCycles();
    if (g_rep.status == 0) {
        g_ended = 1;
    }
    return g_rep.status;
}

double qsil_get(qsil_sig s)
{
    return (s >= 0 && s < g_reg.nin) ? g_rep.in[s] : 0.0;
}

void qsil_set(qsil_sig s, double v)
{
    if (s >= 0 && s < g_reg.nout) {
        g_step.out[s] = v;
    }
}

uint64_t qsil_time_ns(void)
{
    return g_rep.t_ns;
}

double qsil_dt(void)
{
    return (double)g_rep.dt_ns * 1e-9;
}

uint32_t qsil_step_index(void)
{
    return g_rep.k;
}

void qsil_close(void)
{
    if (g_fd != -1) {
        close(g_fd);
        g_fd = -1;
    }
}
