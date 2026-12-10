/*
 * scenario.h — synthetic patient for sensor-rm: one clinical scenario at a
 * time (normal, tachycardia, bradycardia, AFib, desaturation, asystole).
 *
 * The ECG is built beat by beat. A beat runs from one R peak to the next, so
 * its length *is* the RR interval and the rhythm can change from one beat to
 * the next (irregular in AFib, flat in asystole). Around each R peak, P, Q,
 * R, S and T are Gaussians; the QRS keeps a fixed width and P/T move closer
 * to it on short beats.
 *
 * SpO2, respiration and blood pressure follow the scenario's targets through
 * a first-order lag, so a scenario change never makes a value jump.
 *
 * Like a real monitor, the trace is not perfect (noise_gain, 0 = clean):
 * breathing makes the baseline wander, modulates the QRS amplitude and, in
 * sinus rhythm, the heart rate (respiratory sinus arrhythmia); 50 Hz mains
 * hum and a little white noise come on top. The noise has its own RNG, so
 * the beat sequence is the same with or without it.
 *
 * Plain C with no QNX API: sensor-rm includes it on QNX, and `make test`
 * checks it on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_SENSOR_SCENARIO_H
#define VIGIL_SENSOR_SCENARIO_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"

/* vigil_scenario_t itself is in vigil/protocol.h: clients use it with
 * DCMD_VIGIL_SET_SCENARIO. */

/* What the patient converges to in each scenario. */
typedef struct scen_target {
    const char *name;
    double hr_bpm;       /* mean heart rate (ignored in asystole)            */
    double spo2;         /* percent                                          */
    double resp_rpm;
    double sys_mmhg, dia_mmhg;
} scen_target_t;

static const scen_target_t scen_targets[VIGIL_SCEN_COUNT] = {
    [VIGIL_SCEN_NORMAL]   = { "normal",    72.0, 98.5, 16.0, 120.0, 80.0 },
    [VIGIL_SCEN_TACHY]    = { "tachy",    150.0, 96.0, 22.0, 135.0, 88.0 },
    [VIGIL_SCEN_BRADY]    = { "brady",     35.0, 95.0, 12.0,  95.0, 60.0 },
    [VIGIL_SCEN_AFIB]     = { "afib",     100.0, 97.0, 18.0, 115.0, 75.0 },
    [VIGIL_SCEN_DESAT]    = { "desat",     95.0, 85.0, 24.0, 125.0, 82.0 },
    [VIGIL_SCEN_ASYSTOLE] = { "asystole",   0.0, 80.0,  0.0,  50.0, 30.0 },
};

/* Time constants of the lag towards the targets, in seconds. With 8 s, a
 * desaturation crosses the 90 % alarm threshold about 8 s after it starts. */
#define SCEN_TAU_HR_S     1.0      /* fast enough to show within 1-2 beats */
#define SCEN_TAU_SPO2_S   8.0
#define SCEN_TAU_RESP_S   5.0
#define SCEN_TAU_BP_S     6.0

/* Beat-to-beat RR change: below 5 % in sinus rhythm, at least 15 % in AFib
 * (with margin, because a 250 Hz detector sees each R peak ±4 ms late). */
#define SCEN_SINUS_JITTER 0.01     /* each RR within ±1 % of the mean        */
#define SCEN_AFIB_MIN_DRR 0.18

/* Artefacts at noise_gain = 1 */
#define SCEN_RSA          0.012    /* RR modulation by breathing, sinus only */
#define SCEN_WANDER_UV    120.0    /* baseline wander, follows breathing     */
#define SCEN_QRS_RESP     0.05     /* QRS amplitude modulation by breathing  */
#define SCEN_MAINS_UV     15.0     /* 50 Hz hum                              */
#define SCEN_WHITE_UV     10.0     /* white noise, standard deviation        */

typedef struct scen_gen {
    vigil_scenario_t scenario;

    /* current (lagged) values */
    double hr_bpm, spo2, resp_rpm, sys_mmhg, dia_mmhg;

    /* current beat: from the R peak at beat_start_s to the next one */
    double beat_start_s, beat_len_s;
    int    beat_has_qrs;           /* 0 while in asystole                    */
    int    beat_has_p;             /* 0 in AFib                              */
    double prev_len_s;             /* previous beat (0 if it had no QRS)     */
    double t_s;                    /* time of the last sample                */
    int    started;

    uint64_t rng;

    /* artefacts */
    double   noise_gain;           /* 0 = clean trace, 1 = default           */
    double   resp_phase;           /* breathing cycle, 0..1                  */
    uint64_t noise_rng;
} scen_gen_t;

static inline const char *scen_name(vigil_scenario_t s)
{
    return (unsigned)s < VIGIL_SCEN_COUNT ? scen_targets[s].name : "?";
}

/* Returns the scenario called `name`, or -1. */
static inline int scen_from_name(const char *name)
{
    for (int i = 0; i < VIGIL_SCEN_COUNT; i++)
        if (strcmp(name, scen_targets[i].name) == 0)
            return i;
    return -1;
}

static inline double scen_xorshift(uint64_t *r)              /* (0, 1) */
{
    *r ^= *r << 13;
    *r ^= *r >> 7;
    *r ^= *r << 17;
    return ((double)(*r >> 11) + 0.5) / 9007199254740992.0;
}

static inline double scen_uniform(scen_gen_t *g)
{
    return scen_xorshift(&g->rng);
}

static inline double scen_noise_normal(scen_gen_t *g)         /* N(0, 1) */
{
    double u1 = scen_xorshift(&g->noise_rng), u2 = scen_xorshift(&g->noise_rng);
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

/* Inspiration speeds the heart up and lifts the baseline. */
static inline double scen_breath(const scen_gen_t *g)
{
    return sin(6.283185307179586 * g->resp_phase);
}

/* Length of the beat that follows one of length `prev_len`. */
static inline double scen_next_beat_len(scen_gen_t *g, double prev_len)
{
    if (g->scenario == VIGIL_SCEN_ASYSTOLE)
        return 1.0;                        /* silent 1 s slots              */

    double mean = 60.0 / g->hr_bpm;
    double len;
    if (g->scenario == VIGIL_SCEN_AFIB) {
        /* Irregularly irregular: RR drawn in [0.6, 1.4] x mean, and redrawn
         * while it is too close to the previous one. */
        int tries = 0;
        do {
            len = mean * (0.6 + 0.8 * scen_uniform(g));
        } while (prev_len > 0 && fabs(len - prev_len) < SCEN_AFIB_MIN_DRR * prev_len
                 && ++tries < 16);
        if (prev_len > 0 && fabs(len - prev_len) < SCEN_AFIB_MIN_DRR * prev_len)
            len = prev_len * (len < prev_len ? 1.0 - SCEN_AFIB_MIN_DRR
                                             : 1.0 + SCEN_AFIB_MIN_DRR);
    } else {
        len = mean * (1.0 + SCEN_SINUS_JITTER * (2.0 * scen_uniform(g) - 1.0));
        double rsa = SCEN_RSA * fmin(g->noise_gain, 1.0);
        len *= 1.0 - rsa * scen_breath(g);
    }
    return len < 0.25 ? 0.25 : len;
}

/* Start in `scenario` with every value already at its target, so that
 * `sensor-rm -s tachy` is tachycardic from the first sample. */
static inline void scen_init(scen_gen_t *g, vigil_scenario_t scenario, uint64_t seed)
{
    const scen_target_t *t = &scen_targets[scenario];
    memset(g, 0, sizeof *g);
    g->scenario = scenario;
    g->hr_bpm   = t->hr_bpm > 0 ? t->hr_bpm : scen_targets[VIGIL_SCEN_NORMAL].hr_bpm;
    g->spo2     = t->spo2;
    g->resp_rpm = t->resp_rpm;
    g->sys_mmhg = t->sys_mmhg;
    g->dia_mmhg = t->dia_mmhg;
    g->rng      = seed ? seed : 0x9E3779B97F4A7C15ull;
    g->noise_rng  = g->rng ^ 0xD1B54A32D192ED03ull;
    g->noise_gain = 1.0;
}

/* Switch scenario at run time. The next R peak comes no later than one RR
 * of the new rhythm (a 1.7 s brady beat is cut short), so the change shows
 * in under a second; the other values drift towards their new targets. */
static inline void scen_set(scen_gen_t *g, vigil_scenario_t scenario)
{
    g->scenario = scenario;
    if (!g->started)
        return;
    const scen_target_t *t = &scen_targets[scenario];
    double max_len = t->hr_bpm > 0 ? 60.0 / t->hr_bpm : 1.0;
    double into    = g->t_s - g->beat_start_s;
    if (g->beat_len_s - into > max_len)
        g->beat_len_s = into + max_len;
}

static inline double scen_lag(double cur, double target, double dt, double tau)
{
    return cur + (target - cur) * (1.0 - exp(-dt / tau));
}

static inline double scen_gauss(double x, double mu, double sigma, double amp)
{
    double d = (x - mu) / sigma;
    return amp * exp(-0.5 * d * d);
}

/* One heartbeat seen from its R peak: x is the time since that peak (can be
 * negative), rr_before / rr_after the RR intervals around it. */
static inline double scen_beat_mv(double x, double rr_before, double rr_after,
                                  int has_p)
{
    double mv = 0.0;
    if (x < -0.3 || x > 0.5)
        return 0.0;
    if (has_p)
        mv += scen_gauss(x, -fmin(0.15, 0.25 * rr_before), 0.020, 0.15); /* P */
    mv -= scen_gauss(x, -0.017, 0.007, 0.12);                           /* Q */
    mv += scen_gauss(x,  0.0,   0.008, 1.20);                           /* R */
    mv -= scen_gauss(x,  0.017, 0.007, 0.25);                           /* S */
    mv += scen_gauss(x, fmin(0.22, 0.40 * rr_after), 0.040, 0.35);      /* T */
    return mv;
}

/* Advance the patient to time t_s (seconds, monotonic) and fill the vitals
 * of `s`. seq and t_ns are left to the caller. */
static inline void scen_sample(scen_gen_t *g, double t_s, vigil_sample_t *s)
{
    const scen_target_t *tg = &scen_targets[g->scenario];

    if (!g->started) {
        /* Start half-way through a beat rather than on an R peak. */
        g->started      = 1;
        g->t_s          = t_s;
        g->beat_has_qrs = g->scenario != VIGIL_SCEN_ASYSTOLE;
        g->beat_has_p   = g->scenario != VIGIL_SCEN_AFIB;
        g->beat_len_s   = scen_next_beat_len(g, 0.0);
        g->beat_start_s = t_s - 0.5 * g->beat_len_s;
    }

    double dt = t_s - g->t_s;
    if (dt < 0)
        dt = 0;
    g->t_s = t_s;

    if (tg->hr_bpm > 0)
        g->hr_bpm = scen_lag(g->hr_bpm, tg->hr_bpm, dt, SCEN_TAU_HR_S);
    g->spo2     = scen_lag(g->spo2,     tg->spo2,     dt, SCEN_TAU_SPO2_S);
    g->resp_rpm = scen_lag(g->resp_rpm, tg->resp_rpm, dt, SCEN_TAU_RESP_S);
    g->sys_mmhg = scen_lag(g->sys_mmhg, tg->sys_mmhg, dt, SCEN_TAU_BP_S);
    g->dia_mmhg = scen_lag(g->dia_mmhg, tg->dia_mmhg, dt, SCEN_TAU_BP_S);
    g->resp_phase = fmod(g->resp_phase + dt * g->resp_rpm / 60.0, 1.0);

    while (t_s - g->beat_start_s >= g->beat_len_s) {
        g->prev_len_s    = g->beat_has_qrs ? g->beat_len_s : 0.0;
        g->beat_start_s += g->beat_len_s;
        g->beat_has_qrs  = g->scenario != VIGIL_SCEN_ASYSTOLE;
        g->beat_has_p    = g->scenario != VIGIL_SCEN_AFIB;
        g->beat_len_s    = scen_next_beat_len(g, g->prev_len_s);
    }

    /* The waves of a beat spill over its neighbours (P and Q come before the
     * R peak, the T wave may be late), so sum the previous, current and next
     * beats. The next one is predicted from the current scenario. */
    double len  = g->beat_len_s;
    double prev = g->prev_len_s;
    double into = t_s - g->beat_start_s;
    double mv   = 0.0;
    if (prev > 0)
        mv += scen_beat_mv(into + prev, prev, prev, 0);
    if (g->beat_has_qrs)
        mv += scen_beat_mv(into, prev > 0 ? prev : len, len, g->beat_has_p);
    if (g->scenario != VIGIL_SCEN_ASYSTOLE)
        mv += scen_beat_mv(into - len, len, len,
                           g->scenario != VIGIL_SCEN_AFIB);
    if (g->scenario == VIGIL_SCEN_AFIB)          /* fibrillatory waves, ~6 Hz */
        mv += 0.04 * sin(6.283185307179586 * 6.0 * t_s);

    double uv = mv * 1000.0;
    if (g->noise_gain > 0) {
        double k = g->noise_gain, breath = scen_breath(g);
        uv *= 1.0 + SCEN_QRS_RESP * fmin(k, 1.0) * breath;
        uv += k * SCEN_WANDER_UV * breath;
        uv += k * SCEN_MAINS_UV * sin(6.283185307179586 * 50.0 * t_s);
        uv += k * SCEN_WHITE_UV * scen_noise_normal(g);
    }

    s->ecg_uv   = (int32_t)lrint(uv);
    s->spo2_x10 = (uint16_t)lrint(g->spo2 * 10.0);
    s->resp_rpm = (uint16_t)lrint(g->resp_rpm);
    s->sys_mmhg = (uint16_t)lrint(g->sys_mmhg);
    s->dia_mmhg = (uint16_t)lrint(g->dia_mmhg);
}

#endif /* VIGIL_SENSOR_SCENARIO_H */
