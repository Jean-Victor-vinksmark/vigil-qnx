#!/bin/sh
# chaos.sh — break things on purpose during the demo (run on the QNX target).
#
#   chaos.sh kill <process>   SIGKILL a process (guardian restarts it)
#   chaos.sh hang <process>   SIGSTOP a process: alive but stuck. guardian
#                             finds it by its heartbeats and restarts it
#   chaos.sh storm [n] [s]    kill the sensor driver n times, every s seconds
#                             (default 10 times, every 0.5 s)
#   chaos.sh hog [seconds] [priority]
#                             burn every CPU in real time (default 10 s at 20;
#                             49 = worst case, but it freezes the dashboard)
#   chaos.sh demo             the sequence of the video, in about 40 s
#
# Watch vitals-core's "missed=" counter stay at 0 while this runs.
# Needs the hog binary (make) in the same directory.
#
# storm and demo kill more often than guardian accepts by default, and demo
# reads guardian's log to print its summary. Start guardian like this:
#
#   ./guardian -r 100 /tmp > /tmp/guardian.log 2>&1 &
#
# (VIGIL_LOG=<file> chaos.sh demo, if the log is somewhere else.)
set -eu

DIR=$(dirname "$0")
LOG=${VIGIL_LOG:-/tmp/guardian.log}

# strike <signal> <process>: fails if there is no such process. slay returns
# the number of processes it found, so 0 means failure here. -f: never ask.
strike() {
    if slay -f -s "$1" "$2" > /dev/null 2>&1; then
        return 1
    fi
}

# storm <n> <seconds between two kills>: sets $hits, the kills that found
# the driver alive.
storm() {
    hits=0
    i=0
    while [ "$i" -lt "$1" ]; do
        if strike KILL sensor-rm; then
            hits=$((hits + 1))
        fi
        sleep "$2"
        i=$((i + 1))
    done
}

# 20 (docs/PRIORITIES.md): above the AI, below telemetry, so the dashboard
# shows that missed stays at 0 during the hog.
HOG_PRIO=20

say() { printf '\n>>> %s\n' "$*"; }

# One step of the demo: announce it, do it, leave time to see the result.
step() {
    say "[$1/6] $2"
    sleep 0.5
}

hit() {
    if strike "$1" "$2"; then
        kills=$((kills + 1))
    else
        echo "chaos: no process named $2"
    fi
}

demo() {
    start_cmd="./guardian -r 100 $DIR > $LOG 2>&1 &"
    if [ ! -r "$LOG" ]; then
        echo "chaos: no guardian log in $LOG. Start guardian with:  $start_cmd"
        exit 1
    fi
    # The budget that guardian announced when it started.
    budget=$(sed -n 's/.*guardian: restart budget \([0-9]*\) in.*/\1/p' "$LOG" | tail -n 1)
    if [ "${budget:-0}" -lt 60 ]; then
        echo "chaos: guardian allows only ${budget:-?} restarts in 10 s, it would give up" \
             "during the storm. Start it with:  $start_cmd"
        exit 1
    fi
    [ -x "$DIR/hog" ] || { echo "chaos: $DIR/hog not found (build it with make)"; exit 1; }

    first=$(($(wc -l < "$LOG")))
    kills=0

    say "Vigil: trying to kill a heart monitor"
    sleep 1

    step 1 "Kill the sensor driver"
    hit KILL sensor-rm
    sleep 2

    step 2 "Kill it 50 times in a row"
    storm 50 0.15
    kills=$((kills + hits))
    sleep 1

    step 3 "Flood every CPU for 15 s"
    "$DIR/hog" -t 15 -p "$HOG_PRIO" > /dev/null || true
    sleep 1

    step 4 "Crash the AI"
    hit USR1 anomaly
    sleep 2

    step 5 "Freeze the AI: not dead, but silent"
    hit STOP anomaly
    sleep 2

    step 6 "Kill telemetry: the dashboard reconnects by itself"
    hit KILL telemetry
    sleep 2

    summary
}

# What guardian and vitals-core wrote since the demo started. Several
# processes share the log, so a line may start with a piece of another one:
# look for "guardian:" anywhere. Fails if anything went wrong.
summary() {
    awk -v first="$first" -v kills="$kills" '
        /vitals-core:.* missed=/ {
            m = $0; sub(/.* missed=/, "", m); m += 0
            if (NR <= first || !seen) m0 = m
            seen = 1; m1 = m
        }
        NR <= first { next }
        /guardian: .* -> restarted pid=/ {
            sub(/.*guardian: /, "")
            restarts++
            for (i = 1; i < NF; i++)
                if ($i == "in") ms = $(i + 1) + 0
            if (ms >= slowest) { slowest = ms; who = $1 }
        }
        /guardian: .* FAILED: / { sub(/.*guardian: /, ""); failed = failed " " $1 }
        END {
            printf "\n>>> %d kills, %d restarts by guardian\n", kills, restarts
            if (restarts) printf ">>> slowest restart: %.2f ms (%s)\n", slowest, who
            if (seen) printf ">>> missed deadlines of the heart loop: %d\n", m1 - m0
            else      print  ">>> missed deadlines: unknown, vitals-core is not in the log"
            if (failed) print ">>> guardian gave up on:" failed
            exit !(restarts == kills && seen && m1 == m0 && !failed)
        }' "$LOG"
}

cmd=${1:-help}
case "$cmd" in
kill|hang)
    name=${2:?process name}
    if [ "$cmd" = kill ]; then sig=KILL; else sig=STOP; fi
    strike "$sig" "$name" || { echo "chaos: no process named $name"; exit 1; }
    echo "chaos: $cmd $name"
    ;;
hog)
    "$DIR/hog" -t "${2:-10}" -p "${3:-$HOG_PRIO}"
    ;;
storm)
    storm "${2:-10}" "${3:-0.5}"
    echo "chaos: killed sensor-rm $hits times"
    ;;
demo)
    demo
    ;;
*)
    sed -n '2,16p' "$0"
    ;;
esac
