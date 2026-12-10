/*
 * jitter.h — lateness histogram of the critical loop.
 *
 * 400 buckets of 10 us cover 0 to 4 ms (one full period), plus one bucket
 * for ">= 4 ms". The "worst jitter over the last second" shows an instant;
 * the histogram shows the whole distribution, which is the stronger proof
 * (and the base of the QNX vs Linux comparison).
 *
 * The same bucketing is used by vitals-core on QNX and by the Linux
 * comparison loop (tools/linux-compare), so their CSV files line up.
 *
 * Plain C with no QNX API.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_JITTER_H
#define VIGIL_CORE_JITTER_H

#include <stdint.h>
#include <stdio.h>

#include "vigil/protocol.h"

static inline unsigned hist_bucket(uint64_t late_ns)
{
    uint64_t b = late_ns / (VIGIL_HIST_BUCKET_US * 1000u);
    return b >= VIGIL_HIST_BUCKETS - 1 ? VIGIL_HIST_BUCKETS - 1 : (unsigned)b;
}

/* Lateness (us) under which `permille` of the ticks fall, from counts.
 * Returns the upper edge of the bucket; UINT32_MAX if in the last bucket. */
static inline uint32_t hist_percentile_us(const uint32_t *count, uint64_t total,
                                          unsigned permille)
{
    if (total == 0)
        return 0;
    uint64_t want = (total * permille + 999u) / 1000u, acc = 0;
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++) {
        acc += count[i];
        if (acc >= want)
            return i == VIGIL_HIST_BUCKETS - 1 ? UINT32_MAX : (i + 1) * VIGIL_HIST_BUCKET_US;
    }
    return UINT32_MAX;
}

/*
 * Write a histogram as CSV (the format tools/jitter-plot.py reads):
 *
 *   # vigil jitter histogram
 *   # system=qnx label=rest ticks=15000 seconds=60.0 max_us=63
 *   lower_us,upper_us,count
 *   0,10,14210
 *   ...
 *   4000,,0
 */
static inline void hist_write_csv(FILE *f, const uint32_t *count, const char *system,
                                  const char *label, double seconds, uint32_t max_us)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++)
        total += count[i];
    /* The header is space-separated key=value pairs: "CPU hog" -> "CPU_hog"
     * (jitter-plot.py turns it back into spaces). */
    char lab[64];
    snprintf(lab, sizeof lab, "%s", label);
    for (char *c = lab; *c; c++)
        if (*c == ' ' || *c == '\t')
            *c = '_';
    fprintf(f, "# vigil jitter histogram\n");
    fprintf(f, "# system=%s label=%s ticks=%llu seconds=%.1f max_us=%u\n", system, lab,
            (unsigned long long)total, seconds, max_us);
    fprintf(f, "lower_us,upper_us,count\n");
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++) {
        unsigned lo = i * VIGIL_HIST_BUCKET_US;
        if (i == VIGIL_HIST_BUCKETS - 1)
            fprintf(f, "%u,,%u\n", lo, count[i]);
        else
            fprintf(f, "%u,%u,%u\n", lo, lo + VIGIL_HIST_BUCKET_US, count[i]);
    }
}

#endif /* VIGIL_CORE_JITTER_H */
