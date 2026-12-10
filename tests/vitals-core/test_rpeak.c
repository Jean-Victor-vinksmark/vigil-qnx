/*
 * test_rpeak.c — host tests for src/vitals-core/rpeak.h on every clinical
 * scenario, with and without noise, and across sensor-rm restarts.
 *
 * Criteria from issue #38: HR within ±2 bpm of the scenario in normal,
 * tachy and brady, stable with noise; bounded cost per sample.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../../src/vitals-core/rpeak.h"
#include "check.h"
#include "patient.h"

#define HZ        VIGIL_SAMPLE_HZ
#define SEEDS     5

typedef struct {
    unsigned hr_min, hr_max;           /* HR range after the warm-up       */
    uint64_t beats;                    /* beats after the warm-up          */
    double   seconds;                  /* duration after the warm-up       */
} run_t;

/* Run `secs` seconds of `scen`. Every `drop_every` samples (0 = never),
 * `drop_n` samples are dropped, as when sensor-rm is killed. */
static run_t run(int scen, uint64_t seed, double noise, double secs, double warm_s,
                 unsigned drop_every, unsigned drop_n)
{
    patient_t p;
    rpeak_t d;
    run_t r = { .hr_min = 1000, .hr_max = 0 };
    patient_init(&p, scen, seed, noise);
    rpeak_init(&d);

    uint64_t n = (uint64_t)(secs * HZ);
    for (uint64_t k = 0; k < n; k++) {
        vigil_sample_t s;
        patient_tick(&p, 100.0, k, &s);
        if (drop_every && k % drop_every < drop_n)
            continue;
        uint32_t rr;
        int beat = rpeak_feed(&d, s.t_ns, s.ecg_uv, &rr);
        if ((double)k / HZ < warm_s)
            continue;
        r.beats += (uint64_t)beat;
        unsigned hr = rpeak_hr_bpm(&d);
        if (hr < r.hr_min) r.hr_min = hr;
        if (hr > r.hr_max) r.hr_max = hr;
    }
    r.seconds = secs - warm_s;
    return r;
}

static void test_sinus(int scen, double noise)
{
    unsigned target = (unsigned)p_hr[scen];
    for (uint64_t seed = 1; seed <= SEEDS; seed++) {
        run_t r = run(scen, seed, noise, 120, 20, 0, 0);
        CHECK(r.hr_min + 2 >= target && r.hr_max <= target + 2,
              "%s noise=%.0f seed=%llu: HR %u..%u, want %u±2", p_names[scen], noise,
              (unsigned long long)seed, r.hr_min, r.hr_max, target);
        double expect = r.seconds * target / 60.0;
        CHECK(r.beats > expect - 3 && r.beats < expect + 3,
              "%s noise=%.0f seed=%llu: %llu beats, want ~%.0f", p_names[scen], noise,
              (unsigned long long)seed, (unsigned long long)r.beats, expect);
        if (seed == 1)
            printf("  %-6s noise=%.0f  HR %3u..%3u bpm  (target %u)  beats %llu\n",
                   p_names[scen], noise, r.hr_min, r.hr_max, target,
                   (unsigned long long)r.beats);
    }
}

/* AFib: irregular RR, the averaged HR wanders but stays near ~100 bpm. */
static void test_afib(double noise)
{
    for (uint64_t seed = 1; seed <= SEEDS; seed++) {
        run_t r = run(P_AFIB, seed, noise, 120, 20, 0, 0);
        CHECK(r.hr_min >= 70 && r.hr_max <= 140,
              "afib noise=%.0f seed=%llu: HR %u..%u", noise, (unsigned long long)seed,
              r.hr_min, r.hr_max);
        if (seed == 1)
            printf("  afib   noise=%.0f  HR %3u..%3u bpm  (irregular, ~100)\n",
                   noise, r.hr_min, r.hr_max);
    }
}

/* Asystole: flat line plus noise must never produce a beat. */
static void test_asystole(void)
{
    uint64_t total = 0;
    for (uint64_t seed = 1; seed <= SEEDS; seed++) {
        run_t r = run(P_ASYSTOLE, seed, 1.0, 300, 0, 0, 0);
        CHECK(r.beats == 0, "asystole seed=%llu: %llu false beats",
              (unsigned long long)seed, (unsigned long long)r.beats);
        total += r.beats;
    }
    printf("  asystole: %llu false beat(s) in %d x 300 s\n", (unsigned long long)total, SEEDS);
}

/* normal -> asystole: beats stop, none for the next 60 s. */
static void test_to_asystole(void)
{
    patient_t p;
    rpeak_t d;
    patient_init(&p, P_NORMAL, 7, 1.0);
    rpeak_init(&d);
    uint64_t after = 0;
    for (uint64_t k = 0; k < 90 * HZ; k++) {
        vigil_sample_t s;
        if (k == 30 * HZ)
            patient_set(&p, P_ASYSTOLE);
        patient_tick(&p, 100.0, k, &s);
        uint32_t rr;
        int beat = rpeak_feed(&d, s.t_ns, s.ecg_uv, &rr);
        if (k > 32 * HZ)
            after += (uint64_t)beat;
    }
    CHECK(after == 0, "beats after asystole: %llu", (unsigned long long)after);
    CHECK(rpeak_ms_since_beat(&d, (uint64_t)((100.0 + 90) * 1e9)) > 55000, "since beat");
}

/* Scenario switches: how long after the patient's true HR crosses the
 * threshold until the measured HR does too. (How fast the generator ramps
 * the HR is the patient's physiology, not the detector's latency.) */
static double time_to(int from, int to, unsigned lo, unsigned hi)
{
    patient_t p;
    rpeak_t d;
    patient_init(&p, from, 3, 1.0);
    rpeak_init(&d);
    uint64_t cross = UINT64_MAX;
    for (uint64_t k = 0; k < 80 * HZ; k++) {
        vigil_sample_t s;
        if (k == 20 * HZ)
            patient_set(&p, to);
        patient_tick(&p, 100.0, k, &s);
        double true_hr = patient_hr(&p);
        if (k >= 20 * HZ && cross == UINT64_MAX && true_hr >= lo && true_hr <= hi)
            cross = k;
        uint32_t rr;
        rpeak_feed(&d, s.t_ns, s.ecg_uv, &rr);
        unsigned hr = rpeak_hr_bpm(&d);
        if (cross != UINT64_MAX && hr >= lo && hr <= hi)
            return (double)(k - cross) / HZ;
    }
    return 1e9;
}

static void test_switch(void)
{
    double tb = time_to(P_NORMAL, P_BRADY, 0, 39);
    double tt = time_to(P_NORMAL, P_TACHY, 141, 300);
    printf("  normal -> brady: measured HR < 40 %.1f s after the true HR;  "
           "normal -> tachy: > 140 %.1f s after\n", tb, tt);
    CHECK(tb < 7.0, "brady shows %.1f s after the true HR", tb);
    CHECK(tt < 5.0, "tachy shows %.1f s after the true HR", tt);
}

/* chaos.sh storm: 2 samples lost every 0.5 s (125 samples). */
static void test_storm(void)
{
    for (int scen = P_NORMAL; scen <= P_BRADY; scen++) {
        unsigned target = (unsigned)p_hr[scen];
        run_t r = run(scen, 11, 1.0, 120, 20, 125, 2);
        CHECK(r.hr_min + 2 >= target && r.hr_max <= target + 2,
              "storm %s: HR %u..%u want %u", p_names[scen], r.hr_min, r.hr_max, target);
        double expect = r.seconds * target / 60.0;
        CHECK(r.beats > expect - 3 && r.beats < expect + 3,
              "storm %s: %llu beats want ~%.0f", p_names[scen],
              (unsigned long long)r.beats, expect);
    }
    /* A long outage (300 ms) every 5 s: filters reset, RR across it dropped. */
    run_t r = run(P_NORMAL, 12, 1.0, 120, 20, 1250, 75);
    CHECK(r.hr_min + 2 >= 72 && r.hr_max <= 74, "outage: HR %u..%u", r.hr_min, r.hr_max);
    printf("  storm (2 samples lost / 0.5 s) and 300 ms outages: HR unchanged\n");
}

/* Cost per sample on this host, for the record (the target is slower). */
static void test_cost(void)
{
    patient_t p;
    rpeak_t d;
    static vigil_sample_t buf[60 * HZ];
    patient_init(&p, P_NORMAL, 5, 1.0);
    rpeak_init(&d);
    for (uint64_t k = 0; k < 60 * HZ; k++)
        patient_tick(&p, 100.0, k, &buf[k]);

    struct timespec a, b;
    uint32_t rr;
    unsigned beats = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int rep = 0; rep < 20; rep++)
        for (uint64_t k = 0; k < 60 * HZ; k++)
            beats += (unsigned)rpeak_feed(&d, buf[k].t_ns + (uint64_t)rep * 60000000000ull,
                                          buf[k].ecg_uv, &rr);
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ns = ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec))
              / (20.0 * 60 * HZ);
    printf("  cost: %.0f ns per sample on this host (%u beats)\n", ns, beats);
    CHECK(ns < 2000, "%.0f ns per sample", ns);
}

int main(void)
{
    printf("test_rpeak: signal from %s\n", PATIENT_SOURCE);
    for (int noise = 0; noise <= 1; noise++) {
        test_sinus(P_NORMAL, noise);
        test_sinus(P_TACHY, noise);
        test_sinus(P_BRADY, noise);
        test_afib(noise);
    }
    test_asystole();
    test_to_asystole();
    test_switch();
    test_storm();
    test_cost();
    return check_report("test_rpeak");
}
