/*
 * test_timing.c — host tests for src/vitals-core/timing.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../../src/vitals-core/timing.h"
#include "check.h"

#define P 4000000ull                     /* 4 ms */

/* Run one tick woken `late` ns after its slot and lasting `exec` ns. */
static int tick(tick_timing_t *t, uint64_t base, uint64_t k, uint64_t late, uint64_t exec)
{
    uint64_t wake = base + k * P + late;
    tt_wake(t, wake, 0);
    return tt_done(t, wake, wake + exec);
}

static void test_on_time(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    for (uint64_t k = 0; k < 1000; k++)
        tick(&t, 1000000000ull, k, k % 7 * 1000, 20000);
    CHECK(t.ticks == 1000, "ticks=%llu", (unsigned long long)t.ticks);
    CHECK(t.missed == 0, "missed=%llu", (unsigned long long)t.missed);
    CHECK(t.max_late_ns == 6000, "max_late=%u", t.max_late_ns);
    CHECK(t.max_exec_ns == 20000, "max_exec=%u", t.max_exec_ns);
    CHECK(t.last_late_ns == 6000, "last_late=%u", t.last_late_ns);
}

static void test_window(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    int windows = 0;
    for (uint64_t k = 0; k < 500; k++)
        windows += tick(&t, 0, k, k == 10 ? 900000 : 0, 1000);
    CHECK(windows == 2, "windows=%d", windows);
    /* The 900 us spike was in the first window, not the second. */
    CHECK(t.last_late_ns == 0, "last_late=%u", t.last_late_ns);
    CHECK(t.max_late_ns == 900000, "max_late=%u", t.max_late_ns);
}

static void test_missed(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    tick(&t, 0, 0, 0, 1000);
    tick(&t, 0, 1, 3500000, 600000);     /* ends 4.1 ms after its slot     */
    CHECK(t.missed == 1, "late end: missed=%llu", (unsigned long long)t.missed);
    tick(&t, 0, 2, 3900000, 50000);      /* late but ends just before next */
    CHECK(t.missed == 1, "on time: missed=%llu", (unsigned long long)t.missed);
}

/* Pulses queued during a 20 ms stall: the 5 slots are counted once each. */
static void test_queued_stall(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    tick(&t, 0, 0, 0, 1000);
    uint64_t resume = 1 * P + 20000000ull;
    for (uint64_t k = 1; k <= 6; k++) {
        tt_wake(&t, resume, 0);
        tt_done(&t, resume, resume + 1000);
        resume += 1000;
    }
    CHECK(t.missed == 5, "missed=%llu", (unsigned long long)t.missed);
    tick(&t, 0, 7, 0, 1000);
    CHECK(t.missed == 5, "after: missed=%llu", (unsigned long long)t.missed);
}

/* Kernel merged 4 expirations into one pulse (timer overrun). */
static void test_overrun(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    tick(&t, 0, 0, 0, 1000);
    uint64_t wake = 5 * P + 3000;        /* slots 1..4 never delivered */
    tt_wake(&t, wake, 4);
    tt_done(&t, wake, wake + 1000);
    CHECK(t.overruns == 4, "overruns=%llu", (unsigned long long)t.overruns);
    CHECK(t.missed == 4, "missed=%llu", (unsigned long long)t.missed);
    tick(&t, 0, 6, 2000, 1000);
    CHECK(t.missed == 4, "after: missed=%llu", (unsigned long long)t.missed);
    CHECK(t.max_late_ns == 3000, "max_late=%u", t.max_late_ns);
}

/* Process stopped for 2 s: count the slots, then measure from the new grid. */
static void test_resync(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    tick(&t, 0, 0, 0, 1000);
    uint64_t wake = 1 * P + 2000000000ull;
    tt_wake(&t, wake, 0);
    tt_done(&t, wake, wake + 1000);
    CHECK(t.resyncs == 1, "resyncs=%llu", (unsigned long long)t.resyncs);
    CHECK(t.missed == 500, "missed=%llu", (unsigned long long)t.missed);
    tt_wake(&t, wake + P + 1000, 0);
    tt_done(&t, wake + P + 1000, wake + P + 2000);
    CHECK(t.missed == 500, "after: missed=%llu", (unsigned long long)t.missed);
}

/* The timer moved 6 ms later without an overrun (VM timer step): one slot
 * is lost, then the loop runs on the new phase without counting more. */
static void test_phase_step(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    for (uint64_t k = 0; k < 10; k++)
        tick(&t, 0, k, 0, 1000);
    uint64_t step = 6000000ull;
    for (uint64_t k = 10; k < 1000; k++)
        tick(&t, step, k, 0, 1000);
    CHECK(t.missed == 1, "missed=%llu", (unsigned long long)t.missed);
    CHECK(t.resyncs == 1, "resyncs=%llu", (unsigned long long)t.resyncs);
    CHECK(t.last_late_ns == 0, "last_late=%u", t.last_late_ns);
}

/* Same, but the step is just under one period, so tt_wake() alone does not
 * resync (seen in the VM: 3.93 to 3.99 ms, missed went up to 105). The first
 * tick that ends past its deadline is counted, then the grid follows. */
static void test_phase_step_under_period(void)
{
    for (uint64_t step = 3930000ull; step <= 3990000ull; step += 10000ull) {
        tick_timing_t t;
        tt_init(&t, P, 250);
        for (uint64_t k = 0; k < 10; k++)
            tick(&t, 0, k, 0, 20000);
        for (uint64_t k = 10; k < 1000; k++)
            tick(&t, step, k, k % 5 * 10000, 20000 + k % 7 * 5000);
        CHECK(t.missed == 1, "step=%llu missed=%llu", (unsigned long long)step,
              (unsigned long long)t.missed);
        CHECK(t.last_late_ns <= 40000, "step=%llu last_late=%u",
              (unsigned long long)step, t.last_late_ns);
    }
}

/* The work itself is too long, tick after tick: every one is a miss. Moving
 * the grid must not hide it. */
static void test_overload(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    uint64_t wake = 0;
    for (int i = 0; i < 100; i++) {          /* 5 ms of work, pulses queue up */
        tt_wake(&t, wake, 0);
        tt_done(&t, wake, wake + 5000000ull);
        wake += 5000000ull;
    }
    CHECK(t.missed >= 100, "missed=%llu", (unsigned long long)t.missed);
}

/* One tick woken 4.2 ms late (a real missed deadline), the next pulse was
 * queued meanwhile: exactly one missed slot, then back on the grid. */
static void test_one_late_tick(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    for (uint64_t k = 0; k < 10; k++)
        tick(&t, 0, k, 0, 1000);
    uint64_t wake = 10 * P + 4200000ull;
    tt_wake(&t, wake, 0);
    tt_done(&t, wake, wake + 1000);
    tt_wake(&t, wake + 2000, 0);         /* queued pulse of slot 11 */
    tt_done(&t, wake + 2000, wake + 3000);
    for (uint64_t k = 12; k < 600; k++)
        tick(&t, 0, k, 0, 1000);
    CHECK(t.missed == 1, "missed=%llu", (unsigned long long)t.missed);
    CHECK(t.last_late_ns == 0, "last_late=%u", t.last_late_ns);
}

/* First wake-up was late by 300 us: the grid moves to the true phase. */
static void test_reanchor(void)
{
    tick_timing_t t;
    tt_init(&t, P, 250);
    tick(&t, 300000, 0, 0, 1000);
    for (uint64_t k = 1; k < 100; k++)
        tick(&t, 0, k, 0, 1000);
    CHECK(t.reanchors == 1, "reanchors=%llu", (unsigned long long)t.reanchors);
    CHECK(t.missed == 0, "missed=%llu", (unsigned long long)t.missed);
    /* Only the first tick was measured against the old, wrong phase. */
    CHECK(t.max_late_ns == 0, "max_late=%u", t.max_late_ns);
}

int main(void)
{
    test_on_time();
    test_window();
    test_missed();
    test_queued_stall();
    test_overrun();
    test_resync();
    test_reanchor();
    test_phase_step();
    test_phase_step_under_period();
    test_overload();
    test_one_late_tick();
    return check_report("test_timing");
}
