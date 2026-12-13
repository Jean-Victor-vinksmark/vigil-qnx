#!/bin/sh
# chaos.sh — break things on purpose during the demo (run on the QNX target).
#
#   chaos.sh kill <process>   SIGKILL a process (guardian restarts it)
#   chaos.sh hog [seconds] [priority]
#                             burn every CPU in real time (default 10 s at 20;
#                             49 = worst case, but it freezes the dashboard)
#   chaos.sh storm [n]        kill the sensor driver n times in a row
#
# Watch vitals-core's "missed=" counter stay at 0 while this runs.
# Needs the hog binary (make) in the same directory.
set -eu

DIR=$(dirname "$0")

cmd=${1:-help}
case "$cmd" in
kill)
    name=${2:?process name}
    slay -s KILL "$name"
    echo "chaos: killed $name"
    ;;
hog)
    # 20 (docs/PRIORITIES.md): above the AI, below telemetry, so the
    # dashboard shows that missed stays at 0 during the hog.
    "$DIR/hog" -t "${2:-10}" -p "${3:-20}"
    ;;
storm)
    n=${2:-10}
    i=0
    while [ "$i" -lt "$n" ]; do
        slay -s KILL sensor-rm || true
        sleep 0.5
        i=$((i + 1))
    done
    echo "chaos: killed sensor-rm $n times"
    ;;
*)
    sed -n '2,10p' "$0"
    ;;
esac
