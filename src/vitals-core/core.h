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
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_CORE_H
#define VIGIL_CORE_CORE_H

#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"

typedef struct core {
    vigil_sample_t last;           /* last valid sample, held during gaps    */
    int            have_sample;    /* at least one sample since start        */

    uint64_t samples_ok;           /* ticks with a fresh sample              */
    uint64_t samples_lost;         /* ticks without one, after the first     */
    uint32_t gap_ticks;            /* current run of ticks without a sample  */
    uint32_t longest_gap_ticks;
    uint64_t gaps;                 /* number of separate gaps                */
} core_t;

static inline void core_init(core_t *c)
{
    memset(c, 0, sizeof *c);
}

/* True while the current gap is longer than `ticks`. */
static inline int core_gap_longer_than(const core_t *c, uint32_t ticks)
{
    return c->have_sample && c->gap_ticks > ticks;
}

/*
 * One tick. `s` is the sample read this tick, or NULL if there was none
 * (sensor-rm dead, restarting, or too slow to answer).
 */
static inline void core_tick(core_t *c, const vigil_sample_t *s)
{
    if (s == NULL) {
        if (!c->have_sample)       /* still starting up: nothing is lost yet */
            return;
        if (c->gap_ticks++ == 0)
            c->gaps++;
        if (c->gap_ticks > c->longest_gap_ticks)
            c->longest_gap_ticks = c->gap_ticks;
        c->samples_lost++;
        return;
    }

    c->last        = *s;
    c->have_sample = 1;
    c->gap_ticks   = 0;
    c->samples_ok++;
}

#endif /* VIGIL_CORE_CORE_H */
