/*
 * test_rules.c — host tests for anomaly v1 (AFib rules, #29).
 *
 * Runs the full pipeline (synth.h -> rpeak.h -> rules.h) at 250 Hz and
 * checks the issue's acceptance criteria:
 *   - AFib scenario: "AFib suspected" in less than 30 s
 *   - normal rhythm with noise: no false positive during 5 minutes
 * plus rate trends, an isolated ectopic beat, and no flickering.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>

#include "vigil/protocol.h"
#include "../../src/anomaly/rpeak.h"
#include "../../src/anomaly/rules.h"
#include "../../src/anomaly/synth.h"

static int failures;
static int g_model;               /* 0: v1 rules, 1: v2 model (#32) */

#define CHECK(cond, ...) do {                                   \
        if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } \
    } while (0)

typedef struct {
    double   first_afib_s;       /* -1 if never                             */
    unsigned afib_beats, changes;
    rhythm_t final;
    double   final_conf;
    rules_features_t f;
} result_t;

static result_t run(double hr, synth_rhythm_t rh, double noise, double jitter,
                    double secs, uint64_t seed)
{
    synth_t s;
    rpeak_t d;
    rules_t r;
    synth_init(&s, hr, rh, noise, seed);
    if (jitter >= 0)
        s.rr_jitter = jitter;
    rpeak_init(&d);
    rules_init(&r);
    r.use_model = g_model;

    result_t res = { -1, 0, 0, RHYTHM_UNKNOWN, 0, { 0 } };
    uint64_t t_ns = 1000000000ull;
    const double dt = 1.0 / VIGIL_SAMPLE_HZ;
    for (double t = 0; t < secs; t += dt) {
        int32_t uv = synth_step(&s, dt);
        t_ns += VIGIL_PERIOD_NS;
        uint32_t rr;
        if (!rpeak_feed(&d, t_ns, uv, &rr) || !rr)
            continue;
        if (rules_feed(&r, rr))
            res.changes++;
        if (r.state == RHYTHM_AFIB) {
            res.afib_beats++;
            if (res.first_afib_s < 0)
                res.first_afib_s = t;
        }
    }
    res.final = r.state;
    res.final_conf = r.confidence;
    res.f = r.f;
    return res;
}

static void show(const char *name, const result_t *x)
{
    printf("%-32s -> %-15s conf=%.2f  nRMSSD=%.3f CV=%.3f pNN50=%.2f  afib_at=%5.1fs changes=%u\n",
           name, rhythm_label(x->final), x->final_conf, x->f.nrmssd, x->f.cv,
           x->f.pnn50, x->first_afib_s, x->changes);
}

static void suite(void)
{
    /* AFib detected in < 30 s, at several rates, and stays on */
    const double af_rates[] = { 70, 90, 120 };
    for (unsigned i = 0; i < 3; i++) {
        char name[64];
        snprintf(name, sizeof name, "afib %.0f bpm + noise", af_rates[i]);
        result_t x = run(af_rates[i], SYNTH_AFIB, 30, -1, 120, 11 + i);
        show(name, &x);
        CHECK(x.first_afib_s >= 0 && x.first_afib_s < 30, "%s: detected at %.1f s", name, x.first_afib_s);
        CHECK(x.final == RHYTHM_AFIB, "%s: final state %s", name, rhythm_label(x.final));
        CHECK(x.changes <= 2, "%s: %u state changes (flicker)", name, x.changes);
    }

    /* No false positive in 5 minutes of normal rhythm, several seeds,
     * including a livelier sinus rhythm (5 % RR variability). */
    for (uint64_t seed = 1; seed <= 5; seed++) {
        double jitter = seed == 5 ? 0.05 : -1;
        char name[64];
        snprintf(name, sizeof name, "normal 72 + noise, seed %llu%s",
                 (unsigned long long)seed, seed == 5 ? " (5%)" : "");
        result_t x = run(72, SYNTH_NORMAL, 30, jitter, 300, seed);
        show(name, &x);
        CHECK(x.afib_beats == 0, "%s: %u beats flagged AFib", name, x.afib_beats);
        CHECK(x.final == RHYTHM_NORMAL, "%s: final %s", name, rhythm_label(x.final));
    }

    /* Rate trends on a regular rhythm */
    result_t t = run(150, SYNTH_NORMAL, 30, -1, 60, 21);
    show("tachycardia 150", &t);
    CHECK(t.final == RHYTHM_TACHY && t.afib_beats == 0, "tachy: %s", rhythm_label(t.final));
    result_t b = run(40, SYNTH_NORMAL, 30, -1, 90, 22);
    show("bradycardia 40", &b);
    CHECK(b.final == RHYTHM_BRADY && b.afib_beats == 0, "brady: %s", rhythm_label(b.final));

    /* One ectopic beat (short then long RR) inside a regular rhythm */
    {
        rules_t r;
        rules_init(&r);
        r.use_model = g_model;
        int afib = 0;
        for (int i = 0; i < 60; i++) {
            uint32_t rr = 833 + (uint32_t)((i * 7) % 21) - 10;   /* +-10 ms */
            if (i == 40) rr = 500;                                /* early  */
            if (i == 41) rr = 1166;                               /* pause  */
            rules_feed(&r, rr);
            afib |= r.state == RHYTHM_AFIB;
        }
        printf("%-32s -> %-15s nRMSSD=%.3f CV=%.3f\n", "one ectopic beat",
               rhythm_label(r.state), r.f.nrmssd, r.f.cv);
        CHECK(!afib, "ectopic: a single extra beat raised AFib");
    }

    /* AFib that converts back to sinus rhythm clears the banner */
    {
        rules_t r;
        rules_init(&r);
        r.use_model = g_model;
        synth_t s;
        synth_init(&s, 90, SYNTH_AFIB, 0, 99);
        for (int i = 0; i < 60; i++)
            rules_feed(&r, (uint32_t)(synth_next_beat_len(&s) * 1000));
        rhythm_t during = r.state;
        for (int i = 0; i < 60; i++)
            rules_feed(&r, 800 + (uint32_t)(i % 5) * 4);
        printf("%-32s -> during=%s after=%s\n", "afib then sinus", rhythm_label(during),
               rhythm_label(r.state));
        CHECK(during == RHYTHM_AFIB && r.state == RHYTHM_NORMAL, "conversion not reported");
    }

}

int main(void)
{
    /* The same acceptance criteria (#29) for both detectors. */
    for (g_model = 0; g_model <= 1; g_model++) {
        printf("-- %s\n", g_model ? "v2 model (model.h)" : "v1 rules");
        suite();
    }

    /* Why v2 (#32): a milder AFib (RR spread +/-25 % instead of +/-40 %)
     * that v1 misses or sees late. v2 must find it in < 30 s. */
    printf("-- mild AFib (+/-25 %%), v1 vs v2\n");
    for (uint64_t seed = 1; seed <= 3; seed++) {
        double first[2];
        for (int m = 0; m <= 1; m++) {
            synth_t s;
            rpeak_t d;
            rules_t r;
            synth_init(&s, 90, SYNTH_AFIB, 30, seed);
            s.af_spread  = 0.25;
            s.beat_len_s = synth_next_beat_len(&s);
            rpeak_init(&d);
            rules_init(&r);
            r.use_model = m;
            first[m] = -1;
            for (uint64_t i = 1; i <= 120ull * VIGIL_SAMPLE_HZ; i++) {
                uint32_t rr;
                if (rpeak_feed(&d, i * VIGIL_PERIOD_NS,
                               synth_step(&s, 1.0 / VIGIL_SAMPLE_HZ), &rr) && rr) {
                    rules_feed(&r, rr);
                    if (r.state == RHYTHM_AFIB && first[m] < 0)
                        first[m] = (double)i / VIGIL_SAMPLE_HZ;
                }
            }
        }
        printf("mild afib 90 bpm, seed %llu      -> v1 at %6.1f s, v2 at %6.1f s (-1 = never)\n",
               (unsigned long long)seed, first[0], first[1]);
        CHECK(first[1] >= 0 && first[1] < 30, "v2 mild AFib seed %llu at %.1f s",
              (unsigned long long)seed, first[1]);
    }
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("all rules tests passed\n");
    return EXIT_SUCCESS;
}
