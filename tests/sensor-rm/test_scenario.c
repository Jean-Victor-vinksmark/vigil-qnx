/*
 * test_scenario.c — host checks for the sensor-rm clinical scenarios
 * (issue #5): heart rate, RR regularity, alarm thresholds and smooth
 * transitions of SpO2 / respiration / blood pressure. Run: make test
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../src/sensor-rm/scenario.h"

#define FS        VIGIL_SAMPLE_HZ
#define MAX_PEAKS 4096

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

typedef struct run {
    double  peaks[MAX_PEAKS];    /* R-peak times, seconds                   */
    int     npeaks;
    int     min_spo2_x10, max_spo2_x10;
    double  max_spo2_step;       /* largest change between two samples, %   */
    double  max_bp_step;         /* mmHg                                    */
    int32_t max_abs_uv;
} run_t;

/* Sample the generator at 250 Hz for `secs` and find R peaks with a plain
 * threshold + local maximum + 200 ms refractory period. */
static void simulate(scen_gen_t *g, double t0, double secs, run_t *r)
{
    vigil_sample_t prev = {0}, cur = {0}, next = {0};
    int n = (int)(secs * FS);
    double last_peak = -1.0;

    r->npeaks = 0;
    r->min_spo2_x10 = 10000;
    r->max_spo2_x10 = 0;
    r->max_spo2_step = r->max_bp_step = 0;
    r->max_abs_uv = 0;

    scen_sample(g, t0, &cur);
    for (int i = 1; i <= n; i++) {
        double t = t0 + (double)i / FS;
        scen_sample(g, t, &next);

        double dspo2 = fabs((double)next.spo2_x10 - cur.spo2_x10) / 10.0;
        double dbp   = fabs((double)next.sys_mmhg - cur.sys_mmhg);
        if (dspo2 > r->max_spo2_step) r->max_spo2_step = dspo2;
        if (dbp > r->max_bp_step)     r->max_bp_step = dbp;
        if (next.spo2_x10 < r->min_spo2_x10) r->min_spo2_x10 = next.spo2_x10;
        if (next.spo2_x10 > r->max_spo2_x10) r->max_spo2_x10 = next.spo2_x10;
        if (abs(next.ecg_uv) > r->max_abs_uv) r->max_abs_uv = abs(next.ecg_uv);

        double tc = t - 1.0 / FS;        /* time of `cur` */
        if (i > 1 && cur.ecg_uv > 600 && cur.ecg_uv >= prev.ecg_uv
            && cur.ecg_uv > next.ecg_uv
            && (last_peak < 0 || tc - last_peak > 0.2)
            && r->npeaks < MAX_PEAKS) {
            r->peaks[r->npeaks++] = tc;
            last_peak = tc;
        }
        prev = cur;
        cur  = next;
    }
}

static double mean_hr(const run_t *r)
{
    if (r->npeaks < 2)
        return 0.0;
    return 60.0 * (r->npeaks - 1) / (r->peaks[r->npeaks - 1] - r->peaks[0]);
}

/* Smallest and largest relative change between consecutive RR intervals. */
static void drr_range(const run_t *r, double *lo, double *hi)
{
    *lo = 1e9;
    *hi = 0.0;
    for (int i = 2; i < r->npeaks; i++) {
        double a = r->peaks[i - 1] - r->peaks[i - 2];
        double b = r->peaks[i] - r->peaks[i - 1];
        double d = fabs(b - a) / a;
        if (d < *lo) *lo = d;
        if (d > *hi) *hi = d;
    }
}

static void test_names(void)
{
    printf("== names\n");
    for (int i = 0; i < VIGIL_SCEN_COUNT; i++)
        CHECK(scen_from_name(scen_name((vigil_scenario_t)i)) == i,
              "round trip for %d", i);
    CHECK(scen_from_name("bogus") == -1, "unknown name must be rejected");
}

static void test_scenario(vigil_scenario_t sc, uint64_t seed)
{
    static run_t r;
    scen_gen_t g;
    double lo, hi;

    scen_init(&g, sc, seed);
    simulate(&g, 1000.0, 60.0, &r);
    drr_range(&r, &lo, &hi);
    printf("== %-8s peaks=%3d hr=%6.1f dRR=[%4.1f%%, %4.1f%%] spo2=[%.1f, %.1f]\n",
           scen_name(sc), r.npeaks, mean_hr(&r), r.npeaks > 2 ? lo * 100 : 0,
           r.npeaks > 2 ? hi * 100 : 0,
           r.min_spo2_x10 / 10.0, r.max_spo2_x10 / 10.0);

    switch (sc) {
    case VIGIL_SCEN_NORMAL:
        CHECK(fabs(mean_hr(&r) - 72.0) < 3.0, "normal HR %.1f", mean_hr(&r));
        CHECK(hi < 0.05, "normal RR changes %.1f%% (want < 5%%)", hi * 100);
        CHECK(r.min_spo2_x10 >= 950, "normal SpO2 too low");
        break;
    case VIGIL_SCEN_TACHY:
        CHECK(mean_hr(&r) > 140.0, "tachy HR %.1f (want > 140)", mean_hr(&r));
        CHECK(hi < 0.05, "tachy RR changes %.1f%%", hi * 100);
        break;
    case VIGIL_SCEN_BRADY:
        CHECK(mean_hr(&r) < 40.0 && r.npeaks > 10, "brady HR %.1f (want < 40)",
              mean_hr(&r));
        CHECK(hi < 0.05, "brady RR changes %.1f%%", hi * 100);
        break;
    case VIGIL_SCEN_AFIB:
        CHECK(r.npeaks > 60, "afib: only %d beats", r.npeaks);
        CHECK(lo >= 0.15 - 1e-3, "afib RR changes only %.1f%% (want >= 15%%)",
              lo * 100);
        break;
    case VIGIL_SCEN_DESAT:
        CHECK(r.min_spo2_x10 >= 850, "desat below 85%%: %d", r.min_spo2_x10);
        break;
    case VIGIL_SCEN_ASYSTOLE:
        CHECK(r.npeaks == 0, "asystole: %d R peaks", r.npeaks);
        CHECK(r.max_abs_uv < 100, "asystole: not flat (%d uV)", r.max_abs_uv);
        break;
    default:
        break;
    }
}

/* Start normal, switch at run time, check the values drift without a jump. */
static void test_transition(vigil_scenario_t to, int spo2_below_x10,
                            double within_s)
{
    static run_t r;
    scen_gen_t g;

    scen_init(&g, VIGIL_SCEN_NORMAL, 42);
    simulate(&g, 0.0, 10.0, &r);
    scen_set(&g, to);
    simulate(&g, 10.0, within_s, &r);
    printf("== normal -> %-8s over %2.0f s: spo2 min %.1f, max step %.2f%%,"
           " bp max step %.2f\n", scen_name(to), within_s,
           r.min_spo2_x10 / 10.0, r.max_spo2_step, r.max_bp_step);
    CHECK(r.max_spo2_step <= 0.2, "SpO2 jumps by %.2f%%", r.max_spo2_step);
    CHECK(r.max_bp_step <= 1.0, "BP jumps by %.1f mmHg", r.max_bp_step);
    if (spo2_below_x10)
        CHECK(r.min_spo2_x10 < spo2_below_x10,
              "SpO2 still %.1f after %.0f s", r.min_spo2_x10 / 10.0, within_s);
}

/* No R peak for more than 4 s once asystole starts (vitals-core alarm). */
static void test_asystole_gap(void)
{
    static run_t r;
    scen_gen_t g;

    scen_init(&g, VIGIL_SCEN_NORMAL, 7);
    simulate(&g, 0.0, 5.0, &r);
    scen_set(&g, VIGIL_SCEN_ASYSTOLE);
    simulate(&g, 5.0, 10.0, &r);
    printf("== normal -> asystole: %d R peak(s) in the 10 s after the switch\n",
           r.npeaks);
    CHECK(r.npeaks <= 1, "%d peaks after asystole (only the beat in progress"
          " may finish)", r.npeaks);
    CHECK(r.npeaks == 0 || r.peaks[0] < 5.0 + 1.5, "late beat at %.2f s",
          r.peaks[0]);
}

/* Issue #6: after a switch, the first R peak of the new rhythm comes in
 * under a second, even out of a 1.7 s brady beat, and the next ones follow
 * quickly. Tried at many points of the beat; beats are read from the
 * generator (a new beat with a QRS starts on its R peak). */
static void test_switch_latency(vigil_scenario_t from, vigil_scenario_t to)
{
    double worst_first = 0.0, worst_second = 0.0;

    for (int k = 0; k < 40; k++) {
        scen_gen_t g;
        vigil_sample_t s;
        double t_switch = 10.0 + k * 0.043, t = 0.0;
        int i = 0;

        scen_init(&g, from, 99);
        for (; (t = (double)i / FS) <= t_switch; i++)
            scen_sample(&g, t, &s);
        scen_set(&g, to);

        double beats[2] = { 99.0, 99.0 }, last_start = g.beat_start_s;
        int nb = 0;
        for (; nb < 2 && t < t_switch + 5.0; i++) {
            t = (double)i / FS;
            scen_sample(&g, t, &s);
            if (g.beat_start_s != last_start && g.beat_has_qrs)
                beats[nb++] = g.beat_start_s - t_switch;
            last_start = g.beat_start_s;
        }
        if (beats[0] > worst_first)  worst_first  = beats[0];
        if (beats[1] > worst_second) worst_second = beats[1];
    }
    printf("== %-8s -> %-6s R peaks at most %.2f s and %.2f s after the switch\n",
           scen_name(from), scen_name(to), worst_first, worst_second);
    CHECK(worst_first < 1.0, "%s -> %s: %.2f s before the first beat",
          scen_name(from), scen_name(to), worst_first);
    CHECK(worst_second < 2.0, "%s -> %s: %.2f s before the second beat",
          scen_name(from), scen_name(to), worst_second);
}

/* Issue #9: -n 0 must give a clean trace (asystole = exactly 0 uV), and the
 * beat sequence must not depend on the noise. */
static void test_noise_option(void)
{
    scen_gen_t g, clean;
    vigil_sample_t s;
    int32_t max_abs = 0;

    scen_init(&g, VIGIL_SCEN_ASYSTOLE, 3);
    g.noise_gain = 0.0;
    for (int i = 0; i < 10 * FS; i++) {
        scen_sample(&g, (double)i / FS, &s);
        if (abs(s.ecg_uv) > max_abs)
            max_abs = abs(s.ecg_uv);
    }
    printf("== -n 0 in asystole: max |ecg| = %d uV\n", max_abs);
    CHECK(max_abs == 0, "-n 0 still noisy: %d uV", max_abs);

    scen_init(&g, VIGIL_SCEN_AFIB, 3);
    scen_init(&clean, VIGIL_SCEN_AFIB, 3);
    clean.noise_gain = 0.0;
    for (int i = 0; i < 30 * FS; i++) {
        scen_sample(&g, (double)i / FS, &s);
        scen_sample(&clean, (double)i / FS, &s);
    }
    CHECK(g.beat_start_s == clean.beat_start_s && g.beat_len_s == clean.beat_len_s,
          "AFib beats differ with and without noise");
}

int main(void)
{
    test_names();
    for (int sc = 0; sc < VIGIL_SCEN_COUNT; sc++)
        for (uint64_t seed = 1; seed <= 5; seed++)
            test_scenario((vigil_scenario_t)sc, seed * 0x2545F4914F6CDD1Dull);
    test_transition(VIGIL_SCEN_DESAT, 900, 15.0);
    test_transition(VIGIL_SCEN_TACHY, 0, 20.0);
    test_asystole_gap();
    test_switch_latency(VIGIL_SCEN_BRADY, VIGIL_SCEN_TACHY);
    test_switch_latency(VIGIL_SCEN_BRADY, VIGIL_SCEN_AFIB);
    test_switch_latency(VIGIL_SCEN_ASYSTOLE, VIGIL_SCEN_NORMAL);
    test_noise_option();

    if (failures) {
        printf("%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("all scenario checks passed\n");
    return EXIT_SUCCESS;
}
