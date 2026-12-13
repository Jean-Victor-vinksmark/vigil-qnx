#!/bin/sh
# run.sh — guardian against real processes, on Linux (called by `make test`).
#
#   run.sh <guardian binary> <fake binary> <hog binary> <work dir>
#
# The four supervised processes are copies of fake.c in the work dir. Each
# check breaks one of them and reads guardian's log.
#
# SPDX-License-Identifier: Apache-2.0
set -u

GUARDIAN=$1
FAKE=$2
HOG=$3
DIR=$4
LOG=$DIR/guardian.log
PROCS="sensor-rm vitals-core anomaly telemetry"
fail=0
gpid=

mkdir -p "$DIR"
for p in $PROCS; do
    cp "$FAKE" "$DIR/$p" || exit 1
done

# Current pid of process $1, from the log.
pid_of() {
    sed -n "s/^guardian: .*$1 .*pid=\([0-9][0-9]*\).*/\1/p" "$LOG" | tail -n 1
}

# event <proc> <the rest of the JSON line, a pattern>
event() { echo "event {\"type\":\"restart\",\"t\":[0-9.]*,\"proc\":\"$1\",$2}\$"; }

# guardian first, so that it does not restart the others.
stop_guardian() {
    [ -n "$gpid" ] || return 0
    kill -KILL "$gpid" 2>/dev/null
    wait "$gpid" 2>/dev/null
    for p in $PROCS; do
        pid=$(pid_of "$p")
        [ -n "$pid" ] && kill -KILL "$pid" 2>/dev/null
    done
    gpid=
}
trap stop_guardian EXIT

start_guardian() {
    "$GUARDIAN" "$@" "$DIR" > "$LOG" 2>&1 &
    gpid=$!
}

ok() { echo "  ok: $*"; }
ko() { echo "FAIL: $*"; echo "--- guardian's log:"; cat "$LOG"; fail=1; }

# Wait up to $2 tenths of a second for a line matching $1.
wait_log() {
    n=0
    until grep -q "$1" "$LOG"; do
        [ "$n" -ge "$2" ] && return 1
        sleep 0.1
        n=$((n + 1))
    done
}

# expect <what> <pattern> <tenths>   the line appears in time
# refuse <what> <pattern>            the line is not there
expect() { if wait_log "$2" "$3"; then ok "$1"; else ko "$1 (no line '$2')"; fi; }
refuse() { if grep -q -- "$2" "$LOG"; then ko "$1"; else ok "$1"; fi; }

# check_prios <when>: every process has the priority of docs/PRIORITIES.md.
# fake.c never sets its own, so it can only come from guardian.
check_prios() {
    got=
    for p in $PROCS; do
        # fields 41 and 40 of /proc/<pid>/stat: policy (1 = FIFO), priority
        got="$got $(awk '{ print $41 ":" $40 }' "/proc/$(pid_of "$p")/stat")"
    done
    if [ "$got" = " 1:52 1:50 0:0 1:30" ]; then
        ok "priorities $1: 52f 50f other 30f"
    else
        ko "priorities $1:$got"
    fi
}

start_guardian
expect "everything starts" "started telemetry" 20

# --- priorities (#13): needs CAP_SYS_NICE
if grep -q "cannot set SCHED_FIFO" "$LOG"; then
    ok "SCHED_FIFO refused: one warning, and guardian carries on"
else
    check_prios "at start"
    for p in $PROCS; do kill -KILL "$(pid_of "$p")"; done
    for p in $PROCS; do wait_log "$p killed (9) -> restarted" 10; done
    check_prios "after a restart"
    stop_guardian
    start_guardian
    wait_log "started telemetry" 20
fi

# --- heartbeats (#12)
sleep 2
refuse "no false positive in 2 s" "hung\|restarted"

kill -KILL "$(pid_of sensor-rm)"
expect "killed process restarted" "sensor-rm killed (9) -> restarted" 10
expect "... and telemetry told (#15)" \
       "$(event sensor-rm '"cause":"killed","detail":9,"ms":[0-9.]*,"count":1,"pid":[0-9]*')" 10

kill -STOP "$(pid_of anomaly)"
expect "stopped process found and restarted in 400 ms" \
       "anomaly hang (9) -> restarted.*restarts=1\]" 4

expect "... and telemetry told" \
       "$(event anomaly '"cause":"hang","detail":0,"ms":[0-9.]*,"count":1,"pid":[0-9]*')" 10

sleep 0.5
kill -USR2 "$(pid_of anomaly)"
expect "process in an infinite loop found and restarted" \
       "anomaly hang (9) -> restarted.*restarts=2\]" 10
sleep 1
refuse "nobody else was blamed" "vitals-core hang\|telemetry hang\|sensor-rm hang"
stop_guardian

start_guardian -t 0
expect "-t 0 is announced" "hang detection off" 10
wait_log "started telemetry" 20
kill -STOP "$(pid_of anomaly)"
sleep 1
refuse "-t 0: a stopped process is left alone" "anomaly hang"
stop_guardian

# --- restart budget (#14)
export FAKE_EXIT=anomaly
start_guardian
expect "a process that exits at once: waits get longer" \
       "anomaly exited (1), over its restart budget: next try in 800 ms" 50
expect "... then it is FAILED" "anomaly FAILED: exited (1) after 11 restarts" 70
expect "... and telemetry told" \
       "$(event anomaly '"cause":"failed","detail":0,"ms":null,"count":11,"pid":null')" 10
# fields 14 and 15 of /proc/<pid>/stat: CPU time since the start, in 10 ms
used=$(awk '{ print ($14 + $15) * 10 }' "/proc/$gpid/stat")
if [ "$used" -le 100 ]; then
    ok "guardian does not spin on it ($used ms of CPU in all)"
else
    ko "guardian used $used ms of CPU"
fi
kill -KILL "$(pid_of sensor-rm)"
expect "the others are still supervised" "sensor-rm killed (9) -> restarted" 10
stop_guardian
unset FAKE_EXIT

start_guardian -r 100
wait_log "started telemetry" 20
i=0
while [ "$i" -lt 50 ]; do
    i=$((i + 1))
    kill -KILL "$(pid_of sensor-rm)"
    wait_log "sensor-rm .*restarts=$i\]" 10
done
expect "-r 100: 50 kills in a row, 50 restarts" "sensor-rm .*restarts=50\]" 10
refuse "-r 100: no wait, no FAILED" "over its restart budget\|FAILED"
stop_guardian

# --- CPU hog (#17)
if "$HOG" -p 50 -t 1 2> /dev/null; then
    ko "the hog accepted priority 50"
else
    ok "the hog refuses priority 50"
fi

# Needs SCHED_FIFO. On every CPU for 4 s: anomaly starves, and so does its
# restart. Linux leaves 5 % of the time to the others, so this script goes on.
start_guardian -r 100
wait_log "started telemetry" 20
if ! grep -q "cannot set SCHED_FIFO" "$LOG"; then
    "$HOG" -p 20 -t 4 > /dev/null &
    hog=$!
    sleep 2
    refuse "hog: the starved anomaly is not taken for hung" "hung"
    kill -KILL "$(pid_of anomaly)"
    kill -KILL "$(pid_of sensor-rm)"
    expect "hog: sensor-rm restarted at once" "sensor-rm killed (9) -> restarted" 10
    wait "$hog"
    expect "hog: anomaly is back" "anomaly killed (9) -> restarted" 10
    sleep 1
    refuse "hog: nobody was blamed, during or after" "hung\|over its restart budget"
    grep "restarted" "$LOG" | sed 's/^/      /'
fi
stop_guardian

[ "$fail" -eq 0 ] && echo "run.sh: all checks passed"
exit "$fail"
