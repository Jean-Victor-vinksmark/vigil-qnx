/*
 * test_rpeak.c — host unit tests for the anomaly R-peak detector (#28).
 *
 * Feeds the synthetic ECG (synth.h) through rpeak.h at 250 Hz and checks
 * the heart rate and RR intervals against each scenario. Run: make test
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "vigil/protocol.h"
#include "../../src/anomaly/rpeak.h"
#include "../../src/anomaly/synth.h"

static int failures;

#define CHECK(cond, ...) do {                                   \
        if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } \
    } while (0)

typedef struct {
    unsigned beats, hr;
    double   rr_mean, rr_sd;
} run_t;

/* Run `secs` seconds of signal; `gap_at`/`gap_s` simulate a sensor outage. */
static run_t run(double hr, synth_rhythm_t rh, double noise, double secs,
                 double gap_at, double gap_s, uint64_t seed)
{
    synth_t s;
    rpeak_t d;
    synth_init(&s, hr, rh, noise, seed);
    rpeak_init(&d);

    const double dt = 1.0 / VIGIL_SAMPLE_HZ;
    uint64_t t_ns = 1000000000ull;            /* arbitrary non-zero start */
    double rr_sum = 0, rr_sq = 0;
    unsigned rr_cnt = 0;
    run_t r = { 0, 0, 0, 0 };

    for (double t = 0; t < secs; t += dt) {
        int32_t uv = synth_step(&s, dt);
        t_ns += VIGIL_PERIOD_NS;
        if (gap_s > 0 && t >= gap_at && t < gap_at + gap_s)
            continue;                         /* samples lost */
        uint32_t rr;
        if (rpeak_feed(&d, t_ns, uv, &rr)) {
            r.beats++;
            if (rr) { rr_sum += rr; rr_sq += (double)rr * rr; rr_cnt++; }
        }
    }
    r.hr = rpeak_hr_bpm(&d);
    r.rr_mean = rr_cnt ? rr_sum / rr_cnt : 0;
    r.rr_sd = rr_cnt ? sqrt(rr_sq / rr_cnt - r.rr_mean * r.rr_mean) : 0;
    return r;
}

static void expect_hr(const char *name, double hr, double noise)
{
    double secs = 60;
    run_t r = run(hr, SYNTH_NORMAL, noise, secs, 0, 0, 42);
    double exp_beats = hr * (secs - 2.0) / 60.0;      /* minus learning */
    double exp_rr = 60000.0 / hr;
    printf("%-26s hr=%3u (want %3.0f)  rr=%6.1f ms (want %6.1f)  beats=%u\n",
           name, r.hr, hr, r.rr_mean, exp_rr, r.beats);
    CHECK(abs((int)r.hr - (int)hr) <= 2, "%s: HR %u not within 2 of %.0f", name, r.hr, hr);
    CHECK(r.rr_mean > exp_rr * 0.97 && r.rr_mean < exp_rr * 1.03,
          "%s: mean RR %.1f not within 3%% of %.1f", name, r.rr_mean, exp_rr);
    CHECK(r.beats >= exp_beats - 2 && r.beats <= exp_beats + 2,
          "%s: %u beats, expected about %.0f", name, r.beats, exp_beats);
}

int main(void)
{
    expect_hr("normal 72", 72, 0);
    expect_hr("normal 72 + noise", 72, 30);
    expect_hr("tachycardia 150", 150, 0);
    expect_hr("tachycardia 150 + noise", 150, 30);
    expect_hr("bradycardia 40", 40, 0);
    expect_hr("bradycardia 40 + noise", 40, 30);

    /* AFib: beats still detected, RR spread is the job of #29. */
    run_t af = run(90, SYNTH_AFIB, 30, 60, 0, 0, 7);
    printf("%-26s hr=%3u beats=%u\n", "afib 90 + noise", af.hr, af.beats);
    CHECK(af.beats >= 80 && af.beats <= 92, "afib: %u beats, expected about 87", af.beats);

    /* sensor-rm killed for 300 ms: no fake long RR, detection resumes. */
    run_t g = run(72, SYNTH_NORMAL, 30, 30, 10.0, 0.3, 3);
    printf("%-26s hr=%3u rr=%6.1f beats=%u\n", "normal 72, 300 ms gap", g.hr, g.rr_mean, g.beats);
    CHECK(abs((int)g.hr - 72) <= 2, "gap: HR %u", g.hr);
    CHECK(g.rr_mean > 800 && g.rr_mean < 870, "gap: mean RR %.1f polluted by the gap", g.rr_mean);

    /* Beat timing precision: with a perfectly regular rhythm, noise must
     * not create RR spread (it would look like AFib to #29). */
    {
        synth_t s;
        rpeak_t d;
        synth_init(&s, 72, SYNTH_NORMAL, 40, 5);
        s.rr_jitter = 0;
        rpeak_init(&d);
        uint64_t t_ns = 1000000000ull;
        double sum = 0, sq = 0;
        unsigned n = 0;
        for (int i = 0; i < 60 * (int)VIGIL_SAMPLE_HZ; i++) {
            int32_t uv = synth_step(&s, 1.0 / VIGIL_SAMPLE_HZ);
            t_ns += VIGIL_PERIOD_NS;
            uint32_t rr;
            if (rpeak_feed(&d, t_ns, uv, &rr) && rr) { sum += rr; sq += (double)rr * rr; n++; }
        }
        double m = n ? sum / n : 0, sd = n ? sqrt(sq / n - m * m) : 0;
        printf("%-26s rr=%6.1f ms  sd=%4.1f ms (want < 20)\n", "regular 72 + noise", m, sd);
        CHECK(n > 60 && sd < 20.0, "timing: RR sd %.1f ms with a regular rhythm", sd);
    }

    if (failures) {
        printf("%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("all rpeak tests passed\n");
    return EXIT_SUCCESS;
}
