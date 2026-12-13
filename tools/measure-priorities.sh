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
# started 1 s before the load and stopped 1 s after it. The load is the hog of
# chaos.sh (tools/chaos/hog.c): SCHED_FIFO busy threads that stop by
# themselves. Copy the hog binary next to this script.
# Then draw everything on the host:
#
#   tools/jitter-plot.py docs/jitter/qnx-*.csv -o docs/jitter/qnx-priorities.svg --png
#
# SPDX-License-Identifier: Apache-2.0
set -u

SECS=${1:-30}
OUT=${2:-/tmp/vigil-measure}
DIR=$(cd "$(dirname "$0")" && pwd)
# QNX: getconf does not know _NPROCESSORS_ONLN, pidin has one line per CPU.
NCPU=$(pidin info 2>/dev/null | grep -c '^Processor[0-9]')
[ "$NCPU" -gt 0 ] || NCPU=1
HOGS=${3:-$NCPU}
PROBE="$DIR/core-probe"
SUMMARY="$OUT/summary.txt"

mkdir -p "$OUT"
for bin in "$PROBE" "$DIR/hog"; do
    [ -x "$bin" ] || { echo "measure: $bin not found (build it with make)"; exit 1; }
done

log() { echo "$*" | tee -a "$SUMMARY"; }

# One state line from vitals-core: missed, lost, worst jitter.
state() { "$PROBE" -p 45 -t 1.2 2>/dev/null | grep 'core-probe:.*req/s' | tail -1; }

# run <name> <label> [load command]: record one histogram around the load.
# The recording starts first and ends last: with a hog on every CPU this
# script and the probe get no CPU at all until the hogs stop.
LOAD=$((SECS - 2))
run() {
    name=$1; label=$2; shift 2
    log "--- $label"
    log "before: $(state)"
    "$PROBE" -p 45 -H "$SECS" -l "$label" > "$OUT/qnx-$name.csv" 2>> "$SUMMARY" &
    probe=$!
    sleep 1
    [ $# -eq 0 ] || "$@" > /dev/null 2>&1
    wait "$probe"
    log "after:  $(state)"
}

: > "$SUMMARY"
log "vigil priority measurements, $(date), $SECS s per run, $NCPU CPU(s), $HOGS hog(s)"
log "$(uname -a)"
log ""
log "Priorities (pidin):"
pidin | grep -E 'guardian|sensor-rm|vitals-core|anomaly|telemetry' | tee -a "$SUMMARY"
log ""

run rest  "rest"
run hog20 "CPU hog prio 20" "$DIR/hog" -p 20 -n "$HOGS" -t "$LOAD"
run hog49 "CPU hog prio 49" "$DIR/hog" -p 49 -n "$HOGS" -t "$LOAD"
run spam  "GET_STATE spam"  "$PROBE" -s -p 30 -t "$LOAD"
if [ -x "$DIR/chaos.sh" ]; then
    run storm "sensor-rm kill storm" sh "$DIR/chaos.sh" storm $((LOAD * 3 / 2))
fi

log ""
log "Done. Histograms: $OUT/qnx-*.csv"
log "missed must not move between 'before' and 'after' in any run."
