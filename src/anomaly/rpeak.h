/*
 * rpeak.h — portable R-peak detector and RR-interval extraction for anomaly.
 *
 * Header-only and integer-only, with no allocation, so the same code runs
 * on QNX and in the host unit tests (`make test`). It is a simplified
 * Pan-Tompkins:
 *
 *   1. slope    d[n] = x[n] - x[n-2]        (removes baseline wander)
 *   2. energy   e[n] = d[n]^2               (QRS is the steepest part)
 *   3. window   w[n] = sum of e over ~150 ms (one bump per QRS)
 *   4. adaptive threshold on w, 200 ms refractory period
 *   5. the beat is timed at the steepest point of the R wave (max e[n]
 *      inside the bump), not at the max of w: w is a ~150 ms plateau and
 *      noise would move its max by up to +-100 ms, faking irregular RR.
 *
 * Peaks are timestamped with the sample's t_ns rather than a sample count,
 * so a gap (sensor-rm restarted, missed reads) does not shift the RR values.
 * An RR interval that spans a gap longer than RPEAK_GAP_MS is discarded.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_ANOMALY_RPEAK_H
#define VIGIL_ANOMALY_RPEAK_H

#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"     /* VIGIL_PERIOD_NS */

#define RPEAK_WIN          38      /* ~150 ms at 250 Hz                     */
#define RPEAK_REFRACT_MS   200     /* no two beats closer than this          */
#define RPEAK_LEARN_MS     2000    /* initial threshold learning period      */
#define RPEAK_GAP_MS       100     /* input gap that invalidates the next RR */
#define RPEAK_RR_MIN_MS    250     /* 240 bpm                                */
#define RPEAK_RR_MAX_MS    2500    /* 24 bpm                                 */
#define RPEAK_RR_KEEP      8       /* RR intervals averaged for the HR       */

typedef struct rpeak {
    int32_t  x1, x2;               /* previous two input samples             */
    int64_t  e[RPEAK_WIN];         /* energy ring buffer                     */
    int64_t  wsum;                 /* moving sum of e                        */
    unsigned widx, nsamples;

    int64_t  spk;                  /* running estimate of the QRS peak level */
    int64_t  thr;                  /* current detection threshold            */
    int      armed;                /* w went low since learning / resync     */
    int      in_qrs;
    int64_t  cand_val;             /* max of w inside the current QRS        */
    int64_t  cand_e;               /* max of e inside the current QRS        */
    uint64_t cand_t;               /* time of that max of e: the beat time   */

    uint64_t t_first, t_prev, t_last_peak;
    int      have_peak, gap_since_peak;

    uint32_t rr[RPEAK_RR_KEEP];    /* last RR intervals, ms                  */
    unsigned rr_n, rr_idx;
    uint64_t beats;
} rpeak_t;

static inline void rpeak_init(rpeak_t *d)
{
    memset(d, 0, sizeof *d);
}

/* Forget the signal history (e.g. after a long sensor outage), keep the
 * learned threshold so detection resumes immediately. */
static inline void rpeak_resync(rpeak_t *d)
{
    d->nsamples = 0;
    d->wsum = 0;
    memset(d->e, 0, sizeof d->e);
    d->in_qrs = 0;
    d->armed = 0;
    d->gap_since_peak = 1;
}

static inline void rpeak_push_rr(rpeak_t *d, uint32_t rr_ms)
{
    d->rr[d->rr_idx] = rr_ms;
    d->rr_idx = (d->rr_idx + 1) % RPEAK_RR_KEEP;
    if (d->rr_n < RPEAK_RR_KEEP)
        d->rr_n++;
}

/*
 * Feed one sample. Returns 1 when a beat is confirmed; *rr_ms then holds
 * the RR interval that ended with it (0 if not valid: first beat, gap, or
 * out of physiological range).
 */
static inline int rpeak_feed(rpeak_t *d, uint64_t t_ns, int32_t ecg_uv,
                             uint32_t *rr_ms)
{
    int beat = 0;
    *rr_ms = 0;

    if (d->t_first == 0)
        d->t_first = t_ns ? t_ns : 1;
    if (d->t_prev && t_ns - d->t_prev > (uint64_t)RPEAK_GAP_MS * 1000000u)
        rpeak_resync(d);
    d->t_prev = t_ns;

    /* 1-3: slope, energy, moving window */
    int64_t slope = (d->nsamples >= 2) ? (int64_t)ecg_uv - d->x2 : 0;
    d->x2 = d->x1;
    d->x1 = ecg_uv;
    int64_t energy = slope * slope;
    d->wsum += energy - d->e[d->widx];
    d->e[d->widx] = energy;
    d->widx = (d->widx + 1) % RPEAK_WIN;
    d->nsamples++;
    if (d->nsamples < RPEAK_WIN)
        return 0;
    int64_t w = d->wsum;

    /* Learning: the strongest bump in the first 2 s sets the QRS level. */
    uint64_t since_start_ms = (t_ns - d->t_first) / 1000000u;
    if (since_start_ms < RPEAK_LEARN_MS) {
        if (w > d->spk)
            d->spk = w;
        d->thr = d->spk / 3;
        return 0;
    }

    /* No beat for 2 s: the amplitude may have dropped, lower the bar. */
    if (d->have_peak && (t_ns - d->t_last_peak) / 1000000u > 2000u
        && !d->in_qrs) {
        d->spk -= d->spk / 64;
        d->thr = d->spk / 3;
    }

    /* Never start in the middle of a QRS (end of learning, after a gap). */
    if (!d->armed) {
        if (w < d->thr / 2)
            d->armed = 1;
        return 0;
    }

    /* 4-5: threshold crossing, keep the maxima, confirm on the way down.
     * The steepest sample can come a little before w crosses: the window
     * fills up gradually, so start with the max of the energy buffer. */
    if (!d->in_qrs) {
        if (w > d->thr) {
            d->in_qrs = 1;
            d->cand_val = w;
            d->cand_e = -1;
            for (unsigned k = 0; k < RPEAK_WIN; k++) {
                /* k = 0 is the oldest sample in the window */
                unsigned i = (d->widx + k) % RPEAK_WIN;
                if (d->e[i] > d->cand_e) {
                    d->cand_e = d->e[i];
                    d->cand_t = t_ns - (uint64_t)(RPEAK_WIN - 1 - k) * VIGIL_PERIOD_NS;
                }
            }
        }
        return 0;
    }
    if (w > d->cand_val)
        d->cand_val = w;
    if (energy > d->cand_e) {
        d->cand_e = energy;
        d->cand_t = t_ns;
    }
    if (w > d->thr / 2)
        return 0;                       /* still inside the QRS bump */

    d->in_qrs = 0;
    uint64_t since_peak_ms = d->have_peak
        ? (d->cand_t - d->t_last_peak) / 1000000u : UINT64_MAX;
    if (since_peak_ms < RPEAK_REFRACT_MS)
        return 0;                       /* T wave or noise: ignore */

    /* Confirmed beat: adapt the QRS level (1/8 new, 7/8 old). */
    d->spk += (d->cand_val - d->spk) / 8;
    d->thr = d->spk / 3;
    d->beats++;
    beat = 1;

    if (d->have_peak && !d->gap_since_peak
        && since_peak_ms >= RPEAK_RR_MIN_MS && since_peak_ms <= RPEAK_RR_MAX_MS) {
        *rr_ms = (uint32_t)since_peak_ms;
        rpeak_push_rr(d, *rr_ms);
    }
    d->have_peak = 1;
    d->gap_since_peak = 0;
    d->t_last_peak = d->cand_t;
    return beat;
}

/* Heart rate from the mean of the last RR intervals, 0 if unknown. */
static inline unsigned rpeak_hr_bpm(const rpeak_t *d)
{
    if (d->rr_n == 0)
        return 0;
    uint32_t sum = 0;
    for (unsigned i = 0; i < d->rr_n; i++)
        sum += d->rr[i];
    return (unsigned)((60000u * d->rr_n + sum / 2) / sum);
}

/* Most recent RR interval in ms, 0 if none yet. */
static inline uint32_t rpeak_last_rr(const rpeak_t *d)
{
    if (d->rr_n == 0)
        return 0;
    return d->rr[(d->rr_idx + RPEAK_RR_KEEP - 1) % RPEAK_RR_KEEP];
}

#endif /* VIGIL_ANOMALY_RPEAK_H */
