/*
 * test_publish.c — host tests for src/vitals-core/publish.h: one writer
 * hammering the state and the ECG ring, readers copying concurrently.
 * Every copy must be consistent (never half old, half new).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#include "../../src/vitals-core/publish.h"
#include "check.h"

static pub_t pub;
static _Atomic int stop;
static _Atomic uint64_t writes;

static int32_t ecg_of(uint64_t seq) { return (int32_t)(seq * 7u % 100000u); }

static void fill(vigil_core_state_t *st, uint64_t seq)
{
    memset(st, 0, sizeof *st);
    st->seq = seq;
    st->t_ns = seq * 4000000u;
    st->missed_total = seq ^ 0x5555u;
    st->samples_lost = seq + 3;
    st->beats = seq / 3;
    st->worst_jitter_us = (uint32_t)seq;
    st->ecg_uv = ecg_of(seq);
    st->hr_bpm = (uint16_t)seq;
    st->pid = (uint32_t)(seq * 13u);
}

static int consistent(const vigil_core_state_t *st)
{
    vigil_core_state_t ref;
    fill(&ref, st->seq);
    return memcmp(&ref, st, sizeof ref) == 0;
}

static void *writer(void *arg)
{
    (void)arg;
    uint64_t seq = 0;
    while (!atomic_load(&stop)) {
        seq++;
        vigil_core_state_t st;
        fill(&st, seq);
        pub_push_ecg(&pub, seq, ecg_of(seq));
        pub_write_state(&pub, &st);
    }
    atomic_store(&writes, seq);
    return NULL;
}

typedef struct { uint64_t reads, bad_state, bad_ecg, samples, fails; } rstats_t;

static void *reader(void *arg)
{
    rstats_t *r = arg;
    static _Thread_local int32_t buf[VIGIL_ECG_BATCH_MAX];
    uint64_t after = 0;
    while (!atomic_load(&stop)) {
        vigil_core_state_t st;
        if (pub_read_state(&pub, &st) != 0) {
            r->fails++;
            continue;
        }
        r->reads++;
        if (st.seq && !consistent(&st))
            r->bad_state++;

        uint64_t first;
        uint32_t dropped;
        uint32_t n = pub_read_ecg(&pub, after, VIGIL_ECG_BATCH_MAX, buf, &first, &dropped);
        for (uint32_t i = 0; i < n; i++)
            if (buf[i] != ecg_of(first + i))
                r->bad_ecg++;
        r->samples += n;
        if (n)
            after = first + n - 1;
    }
    return NULL;
}

/* Concurrency: 1 writer flat out, 2 readers. */
static void test_concurrent(void)
{
    pub_init(&pub);
    atomic_store(&stop, 0);
    pthread_t w, r1, r2;
    rstats_t s1 = { 0 }, s2 = { 0 };
    pthread_create(&w, NULL, writer, NULL);
    pthread_create(&r1, NULL, reader, &s1);
    pthread_create(&r2, NULL, reader, &s2);
    struct timespec d = { 1, 0 };
    nanosleep(&d, NULL);
    atomic_store(&stop, 1);
    pthread_join(w, NULL);
    pthread_join(r1, NULL);
    pthread_join(r2, NULL);

    rstats_t *rs[2] = { &s1, &s2 };
    for (int i = 0; i < 2; i++) {
        CHECK(rs[i]->bad_state == 0, "reader %d: %llu torn snapshots", i,
              (unsigned long long)rs[i]->bad_state);
        CHECK(rs[i]->bad_ecg == 0, "reader %d: %llu wrong ECG samples", i,
              (unsigned long long)rs[i]->bad_ecg);
        CHECK(rs[i]->reads > 1000, "reader %d: only %llu reads", i,
              (unsigned long long)rs[i]->reads);
    }
    printf("  1 s, writer flat out (%llu ticks), 2 readers: %llu + %llu snapshots, "
           "%llu + %llu ECG samples, 0 torn\n", (unsigned long long)atomic_load(&writes),
           (unsigned long long)s1.reads, (unsigned long long)s2.reads,
           (unsigned long long)s1.samples, (unsigned long long)s2.samples);
}

/* Batching rules, single-threaded. */
static void test_batches(void)
{
    static int32_t buf[VIGIL_ECG_BATCH_MAX];
    uint64_t first;
    uint32_t dropped, n;

    pub_init(&pub);
    n = pub_read_ecg(&pub, 0, 100, buf, &first, &dropped);
    CHECK(n == 0, "empty: n=%u", n);

    for (uint64_t s = 1; s <= 300; s++)
        pub_push_ecg(&pub, s, ecg_of(s));

    n = pub_read_ecg(&pub, 0, 100, buf, &first, &dropped);      /* last 100 */
    CHECK(n == 100 && first == 201 && dropped == 0, "last100: n=%u first=%llu d=%u",
          n, (unsigned long long)first, dropped);

    n = pub_read_ecg(&pub, 250, 500, buf, &first, &dropped);    /* since 250 */
    CHECK(n == 50 && first == 251 && buf[0] == ecg_of(251), "since: n=%u first=%llu",
          n, (unsigned long long)first);

    n = pub_read_ecg(&pub, 300, 500, buf, &first, &dropped);    /* up to date */
    CHECK(n == 0, "uptodate: n=%u", n);

    n = pub_read_ecg(&pub, 0, 1000, buf, &first, &dropped);     /* capped at 500 */
    CHECK(n == 300 && first == 1, "all: n=%u first=%llu", n, (unsigned long long)first);

    for (uint64_t s = 301; s <= 3000; s++)
        pub_push_ecg(&pub, s, ecg_of(s));
    /* A client that last read tick 100 is 2900 samples behind: it gets the
     * newest 500 and learns that 2400 are gone. */
    n = pub_read_ecg(&pub, 100, 500, buf, &first, &dropped);
    CHECK(n == 500 && first == 2501 && dropped == 2400, "behind: n=%u first=%llu d=%u",
          n, (unsigned long long)first, dropped);
    CHECK(buf[499] == ecg_of(3000), "last value");
    printf("  batching: last N, since tick, up to date, capped at 500, late client\n");
}

int main(void)
{
    test_batches();
    test_concurrent();
    return check_report("test_publish");
}
