/*
 * patient.h — synthetic patient for the vitals-core host tests.
 *
 * If sensor-rm's generator (src/sensor-rm/scenario.h, workstream W2) is in
 * the tree, the tests use it, so vitals-core is checked against exactly the
 * signal it will see in the demo. Otherwise they fall back to the small
 * generator below, which follows the same scenarios: normal 72 bpm, tachy
 * 150, brady 35, AFib ~100 with irregular RR, desaturation to 85 % SpO2,
 * asystole; with breathing baseline wander, 50 Hz hum and white noise.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_TEST_PATIENT_H
#define VIGIL_TEST_PATIENT_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"

enum { P_NORMAL, P_TACHY, P_BRADY, P_AFIB, P_DESAT, P_ASYSTOLE, P_COUNT };

static const char *const p_names[P_COUNT] = {
    "normal", "tachy", "brady", "afib", "desat", "asystole"
};
static const double p_hr[P_COUNT]   = { 72, 150, 35, 100, 95, 0 };

#if defined(__has_include)
#if __has_include("../../src/sensor-rm/scenario.h")
#define PATIENT_USES_SENSOR_RM 1
#endif
#endif

#ifdef PATIENT_USES_SENSOR_RM
/* ---- sensor-rm's own generator (W2) ---------------------------------- */
#include "../../src/sensor-rm/scenario.h"

#define PATIENT_SOURCE "src/sensor-rm/scenario.h"
typedef struct { scen_gen_t g; } patient_t;

static inline void patient_init(patient_t *p, int scen, uint64_t seed, double noise)
{
    scen_init(&p->g, (vigil_scenario_t)scen, seed);
#ifdef SCEN_WHITE_UV        /* noise_gain arrived with W2's noise (#53) */
    p->g.noise_gain = noise;
#else
    (void)noise;
#endif
}
static inline void patient_set(patient_t *p, int scen)
{
    scen_set(&p->g, (vigil_scenario_t)scen);
}
static inline void patient_sample(patient_t *p, double t_s, vigil_sample_t *s)
{
    scen_sample(&p->g, t_s, s);
}
/* The patient's true current values (what the monitor tries to measure). */
static inline double patient_hr(const patient_t *p)   { return p->g.hr_bpm; }
static inline double patient_spo2(const patient_t *p) { return p->g.spo2; }

#else
/* ---- fallback generator ---------------------------------------------- */
#define PATIENT_SOURCE "tests/vitals-core/patient.h (fallback)"
static const double p_spo2[P_COUNT] = { 98.5, 96, 95, 97, 85, 80 };

typedef struct {
    int      scen;
    double   noise;
    uint64_t rng;
    double   r_prev, r_cur, r_next;    /* R-peak times; r_cur <= t < r_next */
    int      qrs_cur, qrs_next;        /* 0 = silent slot (asystole)         */
    double   hr, spo2, t_last, resp_phase;
    int      started;
} patient_t;

static inline double p_rand(patient_t *p)                   /* (0, 1) */
{
    p->rng ^= p->rng << 13;
    p->rng ^= p->rng >> 7;
    p->rng ^= p->rng << 17;
    return ((double)(p->rng >> 11) + 0.5) / 9007199254740992.0;
}

static inline double p_next_rr(patient_t *p)
{
    if (p->scen == P_ASYSTOLE)
        return 1.0;
    double mean = 60.0 / p->hr;
    if (p->scen == P_AFIB)
        return mean * (0.6 + 0.8 * p_rand(p));
    return mean * (1.0 + 0.01 * (2.0 * p_rand(p) - 1.0));
}

static inline void patient_init(patient_t *p, int scen, uint64_t seed, double noise)
{
    memset(p, 0, sizeof *p);
    p->scen  = scen;
    p->noise = noise;
    p->rng   = seed ? seed : 0x9E3779B97F4A7C15ull;
    p->hr    = p_hr[scen] > 0 ? p_hr[scen] : 72;
    p->spo2  = p_spo2[scen];
}

static inline void patient_set(patient_t *p, int scen)
{
    p->scen = scen;
    if (p->started && p_hr[scen] > 0 && p->r_next - p->t_last > 60.0 / p_hr[scen])
        p->r_next = p->t_last + 60.0 / p_hr[scen];
    if (scen == P_ASYSTOLE)
        p->qrs_next = 0;
}

static inline double p_gauss(double x, double mu, double sd, double a)
{
    double d = (x - mu) / sd;
    return a * exp(-0.5 * d * d);
}

static inline double p_beat_mv(double x)                 /* x: s since R */
{
    if (x < -0.3 || x > 0.5)
        return 0;
    return p_gauss(x, -0.15, 0.02, 0.15) - p_gauss(x, -0.017, 0.007, 0.12)
         + p_gauss(x, 0, 0.008, 1.2) - p_gauss(x, 0.017, 0.007, 0.25)
         + p_gauss(x, 0.22, 0.04, 0.35);
}

static inline double patient_hr(const patient_t *p)   { return p->hr; }
static inline double patient_spo2(const patient_t *p) { return p->spo2; }

static inline void patient_sample(patient_t *p, double t, vigil_sample_t *s)
{
    if (!p->started) {
        p->started = 1;
        p->t_last  = t;
        p->r_cur   = t - 0.4;
        p->r_prev  = p->r_cur - p_next_rr(p);
        p->r_next  = p->r_cur + p_next_rr(p);
        p->qrs_cur = p->qrs_next = p->scen != P_ASYSTOLE;
    }
    double dt = t - p->t_last;
    p->t_last = t;
    if (p_hr[p->scen] > 0)
        p->hr += (p_hr[p->scen] - p->hr) * (1 - exp(-dt / 1.0));
    p->spo2 += (p_spo2[p->scen] - p->spo2) * (1 - exp(-dt / 8.0));
    p->resp_phase = fmod(p->resp_phase + dt * 16.0 / 60.0, 1.0);

    while (t >= p->r_next) {
        p->r_prev   = p->qrs_cur ? p->r_cur : -1e9;
        p->r_cur    = p->r_next;
        p->qrs_cur  = p->qrs_next;
        p->r_next  += p_next_rr(p);
        p->qrs_next = p->scen != P_ASYSTOLE;
    }
    double mv = p_beat_mv(t - p->r_prev);
    if (p->qrs_cur)
        mv += p_beat_mv(t - p->r_cur);
    if (p->qrs_next)
        mv += p_beat_mv(t - p->r_next);

    double uv = mv * 1000.0, breath = sin(6.283185307179586 * p->resp_phase);
    if (p->noise > 0) {
        double u1 = p_rand(p), u2 = p_rand(p);
        uv *= 1.0 + 0.05 * breath;
        uv += p->noise * (120.0 * breath + 15.0 * sin(6.283185307179586 * 50.0 * t)
                          + 10.0 * sqrt(-2 * log(u1)) * cos(6.283185307179586 * u2));
    }
    s->ecg_uv   = (int32_t)lrint(uv);
    s->spo2_x10 = (uint16_t)lrint(p->spo2 * 10.0);
    s->resp_rpm = 16;
    s->sys_mmhg = 120;
    s->dia_mmhg = 80;
}
#endif

/* Sample k of a run started at t0_s, timestamped like sensor-rm does. */
static inline void patient_tick(patient_t *p, double t0_s, uint64_t k, vigil_sample_t *s)
{
    double t = t0_s + (double)k * ((double)VIGIL_PERIOD_NS / 1e9);
    patient_sample(p, t, s);
    s->seq  = k + 1;
    s->t_ns = (uint64_t)llround(t * 1e9);
}

#endif /* VIGIL_TEST_PATIENT_H */
