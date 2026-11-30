/*
 * qsil_host.c - host (Windows/Linux/macOS) implementation of qsil.h.
 *
 * Builds the same controller source as a native host program, so the host
 * runner can compare it back-to-back against the QNX 8.0 build. The link
 * code and fault injection are the very same files the QNX bus uses.
 *
 * Port: QSIL_PORT environment variable, default 7700.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "qsil.h"
#include "qsil_link.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/utsname.h>
#include <time.h>
#endif

static qsil_frame g_f;
static qsil_conn g_c;
static qsil_sock_t g_l;
static int g_started;
static int g_ended;
static uint64_t g_t_start;

static uint64_t now_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    QueryPerformanceCounter(&c);
    /* whole seconds and the remainder separately: exact, and no 64-bit overflow */
    return (uint64_t)(c.QuadPart / freq.QuadPart) * 1000000000ULL +
           (uint64_t)(c.QuadPart % freq.QuadPart) * 1000000000ULL / (uint64_t)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

int qsil_init(const char *name)
{
    if (name == NULL || !qlink_valid_name(name)) {
        fprintf(stderr, "qsil-host: invalid controller name\n");
        return -1;
    }
    if (g_started) {
        qsil_close(); /* allow init again after a finished run */
    }
    memset(&g_f, 0, sizeof g_f);
    g_c.fd = QSIL_BADSOCK;
    g_started = g_ended = 0;
    strcpy(g_f.name, name);
#ifdef _WIN32
    snprintf(g_f.target, sizeof g_f.target, "Windows host-reference-build");
#else
    {
        struct utsname u;
        if (uname(&u) == 0) {
            snprintf(g_f.target, sizeof g_f.target, "%.40s %.40s %.40s host-reference-build",
                     u.sysname, u.release, u.machine);
        }
    }
#endif
    return qlink_sys_init();
}

qsil_sig qsil_input(const char *name)
{
    return g_started ? -1 : qlink_add_signal(&g_f, 1, name);
}

qsil_sig qsil_output(const char *name)
{
    return g_started ? -1 : qlink_add_signal(&g_f, 0, name);
}

int qsil_step(void)
{
    int r;
    if (g_ended) {
        return 0;
    }
    if (!g_started) {
        const char *ps = getenv("QSIL_PORT");
        uint16_t port = QSIL_DEFAULT_PORT;
        if (ps != NULL) {
            char *end;
            long v = strtol(ps, &end, 10);
            if (!isdigit((unsigned char)ps[0]) || *end != '\0' || v < 1 || v > 65535) {
                fprintf(stderr, "qsil-host: bad QSIL_PORT %s\n", ps);
                return -1;
            }
            port = (uint16_t)v;
        }
        g_started = 1;
        g_l = QSIL_BADSOCK;
        if (qlink_listen(port, &g_l) != 0) {
            fprintf(stderr, "qsil-host: cannot listen on port %u\n", port);
            return -1;
        }
        fprintf(stderr, "qsil-host: %s waiting for runner on port %u\n", g_f.name, port);
        if (qlink_accept(g_l, &g_c) != 0 || qlink_handshake(&g_c, &g_f) != 0) {
            fprintf(stderr, "qsil-host: handshake failed\n");
            return -1;
        }
    } else {
        uint64_t now = now_ns();
        if (qlink_send_out(&g_c, &g_f, now > g_t_start ? now - g_t_start : 0) != 0) {
            return -1;
        }
    }
    r = qlink_next(&g_c, &g_f);
    if (r == 0) {
        g_ended = 1;
        qlink_send_bye(&g_c);
    }
    g_t_start = now_ns();
    return r;
}

double qsil_get(qsil_sig s)
{
    return (s >= 0 && s < g_f.nin) ? g_f.in[s] : 0.0;
}

void qsil_set(qsil_sig s, double v)
{
    if (s >= 0 && s < g_f.nout) {
        g_f.out[s] = v;
    }
}

uint64_t qsil_time_ns(void)
{
    return g_f.t_ns;
}

double qsil_dt(void)
{
    return (double)g_f.dt_ns * 1e-9;
}

uint32_t qsil_step_index(void)
{
    return g_f.k;
}

void qsil_close(void)
{
    qlink_close(&g_c);
    if (g_started && g_l != QSIL_BADSOCK) {
        qlink_close_listener(g_l);
    }
    g_l = QSIL_BADSOCK;
}
