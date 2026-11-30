#!/bin/sh
# qsil-paced.sh - paced (real-time) runs on a QNX 8.0 target.
#
# Usage: ./qsil-paced.sh [controller] [period_us] [steps]
#
# A QNX timer pulse releases one controller step per period (qsil-bus -P).
# The same controller (priority 10 round robin unless noted) runs four times:
#   0. idle system (for reference only: an idle QEMU guest can deliver timer
#      pulses at a different rate, so it is not compared with the others);
#   1. one CPU-bound job per CPU below the controller's priority (5r);
#   2. the same jobs at the controller's own priority (10r);
#   3. the same jobs at 10r, controller at priority 20 FIFO.
# Runs 1 to 3 keep every CPU busy, so the emulated timer behaves alike in all
# three and they can be compared. Each run prints its deadline misses (steps
# whose response time, measured by the bus from the release to the
# controller's next request, exceeds the period), the controller's own step
# time, and the timer statistics (pulses that found the controller not ready,
# pulse intervals, releases against the nominal schedule).
# Under QEMU without acceleration the absolute numbers are not hardware
# timing; compare the runs with each other.
#
# SPDX-License-Identifier: Apache-2.0

DIR=$(cd "$(dirname "$0")" && pwd)
CTRL=${1:-cruise}
PERIOD=${2:-2000}
STEPS=${3:-5000}
DEV=/dev/qsil-paced
# constant inputs per controller (the bus refuses a name the controller does not have);
# for another controller set QSIL_PACED_INPUTS, e.g. "-i speed=10 -i enable=1"
case "$CTRL" in
cruise*) INPUTS="-i v_set=25 -i cc_enable=1 -i brake=0 -i wheel_speed_l=24 -i wheel_speed_r=24" ;;
thermal*) INPUTS="-i ntc_r=6000 -i t_set=35 -i enable=1" ;;
*) INPUTS=${QSIL_PACED_INPUTS:-} ;;
esac
INPUTS=${QSIL_PACED_INPUTS:-$INPUTS}

if [ ! -x "$DIR/$CTRL" ] || [ ! -x "$DIR/qsil-bus" ]; then
    echo "qsil-paced: $DIR/$CTRL or $DIR/qsil-bus is missing (deploy with tools/deploy.py --controller $CTRL)" >&2
    exit 1
fi

# the bus drops root after attaching its path (QSIL_USER, default qnxuser)
USER_OPT=""
QSIL_USER=${QSIL_USER:-qnxuser}
if id "$QSIL_USER" >/dev/null 2>&1; then USER_OPT="-U $QSIL_USER"; fi

hog_pids=""
bus=""
ctl=""
hog_start() {
    hprio=${1:-10r}
    ncpu=$(pidin info | grep -c '^Processor')
    if [ "$ncpu" -lt 1 ]; then
        echo "qsil-paced: could not count the CPUs from 'pidin info', no load started" >&2
        exit 1
    fi
    i=0
    while [ $i -lt "$ncpu" ]; do
        on -p "$hprio" sh -c 'while :; do :; done' &
        hog_pids="$hog_pids $!"
        i=$((i + 1))
    done
    echo "(load: $ncpu CPU-bound jobs at priority $hprio, one per CPU)"
}
hog_stop() {
    if [ -n "$hog_pids" ]; then
        kill $hog_pids 2>/dev/null
        wait $hog_pids 2>/dev/null
    fi
    hog_pids=""
}
cleanup() {
    hog_stop
    [ -n "$ctl" ] && kill "$ctl" 2>/dev/null
    [ -n "$bus" ] && kill "$bus" 2>/dev/null
    ctl=""
    bus=""
}
trap 'cleanup; exit 1' INT TERM HUP
trap 'cleanup; [ "$(cat "$DIR/paced.pid" 2>/dev/null)" = "$$" ] && rm -f "$DIR/paced.pid"' EXIT

run() {
    label=$1
    prio=$2
    echo "=== $label: controller priority $prio, period $PERIOD us, $STEPS steps"
    # wait until the previous run's bus has released the path
    n=0
    while [ -e "$DEV" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
    if [ -e "$DEV" ]; then
        echo "qsil-paced: $DEV is still attached by another process (slay -f qsil-bus)" >&2
        exit 1
    fi
    # the bus starts at 30r (so it starts promptly under load) and keeps priority
    # 30 (-q) on a fixed-priority channel, so a controller at a lower priority
    # cannot pull it down (no priority inheritance)
    on -p 30r "$DIR/qsil-bus" -P "$PERIOD" -n "$STEPS" -q 30 -d "$DEV" $USER_OPT $INPUTS &
    bus=$!
    n=0
    while [ ! -e "$DEV" ]; do
        if ! kill -0 "$bus" 2>/dev/null || [ $n -ge 100 ]; then
            echo "qsil-paced: qsil-bus did not start" >&2
            exit 1
        fi
        sleep 0.1
        n=$((n + 1))
    done
    QSIL_DEV=$DEV on -p "$prio" "$DIR/$CTRL" >"$DIR/paced-controller.log" 2>&1 &
    ctl=$!
    wait "$bus"
    rc=$?
    # a bus that failed leaves nobody to release the controller: stop it before waiting
    [ $rc -ne 0 ] && kill "$ctl" 2>/dev/null
    wait "$ctl" 2>/dev/null
    bus=""
    ctl=""
    if [ $rc -ne 0 ]; then
        echo "qsil-paced: run failed (qsil-bus exit $rc); controller output:" >&2
        cat "$DIR/paced-controller.log" >&2
        exit 1
    fi
}

# another paced run in progress owns the device (and the pid file): do not touch either
if [ -e "$DEV" ]; then
    echo "qsil-paced: $DEV is in use (another paced run?)" >&2
    exit 1
fi
# lets qsil paced stop this script (and its load) if the host side is interrupted
echo $$ > "$DIR/paced.pid"
run "0 idle (reference only)" 10r
hog_start 5r
run "1 load below the controller (5r)" 10r
hog_stop
hog_start 10r
run "2 load at the controller's priority (10r)" 10r
run "3 load at 10r, controller FIFO 20" 20f
hog_stop
