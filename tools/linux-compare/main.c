/*
 * linux-compare — the vitals-core loop on stock Linux, for the QNX vs
 * Linux jitter comparison (issue #44, demo video at 2:10).
 *
 * Same period (4 ms), same per-tick work (R-peak detection and alarms from
 * src/vitals-core/core.h on a synthetic ECG), same timing bookkeeping
 * (timing.h) and the same 10 us buckets (jitter.h), so the CSV lines up
 * with `core-probe -H` on QNX. Only the wake-up mechanism differs:
 * clock_nanosleep(TIMER_ABSTIME) under SCHED_FIFO, the usual way to write
 * a periodic real-time loop on Linux.
 *
 *   sudo ./build/host/linux-compare -t 60 -l rest            > linux-rest.csv
 *   sudo ./build/host/linux-compare -t 60 -l "CPU hog" -g 4  > linux-hog.csv
 *
 *   -t <s>     duration (default 30)
 *   -l <text>  label written in the CSV (default "rest")
 *   -p <prio>  SCHED_FIFO priority of the loop (default 50, like vitals-core)
 *   -g <n>     start n CPU hogs (busy loops) for the duration
 *   -q <prio>  SCHED_FIFO priority of the hogs (default 20, like the QNX
 *              demo hog); 0 = SCHED_OTHER
 *   -m         lock memory (mlockall), as a careful RT program would
 *
 * Without the rights for SCHED_FIFO (run as root, or give CAP_SYS_NICE),
 * it says so and runs under SCHED_OTHER; the CSV header records the policy
 * actually obtained, so a chart never compares unlike with unlike silently.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"
#include "../../src/vitals-core/core.h"
#include "../../src/vitals-core/jitter.h"
#include "../../src/vitals-core/timing.h"

static _Atomic int stop;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The same kind of signal sensor-rm produces: 72 bpm, P-QRS-T. */
static int32_t synth_ecg_uv(double t)
{
    double ph = fmod(t, 60.0 / 72.0) - 0.4, mv = 0;
    mv += 0.15 * exp(-0.5 * pow((ph + 0.15) / 0.02, 2));
    mv -= 0.12 * exp(-0.5 * pow((ph + 0.017) / 0.007, 2));
    mv += 1.20 * exp(-0.5 * pow(ph / 0.008, 2));
    mv -= 0.25 * exp(-0.5 * pow((ph - 0.017) / 0.007, 2));
    mv += 0.35 * exp(-0.5 * pow((ph - 0.22) / 0.04, 2));
    return (int32_t)lrint(mv * 1000.0);
}

static void *hog(void *arg)
{
    (void)arg;
    volatile uint64_t x = 0;
    while (!atomic_load_explicit(&stop, memory_order_relaxed))
        x++;
    return NULL;
}

static int set_fifo(pthread_t t, int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    return pthread_setschedparam(t, SCHED_FIFO, &sp);
}

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [-t s] [-l label] [-p prio] [-g hogs] [-q hog_prio] [-m]\n",
            argv0);
    exit(EXIT_FAILURE);
}

int main(int argc, char **argv)
{
    double secs = 30;
    const char *label = "rest";
    int prio = 50, nhogs = 0, hog_prio = 20, lock = 0, opt;
    while ((opt = getopt(argc, argv, "t:l:p:g:q:mh")) != -1) {
        switch (opt) {
        case 't': secs = atof(optarg); break;
        case 'l': label = optarg; break;
        case 'p': prio = atoi(optarg); break;
        case 'g': nhogs = atoi(optarg); break;
        case 'q': hog_prio = atoi(optarg); break;
        case 'm': lock = 1; break;
        default:  usage(argv[0]);
        }
    }

    if (lock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        fprintf(stderr, "linux-compare: mlockall: %s\n", strerror(errno));

    const char *policy = "SCHED_FIFO";
    int rc = set_fifo(pthread_self(), prio);
    if (rc != 0) {
        fprintf(stderr, "linux-compare: cannot set SCHED_FIFO %d (%s): running as "
                "SCHED_OTHER. Run as root for a fair comparison.\n", prio, strerror(rc));
        policy = "SCHED_OTHER";
    }

    pthread_t hogs[64];
    nhogs = nhogs > 64 ? 64 : nhogs;
    for (int i = 0; i < nhogs; i++) {
        pthread_create(&hogs[i], NULL, hog, NULL);
        if (hog_prio > 0 && set_fifo(hogs[i], hog_prio) != 0 && i == 0)
            fprintf(stderr, "linux-compare: hogs stay SCHED_OTHER\n");
    }

    static uint32_t hist[VIGIL_HIST_BUCKETS];
    tick_timing_t tt;
    core_t core;
    tt_init(&tt, VIGIL_PERIOD_NS, VIGIL_SAMPLE_HZ);
    core_init(&core);

    /* Tick in the middle of each 4 ms slot, like vitals-core. */
    uint64_t start = now_ns();
    uint64_t next  = (start / VIGIL_PERIOD_NS + 1) * VIGIL_PERIOD_NS + VIGIL_PERIOD_NS / 2;
    uint64_t end   = start + (uint64_t)(secs * 1e9);
    uint64_t seq   = 0;

    while (next < end) {
        struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
            ;
        uint64_t wake = now_ns();
        uint64_t late = tt_wake(&tt, wake, 0);
        hist[hist_bucket(late)]++;

        vigil_sample_t s = { .seq = ++seq, .t_ns = next,
                             .ecg_uv = synth_ecg_uv((double)next / 1e9),
                             .spo2_x10 = 985, .resp_rpm = 16, .sys_mmhg = 120, .dia_mmhg = 80 };
        core_tick(&core, &s);
        tt_done(&tt, wake, now_ns());

        /* Next slot after the one we just served; if we overran, the slots
         * we skipped are counted by tt_wake() as missed on the next tick. */
        next += VIGIL_PERIOD_NS;
    }

    atomic_store(&stop, 1);
    for (int i = 0; i < nhogs; i++)
        pthread_join(hogs[i], NULL);

    uint32_t max_us = tt.max_late_ns / 1000u + 1;
    printf("# policy=%s loop_prio=%d hogs=%d hog_prio=%d missed=%llu hr=%u\n", policy,
           prio, nhogs, hog_prio, (unsigned long long)tt.missed, core.hr_bpm);
    hist_write_csv(stdout, hist, "linux", label, secs, max_us);

    uint64_t total = 0;
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++)
        total += hist[i];
    char p[3][16];
    const unsigned q[3] = { 500, 990, 999 };
    for (int i = 0; i < 3; i++) {
        uint32_t v = hist_percentile_us(hist, total, q[i]);
        if (v == UINT32_MAX)
            snprintf(p[i], sizeof p[i], ">= 4000");
        else
            snprintf(p[i], sizeof p[i], "<= %u", v);
    }
    fprintf(stderr, "linux-compare: %s, %llu ticks, missed=%llu, p50 %s us, p99 %s us, "
            "p99.9 %s us, max %u us (HR seen: %u bpm)\n", policy,
            (unsigned long long)total, (unsigned long long)tt.missed,
            p[0], p[1], p[2], tt.max_late_ns / 1000u, core.hr_bpm);
    return EXIT_SUCCESS;
}
