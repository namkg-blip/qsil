/*
 * qsil_msg.h - private messages between libqsil (controller) and qsil-bus.
 *
 * The controller opens /dev/qsil and talks to the bus with QNX native
 * message passing: MsgSend() on the file descriptor with an _IO_MSG
 * header. One MsgSend per control step both publishes the outputs of the
 * finished step and blocks the controller until the next step is due, so
 * the controller is driven in strict lockstep by the host runner.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef QSIL_MSG_H
#define QSIL_MSG_H

#include <stdint.h>
#include <sys/iomsg.h>

#include "qsil_link.h"

#define QSIL_MGRID (_IOMGR_PRIVATE_BASE + 0x51)

enum {
    QSIL_OP_REGISTER = 1,
    QSIL_OP_STEP = 2
};

typedef struct {
    struct _io_msg hdr;
    char name[QSIL_NAME_MAX];
    int32_t nin;
    int32_t nout;
    char in_names[QSIL_MAX_SIG][QSIL_NAME_MAX];
    char out_names[QSIL_MAX_SIG][QSIL_NAME_MAX];
} qsil_msg_register_t;

typedef struct {
    struct _io_msg hdr;
    uint32_t first;   /* 1 = no outputs yet, just wait for step 0 */
    uint32_t reserved;
    uint64_t exec_ns; /* controller compute time of the finished step */
    double out[QSIL_MAX_SIG];
} qsil_msg_step_t;

typedef struct {
    int32_t status;   /* 1 = step ready, 0 = run ended */
    uint32_t k;
    uint64_t t_ns;
    uint64_t dt_ns;
    double in[QSIL_MAX_SIG];
} qsil_reply_step_t;

#endif /* QSIL_MSG_H */
