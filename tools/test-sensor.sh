#!/bin/sh
# test-sensor.sh — every sensor-rm check in one go (run on the QNX target).
#
#   test-sensor.sh [bin_dir]          bin_dir holds sensor-rm and sensor-test
#                                     (default: the script's directory)
#   DURATION=60 test-sensor.sh        length of the parallel-clients run
#
# Starts sensor-rm itself if it is not running. The restart check needs
# guardian and is skipped without it. A copy of the output goes to
# /tmp/vigil-sensor-tests.txt, to paste into docs/SENSOR-TESTS.md.
set -u

BIN=${1:-$(dirname "$0")}
DURATION=${DURATION:-60}
VITALS=/dev/vigil/vitals
CTL=/dev/vigil/ctl
LOG=/tmp/vigil-sensor-tests.txt
pass=0
fail=0
started_pid=

ok()   { pass=$((pass + 1)); echo "PASS  $*"; }
ko()   { fail=$((fail + 1)); echo "FAIL  $*"; }
info() { echo "      $*"; }

# Wait up to $2 tenths of a second for path $1 to appear.
wait_for() {
    n=0
    while [ ! -e "$1" ] && [ "$n" -lt "$2" ]; do
        sleep 0.1
        n=$((n + 1))
    done
    [ -e "$1" ]
}

run() {
    echo "== sensor-rm tests, $(date)"

    if [ ! -e "$VITALS" ]; then
        info "sensor-rm not running, starting $BIN/sensor-rm -s normal"
        "$BIN/sensor-rm" -s normal &
        started_pid=$!
        wait_for "$VITALS" 30 || { ko "sensor-rm did not come up"; return; }
    fi

    # 1. cat: one human-readable line per open()
    line=$(cat "$VITALS")
    case "$line" in
    seq=*" ecg_uv="*" spo2="*" resp="*" bp="*) ok "cat $VITALS -> $line" ;;
    *) ko "cat $VITALS gave: '$line'" ;;
    esac

    # 2. control path
    if echo tachy > "$CTL" && [ "$(cat "$CTL")" = tachy ]; then
        ok "echo tachy > $CTL, cat $CTL -> tachy"
    else
        ko "switching to tachy through $CTL"
    fi
    if echo bogus > "$CTL" 2>/dev/null; then
        ko "echo bogus > $CTL was accepted"
    else
        ok "echo bogus > $CTL rejected"
    fi
    if [ "$(cat "$CTL")" = tachy ] && [ -n "$(cat "$VITALS")" ]; then
        ok "driver still serving after the bad command (scenario still tachy)"
    else
        ko "driver state after the bad command"
    fi
    if echo normal > /dev/vigil/vitals 2>/dev/null; then
        ko "$VITALS accepted a write (should be read-only)"
    else
        ok "$VITALS is read-only"
    fi
    echo normal > "$CTL"

    # 3. one client, at the vitals-core rate, then at full speed
    "$BIN/sensor-test" -d 5 -r 250 && ok "sensor-test 250 Hz, 5 s" \
        || ko "sensor-test 250 Hz"
    "$BIN/sensor-test" -d 5 -r 0 && ok "sensor-test full speed, 5 s" \
        || ko "sensor-test full speed"

    # 4. three clients in parallel
    info "3 clients in parallel for ${DURATION}s..."
    pids=
    for i in 1 2 3; do
        "$BIN/sensor-test" -q -d "$DURATION" -r 250 &
        pids="$pids $!"
    done
    bad=0
    for p in $pids; do
        wait "$p" || bad=$((bad + 1))
    done
    if [ "$bad" -eq 0 ]; then
        ok "3 parallel clients, ${DURATION}s: no error, no blocking"
    else
        ko "$bad of 3 parallel clients failed"
    fi

    # 5. priority (ARCHITECTURE §2: SCHED_FIFO 52). While it serves a
    # client, the thread runs at that client's priority, so only warn.
    prio=$(pidin | grep sensor-rm | head -n 1)
    case "$prio" in
    *" 52f "*) ok "sensor-rm at 52f: $prio" ;;
    *) info "check by hand, expected 52f: $prio" ;;
    esac

    # 6. scenario kept across a restart by guardian
    if pidin 2>/dev/null | grep -qw guardian && [ -z "$started_pid" ]; then
        echo afib > "$CTL"
        slay -s KILL sensor-rm
        sleep 0.2
        wait_for "$CTL" 30
        got=$(cat "$CTL" 2>/dev/null)
        if [ "$got" = afib ]; then
            ok "afib kept after slay -s KILL sensor-rm"
        else
            ko "after restart the scenario is '$got', expected afib"
        fi
        echo normal > "$CTL"
    else
        info "SKIP restart check (needs sensor-rm started by guardian)"
    fi

    if [ -n "$started_pid" ]; then
        kill "$started_pid" 2>/dev/null
    fi
    echo "== $pass passed, $fail failed"
}

run 2>&1 | tee "$LOG"
grep -q '^== [0-9]* passed, 0 failed' "$LOG"
