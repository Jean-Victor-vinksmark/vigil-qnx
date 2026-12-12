/*
 * rpeak.h — R-peak detection and heart rate for the critical loop.
 *
 * A simplified Pan-Tompkins (IEEE Trans. Biomed. Eng., 1985), in integers,
 * with O(1) work per sample, no allocation and no loop longer than a few
 * iterations: it runs inside the 4 ms tick.
 *
 *   1. low-pass   l[n] = x[n] + ... + x[n-4]   5-sample sum. At 250 Hz that
 *                 is exactly one period of 50 Hz, so mains hum cancels.
 *   2. slope      d[n] = 2l[n] + l[n-1] - l[n-3] - 2l[n-4]  (Pan-Tompkins
 *                 derivative, also removes baseline wander from breathing)
 *   3. energy     e[n] = d[n]^2               (the QRS is the steepest part)
 *   4. window     w[n] = sum of e over 38 samples (~150 ms): one bump per QRS
 *   5. threshold  thr = npk + (spk - npk) / 4, where spk and npk track the
 *                 heights of QRS bumps and of noise bumps (1/8 new, 7/8 old).
 *                 Never below 3 x npk nor below an absolute floor (a QRS of
 *                 ~0.1 mV), so a flat line with noise never makes beats.
 *   6. refractory no beat within 200 ms of the previous one.
 *
 * The beat is timed at the steepest point of the QRS (max of e inside the
 * bump), not at the max of w: w is a ~150 ms plateau whose max moves around
 * with noise. Times come from the samples' t_ns, so a gap in the input
 * (sensor-rm restarted) does not shift anything; an RR interval that spans
 * a gap longer than RPEAK_GAP_MS is thrown away.
 *
 * Heart rate: mean of the last 8 RR intervals, limited to the last 5 s of
 * rhythm. At 35 bpm, 8 beats would be 14 s of history and a bradycardia
 * would take that long to show; with the 5 s cap it shows in about 6 s.
 *
 * Plain C with no QNX API. Checked on the host by tests/vitals-core.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_RPEAK_H
#define VIGIL_CORE_RPEAK_H

#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"     /* VIGIL_PERIOD_NS */

#define RPEAK_LP           5u      /* low-pass length, samples               */
#define RPEAK_WIN          38u     /* integration window, ~150 ms at 250 Hz  */
#define RPEAK_LEARN_MS     2000u   /* initial learning of the QRS level      */
#define RPEAK_REFRACT_MS   200u
#define RPEAK_GAP_MS       100u    /* input gap that resets the filters      */
#define RPEAK_RR_MIN_MS    250u    /* 240 bpm                                */
#define RPEAK_RR_MAX_MS    3000u   /* 20 bpm                                 */
#define RPEAK_RR_KEEP      8u
#define RPEAK_HR_SPAN_MS   5000u   /* max rhythm history used for the HR     */
#define RPEAK_DECAY_MS     2000u   /* no beat for this long: lower spk       */
#define RPEAK_NPK_FLOOR    3       /* threshold >= 3 x noise level           */
#define RPEAK_LOOKBACK     12u     /* samples scanned back at a crossing     */
/* Absolute floor of the threshold, in units of w (uV^2 after the filters).
 * A 1.2 mV R wave gives w ~ 8e8 and w scales with the square of the
 * amplitude, so 4e6 is a QRS of ~0.1 mV. Sensor noise (10 uV white + 50 Hz
 * + breathing) stays below 1e6. Without this floor, a patient who is in
 * asystole from the first sample would teach the detector that noise is
 * the QRS level. */
#define RPEAK_THR_MIN      4000000

typedef struct rpeak {
    /* filters */
    int32_t  x[RPEAK_LP];          /* last raw samples                       */
    int64_t  l[RPEAK_LP];          /* last low-passed samples                */
    int64_t  lsum;
    int64_t  e[RPEAK_WIN];
    int64_t  wsum;
    unsigned xi, li, ei;
    unsigned filled;               /* samples since the last reset           */
    int64_t  w1, w2;               /* previous two values of w               */

    /* adaptive threshold */
    uint64_t t_first;              /* first sample (learning start)          */
    int      learned;
    uint64_t t_learned;            /* when learning ended                    */
    int64_t  spk, npk, thr;
    uint64_t t_decay;              /* last time spk was lowered              */

    /* current QRS candidate */
    int      in_qrs;
    int64_t  cand_w, cand_e;
    uint64_t cand_t;

    /* beats */
    uint64_t t_prev;               /* previous sample                        */
    uint64_t t_last_beat;
    int      have_beat;
    int      gap_since_beat;       /* an input gap since the last beat       */
    uint64_t beats;

    uint32_t rr[RPEAK_RR_KEEP];    /* ring of the last valid RR, ms          */
    unsigned rr_n, rr_i;
} rpeak_t;

static inline void rpeak_init(rpeak_t *d)
{
    memset(d, 0, sizeof *d);
}

/* Forget the signal history (after a gap), keep the learned levels. */
static inline void rpeak_reset_filters(rpeak_t *d)
{
    memset(d->x, 0, sizeof d->x);
    memset(d->l, 0, sizeof d->l);
    memset(d->e, 0, sizeof d->e);
    d->lsum = d->wsum = 0;
    d->xi = d->li = d->ei = 0;
    d->filled = 0;
    d->w1 = d->w2 = 0;
    d->in_qrs = 0;
    d->gap_since_beat = 1;
}

static inline void rpeak_update_thr(rpeak_t *d)
{
    int64_t thr   = d->npk + (d->spk - d->npk) / 4;
    int64_t floor = d->npk * RPEAK_NPK_FLOOR;
    if (floor < RPEAK_THR_MIN)
        floor = RPEAK_THR_MIN;
    d->thr = thr > floor ? thr : floor;
}

static inline void rpeak_push_rr(rpeak_t *d, uint32_t rr_ms)
{
    d->rr[d->rr_i] = rr_ms;
    d->rr_i = (d->rr_i + 1) % RPEAK_RR_KEEP;
    if (d->rr_n < RPEAK_RR_KEEP)
        d->rr_n++;
}

/*
 * Feed one sample. Returns 1 when a beat is confirmed (about 100-150 ms
 * after the R peak, when the energy bump is over). *rr_ms then holds the
 * RR interval it closes, or 0 if there is none (first beat, gap, out of
 * the physiological range).
 */
static inline int rpeak_feed(rpeak_t *d, uint64_t t_ns, int32_t ecg_uv, uint32_t *rr_ms)
{
    *rr_ms = 0;

    if (d->t_first == 0)
        d->t_first = t_ns ? t_ns : 1;
    if (d->t_prev && t_ns - d->t_prev > (uint64_t)RPEAK_GAP_MS * 1000000u)
        rpeak_reset_filters(d);
    d->t_prev = t_ns;

    /* 1. low-pass: running sum of the last 5 raw samples */
    d->lsum += (int64_t)ecg_uv - d->x[d->xi];
    d->x[d->xi] = ecg_uv;
    d->xi = (d->xi + 1) % RPEAK_LP;

    /* 2. derivative on l[n], l[n-1], l[n-3], l[n-4] */
    int64_t l0 = d->lsum;
    int64_t l1 = d->l[(d->li + RPEAK_LP - 1) % RPEAK_LP];
    int64_t l3 = d->l[(d->li + RPEAK_LP - 3) % RPEAK_LP];
    int64_t l4 = d->l[(d->li + RPEAK_LP - 4) % RPEAK_LP];
    d->l[d->li] = l0;
    d->li = (d->li + 1) % RPEAK_LP;
    int64_t slope = 2 * l0 + l1 - l3 - 2 * l4;

    /* 3-4. energy and moving-window integration */
    int64_t energy = slope * slope;
    d->wsum += energy - d->e[d->ei];
    d->e[d->ei] = energy;
    d->ei = (d->ei + 1) % RPEAK_WIN;

    /* Filters are not primed until the low-pass, the derivative and the
     * window are full of real samples. */
    if (d->filled < RPEAK_LP + RPEAK_LP + RPEAK_WIN) {
        d->filled++;
        d->w2 = d->w1;
        d->w1 = d->wsum;
        return 0;
    }
    int64_t w = d->wsum;

    /* Just primed again after a gap: if we are inside a QRS, its start was
     * lost with the gap and its timing would be wrong. Let it pass. */
    if (d->filled == RPEAK_LP + RPEAK_LP + RPEAK_WIN) {
        d->filled++;
        if (d->learned && w > d->thr / 2) {
            d->in_qrs = 1;
            d->cand_w = 0;
            d->cand_e = -1;
        }
    }

    /* Learning: the largest bump of the first 2 s sets the QRS level. */
    if (!d->learned) {
        if (w > d->spk)
            d->spk = w;
        if ((t_ns - d->t_first) / 1000000u < RPEAK_LEARN_MS) {
            d->w2 = d->w1;
            d->w1 = w;
            return 0;
        }
        d->learned = 1;
        d->t_learned = t_ns;
        d->npk = d->spk / 16;
        d->t_decay = t_ns;
        rpeak_update_thr(d);
        d->in_qrs = w > d->thr / 2; /* never start in the middle of a QRS */
        d->cand_w = 0;
        d->cand_e = -1;
    }

    /* No beat for a while: the amplitude may have dropped, lower spk by
     * 1/16 every 250 ms. The npk floor keeps a flat line silent. */
    uint64_t ref = d->have_beat ? d->t_last_beat : d->t_first;
    if (!d->in_qrs && (t_ns - ref) / 1000000u > RPEAK_DECAY_MS
        && (t_ns - d->t_decay) / 1000000u >= 250u) {
        d->spk -= d->spk / 16;
        d->t_decay = t_ns;
        rpeak_update_thr(d);
    }

    int beat = 0;
    if (!d->in_qrs) {
        /* A local max of w below the threshold is a noise bump. */
        if (d->w1 > d->w2 && d->w1 >= w && d->w1 <= d->thr) {
            d->npk += (d->w1 - d->npk) / 8;
            rpeak_update_thr(d);
        }
        if (w > d->thr) {
            /* The window fills up gradually, so the steepest sample can come
             * a little before w crosses: look back over the last 48 ms. */
            d->in_qrs = 1;
            d->cand_w = w;
            d->cand_e = -1;
            for (unsigned k = 0; k < RPEAK_LOOKBACK; k++) {
                int64_t ek = d->e[(d->ei + RPEAK_WIN - 1 - k) % RPEAK_WIN];
                if (ek > d->cand_e) {
                    d->cand_e = ek;
                    d->cand_t = t_ns - (uint64_t)k * VIGIL_PERIOD_NS;
                }
            }
        }
    } else {
        if (w > d->cand_w)
            d->cand_w = w;
        if (energy > d->cand_e && d->cand_e >= 0) {
            d->cand_e = energy;
            d->cand_t = t_ns;
        }
        /* End of the bump: w fell to half its peak. */
        if (d->cand_e >= 0 && w < d->cand_w / 2) {
            d->in_qrs = 0;
            uint64_t since_ms = d->have_beat
                ? (d->cand_t - d->t_last_beat) / 1000000u : UINT64_MAX;
            if (since_ms >= RPEAK_REFRACT_MS) {
                beat = 1;
                d->beats++;
                d->spk += (d->cand_w - d->spk) / 8;
                d->t_decay = t_ns;
                rpeak_update_thr(d);
                if (d->have_beat && !d->gap_since_beat
                    && since_ms >= RPEAK_RR_MIN_MS && since_ms <= RPEAK_RR_MAX_MS) {
                    *rr_ms = (uint32_t)since_ms;
                    rpeak_push_rr(d, *rr_ms);
                }
                d->have_beat = 1;
                d->gap_since_beat = 0;
                d->t_last_beat = d->cand_t;
            }
        } else if (d->cand_e < 0 && w < d->thr / 2) {
            d->in_qrs = 0;         /* started inside a QRS: wait for its end */
        }
    }

    d->w2 = d->w1;
    d->w1 = w;
    return beat;
}

/* Heart rate in bpm: mean of the last RR intervals (at most 8, at most
 * RPEAK_HR_SPAN_MS of rhythm, at least one). 0 if unknown. */
static inline unsigned rpeak_hr_bpm(const rpeak_t *d)
{
    uint32_t sum = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < d->rr_n; k++) {
        uint32_t rr = d->rr[(d->rr_i + RPEAK_RR_KEEP - 1 - k) % RPEAK_RR_KEEP];
        if (n > 0 && sum + rr > RPEAK_HR_SPAN_MS)
            break;
        sum += rr;
        n++;
    }
    if (n == 0)
        return 0;
    return (unsigned)((60000u * n + sum / 2) / sum);
}

/* Milliseconds since the last beat, measured at t_ns (or since the start
 * of the signal if there was no beat yet). */
static inline uint64_t rpeak_ms_since_beat(const rpeak_t *d, uint64_t t_ns)
{
    uint64_t ref = d->have_beat ? d->t_last_beat : d->t_first;
    return ref && t_ns > ref ? (t_ns - ref) / 1000000u : 0;
}

/* Most recent valid RR interval in ms, 0 if none. */
static inline uint32_t rpeak_last_rr(const rpeak_t *d)
{
    return d->rr_n ? d->rr[(d->rr_i + RPEAK_RR_KEEP - 1) % RPEAK_RR_KEEP] : 0;
}

#endif /* VIGIL_CORE_RPEAK_H */
