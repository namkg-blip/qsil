/*
 * qsil_link.h - wire protocol between the host runner and the target side,
 * plus deterministic fault injection on controller inputs.
 *
 * This code is shared by the QNX bus (qsil-bus) and the host reference
 * shim, so a scenario's faults hit the controller identically in both
 * builds. That is what makes back-to-back comparison meaningful.
 *
 * Protocol (one text line per message, floats as C99 hex floats so every
 * value crosses the link bit-exactly):
 *
 *   target -> runner   QSIL 2 <controller-name>
 *   target -> runner   TARGET <os identity, uname() on QNX>
 *   target -> runner   SIGNALS <nin> <in names...> <nout> <out names...>
 *   runner -> target   CONFIG <dt_ns>
 *   runner -> target   FAULT <signal> <type> <t0_ns> <t1_ns> <param>   (0..n)
 *   runner -> target   START
 *   target -> runner   READY
 *   runner -> target   STEP <k> <t_ns> <in values...>
 *   target -> runner   OUT <k> <exec_ns> <out values...> <inputs as seen...>
 *   runner -> target   END
 *   target -> runner   BYE
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef QSIL_LINK_H
#define QSIL_LINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET qsil_sock_t;
#define QSIL_BADSOCK INVALID_SOCKET
#else
typedef int qsil_sock_t;
#define QSIL_BADSOCK (-1)
#endif

#define QSIL_PROTO_VERSION 2
#define QSIL_MAX_SIG 32
#define QSIL_NAME_MAX 32
#define QSIL_MAX_FAULTS 16
#define QSIL_DELAY_MAX 1024
#define QSIL_DEFAULT_PORT 7700

enum qsil_fault_type {
    QF_NONE = 0,
    QF_STUCK,  /* input frozen at param                        */
    QF_OFFSET, /* input + param                                 */
    QF_NOISE,  /* input + deterministic uniform noise +-param   */
    QF_DELAY,  /* input delayed by param steps                  */
    QF_NAN,    /* input replaced by NaN (sensor lost)           */
    QF_HOLD    /* input frozen at its value when the fault hits */
};

typedef struct {
    int sig;
    int type;
    uint64_t t0_ns, t1_ns;
    double param;
    int armed;      /* QF_HOLD: value captured */
    int live;       /* injected from the target shell, not the scenario */
    double held;
} qsil_fault;

typedef struct {
    char name[QSIL_NAME_MAX];
    char target[160];            /* OS identity reported to the runner */
    int nin, nout;
    char in_names[QSIL_MAX_SIG][QSIL_NAME_MAX];
    char out_names[QSIL_MAX_SIG][QSIL_NAME_MAX];
    double in_raw[QSIL_MAX_SIG]; /* as sent by the runner          */
    double in[QSIL_MAX_SIG];     /* after fault injection          */
    double out[QSIL_MAX_SIG];
    uint32_t k;
    int started;                 /* first STEP of the run received */
    uint64_t t_ns, dt_ns;
    qsil_fault faults[QSIL_MAX_FAULTS];
    int nfaults;
    double hist[QSIL_MAX_SIG][QSIL_DELAY_MAX];
} qsil_frame;

typedef struct {
    qsil_sock_t fd;
    char buf[16384];
    size_t len;
} qsil_conn;

int qlink_sys_init(void);
int qlink_listen(uint16_t port, qsil_sock_t *out);
int qlink_accept(qsil_sock_t lfd, qsil_conn *c);
void qlink_close(qsil_conn *c);
void qlink_close_listener(qsil_sock_t lfd);

int qlink_add_signal(qsil_frame *f, int is_input, const char *name);
int qlink_find(const qsil_frame *f, int is_input, const char *name);
/* 1 if name is a usable signal or controller name (non-empty, short, no spaces). */
int qlink_valid_name(const char *name);
/* Parse a whole token as a finite number. 0 on success. */
int qlink_parse_num(const char *s, double *out);

/* Exchange the handshake. Signals must already be declared. 0 on success. */
int qlink_handshake(qsil_conn *c, qsil_frame *f);

/* Wait for the next STEP. Fills f->in. 1 = step, 0 = END, -1 = error. */
int qlink_next(qsil_conn *c, qsil_frame *f);

/* Send OUT for the current step. */
int qlink_send_out(qsil_conn *c, const qsil_frame *f, uint64_t exec_ns);
int qlink_send_bye(qsil_conn *c);

/* Faults: by name, times in ns. Returns the new fault's index or -1. */
int qlink_add_fault(qsil_frame *f, const char *sig, const char *type,
                    uint64_t t0_ns, uint64_t t1_ns, double param);
/* Validate a fault without adding it. 0 if it would be accepted. */
int qlink_check_fault(const qsil_frame *f, const char *sig, const char *type, double param);
void qlink_clear_faults(qsil_frame *f);
/* Remove only faults injected from the target shell. */
void qlink_clear_live_faults(qsil_frame *f);
const char *qlink_fault_name(int type);

/* Apply faults to f->in_raw -> f->in for the current step. */
void qlink_apply_faults(qsil_frame *f);

#endif /* QSIL_LINK_H */
