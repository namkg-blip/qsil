/*
 * qsil_link.c - see qsil_link.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "qsil_link.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <ws2tcpip.h>
#define qsil_closesock closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#define qsil_closesock close
#endif

static void append(size_t cap, size_t *n, int w);

/* ------------------------------------------------------------------ */
/* sockets                                                            */

int qlink_sys_init(void)
{
#ifdef _WIN32
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) == 0 ? 0 : -1;
#else
    return 0;
#endif
}

int qlink_listen(uint16_t port, qsil_sock_t *out)
{
    struct sockaddr_in a;
    int one = 1;
    qsil_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == QSIL_BADSOCK) {
        return -1;
    }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    /* the host reference build only talks to the runner on the same PC */
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 1) != 0) {
        qsil_closesock(s);
        return -1;
    }
    *out = s;
    return 0;
}

int qlink_accept(qsil_sock_t lfd, qsil_conn *c)
{
    int one = 1;
    qsil_sock_t s = accept(lfd, NULL, NULL);
    if (s == QSIL_BADSOCK) {
        return -1;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    c->fd = s;
    c->len = 0;
    return 0;
}

void qlink_close(qsil_conn *c)
{
    if (c->fd != QSIL_BADSOCK) {
        qsil_closesock(c->fd);
        c->fd = QSIL_BADSOCK;
    }
}

void qlink_close_listener(qsil_sock_t lfd)
{
    qsil_closesock(lfd);
}

static int send_all(qsil_conn *c, const char *p, size_t n)
{
    while (n > 0) {
#ifdef MSG_NOSIGNAL
        int r = send(c->fd, p, (int)n, MSG_NOSIGNAL); /* a dropped runner must not kill us */
#else
        int r = send(c->fd, p, (int)n, 0);
#endif
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) {
                continue;
            }
#endif
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* Read one '\n'-terminated line (terminator stripped). 0 ok, -1 eof/error. */
static int read_line(qsil_conn *c, char *line, size_t cap)
{
    for (;;) {
        char *nl = memchr(c->buf, '\n', c->len);
        if (nl != NULL) {
            size_t n = (size_t)(nl - c->buf);
            if (n >= cap) {
                return -1;
            }
            memcpy(line, c->buf, n);
            line[n] = '\0';
            if (n > 0 && line[n - 1] == '\r') {
                line[n - 1] = '\0';
            }
            c->len -= n + 1;
            memmove(c->buf, nl + 1, c->len);
            return 0;
        }
        if (c->len >= sizeof c->buf) {
            return -1;
        }
        {
            int r = recv(c->fd, c->buf + c->len, (int)(sizeof c->buf - c->len), 0);
            if (r <= 0) {
#ifndef _WIN32
                if (r < 0 && errno == EINTR) {
                    continue;
                }
#endif
                return -1;
            }
            c->len += (size_t)r;
        }
    }
}

/* ------------------------------------------------------------------ */
/* signals                                                            */

int qlink_add_signal(qsil_frame *f, int is_input, const char *name)
{
    int *n = is_input ? &f->nin : &f->nout;
    char (*names)[QSIL_NAME_MAX] = is_input ? f->in_names : f->out_names;
    size_t len;
    if (name == NULL) {
        return -1;
    }
    len = strlen(name);
    if (*n >= QSIL_MAX_SIG || !qlink_valid_name(name) || qlink_find(f, is_input, name) >= 0) {
        return -1;
    }
    memcpy(names[*n], name, len + 1);
    return (*n)++;
}

int qlink_find(const qsil_frame *f, int is_input, const char *name)
{
    int i, n = is_input ? f->nin : f->nout;
    for (i = 0; i < n; i++) {
        const char *s = is_input ? f->in_names[i] : f->out_names[i];
        if (strcmp(s, name) == 0) {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* faults                                                             */

static const char *const fault_names[] = {
    "none", "stuck", "offset", "noise", "delay", "nan", "hold"
};

const char *qlink_fault_name(int type)
{
    if (type < 0 || type > QF_HOLD) {
        return "?";
    }
    return fault_names[type];
}

static int fault_type(const char *type)
{
    int i;
    for (i = 1; i <= QF_HOLD; i++) {
        if (strcmp(type, fault_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

int qlink_check_fault(const qsil_frame *f, const char *sig, const char *type, double param)
{
    int t = fault_type(type);
    if (qlink_find(f, 1, sig) < 0 || t < 0 || f->nfaults >= QSIL_MAX_FAULTS) {
        return -1;
    }
    /* NaN fails every comparison, so test finiteness explicitly */
    if (!isfinite(param)) {
        return -1;
    }
    if (t == QF_DELAY && (!(param >= 0 && param < QSIL_DELAY_MAX) || param != floor(param))) {
        return -1; /* whole steps only */
    }
    return 0;
}

/* Parse a whole token as a finite double: "3", "-0.5", "0x1.8p+1". */
int qlink_parse_num(const char *s, double *out)
{
    char *end;
    double v;
    if (s == NULL || *s == '\0') {
        return -1;
    }
    v = strtod(s, &end);
    if (end == s || *end != '\0' || !isfinite(v)) {
        return -1;
    }
    *out = v;
    return 0;
}

int qlink_valid_name(const char *name)
{
    size_t len = strlen(name);
    size_t i;
    if (len == 0 || len >= QSIL_NAME_MAX) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        /* printable ASCII without spaces: the name travels in space-separated text */
        /* no quote or backslash either: names also appear in JSON output */
        if (name[i] <= ' ' || name[i] > '~' || name[i] == '"' || name[i] == '\\') {
            return 0;
        }
    }
    return 1;
}

/* Parse an unsigned decimal token at *pp (after optional spaces). It must be
   followed by a space or the end of the string. 0 on success. */
static int parse_u64(const char **pp, uint64_t *out)
{
    const char *p = *pp;
    char *end;
    unsigned long long v;
    while (*p == ' ') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return -1; /* no sign, no empty token */
    }
    errno = 0;
    v = strtoull(p, &end, 10);
    if (errno == ERANGE || (*end != ' ' && *end != '\0')) {
        return -1;
    }
    *out = (uint64_t)v;
    *pp = end;
    return 0;
}

int qlink_add_fault(qsil_frame *f, const char *sig, const char *type,
                    uint64_t t0_ns, uint64_t t1_ns, double param)
{
    qsil_fault *q;
    if (qlink_check_fault(f, sig, type, param) != 0 || t1_ns < t0_ns) {
        return -1;
    }
    q = &f->faults[f->nfaults];
    memset(q, 0, sizeof *q);
    q->sig = qlink_find(f, 1, sig);
    q->type = fault_type(type);
    q->t0_ns = t0_ns;
    q->t1_ns = t1_ns;
    q->param = param;
    return f->nfaults++;
}

void qlink_clear_faults(qsil_frame *f)
{
    f->nfaults = 0;
}

void qlink_clear_live_faults(qsil_frame *f)
{
    int i, n = 0;
    for (i = 0; i < f->nfaults; i++) {
        if (!f->faults[i].live) {
            f->faults[n++] = f->faults[i];
        }
    }
    f->nfaults = n;
}

/* splitmix64: the noise sequence depends only on (step, signal). */
static uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

void qlink_apply_faults(qsil_frame *f)
{
    int i;
    uint32_t slot = f->k % QSIL_DELAY_MAX;
    for (i = 0; i < f->nin; i++) {
        f->hist[i][slot] = f->in_raw[i];
        f->in[i] = f->in_raw[i];
    }
    for (i = 0; i < f->nfaults; i++) {
        qsil_fault *q = &f->faults[i];
        double *v = &f->in[q->sig];
        if (f->t_ns < q->t0_ns || f->t_ns >= q->t1_ns) {
            continue;
        }
        switch (q->type) {
        case QF_STUCK:
            *v = q->param;
            break;
        case QF_OFFSET:
            *v += q->param;
            break;
        case QF_NOISE: {
            /* depends only on (step, signal, fault slot): two noise faults differ */
            uint64_t r = mix64(((uint64_t)f->k << 16) ^ ((uint64_t)i << 8) ^ (uint64_t)q->sig);
            double u = (double)(r >> 11) / 9007199254740992.0; /* [0,1) */
            *v += (2.0 * u - 1.0) * q->param;
            break;
        }
        case QF_DELAY: {
            uint32_t d = (uint32_t)q->param;
            uint32_t back = d <= f->k ? d : f->k;
            *v = f->hist[q->sig][(f->k - back) % QSIL_DELAY_MAX];
            break;
        }
        case QF_NAN:
            *v = NAN;
            break;
        case QF_HOLD:
            if (!q->armed) {
                q->held = f->in_raw[q->sig];
                q->armed = 1;
            }
            *v = q->held;
            break;
        default:
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* protocol                                                           */

static int put_hex(char *p, size_t cap, double v)
{
    /* Keep NaN/Inf spelled the same on every C library. */
    if (isnan(v)) {
        return snprintf(p, cap, " nan");
    }
    if (isinf(v)) {
        return snprintf(p, cap, v > 0 ? " inf" : " -inf");
    }
    return snprintf(p, cap, " %a", v);
}

int qlink_handshake(qsil_conn *c, qsil_frame *f)
{
    char line[4096];
    size_t n;
    int i;

    f->started = 0;
    /* TARGET carries the OS identity measured on the target (uname), so the
       runner records what the controller actually ran on instead of a label. */
    n = 0;
    append(sizeof line, &n, snprintf(line, sizeof line, "QSIL %d %s\nTARGET %s\nSIGNALS %d",
                                     QSIL_PROTO_VERSION, f->name[0] ? f->name : "controller",
                                     f->target[0] ? f->target : "unknown", f->nin));
    for (i = 0; i < f->nin && n < sizeof line; i++) {
        append(sizeof line, &n, snprintf(line + n, sizeof line - n, " %s", f->in_names[i]));
    }
    if (n < sizeof line) {
        append(sizeof line, &n, snprintf(line + n, sizeof line - n, " %d", f->nout));
    }
    for (i = 0; i < f->nout && n < sizeof line; i++) {
        append(sizeof line, &n, snprintf(line + n, sizeof line - n, " %s", f->out_names[i]));
    }
    if (n < sizeof line) {
        append(sizeof line, &n, snprintf(line + n, sizeof line - n, "\n"));
    }
    if (n >= sizeof line || send_all(c, line, n) != 0) {
        return -1;
    }

    for (;;) {
        if (read_line(c, line, sizeof line) != 0) {
            return -1;
        }
        if (strncmp(line, "CONFIG ", 7) == 0) {
            const char *q = line + 7;
            uint64_t dt;
            if (parse_u64(&q, &dt) != 0 || *q != '\0') {
                return -1;
            }
            f->dt_ns = dt;
        } else if (strncmp(line, "FAULT ", 6) == 0) {
            /* FAULT <signal> <type> <t0_ns> <t1_ns> <param>: exactly five whole tokens */
            char copy[512], *tok[6], *t;
            int nt = 0;
            uint64_t t0, t1;
            const char *q;
            double pv;
            if (strlen(line + 6) >= sizeof copy) {
                fprintf(stderr, "qsil: FAULT line too long\n");
                return -1;
            }
            strcpy(copy, line + 6);
            /* split on spaces by hand (strtok is not thread-safe, strtok_r is not on Windows) */
            for (t = copy; *t != '\0' && nt < 6;) {
                while (*t == ' ') {
                    *t++ = '\0';
                }
                if (*t == '\0') {
                    break;
                }
                tok[nt++] = t;
                while (*t != '\0' && *t != ' ') {
                    t++;
                }
            }
            if (nt != 5 || strlen(tok[0]) >= QSIL_NAME_MAX || strlen(tok[1]) >= 16 ||
                (q = tok[2], parse_u64(&q, &t0)) != 0 || (q = tok[3], parse_u64(&q, &t1)) != 0 ||
                qlink_parse_num(tok[4], &pv) != 0 || qlink_add_fault(f, tok[0], tok[1], t0, t1, pv) < 0) {
                fprintf(stderr, "qsil: rejected fault: %s\n", line);
                return -1;
            }
        } else if (strcmp(line, "START") == 0) {
            break;
        } else {
            fprintf(stderr, "qsil: unexpected line in handshake: %s\n", line);
            return -1;
        }
    }
    if (f->dt_ns == 0) {
        return -1;
    }
    return send_all(c, "READY\n", 6);
}

int qlink_next(qsil_conn *c, qsil_frame *f)
{
    char line[8192];
    char *p, *end;
    int i;

    if (read_line(c, line, sizeof line) != 0) {
        return -1;
    }
    if (strcmp(line, "END") == 0) {
        return 0;
    }
    if (strncmp(line, "STEP ", 5) != 0) {
        fprintf(stderr, "qsil: expected STEP, got: %.60s\n", line);
        return -1;
    }
    {
        const char *q = line + 5;
        uint64_t k, t;
        if (parse_u64(&q, &k) != 0 || k > UINT32_MAX || parse_u64(&q, &t) != 0) {
            fprintf(stderr, "qsil: malformed STEP: %.60s\n", line);
            return -1;
        }
        /* delay faults keep a per-step history: steps must arrive in order */
        if ((f->started && k != (uint64_t)f->k + 1) || (!f->started && k != 0)) {
            fprintf(stderr, "qsil: STEP %u out of sequence\n", (unsigned)k);
            return -1;
        }
        f->k = (uint32_t)k;
        f->t_ns = t;
        f->started = 1;
        p = line + (q - line);
    }
    for (i = 0; i < f->nin; i++) {
        errno = 0;
        f->in_raw[i] = strtod(p, &end);
        if (end == p) {
            fprintf(stderr, "qsil: STEP %u carries too few inputs\n", (unsigned)f->k);
            return -1;
        }
        /* "inf" and "nan" are protocol values; a number too large for a double is not */
        if (errno == ERANGE && isinf(f->in_raw[i])) {
            fprintf(stderr, "qsil: STEP %u has an input out of range\n", (unsigned)f->k);
            return -1;
        }
        /* each value must be followed by a separator or the end of line */
        if (*end != '\0' && *end != ' ') {
            fprintf(stderr, "qsil: STEP %u has a malformed input\n", (unsigned)f->k);
            return -1;
        }
        p = end;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p != '\0') {
        fprintf(stderr, "qsil: STEP %u carries too many inputs\n", (unsigned)f->k);
        return -1;
    }
    qlink_apply_faults(f);
    return 1;
}

/* Append to a fixed buffer; once it is full (or snprintf fails) n stays >= cap. */
static void append(size_t cap, size_t *n, int w)
{
    if (w < 0 || (size_t)w >= cap - *n) {
        *n = cap;
    } else {
        *n += (size_t)w;
    }
}

int qlink_send_out(qsil_conn *c, const qsil_frame *f, uint64_t exec_ns)
{
    char line[8192];
    size_t n = 0;
    int i;
    append(sizeof line, &n,
           snprintf(line, sizeof line, "OUT %u %llu", (unsigned)f->k, (unsigned long long)exec_ns));
    for (i = 0; i < f->nout && n < sizeof line; i++) {
        append(sizeof line, &n, put_hex(line + n, sizeof line - n, f->out[i]));
    }
    for (i = 0; i < f->nin && n < sizeof line; i++) {
        append(sizeof line, &n, put_hex(line + n, sizeof line - n, f->in[i]));
    }
    if (n < sizeof line) {
        append(sizeof line, &n, snprintf(line + n, sizeof line - n, "\n"));
    }
    if (n >= sizeof line) {
        return -1;
    }
    return send_all(c, line, n);
}

int qlink_send_bye(qsil_conn *c)
{
    return send_all(c, "BYE\n", 4);
}
