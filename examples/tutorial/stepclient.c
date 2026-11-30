/*
 * stepclient.c - tutorial client: runs one "control step" per step granted
 * by /dev/stepper and reports how long it was blocked waiting.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "stepper_msg.h"

int main(void)
{
    struct _io_msg req;
    stepper_reply_t rep;
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cps == 0) {
        fprintf(stderr, "stepclient: no cycle rate in the system page\n");
        return 1;
    }
    int fd = open("/dev/stepper", O_RDWR);
    if (fd == -1) {
        perror("open /dev/stepper");
        return 1;
    }
    req.type = _IO_MSG;
    req.combine_len = sizeof req;
    req.mgrid = STEPPER_MGRID;
    req.subtype = 0;

    for (;;) {
        uint64_t t0 = ClockCycles();
        /* Blocks here until the resource manager replies with a step. */
        if (MsgSend(fd, &req, sizeof req, &rep, sizeof rep) == -1) {
            perror("MsgSend"); /* an interrupted client ends here (Steps 6 and 7) */
            return 1;
        }
        uint64_t t1 = ClockCycles();
        printf("step %u (waited %.3f ms)\n", rep.step,
               (double)(t1 > t0 ? t1 - t0 : 0) * 1000.0 / (double)cps);
        fflush(stdout);
        /* ... one control step would run here ... */
    }
}
