/*
 * synth.h — synthetic ECG source for host builds and unit tests.
 *
 * Same waveform model as sensor-rm (P, Q, R, S, T as Gaussians inside each
 * beat), plus what the tests need: a heart rate per scenario, beat-to-beat
 * RR variability, atrial fibrillation (irregular RR, no P wave), baseline
 * wander and white noise. Deterministic: a fixed seed gives the same signal.
 *
 * On QNX the real input is sensor-rm through devctl(); this file is only
 * used when anomaly runs on the host (`make host`) or in `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_ANOMALY_SYNTH_H
#define VIGIL_ANOMALY_SYNTH_H

#include <math.h>
#include <stdint.h>

typedef enum synth_rhythm {
    SYNTH_NORMAL = 0,
    SYNTH_AFIB   = 1,
} synth_rhythm_t;

typedef struct synth {
    double         hr_bpm;      /* mean heart rate                          */
    synth_rhythm_t rhythm;
    double         rr_jitter;   /* normal rhythm: RR std dev, fraction (0.03) */
    double         af_spread;   /* AFib: RR uniform in mean*(1 +/- spread) (0.4) */
    double         ectopic_rate;/* normal: share of premature beats (0)       */
    int            comp_next;   /* next beat is the compensatory pause      */
    double         noise_uv;    /* white noise std dev, microvolts          */
    double         wander_uv;   /* baseline wander amplitude, microvolts    */

    uint64_t       rng;
    double         beat_start_s, beat_len_s, t_s;
} synth_t;

static inline double synth_uniform(synth_t *s)      /* (0, 1) */
{
    s->rng ^= s->rng << 13;
    s->rng ^= s->rng >> 7;
    s->rng ^= s->rng << 17;
    return ((double)(s->rng >> 11) + 0.5) / 9007199254740992.0;
}

static inline double synth_normal(synth_t *s)       /* N(0, 1) */
{
    double u1 = synth_uniform(s), u2 = synth_uniform(s);
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

static inline double synth_next_beat_len(synth_t *s)
{
    double mean = 60.0 / s->hr_bpm;
    double len;
    if (s->rhythm == SYNTH_AFIB) {
        /* irregularly irregular: wide, unpatterned RR spread */
        len = mean * (1.0 - s->af_spread + 2.0 * s->af_spread * synth_uniform(s));
    } else if (s->comp_next) {
        s->comp_next = 0;                    /* pause after an ectopic beat */
        len = mean * 1.35;
    } else if (s->ectopic_rate > 0 && synth_uniform(s) < s->ectopic_rate) {
        s->comp_next = 1;                    /* premature beat              */
        len = mean * 0.65;
    } else {
        len = mean * (1.0 + s->rr_jitter * synth_normal(s));
    }
    if (len < 0.25)
        len = 0.25;
    return len;
}

static inline void synth_init(synth_t *s, double hr_bpm, synth_rhythm_t rhythm,
                              double noise_uv, uint64_t seed)
{
    s->hr_bpm      = hr_bpm;
    s->rhythm      = rhythm;
    s->rr_jitter   = 0.03;
    s->af_spread   = 0.4;
    s->ectopic_rate = 0.0;
    s->comp_next   = 0;
    s->noise_uv    = noise_uv;
    s->wander_uv   = noise_uv > 0 ? 150.0 : 0.0;
    s->rng         = seed ? seed : 0x9E3779B97F4A7C15ull;
    s->t_s         = 0.0;
    s->beat_start_s = 0.0;
    s->beat_len_s  = synth_next_beat_len(s);
}

static inline double synth_gauss(double x, double mu, double sigma, double amp)
{
    double d = (x - mu) / sigma;
    return amp * exp(-0.5 * d * d);
}

/* Advance by dt seconds and return the ECG value in microvolts. */
static inline int32_t synth_step(synth_t *s, double dt)
{
    s->t_s += dt;
    while (s->t_s - s->beat_start_s >= s->beat_len_s) {
        s->beat_start_s += s->beat_len_s;
        s->beat_len_s = synth_next_beat_len(s);
    }

    /* The QRS keeps a fixed width whatever the RR; P and T move closer to
     * it on short beats so they stay inside the beat. */
    double len  = s->beat_len_s;
    double into = s->t_s - s->beat_start_s;            /* seconds into beat */
    double r_at = 0.35 * len;
    double p_at = r_at - fmin(0.15, 0.25 * len);
    double t_at = r_at + fmin(0.22, 0.40 * len);
    double mv = 0.0;
    if (s->rhythm != SYNTH_AFIB)
        mv += synth_gauss(into, p_at, 0.020, 0.15);                 /* P */
    mv -= synth_gauss(into, r_at - 0.017, 0.007, 0.12);             /* Q */
    mv += synth_gauss(into, r_at,         0.008, 1.20);             /* R */
    mv -= synth_gauss(into, r_at + 0.017, 0.007, 0.25);             /* S */
    mv += synth_gauss(into, t_at,         0.040, 0.35);             /* T */

    double uv = mv * 1000.0;
    if (s->rhythm == SYNTH_AFIB)                         /* f-waves, ~6 Hz  */
        uv += 40.0 * sin(6.283185307179586 * 6.0 * s->t_s);
    uv += s->wander_uv * sin(6.283185307179586 * 0.3 * s->t_s);
    if (s->noise_uv > 0)
        uv += s->noise_uv * synth_normal(s);
    return (int32_t)lrint(uv);
}

#endif /* VIGIL_ANOMALY_SYNTH_H */
