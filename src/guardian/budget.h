/*
 * budget.h — how many times may a process be restarted? (W3 #14)
 *
 * Restarting at once is right for a crash, and wrong for a process that
 * dies in a loop: guardian would burn the CPU at priority 60 and hide a
 * real fault. So each process has a budget:
 *
 *   up to `limit` deaths in 10 s     restart at once
 *   beyond                           wait 100 ms, then 200, 400... 3200 ms
 *   still dying after the 6th wait   FAILED: give up and raise the alarm
 *
 * A process that then lives for 10 s is healthy again: full budget.
 *
 * The chaos demo kills sensor-rm 50 times on purpose, so the limit is a
 * setting (guardian -r).
 *
 * Pure logic, no system call: tested on the host by `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_GUARDIAN_BUDGET_H
#define VIGIL_GUARDIAN_BUDGET_H

#include <stdint.h>

#define BUDGET_WINDOW_NS     10000000000ull      /* 10 s                      */
#define BUDGET_BACKOFF_NS    100000000ull        /* first wait, then doubled  */
#define BUDGET_STEPS         6u                  /* waits before giving up    */
#define BUDGET_DEFAULT_LIMIT 5u
#define BUDGET_MAX_LIMIT     1000u
#define BUDGET_FAILED        UINT64_MAX

typedef struct budget {
    unsigned limit;                              /* <= BUDGET_MAX_LIMIT       */
    unsigned step;                               /* waits done in this series */
    uint64_t deaths;                             /* since the beginning       */
    uint64_t when[BUDGET_MAX_LIMIT + 1];         /* the last ones, a ring     */
} budget_t;

/*
 * The process spawned at `started` died at `now` (or could not be spawned).
 * Returns how long to wait before the next try, in ns, or BUDGET_FAILED.
 */
static inline uint64_t budget_death(budget_t *b, uint64_t started, uint64_t now)
{
    const unsigned ring = BUDGET_MAX_LIMIT + 1;

    if (now - started >= BUDGET_WINDOW_NS)
        b->step = 0;

    b->when[b->deaths % ring] = now;
    b->deaths++;
    /* Over budget if the death `limit` before this one is still recent. */
    int over = b->deaths > b->limit
               && now - b->when[(b->deaths - 1 - b->limit) % ring] < BUDGET_WINDOW_NS;

    if (!over && b->step == 0)
        return 0;
    if (b->step == BUDGET_STEPS)
        return BUDGET_FAILED;
    return BUDGET_BACKOFF_NS << b->step++;
}

#endif /* VIGIL_GUARDIAN_BUDGET_H */
