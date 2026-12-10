/*
 * anomaly — on-device arrhythmia / deterioration detection (NON-critical).
 *
 * Runs at low priority on purpose: if it hogs the CPU or crashes, the
 * safety-critical vitals-core must not notice. That isolation is the point
 * of the demo.
 *
 * It reads the sensor itself (its own devctl() connection to sensor-rm),
 * so the critical path never depends on the AI. Pipeline:
 *
 *   sensor-rm --devctl 250 Hz--> rpeak.h (R peaks, RR intervals)
 *             --> rules.h (AFib / tachy / brady, confidence) --> report
 *
 * On the host (`make host`) there is no /dev/vigil/vitals: the same
 * pipeline runs on a synthetic ECG (synth.h), e.g. `anomaly --hr 150`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"
#include "rpeak.h"
#include "rules.h"

#ifndef __QNX__
#include "synth.h"
#endif

/* Low on purpose: below every critical process (vitals-core is 50). */
#define ANOMALY_PRIORITY   10
#define REOPEN_PERIOD_MS   100
#define STALE_AFTER_S      5     /* sensor gone longer: forget the old RR */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t t_ns)
{
    struct timespec ts = {
        .tv_sec  = (time_t)(t_ns / 1000000000ull),
        .tv_nsec = (long)(t_ns % 1000000000ull),
    };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
        ;
}

/* ------------------------------------------------------------------ */
/* Input: sensor-rm on QNX, synthetic ECG on the host                  */
/* ------------------------------------------------------------------ */

typedef struct source {
#ifdef __QNX__
    int      fd;
    uint64_t next_open_ns;
    int      ever_open;
#else
    synth_t  synth;
    uint64_t seq;
#endif
} source_t;

#ifdef __QNX__

static void source_init(source_t *src, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    src->fd = -1;
    src->next_open_ns = 0;
    src->ever_open = 0;
}

/*
 * Never blocks for long: if sensor-rm is gone (killed by chaos.sh, being
 * restarted by guardian), try to reopen at most every 100 ms and report
 * "no sample" in between. O_NONBLOCK so open() does not wait on the path.
 */
static int source_read(source_t *src, vigil_sample_t *s)
{
    if (src->fd == -1) {
        uint64_t t = now_ns();
        if (t < src->next_open_ns)
            return -1;
        src->next_open_ns = t + (uint64_t)REOPEN_PERIOD_MS * 1000000u;
        src->fd = open(VIGIL_SENSOR_PATH, O_RDONLY | O_NONBLOCK);
        if (src->fd == -1)
            return -1;
        fprintf(stderr, "anomaly: %s %s\n",
                src->ever_open ? "reconnected to" : "connected to",
                VIGIL_SENSOR_PATH);
        src->ever_open = 1;
    }

    /* Typed binary read, same call as vitals-core but its own connection. */
    int rc = devctl(src->fd, DCMD_VIGIL_GET_SAMPLE, s, sizeof *s, NULL);
    if (rc != EOK) {
        fprintf(stderr, "anomaly: lost %s (%s), will reconnect\n",
                VIGIL_SENSOR_PATH, strerror(rc));
        close(src->fd);
        src->fd = -1;
        return -1;
    }
    return 0;
}

#else /* host */

static void source_init(source_t *src, int argc, char **argv)
{
    double hr = 72;
    synth_rhythm_t rh = SYNTH_NORMAL;
    double noise = 20;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--hr") && i + 1 < argc)
            hr = atof(argv[++i]);
        else if (!strcmp(argv[i], "--afib"))
            rh = SYNTH_AFIB;
        else if (!strcmp(argv[i], "--noise") && i + 1 < argc)
            noise = atof(argv[++i]);
    }
    synth_init(&src->synth, hr, rh, noise, (uint64_t)now_ns());
    src->seq = 0;
    fprintf(stderr, "anomaly: host build, synthetic ECG (%.0f bpm%s)\n",
            hr, rh == SYNTH_AFIB ? ", AFib" : "");
}

static int source_read(source_t *src, vigil_sample_t *s)
{
    /* Timestamp on the signal's own clock: Linux sleeps are not precise,
     * and real time would disagree with the fixed synthesis step. */
    memset(s, 0, sizeof *s);
    s->seq    = ++src->seq;
    s->t_ns   = src->seq * VIGIL_PERIOD_NS;
    s->ecg_uv = synth_step(&src->synth, 1.0 / VIGIL_SAMPLE_HZ);
    return 0;
}

#endif

/* ------------------------------------------------------------------ */

static void set_low_priority(void)
{
    /* SCHED_OTHER at a low priority: the AI only gets CPU the critical
     * processes (SCHED_FIFO 50-60) leave over. */
    struct sched_param sp = { .sched_priority = 0 };
#ifdef __QNX__
    sp.sched_priority = ANOMALY_PRIORITY;
#endif
    int rc = pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
    if (rc != 0)
        fprintf(stderr, "anomaly: cannot set SCHED_OTHER (%s)\n", strerror(rc));
}

int main(int argc, char **argv)
{
    set_low_priority();

    source_t src;
    source_init(&src, argc, argv);

    rpeak_t det;
    rpeak_init(&det);
    rules_t rules;
    rules_init(&rules);

    uint64_t next  = now_ns() + VIGIL_PERIOD_NS;
    uint64_t last_seq = 0, lost = 0;
    unsigned ticks = 0, missing_ticks = 0;

    for (;;) {
        sleep_until(next);
        next += VIGIL_PERIOD_NS;

        /* Non-critical: if we fell behind (CPU hog), skip ahead instead of
         * bursting to catch up. The detector handles the gap by time. */
        uint64_t t = now_ns();
        if (t > next + VIGIL_PERIOD_NS)
            next = t + VIGIL_PERIOD_NS;

        vigil_sample_t s;
        if (source_read(&src, &s) == 0 && s.seq != last_seq) {
            last_seq = s.seq;
            missing_ticks = 0;
            uint32_t rr;
            if (rpeak_feed(&det, s.t_ns, s.ecg_uv, &rr) && rr
                && rules_feed(&rules, rr)) {
                /* Report on change only (telemetry event comes with #30). */
                printf("anomaly: rhythm -> %s (confidence %.2f)\n",
                       rhythm_label(rules.state), rules.confidence);
                fflush(stdout);
            }
        } else {
            lost++;
            if (++missing_ticks == STALE_AFTER_S * VIGIL_SAMPLE_HZ)
                rules_reset(&rules);
        }

        if (++ticks == VIGIL_SAMPLE_HZ) {
            ticks = 0;
            printf("anomaly: hr=%3u bpm  rr=%4u ms  beats=%llu  lost=%llu  "
                   "%s (%.2f)  nRMSSD=%.3f CV=%.3f\n",
                   rpeak_hr_bpm(&det), (unsigned)rpeak_last_rr(&det),
                   (unsigned long long)det.beats, (unsigned long long)lost,
                   rhythm_label(rules.state), rules.confidence,
                   rules.f.nrmssd, rules.f.cv);
            fflush(stdout);
        }
    }
}
