/*
 * core-probe — test client for vitals-core's "vigil/core" server (QNX).
 *
 *   core-probe                 poll GET_STATE at 20 Hz like telemetry, check
 *                              that the ECG arrives without holes, print one
 *                              line per second
 *   core-probe -s              spam GET_STATE as fast as possible (the loop's
 *                              `missed` and jitter must not move)
 *   core-probe -t <seconds>    stop after that long (default: forever)
 *   core-probe -p <prio>       run at this SCHED_FIFO priority (default 10)
 *   core-probe -H <seconds> [-l label] > file.csv
 *                              record the loop's jitter histogram over that
 *                              many seconds and print it as CSV (for
 *                              tools/jitter-plot.py)
 *
 * Survives a restart of vitals-core: it reconnects and starts over when the
 * pid in the state changes.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "vigil/protocol.h"
#include "../src/vitals-core/jitter.h"

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [-s] [-t seconds] [-p priority]\n"
                    "       %s -H seconds [-l label] > histogram.csv\n", argv0, argv0);
    exit(EXIT_FAILURE);
}

static int get_hist(int coid, vigil_core_hist_reply_t *h)
{
    vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_HIST };
    if (MsgSend(coid, &req, sizeof req, h, sizeof *h) == -1) {
        fprintf(stderr, "core-probe: GET_HIST: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* -H: histogram of the loop's lateness over `secs` seconds, as CSV. */
static int record_hist(double secs, const char *label)
{
    int coid = name_open(VIGIL_CORE_NAME, 0);
    if (coid == -1) {
        fprintf(stderr, "core-probe: %s: %s\n", VIGIL_CORE_NAME, strerror(errno));
        return EXIT_FAILURE;
    }
    static vigil_core_hist_reply_t a, b;
    if (get_hist(coid, &a) != 0)
        return EXIT_FAILURE;
    fprintf(stderr, "core-probe: recording the jitter histogram for %.0f s...\n", secs);
    struct timespec d = { (time_t)secs, (long)((secs - (double)(time_t)secs) * 1e9) };
    nanosleep(&d, NULL);
    if (get_hist(coid, &b) != 0)
        return EXIT_FAILURE;
    if (a.pid != b.pid) {
        fprintf(stderr, "core-probe: vitals-core restarted during the recording\n");
        return EXIT_FAILURE;
    }

    static uint32_t diff[VIGIL_HIST_BUCKETS];
    uint64_t total = 0;
    uint32_t max_us = 0;
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++) {
        diff[i] = b.count[i] - a.count[i];
        total += diff[i];
        if (diff[i])
            max_us = (i + 1) * VIGIL_HIST_BUCKET_US;   /* upper edge of the bucket */
    }
    hist_write_csv(stdout, diff, "qnx", label, (double)(b.t_ns - a.t_ns) / 1e9, max_us);
    fprintf(stderr, "core-probe: %llu ticks, p50 <= %u us, p99 <= %u us, p99.9 <= %u us, "
            "max < %u us\n", (unsigned long long)total,
            hist_percentile_us(diff, total, 500), hist_percentile_us(diff, total, 990),
            hist_percentile_us(diff, total, 999), max_us);
    name_close(coid);
    return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    int spam = 0, prio = 10, opt;
    double secs = 0, hist_secs = 0;
    const char *label = "qnx";
    while ((opt = getopt(argc, argv, "st:p:H:l:h")) != -1) {
        switch (opt) {
        case 's': spam = 1; break;
        case 't': secs = atof(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 'H': hist_secs = atof(optarg); break;
        case 'l': label = optarg; break;
        default:  usage(argv[0]);
        }
    }
    if (hist_secs > 0)
        return record_hist(hist_secs, label);

    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "core-probe: cannot set SCHED_FIFO %d\n", prio);

    static vigil_core_state_reply_t r;
    vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_STATE,
                             .max_ecg = VIGIL_ECG_BATCH_MAX };
    int coid = -1;
    uint32_t pid = 0;
    uint64_t start = now_ns(), next_poll = start, next_line = start + 1000000000ull;

    /* totals, and per-second counters */
    uint64_t requests = 0, samples = 0, gaps = 0, holes = 0, dropped = 0, refused = 0;
    uint64_t req_s = 0, samples_s = 0;

    for (;;) {
        uint64_t t = now_ns();
        if (secs > 0 && t - start >= (uint64_t)(secs * 1e9))
            break;

        if (coid == -1) {
            coid = name_open(VIGIL_CORE_NAME, 0);
            if (coid == -1) {
                fprintf(stderr, "core-probe: %s: %s, retrying\n", VIGIL_CORE_NAME,
                        strerror(errno));
                sleep(1);
                continue;
            }
        }

        if (!spam) {                                   /* 20 Hz, like telemetry */
            next_poll += 50000000ull;
            if (next_poll > t) {
                struct timespec ts = { (time_t)(next_poll / 1000000000ull),
                                       (long)(next_poll % 1000000000ull) };
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
            }
        }

        long n = MsgSend(coid, &req, sizeof req, &r, sizeof r);
        if (n == -1) {
            if (errno == EPERM) {
                refused++;
                fprintf(stderr, "core-probe: refused (priority %d is above the limit)\n", prio);
                return EXIT_FAILURE;
            }
            fprintf(stderr, "core-probe: MsgSend: %s, reconnecting\n", strerror(errno));
            name_close(coid);
            coid = -1;
            continue;
        }
        requests++;
        req_s++;

        if (r.state.pid != pid) {                      /* first reply or restart */
            if (pid)
                printf("core-probe: vitals-core restarted (pid %u -> %u)\n", pid, r.state.pid);
            pid = r.state.pid;
            req.ecg_after = 0;
        } else if (req.ecg_after && r.ecg_count && r.ecg_first != req.ecg_after + 1) {
            holes++;                                   /* we missed samples */
        }
        dropped += r.ecg_dropped;
        for (uint32_t i = 0; i < r.ecg_count; i++)
            gaps += r.ecg[i] == VIGIL_ECG_GAP;
        samples   += r.ecg_count;
        samples_s += r.ecg_count;
        if (r.ecg_count)
            req.ecg_after = r.ecg_first + r.ecg_count - 1;

        if (now_ns() >= next_line) {
            next_line += 1000000000ull;
            const vigil_core_state_t *s = &r.state;
            printf("core-probe: %6llu req/s  %4llu ecg/s  seq=%llu  hr=%u  alarm=%u  "
                   "jitter=%u us  missed=%llu  lost=%llu  | holes=%llu dropped=%llu\n",
                   (unsigned long long)req_s, (unsigned long long)samples_s,
                   (unsigned long long)s->seq, s->hr_bpm, s->alarm, s->worst_jitter_us,
                   (unsigned long long)s->missed_total, (unsigned long long)s->samples_lost,
                   (unsigned long long)holes, (unsigned long long)dropped);
            fflush(stdout);
            req_s = samples_s = 0;
        }
    }

    printf("core-probe: %llu requests, %llu ECG samples (%llu gap markers), "
           "%llu holes, %llu dropped, %llu refused\n",
           (unsigned long long)requests, (unsigned long long)samples,
           (unsigned long long)gaps, (unsigned long long)holes,
           (unsigned long long)dropped, (unsigned long long)refused);
    return holes || dropped ? EXIT_FAILURE : EXIT_SUCCESS;
}
