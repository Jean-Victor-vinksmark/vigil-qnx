/*
 * watch.h — is a silent process really hung? (W3 #12)
 *
 * Pure logic on heartbeat dates: no system call, no QNX API, tested on the
 * host by `make test`. The threads that feed it are in main.c.
 *
 * The rule of ARCHITECTURE §3.4 is simple: no heartbeat for 300 ms = hung,
 * kill and restart. But silence has innocent causes, and killing a healthy
 * process is worse than waiting a little:
 *
 *   - starved: a CPU hog runs above a non-critical process, which is ready
 *     but never scheduled. guardian knows it from its own low-priority
 *     "canary" thread: if the canary does not run either, nobody at that
 *     level can be blamed;
 *   - waiting: vitals-core and anomaly block in devctl() while sensor-rm is
 *     frozen, telemetry while vitals-core is. Only the process at the root
 *     is judged, the others are free again as soon as it is restarted;
 *   - guardian itself was late (the VM or the host froze for a while): it
 *     has not listened, so nobody can be blamed.
 *
 * In those cases the silence is excused: the 300 ms start again from now.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_GUARDIAN_WATCH_H
#define VIGIL_GUARDIAN_WATCH_H

#include <stdint.h>

#include "vigil/protocol.h"

#define WATCH_MS(ms)        ((uint64_t)(ms) * 1000000ull)

/* Until its first heartbeat, a new process has this long to initialise. */
#define WATCH_START_NS      WATCH_MS(3000)
/* One heartbeat is overdue: not hung yet, but do not judge those who wait
 * for this process. */
#define WATCH_LATE_NS       WATCH_MS(VIGIL_HB_PERIOD_MS * 3 / 2)

typedef struct watch {
    int      waits_on;      /* index of the process it can block on, or -1 */
    int      critical;      /* at or above the loop: no hog can starve it  */
    int      running;       /* spawned and not dead                        */
    int      beaten;        /* at least one heartbeat since it was spawned */
    uint64_t last_ns;       /* last heartbeat (or spawn, or excuse)        */
} watch_t;

static inline void watch_spawned(watch_t *w, uint64_t now)
{
    w->running = 1;
    w->beaten  = 0;
    w->last_ns = now;
}

static inline void watch_beat(watch_t *w, uint64_t now)
{
    w->beaten  = 1;
    w->last_ns = now;
}

static inline uint64_t watch_silence(const watch_t *w, uint64_t now)
{
    return now > w->last_ns ? now - w->last_ns : 0;
}

/*
 * Judge process i of the table. starved: the canary has not run lately;
 * self_late: guardian itself has not checked for a while. Returns 1 if the
 * process is hung.
 */
static inline int watch_check(watch_t *table, int i, uint64_t now, uint64_t timeout_ns,
                              int starved, int self_late)
{
    watch_t *w = &table[i];
    if (!w->running)
        return 0;

    int excused = self_late || (starved && !w->critical);
    for (int up = w->waits_on; up != -1 && !excused; up = table[up].waits_on)
        excused = table[up].running && watch_silence(&table[up], now) > WATCH_LATE_NS;
    if (excused) {
        w->last_ns = now;
        return 0;
    }
    uint64_t limit = timeout_ns;
    if (!w->beaten && limit < WATCH_START_NS)
        limit = WATCH_START_NS;
    return watch_silence(w, now) > limit;
}

#endif /* VIGIL_GUARDIAN_WATCH_H */
