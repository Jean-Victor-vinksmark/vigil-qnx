#!/bin/sh
# demo.sh — `chaos.sh demo` from end to end on Linux (make test-demo).
#
#   demo.sh <guardian binary> <fake binary> <hog binary> <work dir> [times]
#
# guardian, chaos.sh and hog are the real ones. The four processes are
# copies of fake.c and slay is the script next to this one, so this checks
# the sequence, its length and its summary, not the real-time behaviour.
#
# SPDX-License-Identifier: Apache-2.0
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
DIR=$4
TIMES=${5:-1}
gpid=

mkdir -p "$DIR"
for p in sensor-rm vitals-core anomaly telemetry; do cp "$2" "$DIR/$p" || exit 1; done
cp "$3" "$DIR/hog" || exit 1
cp "$HERE/../../tools/chaos/chaos.sh" "$DIR/" || exit 1

export VIGIL_LOG="$DIR/guardian.log"
export PATH="$HERE:$PATH"

# guardian first, so that it does not restart the others.
stop_guardian() {
    [ -n "$gpid" ] || return 0
    pids=$(pgrep -P "$gpid")
    kill -KILL "$gpid" $pids
    wait "$gpid" 2>/dev/null
    gpid=
}
trap stop_guardian EXIT

start_guardian() {
    "$1" -r "$2" "$DIR" > "$VIGIL_LOG" 2>&1 &
    gpid=$!
    export GUARDIAN_PID=$gpid
    sleep 2
}

start_guardian "$1" 5
if sh "$DIR/chaos.sh" demo; then
    echo "FAIL: the demo started with the default restart budget"
    exit 1
fi
stop_guardian

start_guardian "$1" 100
i=0
while [ "$i" -lt "$TIMES" ]; do
    i=$((i + 1))
    t0=$(date +%s)
    if ! sh "$DIR/chaos.sh" demo; then
        echo "FAIL: demo $i of $TIMES; guardian's log: $VIGIL_LOG"
        exit 1
    fi
    t=$(($(date +%s) - t0))
    if [ "$t" -ge 45 ]; then
        echo "FAIL: demo $i of $TIMES took $t s, the video has 45"
        exit 1
    fi
    echo "demo $i of $TIMES: ok, $t s"
done
