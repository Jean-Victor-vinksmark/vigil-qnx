#!/bin/sh
# chaos.sh — break things on purpose during the demo (run on the QNX target).
#
#   chaos.sh kill <process>   SIGKILL a process (guardian restarts it)
#   chaos.sh hog [seconds]    burn CPU at high priority in a non-critical process
#   chaos.sh storm [n]        kill the sensor driver n times in a row
#
# Watch vitals-core's "missed=" counter stay at 0 while this runs.
set -eu

cmd=${1:-help}
case "$cmd" in
kill)
    name=${2:?process name}
    slay -s KILL "$name"
    echo "chaos: killed $name"
    ;;
hog)
    secs=${2:-10}
    echo "chaos: CPU hog for ${secs}s"
    # TODO: replace with a dedicated C hog pinned to a priority just below vitals-core
    end=$(( $(date +%s) + secs ))
    while [ "$(date +%s)" -lt "$end" ]; do :; done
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
    sed -n '2,8p' "$0"
    ;;
esac
