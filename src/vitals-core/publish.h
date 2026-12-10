/*
 * publish.h — hand the loop's state to slower readers without ever making
 * the loop wait.
 *
 * One writer (the critical loop, priority 50) and any number of readers
 * (the vigil/core server thread, the console report thread), which run at
 * lower priority. A lock would be wrong here: a reader holding it while
 * preempted would block the loop (priority inversion), and even with
 * priority inheritance the loop would wait for a reader's copy. Instead:
 *
 *   - State snapshot: a sequence lock. The writer bumps `gen` to an odd
 *     value, writes, then bumps it to the next even value. A reader copies
 *     the snapshot and retries if `gen` was odd or changed meanwhile. The
 *     writer never waits; a reader retries at most once or twice, since
 *     the writer only writes once every 4 ms.
 *
 *   - ECG ring: one int32 per tick, indexed by tick number, published by a
 *     `head` counter. A reader copies the range it wants, then re-reads
 *     `head` and drops whatever the writer may have overwritten during the
 *     copy. The ring holds 4 s; a batch is at most 2 s.
 *
 *   - Jitter histogram (jitter.h): one atomic counter per bucket, bumped
 *     by the writer only. A reader's copy may be up to one tick out of
 *     date in some buckets, which does not matter for a distribution.
 *
 * Plain C11 atomics, no QNX API. Tested on the host with a writer and
 * readers in separate threads (tests/vitals-core/test_publish.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_PUBLISH_H
#define VIGIL_CORE_PUBLISH_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"
#include "jitter.h"

#define PUB_RING      1024u                 /* power of two, > 2 batches    */
#define PUB_RETRIES   64                    /* reader gives up after this   */

typedef struct pub {
    _Atomic uint32_t   gen;                 /* seqlock generation           */
    vigil_core_state_t st;

    _Atomic uint64_t   head;                /* last tick written, 0 = none  */
    _Atomic int32_t    ecg[PUB_RING];

    _Atomic uint32_t   hist[VIGIL_HIST_BUCKETS];
    _Atomic uint32_t   hist_max_us;
} pub_t;

static inline void pub_init(pub_t *p)
{
    atomic_init(&p->gen, 0);
    memset(&p->st, 0, sizeof p->st);
    atomic_init(&p->head, 0);
    for (unsigned i = 0; i < PUB_RING; i++)
        atomic_init(&p->ecg[i], VIGIL_ECG_GAP);
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++)
        atomic_init(&p->hist[i], 0);
    atomic_init(&p->hist_max_us, 0);
}

/* ---- writer side (critical loop only) ------------------------------- */

/* ECG value of tick `seq` (seq >= 1, consecutive). */
static inline void pub_push_ecg(pub_t *p, uint64_t seq, int32_t uv)
{
    atomic_store_explicit(&p->ecg[seq % PUB_RING], uv, memory_order_relaxed);
    atomic_store_explicit(&p->head, seq, memory_order_release);
}

/* Lateness of one tick, into the histogram. Single writer: a plain
 * load + store is enough, no read-modify-write instruction needed. */
static inline void pub_hist_add(pub_t *p, uint64_t late_ns)
{
    _Atomic uint32_t *b = &p->hist[hist_bucket(late_ns)];
    atomic_store_explicit(b, atomic_load_explicit(b, memory_order_relaxed) + 1,
                          memory_order_relaxed);
    uint64_t us = late_ns / 1000u;
    if (us > atomic_load_explicit(&p->hist_max_us, memory_order_relaxed))
        atomic_store_explicit(&p->hist_max_us, us > UINT32_MAX ? UINT32_MAX : (uint32_t)us,
                              memory_order_relaxed);
}

static inline void pub_write_state(pub_t *p, const vigil_core_state_t *st)
{
    uint32_t g = atomic_load_explicit(&p->gen, memory_order_relaxed);
    atomic_store_explicit(&p->gen, g + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(&p->st, st, sizeof *st);
    atomic_store_explicit(&p->gen, g + 2, memory_order_release);
}

/* ---- reader side (any lower-priority thread) ------------------------ */

/* Copy a consistent snapshot. Returns 0, or -1 if the writer kept
 * changing it (cannot happen unless the reader is starved for > 4 ms
 * PUB_RETRIES times in a row). */
static inline int pub_read_state(pub_t *p, vigil_core_state_t *out)
{
    for (int i = 0; i < PUB_RETRIES; i++) {
        uint32_t g1 = atomic_load_explicit(&p->gen, memory_order_acquire);
        if (g1 & 1u)
            continue;
        memcpy(out, &p->st, sizeof *out);
        atomic_thread_fence(memory_order_acquire);
        uint32_t g2 = atomic_load_explicit(&p->gen, memory_order_relaxed);
        if (g1 == g2)
            return 0;
    }
    return -1;
}

/*
 * Copy the ECG of ticks after `after` (all of the last `max` if after is 0
 * or too old) into out[]. Returns the number of samples; *first gets the
 * tick of out[0], *dropped the number of wanted samples that were already
 * overwritten.
 */
static inline uint32_t pub_read_ecg(pub_t *p, uint64_t after, uint32_t max,
                                    int32_t *out, uint64_t *first, uint32_t *dropped)
{
    *dropped = 0;
    if (max > VIGIL_ECG_BATCH_MAX)
        max = VIGIL_ECG_BATCH_MAX;
    uint64_t head = atomic_load_explicit(&p->head, memory_order_acquire);
    if (head == 0 || max == 0 || after >= head) {
        *first = head + 1;
        return 0;
    }

    uint64_t from = after + 1;
    if (after == 0 || head - after > max) {
        uint64_t newest = head - max + 1;         /* keep the last `max`    */
        if (after != 0 && newest > from)
            *dropped += (uint32_t)(newest - from);
        from = head >= max ? newest : 1;
    }
    uint64_t oldest = head >= PUB_RING ? head - PUB_RING + 1 : 1;
    if (from < oldest) {
        *dropped += (uint32_t)(oldest - from);
        from = oldest;
    }

    uint32_t n = (uint32_t)(head - from + 1);
    for (uint32_t i = 0; i < n; i++)
        out[i] = atomic_load_explicit(&p->ecg[(from + i) % PUB_RING], memory_order_relaxed);

    /* Anything the writer overwrote during the copy is not trustworthy. */
    atomic_thread_fence(memory_order_acquire);
    uint64_t head2 = atomic_load_explicit(&p->head, memory_order_relaxed);
    uint64_t safe  = head2 >= PUB_RING ? head2 - PUB_RING + 1 : 1;
    if (safe > from) {
        uint32_t bad = (uint32_t)(safe - from);
        if (bad > n)
            bad = n;
        memmove(out, out + bad, (n - bad) * sizeof *out);
        n -= bad;
        *dropped += bad;
        from += bad;
    }
    *first = from;
    return n;
}

/* Copy the histogram (counts since start). */
static inline void pub_read_hist(pub_t *p, vigil_core_hist_reply_t *out)
{
    out->ticks = 0;
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++) {
        out->count[i] = atomic_load_explicit(&p->hist[i], memory_order_relaxed);
        out->ticks += out->count[i];
    }
    out->bucket_us   = VIGIL_HIST_BUCKET_US;
    out->nbuckets    = VIGIL_HIST_BUCKETS;
    out->max_late_us = atomic_load_explicit(&p->hist_max_us, memory_order_relaxed);
    out->reserved    = 0;
}

#endif /* VIGIL_CORE_PUBLISH_H */
