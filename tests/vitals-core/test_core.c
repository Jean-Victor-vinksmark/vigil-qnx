/*
 * test_core.c — host tests for src/vitals-core/core.h: sample hold and
 * loss accounting across sensor-rm restarts.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../../src/vitals-core/core.h"
#include "../../src/vitals-core/publish.h"
#include "check.h"

static vigil_sample_t sample(uint64_t seq, int32_t ecg)
{
    vigil_sample_t s = { .seq = seq, .t_ns = seq * VIGIL_PERIOD_NS, .ecg_uv = ecg,
                         .spo2_x10 = 985, .resp_rpm = 16, .sys_mmhg = 120, .dia_mmhg = 80 };
    return s;
}

static void test_startup_is_not_loss(void)
{
    core_t c;
    core_init(&c);
    for (int i = 0; i < 50; i++)
        core_tick(&c, NULL);             /* sensor not there yet */
    CHECK(c.samples_lost == 0, "lost=%llu", (unsigned long long)c.samples_lost);
    CHECK(!c.have_sample, "have_sample");
}

static void test_gap_holds_last_sample(void)
{
    core_t c;
    core_init(&c);
    uint64_t seq = 1;
    for (int i = 0; i < 100; i++) {
        vigil_sample_t s = sample(seq++, 100 + i);
        core_tick(&c, &s);
    }
    /* chaos.sh kill sensor-rm: three ticks without data */
    for (int i = 0; i < 3; i++) {
        core_tick(&c, NULL);
        CHECK(c.last.ecg_uv == 199, "held ecg=%d", c.last.ecg_uv);
        CHECK(c.last.spo2_x10 == 985, "held spo2=%u", c.last.spo2_x10);
    }
    CHECK(c.samples_lost == 3, "lost=%llu", (unsigned long long)c.samples_lost);
    CHECK(c.gaps == 1, "gaps=%llu", (unsigned long long)c.gaps);
    CHECK(core_gap_longer_than(&c, 2), "gap > 2");
    CHECK(!core_gap_longer_than(&c, 3), "gap not > 3");

    vigil_sample_t s = sample(seq++, 7);
    core_tick(&c, &s);
    CHECK(c.gap_ticks == 0, "gap_ticks=%u", c.gap_ticks);
    CHECK(c.last.ecg_uv == 7, "fresh ecg=%d", c.last.ecg_uv);
    CHECK(c.longest_gap_ticks == 3, "longest=%u", c.longest_gap_ticks);
}

/* chaos.sh storm 50: each kill costs a couple of samples, never more. */
static void test_storm(void)
{
    core_t c;
    core_init(&c);
    uint64_t seq = 1;
    for (int kill = 0; kill < 50; kill++) {
        for (int i = 0; i < 125; i++) {          /* 0.5 s between kills */
            vigil_sample_t s = sample(seq++, 0);
            core_tick(&c, &s);
        }
        core_tick(&c, NULL);
        core_tick(&c, NULL);
    }
    CHECK(c.gaps == 50, "gaps=%llu", (unsigned long long)c.gaps);
    CHECK(c.samples_lost == 100, "lost=%llu", (unsigned long long)c.samples_lost);
    CHECK(c.samples_ok == 50 * 125, "ok=%llu", (unsigned long long)c.samples_ok);
}

/* Two ticks in the same 4 ms slot of sensor-rm: the second is stale. */
static void test_stale(void)
{
    core_t c;
    core_init(&c);
    vigil_sample_t a = sample(10, 5), b = sample(11, 6);
    core_tick(&c, &a);
    core_tick(&c, &a);
    core_tick(&c, &b);
    CHECK(c.samples_stale == 1, "stale=%llu", (unsigned long long)c.samples_stale);
    CHECK(c.samples_ok == 2, "ok=%llu", (unsigned long long)c.samples_ok);
    CHECK(c.samples_lost == 0, "lost=%llu", (unsigned long long)c.samples_lost);
}

/* vitals-core frozen for 1.5 s, then resumed: the queued timer pulses run
 * 375 ticks at once and all read the sample of the current slot. The ECG
 * must show a hole there, not a flat line. */
static void test_frozen_core_leaves_a_hole(void)
{
    static pub_t pub;
    static int32_t out[VIGIL_ECG_BATCH_MAX];
    core_t c;
    core_init(&c);
    pub_init(&pub);
    uint64_t tick = 0;
    for (uint64_t slot = 1; slot <= 600; slot++) {
        if (slot > 100 && slot < 475)
            continue;                            /* frozen */
        vigil_sample_t s = sample(slot, (int32_t)slot);
        for (int i = 0; i < (slot == 475 ? 375 : 1); i++) {
            core_tick(&c, &s);
            pub_push_ecg(&pub, ++tick, core_ecg(&c));
        }
    }
    CHECK(tick == 600, "ticks=%llu", (unsigned long long)tick);
    CHECK(c.samples_stale == 374, "stale=%llu", (unsigned long long)c.samples_stale);
    CHECK(c.samples_lost == 0, "lost=%llu", (unsigned long long)c.samples_lost);

    uint64_t first;
    uint32_t dropped, holes = 0;
    uint32_t n = pub_read_ecg(&pub, 100, VIGIL_ECG_BATCH_MAX, out, &first, &dropped);
    for (uint32_t i = 0; i < n; i++)
        holes += out[i] == VIGIL_ECG_GAP;
    CHECK(n == 500 && first == 101, "n=%u first=%llu", n, (unsigned long long)first);
    CHECK(holes == 374, "holes=%u", holes);
    CHECK(out[n - 1] == 600, "last=%d", out[n - 1]);

    core_tick(&c, NULL);                         /* no sample at all: a hole too */
    CHECK(core_ecg(&c) == VIGIL_ECG_GAP, "ecg=%d", core_ecg(&c));
}

int main(void)
{
    test_frozen_core_leaves_a_hole();
    test_stale();
    test_startup_is_not_loss();
    test_gap_holds_last_sample();
    test_storm();
    return check_report("test_core");
}
