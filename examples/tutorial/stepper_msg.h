/* stepper_msg.h - message shared by stepper.c and stepclient.c
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef STEPPER_MSG_H
#define STEPPER_MSG_H

#include <stdint.h>
#include <sys/iomsg.h>

/* Private manager ID so the resource manager can recognise our _IO_MSG. */
#define STEPPER_MGRID (_IOMGR_PRIVATE_BASE + 0x52)

typedef struct {
    uint32_t step;
} stepper_reply_t;

#endif
