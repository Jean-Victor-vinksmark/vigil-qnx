/*
 * Host tests for src/guardian/watch.h: a silent process is hung after
 * 300 ms, except when the silence has an innocent cause.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../../src/guardian/watch.h"
#include "../vitals-core/check.h"

#define TIMEOUT WATCH_MS(VIGIL_HB_TIMEOUT_MS)

enum { SENSOR, CORE, AI, TELE, N };
static watch_t w[N];

#define ALL    ((1u << N) - 1)
#define BUT(i) (ALL & ~(1u << (i)))

/* Everybody spawned and beating at t. */
static void reset(uint64_t t)
{
    static const watch_t init[N] = {
        [SENSOR] = { .waits_on = -1,     .critical = 1 },
        [CORE]   = { .waits_on = SENSOR, .critical = 1 },
        [AI]     = { .waits_on = SENSOR },
        [TELE]   = { .waits_on = CORE },
    };
    for (int i = 0; i < N; i++) {
        w[i] = init[i];
        watch_spawned(&w[i], t);
        watch_beat(&w[i], t);
    }
}

/* From t0 to t1 in steps of 20 ms, like guardian. The processes of the
 * mask `beating` beat every 100 ms. Returns the time of the first verdict
 * (on whom: *hung), or 0. */
static uint64_t run(uint64_t t0, uint64_t t1, unsigned beating, int starved, int *hung)
{
    for (uint64_t t = t0; t <= t1; t += WATCH_MS(20)) {
        if ((t - t0) % WATCH_MS(100) == 0)
            for (int i = 0; i < N; i++)
                if (beating & (1u << i))
                    watch_beat(&w[i], t);
        for (int i = 0; i < N; i++)
            if (watch_check(w, i, t, TIMEOUT, starved, 0)) {
                *hung = i;
                return t;
            }
    }
    return 0;
}

int main(void)
{
    const uint64_t T = WATCH_MS(5000);
    int who = -1;
    uint64_t t;

    /* Ten minutes of normal work: nobody is hung. */
    reset(T);
    CHECK(run(T, T + WATCH_MS(600000), ALL, 0, &who) == 0, "false positive on %d", who);

    /* Each one alone goes silent: caught between 300 and 340 ms. */
    for (int i = 0; i < N; i++) {
        reset(T);
        t = run(T, T + WATCH_MS(1000), BUT(i), 0, &who);
        CHECK(who == i, "silent %d, verdict on %d", i, who);
        CHECK(t > T + WATCH_MS(300) && t <= T + WATCH_MS(340), "process %d after %llu ms", i,
              (unsigned long long)((t - T) / 1000000));
    }

    /* sensor-rm frozen: the others block on it and fall silent too, even a
     * little before it. Only sensor-rm is blamed. */
    reset(T);
    watch_beat(&w[SENSOR], T + WATCH_MS(90));
    who = -1;
    t = run(T + WATCH_MS(90), T + WATCH_MS(2000), 0, 0, &who);
    CHECK(who == SENSOR, "verdict on %d", who);
    /* guardian restarts it: the others get a full delay to beat again. */
    watch_spawned(&w[SENSOR], t);
    watch_beat(&w[SENSOR], t);
    CHECK(run(t, t + WATCH_MS(280), 1u << SENSOR, 0, &who) == 0, "verdict on %d", who);

    /* vitals-core frozen: telemetry waits for it, anomaly does not. */
    reset(T);
    who = -1;
    run(T, T + WATCH_MS(2000), (1u << SENSOR) | (1u << AI), 0, &who);
    CHECK(who == CORE, "verdict on %d", who);

    /* CPU hog for 15 s: the AI and telemetry are starved, not hung... */
    reset(T);
    CHECK(run(T, T + WATCH_MS(15000), (1u << SENSOR) | (1u << CORE), 1, &who) == 0,
          "starved %d declared hung", who);
    /* ...they have 300 ms to beat again when it stops... */
    CHECK(run(T + WATCH_MS(15020), T + WATCH_MS(15280), BUT(AI), 0, &who) == 0,
          "verdict on %d", who);
    who = -1;
    run(T + WATCH_MS(15300), T + WATCH_MS(15400), BUT(AI), 0, &who);
    CHECK(who == AI, "the AI stayed silent: verdict on %d", who);
    /* ...but a hog is no excuse for the critical processes. */
    reset(T);
    who = -1;
    run(T, T + WATCH_MS(1000), BUT(CORE), 1, &who);
    CHECK(who == CORE, "verdict on %d", who);

    /* guardian itself did not run for a minute (VM suspended). */
    reset(T);
    for (int i = 0; i < N; i++)
        CHECK(!watch_check(w, i, T + WATCH_MS(60000), TIMEOUT, 1, 1), "process %d", i);
    CHECK(run(T + WATCH_MS(60020), T + WATCH_MS(60280), 0, 0, &who) == 0, "verdict on %d", who);

    /* A new process has 3 s to send its first heartbeat, then no more. */
    reset(T);
    watch_spawned(&w[AI], T);
    CHECK(run(T, T + WATCH_MS(3000), BUT(AI), 0, &who) == 0, "verdict on %d", who);
    who = -1;
    run(T + WATCH_MS(3020), T + WATCH_MS(3100), BUT(AI), 0, &who);
    CHECK(who == AI, "verdict on %d", who);

    /* A dead process is not hung. */
    reset(T);
    w[TELE].running = 0;
    CHECK(run(T, T + WATCH_MS(5000), BUT(TELE), 0, &who) == 0, "verdict on %d", who);

    return check_report("test_watch");
}
