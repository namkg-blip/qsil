#!/bin/sh
# qsil-serve.sh - start the qsil bus and keep a controller ready for runs.
#
# Usage on the QNX 8.0 target:   ./qsil-serve.sh [controller] [port]
#                                ./qsil-serve.sh stop
# Each run from the host gets a freshly started controller process, so
# every scenario starts from the controller's real initial state.

DIR=$(dirname "$0")
PIDFILE="$DIR/serve.pid"
BUSPID="$DIR/bus.pid"

# kill the pid in a pid file only if that process still runs the named program
# (a stale file after a crash may hold a pid that was reused by something else)
stop_pidfile() {
    if [ -f "$1" ]; then
        p=$(cat "$1")
        if [ -n "$p" ] && pidin -p "$p" arg 2>/dev/null | grep -q "$2"; then
            kill "$p" 2>/dev/null
        fi
        rm -f "$1"
    fi
}

serve_stop() {
    stop_pidfile "$PIDFILE" qsil-serve.sh
    # only the bus this script started (a paced bus on /dev/qsil-paced keeps running)
    stop_pidfile "$BUSPID" qsil-bus
    # wait until the bus has released /dev/qsil
    n=0
    while [ -e /dev/qsil ] && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
}

if [ "$1" = stop ]; then
    serve_stop
    exit 0
fi

CTRL=${1:-cruise}
PORT=${2:-7700}

for f in "$DIR/qsil-bus" "$DIR/$CTRL"; do
    if [ ! -x "$f" ]; then
        echo "qsil-serve: $f is missing or not executable (run tools/deploy.py)" >&2
        exit 1
    fi
done

serve_stop
if [ -e /dev/qsil ]; then
    echo "qsil-serve: /dev/qsil is still served by another process (slay -f qsil-bus, then retry)" >&2
    exit 1
fi
echo $$ > "$PIDFILE"
mine() { [ "$(cat "$PIDFILE" 2>/dev/null)" = "$$" ]; }
# on a signal stop our bus, and remove the pid files only if a newer instance has not taken them over
trap 'kill "$BUS" 2>/dev/null; if mine; then rm -f "$PIDFILE" "$BUSPID"; fi; exit 1' INT TERM HUP
# after attaching /dev/qsil the bus drops root and runs as QSIL_USER (default qnxuser)
USER_OPT=""
QSIL_USER=${QSIL_USER:-qnxuser}
if id "$QSIL_USER" >/dev/null 2>&1; then USER_OPT="-U $QSIL_USER"; fi
"$DIR/qsil-bus" -p "$PORT" -v $USER_OPT &
BUS=$!
echo $BUS > "$BUSPID"
# wait until the resource manager has registered its path; give up if the
# bus died (port in use, not root) or never came up
n=0
while [ ! -e /dev/qsil ]; do
    if ! kill -0 "$BUS" 2>/dev/null || [ $n -ge 100 ]; then
        echo "qsil-serve: qsil-bus did not start (see the message above)" >&2
        kill "$BUS" 2>/dev/null
        if mine; then rm -f "$PIDFILE" "$BUSPID"; fi
        exit 1
    fi
    sleep 0.1
    n=$((n + 1))
done

echo "qsil-serve: controller '$CTRL' on /dev/qsil, host runner port $PORT"
while mine; do
    if ! kill -0 "$BUS" 2>/dev/null; then
        echo "qsil-serve: qsil-bus exited, stopping" >&2
        if mine; then rm -f "$PIDFILE" "$BUSPID"; fi
        exit 1
    fi
    "$DIR/$CTRL" || sleep 1
done
