#!/bin/sh
# measure-priorities.sh — measure vitals-core under every kind of load, on
# the QNX target, for issue #43 (final priorities). Run it while
# `guardian -r 100` (allow the kill storm) is running the whole system.
#
#   sh measure-priorities.sh [seconds per run] [output dir] [hogs]
#
#   seconds   duration of each measurement (default 30)
#   output    where the CSV histograms and the summary go (default
#             /tmp/vigil-measure); copy it back to docs/jitter/ on the host
#   hogs      number of CPU hogs per load (default: one per CPU)
#
# Each run records the loop's lateness histogram with `core-probe -H`
# (core-probe runs at priority 45, above every hog, so it is never starved
# and the window it measures is exactly the run). The hogs are shell busy
# loops started with `on -p <prio>f` (SCHED_FIFO) and stop by themselves.
# Then draw everything on the host:
#
#   tools/jitter-plot.py docs/jitter/qnx-*.csv -o docs/jitter/qnx-priorities.svg --png
#
# SPDX-License-Identifier: Apache-2.0
set -u

SECS=${1:-30}
OUT=${2:-/tmp/vigil-measure}
DIR=$(cd "$(dirname "$0")" && pwd)
NCPU=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
HOGS=${3:-$NCPU}
PROBE="$DIR/core-probe"
SUMMARY="$OUT/summary.txt"

mkdir -p "$OUT"
[ -x "$PROBE" ] || { echo "measure: $PROBE not found (build it with make)"; exit 1; }

log() { echo "$*" | tee -a "$SUMMARY"; }

# Start $HOGS busy loops at SCHED_FIFO priority $1, each stopping after $2 s.
hogs() {
    i=0
    while [ "$i" -lt "$HOGS" ]; do
        on -p "${1}f" sh -c "end=\$(( \$(date +%s) + $2 )); while [ \$(date +%s) -lt \$end ]; do :; done" &
        i=$((i + 1))
    done
}

# One state line from vitals-core: missed, lost, worst jitter.
state() { "$PROBE" -p 45 -t 1.2 2>/dev/null | grep 'core-probe:.*req/s' | tail -1; }

# run <name> <label>: record one histogram while the load runs.
run() {
    log "--- $2"
    log "before: $(state)"
    "$PROBE" -p 45 -H "$SECS" -l "$2" > "$OUT/qnx-$1.csv" 2>> "$SUMMARY"
    log "after:  $(state)"
    sleep 2                                      # let the load die out
}

: > "$SUMMARY"
log "vigil priority measurements, $(date), $SECS s per run, $NCPU CPU(s), $HOGS hog(s)"
log "$(uname -a)"
log ""
log "Priorities (pidin):"
pidin | grep -E 'guardian|sensor-rm|vitals-core|anomaly|telemetry' | tee -a "$SUMMARY"
log ""

run rest "rest"

hogs 20 $((SECS + 2)); sleep 1
run hog20 "CPU hog prio 20"

hogs 49 $((SECS + 2)); sleep 1
run hog49 "CPU hog prio 49"

"$PROBE" -s -p 30 -t $((SECS + 2)) > /dev/null 2>&1 & sleep 1
run spam "GET_STATE spam"

if [ -x "$DIR/chaos.sh" ]; then
    sh "$DIR/chaos.sh" storm $((SECS * 2)) > /dev/null 2>&1 & sleep 1
    run storm "sensor-rm kill storm"
fi

log ""
log "Done. Histograms: $OUT/qnx-*.csv"
log "missed must not move between 'before' and 'after' in any run."
