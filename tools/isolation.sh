#!/bin/sh
# isolation.sh — measure that a broken anomaly never hurts vitals-core (#31).
#
# Run on the QNX target, with everything started by `guardian -r 100 -t 0`
# (allow the crash loop, let anomaly spin: see docs/ISOLATION.md) and
# core-probe next to it. Each scenario records core-probe's per-second lines for the
# whole duration, then prints one Markdown row for docs/ISOLATION.md:
# worst jitter seen, missed deadlines during the scenario, anomaly pid
# before/after (a new pid = guardian restarted it).
#
#   tools/isolation.sh [seconds per scenario]   (default 60)
#
# Raw logs go to /tmp/isolation/*.log: copy them to docs/logs/.
set -u

SECS=${1:-60}
DIR=/tmp/isolation
PROBE=${PROBE:-./core-probe}
mkdir -p "$DIR"

pid_of() { slay -p anomaly 2>/dev/null | tr '\n' ' ' | sed 's/ *$//'; }

# $1 = name, $2 = function that injects the fault (runs during the probe)
scenario() {
    name=$1 inject=$2 log="$DIR/$1.log"
    before=$(pid_of)
    "$PROBE" -t "$SECS" > "$log" 2>&1 &
    probe=$!
    sleep 2                       # let the probe connect and print a line
    "$inject"
    wait "$probe"
    after=$(pid_of)
    # jitter=<n> us ... missed=<n>: worst jitter, first and last missed
    awk -v name="$name" -v secs="$SECS" -v b="${before:--}" -v a="${after:--}" '
        /jitter=/ {
            for (i = 1; i <= NF; i++) {
                if ($i ~ /^jitter=/) { j = substr($i, 8) + 0; if (j > jmax) jmax = j }
                if ($i ~ /^missed=/) { m = substr($i, 8) + 0; if (!seen) { m0 = m; seen = 1 } m1 = m }
            }
        }
        END {
            if (!seen) { printf "| %s | %s s | no data, see the log | | %s -> %s |\n", name, secs, b, a; exit }
            printf "| %s | %s s | %d | %d | %s -> %s |\n", name, secs, m1 - m0, jmax, b, a
        }' "$log"
}

none()       { :; }
spin()       { slay -s USR2 anomaly; sleep $((SECS - 4)); slay -s KILL anomaly; }
crash10()    { i=0; while [ $i -lt 10 ]; do slay -s USR1 anomaly; sleep 3; i=$((i + 1)); done; }
crashloop()  { i=0; while [ $i -lt $((SECS - 4)) ]; do slay -s USR1 anomaly 2>/dev/null; sleep 1; i=$((i + 1)); done; }

echo "isolation: $(uname -a)"
echo "isolation: $SECS s per scenario, logs in $DIR"
pidin -p anomaly -p vitals-core 2>/dev/null | head -20
echo
echo "| Scenario | Duration | \`missed\` | Worst jitter (µs) | \`anomaly\` pid before -> after |"
echo "|---|---|---|---|---|"
scenario baseline  none
scenario spin      spin
scenario crash10   crash10
scenario crashloop crashloop
