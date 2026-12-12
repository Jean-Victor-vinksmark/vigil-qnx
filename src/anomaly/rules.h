/*
 * rules.h — anomaly v1: rhythm classification from RR intervals (#29).
 *
 * Atrial fibrillation is "irregularly irregular": the RR intervals jump
 * around with no pattern. On a sliding window of the last 32 RR intervals
 * we compute three classic irregularity features:
 *
 *   nRMSSD  RMSSD / mean RR      (beat-to-beat change, normalised)
 *   CV      std dev / mean RR    (overall spread)
 *   pNN50   share of successive RR that differ by more than 50 ms
 *
 * Each feature is mapped to 0..1 and combined into a confidence. One
 * ectopic beat makes two large successive differences, so the two largest
 * are dropped before nRMSSD and pNN50: a single extra beat is not AFib.
 *
 * Hysteresis: "AFib suspected" turns on at confidence >= 0.70 and off below
 * 0.40, so the banner does not flicker. When the rhythm is regular, a
 * sustained mean heart rate > 100 or < 50 bpm is reported as a trend
 * (Tachycardia / Bradycardia), also with a 5 bpm hysteresis.
 *
 * This is decision support, not an alarm: clinical alarms come from
 * vitals-core only. Header-only, no allocation, tested by `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_ANOMALY_RULES_H
#define VIGIL_ANOMALY_RULES_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "model.h"

#define RULES_WIN        32      /* RR intervals in the sliding window     */
#define RULES_MIN_RR     20      /* no verdict before this many            */
#define RULES_AF_ON      0.70
#define RULES_AF_OFF     0.40
/* v2 (model.h): on at the calibrated threshold, off below 0.5 */
#define RULES_MODEL_OFF  0.50
#define RULES_TACHY_BPM  100
#define RULES_BRADY_BPM  50
#define RULES_HYST_BPM   5

typedef enum rhythm {
    RHYTHM_UNKNOWN = 0,          /* not enough beats yet                   */
    RHYTHM_NORMAL,
    RHYTHM_AFIB,
    RHYTHM_TACHY,
    RHYTHM_BRADY,
} rhythm_t;

static inline const char *rhythm_label(rhythm_t r)
{
    switch (r) {
    case RHYTHM_NORMAL: return "Normal rhythm";
    case RHYTHM_AFIB:   return "AFib suspected";
    case RHYTHM_TACHY:  return "Tachycardia";
    case RHYTHM_BRADY:  return "Bradycardia";
    default:            return "Learning";
    }
}

typedef struct rules_features {
    unsigned n;                  /* RR intervals in the window             */
    double   mean_rr, hr_bpm;
    double   nrmssd, cv, pnn50;
    double   af_score;           /* v1 rules score, 0..1                    */
    double   af_prob;            /* v2 model probability, 0..1              */
} rules_features_t;

typedef struct rules {
    uint32_t rr[RULES_WIN];
    unsigned n, idx;
    rhythm_t state;
    double   confidence;         /* of the current state, 0..1             */
    int      use_model;          /* 1: v2 model decides AFib, 0: v1 rules  */
    rules_features_t f;
} rules_t;

static inline void rules_init(rules_t *r)
{
    memset(r, 0, sizeof *r);
    r->state = RHYTHM_UNKNOWN;
}

/* After a long sensor outage the old RR are stale: start over. */
static inline void rules_reset(rules_t *r)
{
    int use_model = r->use_model;
    rules_init(r);
    r->use_model = use_model;
}

static inline double rules_ramp(double x, double lo, double hi)
{
    if (x <= lo) return 0.0;
    if (x >= hi) return 1.0;
    return (x - lo) / (hi - lo);
}

static inline void rules_compute(const rules_t *r, rules_features_t *f)
{
    memset(f, 0, sizeof *f);
    f->n = r->n;
    if (r->n < 3)
        return;

    /* RR in chronological order */
    uint32_t rr[RULES_WIN];
    unsigned start = (r->idx + RULES_WIN - r->n) % RULES_WIN;
    double sum = 0;
    for (unsigned i = 0; i < r->n; i++) {
        rr[i] = r->rr[(start + i) % RULES_WIN];
        sum += rr[i];
    }
    double mean = sum / r->n, var = 0;
    for (unsigned i = 0; i < r->n; i++)
        var += (rr[i] - mean) * (rr[i] - mean);
    f->mean_rr = mean;
    f->hr_bpm  = 60000.0 / mean;
    f->cv      = sqrt(var / r->n) / mean;

    /* successive differences, without the two largest (one ectopic beat) */
    unsigned nd = r->n - 1;
    double diff[RULES_WIN];
    for (unsigned i = 0; i < nd; i++)
        diff[i] = fabs((double)rr[i + 1] - (double)rr[i]);
    for (int drop = 0; drop < 2 && nd > 2; drop++) {
        unsigned imax = 0;
        for (unsigned i = 1; i < nd; i++)
            if (diff[i] > diff[imax]) imax = i;
        diff[imax] = diff[--nd];
    }
    double sq = 0;
    unsigned over50 = 0;
    for (unsigned i = 0; i < nd; i++) {
        sq += diff[i] * diff[i];
        if (diff[i] > 50.0) over50++;
    }
    f->nrmssd = sqrt(sq / nd) / mean;
    f->pnn50  = (double)over50 / nd;

    /* Thresholds: a healthy resting rhythm sits around nRMSSD 0.02-0.05,
     * CV 0.02-0.06; AFib is typically above 0.10 on both. */
    f->af_score = 0.40 * rules_ramp(f->nrmssd, 0.06, 0.14)
                + 0.40 * rules_ramp(f->cv,     0.06, 0.14)
                + 0.20 * rules_ramp(f->pnn50,  0.30, 0.70);
    f->af_prob  = model_af_prob(f->nrmssd, f->cv, f->pnn50);
}

/*
 * Feed one valid RR interval (ms). Returns 1 when the reported rhythm
 * changed (the caller sends an event only then), 0 otherwise.
 */
static inline int rules_feed(rules_t *r, uint32_t rr_ms)
{
    r->rr[r->idx] = rr_ms;
    r->idx = (r->idx + 1) % RULES_WIN;
    if (r->n < RULES_WIN)
        r->n++;

    rules_compute(r, &r->f);
    if (r->n < RULES_MIN_RR)
        return 0;

    rhythm_t prev = r->state;
    double af = r->use_model ? r->f.af_prob : r->f.af_score, hr = r->f.hr_bpm;
    double af_thr = r->use_model
                  ? (prev == RHYTHM_AFIB ? RULES_MODEL_OFF : MODEL_AF_THRESHOLD)
                  : (prev == RHYTHM_AFIB ? RULES_AF_OFF : RULES_AF_ON);
    rhythm_t next = af >= af_thr ? RHYTHM_AFIB : RHYTHM_NORMAL;

    if (next == RHYTHM_NORMAL) {
        /* rate trends, sticky by 5 bpm so they do not flicker at the edge */
        int tachy_thr = RULES_TACHY_BPM - (prev == RHYTHM_TACHY ? RULES_HYST_BPM : 0);
        int brady_thr = RULES_BRADY_BPM + (prev == RHYTHM_BRADY ? RULES_HYST_BPM : 0);
        if (hr > tachy_thr)
            next = RHYTHM_TACHY;
        else if (hr < brady_thr)
            next = RHYTHM_BRADY;
    }

    r->state = next;
    switch (next) {
    case RHYTHM_AFIB:
        r->confidence = af;
        break;
    case RHYTHM_TACHY:
        r->confidence = 0.5 + 0.5 * rules_ramp(hr, RULES_TACHY_BPM, RULES_TACHY_BPM + 40);
        break;
    case RHYTHM_BRADY:
        r->confidence = 0.5 + 0.5 * rules_ramp(-hr, -RULES_BRADY_BPM, -(RULES_BRADY_BPM - 15));
        break;
    default:
        r->confidence = 1.0 - af;
        break;
    }
    return next != prev;
}

#endif /* VIGIL_ANOMALY_RULES_H */
