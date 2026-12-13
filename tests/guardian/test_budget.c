/*
 * Host tests for src/guardian/budget.h: immediate restarts within the
 * budget, growing waits beyond, FAILED at the end.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>

#include "../../src/guardian/budget.h"
#include "../vitals-core/check.h"

#define MS(n) ((uint64_t)(n) * 1000000ull)

static budget_t b;

static void reset(unsigned limit)
{
    memset(&b, 0, sizeof b);
    b.limit = limit;
}

/* n kills, one every `every` ms. Returns the number of deaths that were not
 * followed by an immediate restart. */
static unsigned storm(unsigned n, unsigned every)
{
    unsigned delayed = 0;
    uint64_t t = MS(1000);
    for (unsigned i = 0; i < n; i++, t += MS(every))
        delayed += budget_death(&b, t - MS(every), t) != 0;
    return delayed;
}

int main(void)
{
    /* A binary that exits at once: 5 immediate restarts, 6 growing waits,
     * then FAILED, in 6.3 s. */
    static const unsigned waits_ms[] = { 0, 0, 0, 0, 0, 100, 200, 400, 800, 1600, 3200 };
    reset(BUDGET_DEFAULT_LIMIT);
    uint64_t t = MS(1000), wait;
    unsigned n = 0;
    while ((wait = budget_death(&b, t, t)) != BUDGET_FAILED && n < 100) {
        CHECK(n < 11 && wait == MS(waits_ms[n]), "death %u: wait %llu ms", n + 1,
              (unsigned long long)(wait / 1000000));
        t += wait;
        n++;
    }
    CHECK(n == 11, "gave up after %u restarts", n);
    CHECK(t - MS(1000) == MS(6300), "after %llu ms",
          (unsigned long long)((t - MS(1000)) / 1000000));

    /* The default budget accepts a kill now and then, for ever. */
    reset(BUDGET_DEFAULT_LIMIT);
    CHECK(storm(1000, 2100) == 0, "a kill every 2.1 s must never wait");
    reset(BUDGET_DEFAULT_LIMIT);
    CHECK(storm(50, 500) > 0, "a storm must be noticed with the default budget");

    /* The demo setting: chaos.sh storm 50, at 0.5 s and at 0.2 s. */
    reset(100);
    CHECK(storm(50, 500) == 0, "storm at 0.5 s");
    reset(100);
    CHECK(storm(50, 200) == 0, "storm at 0.2 s");
    /* The largest limit: the ring must not wrap too early. */
    reset(BUDGET_MAX_LIMIT);
    CHECK(storm(BUDGET_MAX_LIMIT, 1) == 0, "within the largest budget");
    reset(BUDGET_MAX_LIMIT);
    CHECK(storm(BUDGET_MAX_LIMIT + 1, 1) == 1, "one over the largest budget");

    /* After a few waits the process stays up 10 s: the series is over. */
    reset(BUDGET_DEFAULT_LIMIT);
    storm(8, 10);
    CHECK(b.step == 3, "step %u", b.step);
    t = MS(30000);
    CHECK(budget_death(&b, t - BUDGET_WINDOW_NS, t) == 0, "healthy again: no wait");
    /* ... but not if it only survived a little. */
    reset(BUDGET_DEFAULT_LIMIT);
    storm(8, 10);
    CHECK(budget_death(&b, t - MS(9000), t) == MS(800), "still the same series");

    /* Limit 0: never an immediate restart. */
    reset(0);
    CHECK(budget_death(&b, t, t) == BUDGET_BACKOFF_NS, "limit 0");

    return check_report("test_budget");
}
