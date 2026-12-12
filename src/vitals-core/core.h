/*
 * core.h — what vitals-core does with each tick's sample, minus the QNX I/O.
 *
 * main.c fetches a sample from sensor-rm (or fails to) and hands the result
 * to core_tick(). Everything here is plain C with no QNX API, bounded in
 * time and allocation-free, so `make test` can replay hours of signal on the
 * host and check the clinical logic.
 *
 * Sensor gaps. When sensor-rm dies, guardian restarts it in about a
 * millisecond, but a few ticks go by without a sample. Those ticks are not
 * missed deadlines: the loop ran on time, there was just nothing to read.
 * They are counted apart in samples_lost, and the last valid sample is held
 * so that nothing downstream sees a fake zero (no ghost alarm on a gap).
 *
 * Heart rate: every fresh sample goes through the R-peak detector
 * (rpeak.h); the HR is the mean of the last RR intervals.
 *
 * Alarms (alarms.h) are evaluated on every tick: clinical ones on fresh
 * samples, the technical "sensor lost" one during gaps.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_CORE_H
#define VIGIL_CORE_CORE_H

#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"
#include "rpeak.h"
#include "alarms.h"

typedef struct core {
    vigil_sample_t last;           /* last valid sample, held during gaps    */
    int            have_sample;    /* at least one sample since start        */
    int            fresh;          /* this tick brought a new sample         */

    uint64_t samples_ok;           /* ticks with a fresh sample              */
    uint64_t samples_lost;         /* ticks without one, after the first     */
    uint32_t gap_ticks;            /* current run of ticks without a sample  */
    uint32_t longest_gap_ticks;
    uint64_t gaps;                 /* number of separate gaps                */
    uint64_t samples_stale;        /* same seq as the previous tick          */

    rpeak_t  rpeak;                /* R-peak detector (rpeak.h)              */
    uint16_t hr_bpm;               /* current heart rate, 0 = unknown        */
    uint32_t last_rr_ms;           /* RR interval closed by the last beat    */
    int      beat;                 /* a beat was confirmed on this tick      */

    alarms_t alarms;               /* alarms.h: flags and overall level      */
} core_t;

static inline void core_init(core_t *c)
{
    memset(c, 0, sizeof *c);
    rpeak_init(&c->rpeak);
    alarms_init(&c->alarms);
}

/* True while the current gap is longer than `ticks`. */
static inline int core_gap_longer_than(const core_t *c, uint32_t ticks)
{
    return c->have_sample && c->gap_ticks > ticks;
}

/* ECG value to publish for the tick just done. A sample read twice is a
 * gap, not a second sample: after a freeze of vitals-core, the late ticks
 * all read the same one, and repeating it would draw a flat line. */
static inline int32_t core_ecg(const core_t *c)
{
    return c->fresh ? c->last.ecg_uv : VIGIL_ECG_GAP;
}

/*
 * One tick. `s` is the sample read this tick, or NULL if there was none
 * (sensor-rm dead, restarting, or too slow to answer).
 */
static inline void core_tick(core_t *c, const vigil_sample_t *s)
{
    c->beat  = 0;
    c->fresh = 0;
    if (s == NULL) {
        if (!c->have_sample)       /* still starting up: nothing is lost yet */
            return;
        if (c->gap_ticks++ == 0)
            c->gaps++;
        if (c->gap_ticks > c->longest_gap_ticks)
            c->longest_gap_ticks = c->gap_ticks;
        c->samples_lost++;
        alarms_on_gap(&c->alarms,
                      (uint32_t)((uint64_t)c->gap_ticks * VIGIL_PERIOD_NS / 1000000u));
        return;
    }

    /* Same sample as last tick: sensor-rm serves one sample per 4 ms slot
     * of CLOCK_MONOTONIC, and two ticks fell in the same slot. Nothing new
     * to process; the loop's timer phase (main.c) makes this rare. */
    if (c->have_sample && s->seq == c->last.seq) {
        c->samples_stale++;
        return;
    }

    c->last        = *s;
    c->have_sample = 1;
    c->fresh       = 1;
    c->gap_ticks   = 0;
    c->samples_ok++;

    /* Heart rate. A gap needs nothing special here: rpeak times beats with
     * the samples' own timestamps, and drops an RR that spans a gap longer
     * than 100 ms. */
    uint32_t rr;
    if (rpeak_feed(&c->rpeak, s->t_ns, s->ecg_uv, &rr)) {
        c->beat = 1;
        if (rr)
            c->last_rr_ms = rr;
    }
    c->hr_bpm = (uint16_t)rpeak_hr_bpm(&c->rpeak);

    alarms_on_sample(&c->alarms, s->t_ns, c->rpeak.learned, c->beat,
                     c->hr_bpm, s->spo2_x10);
}

#endif /* VIGIL_CORE_CORE_H */
