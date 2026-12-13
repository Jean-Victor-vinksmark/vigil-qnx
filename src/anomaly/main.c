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
 *             --> rules.h (AFib / tachy / brady, confidence)
 *             --> events.h --MsgSend--> telemetry (on change only)
 *
 * AFib is decided by the v2 model (model.h, #32) by default; `--v1` falls
 * back to the v1 hand-written rules. Same features, same hysteresis.
 *
 * On the host (`make host`) there is no /dev/vigil/vitals: the same
 * pipeline runs on a synthetic ECG (synth.h), e.g. `anomaly --hr 150`.
 *
 * Fault injection, to prove the AI can never hurt the critical path (#31,
 * docs/ISOLATION.md):
 *   anomaly --crash [s]   segfault on purpose after s seconds (default 10)
 *   anomaly --spin [s]    after s seconds, burn 100 % of every CPU forever
 *   slay -s USR1 anomaly  same as --crash, on the running instance
 *   slay -s USR2 anomaly  same as --spin,  on the running instance
 * The signals matter for the demo: guardian restarts anomaly without
 * arguments, so the supervised instance is broken with a signal.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"
#include "vigil/heartbeat.h"
#include "rpeak.h"
#include "rules.h"
#include "events.h"

#ifdef __QNX__
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#else
#include "synth.h"
#endif

/* Low on purpose: below every critical process (vitals-core is 50). */
#define ANOMALY_PRIORITY   10
#define REOPEN_PERIOD_MS   100
#define STALE_AFTER_S      5     /* sensor gone longer: forget the old RR */
#define EVENT_RETRY_MS     500   /* telemetry absent: retry the last state */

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
/* Output: rhythm changes to telemetry (W5 #30)                        */
/* ------------------------------------------------------------------ */

#ifdef __QNX__

/*
 * The detector loop never talks to telemetry itself: it drops the newest
 * event in this one-slot mailbox and goes on. The event thread does the
 * name_open() / MsgSend(), which can block or fail (telemetry dead, hung,
 * restarted by guardian), without the loop ever noticing.
 *
 * Only the latest event matters: it is the current rhythm. If telemetry
 * is away, the event thread keeps it and retries every 500 ms, so the
 * dashboard shows the right state as soon as telemetry is back. An older
 * change still in the slot is simply replaced.
 */
static pthread_mutex_t       g_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t        g_ev_cond;
static vigil_event_anomaly_t g_ev_slot;
static int                   g_ev_full;

static void *event_thread(void *arg)
{
    (void)arg;
    vigil_event_anomaly_t cur;
    int unsent = 0, coid = -1, warned = 0;

    for (;;) {
        pthread_mutex_lock(&g_ev_lock);
        if (unsent && !g_ev_full) {
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_nsec += (long)EVENT_RETRY_MS * 1000000L;
            until.tv_sec  += until.tv_nsec / 1000000000L;
            until.tv_nsec %= 1000000000L;
            pthread_cond_timedwait(&g_ev_cond, &g_ev_lock, &until);
        } else {
            while (!g_ev_full)
                pthread_cond_wait(&g_ev_cond, &g_ev_lock);
        }
        if (g_ev_full) {
            cur = g_ev_slot;
            g_ev_full = 0;
            unsent = 1;
        }
        pthread_mutex_unlock(&g_ev_lock);
        if (!unsent)
            continue;

        if (coid == -1) {
            coid = name_open(VIGIL_TELEMETRY_NAME, 0);
            if (coid == -1) {
                if (!warned)
                    fprintf(stderr, "anomaly: no %s yet (%s), will retry\n",
                            VIGIL_TELEMETRY_NAME, strerror(errno));
                warned = 1;
                continue;
            }
            fprintf(stderr, "anomaly: events to %s\n", VIGIL_TELEMETRY_NAME);
            warned = 0;
        }

        /* Contract (protocol.h): at most 1 ms blocked, send and reply
         * phases included. telemetry replies as soon as it has copied. */
        uint64_t timeout = VIGIL_EVENT_TIMEOUT_NS;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                     NULL, &timeout, NULL);
        if (MsgSend(coid, &cur, sizeof cur, NULL, 0) == -1) {
            fprintf(stderr, "anomaly: event to %s failed (%s), reconnecting\n",
                    VIGIL_TELEMETRY_NAME, strerror(errno));
            name_close(coid);
            coid = -1;
            continue;                  /* keep cur, retry in 500 ms */
        }
        unsent = 0;
    }
    return NULL;
}

static void events_start(void)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_ev_cond, &ca);
    pthread_condattr_destroy(&ca);

    /* Inherits SCHED_OTHER 10 from main: as unimportant as the detector. */
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, event_thread, NULL);
    if (rc != 0)
        fprintf(stderr, "anomaly: no event thread (%s), detections stay local\n",
                strerror(rc));
}

/* Called by the loop. Never blocks for more than a mutex hand-over. */
static void event_post(const vigil_event_anomaly_t *ev)
{
    pthread_mutex_lock(&g_ev_lock);
    g_ev_slot = *ev;
    g_ev_full = 1;
    pthread_cond_signal(&g_ev_cond);
    pthread_mutex_unlock(&g_ev_lock);
}

#else /* host: no telemetry, print the line telemetry would stream */

static void events_start(void) {}

static void event_post(const vigil_event_anomaly_t *ev)
{
    char line[192];
    event_anomaly_json(ev, line, sizeof line);
    printf("anomaly: event %s\n", line);
    fflush(stdout);
}

#endif

static void report_rhythm(const rules_t *r)
{
    vigil_event_anomaly_t ev;
    event_anomaly_make(&ev, r->state, r->confidence,
                       r->state == RHYTHM_UNKNOWN ? 0 : r->f.hr_bpm, now_ns());
    event_post(&ev);
}

/* ------------------------------------------------------------------ */
/* Fault injection (#31)                                               */
/* ------------------------------------------------------------------ */

enum { FAULT_NONE = 0, FAULT_CRASH, FAULT_SPIN };
static volatile sig_atomic_t g_fault = FAULT_NONE;

static void on_fault_signal(int sig)
{
    g_fault = sig == SIGUSR1 ? FAULT_CRASH : FAULT_SPIN;
}

static void *spin_thread(void *arg)
{
    (void)arg;
    volatile uint64_t n = 0;
    for (;;)
        n++;                        /* never yields, never sleeps */
    return NULL;
}

static void do_fault(int fault)
{
    if (fault == FAULT_CRASH) {
        fprintf(stderr, "anomaly: injected fault: segfault now\n");
        fflush(NULL);
        volatile int *bad = NULL;
        *bad = 42;                  /* SIGSEGV: the kernel kills only us */
        abort();                    /* not reached */
    }

    /* Spin on every CPU so the hog cannot simply land on a free core:
     * the only thing protecting vitals-core is then its priority. */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1)
        ncpu = 1;
    fprintf(stderr, "anomaly: injected fault: infinite loop on %ld CPU(s)\n", ncpu);
    fflush(NULL);
    for (long i = 1; i < ncpu; i++) {
        pthread_t th;
        pthread_create(&th, NULL, spin_thread, NULL);  /* inherits our prio */
    }
    spin_thread(NULL);
}

/* Parse --crash/--spin [seconds]; returns the deadline in ns, 0 if none. */
static uint64_t parse_fault_args(int argc, char **argv, int *fault)
{
    *fault = FAULT_NONE;
    for (int i = 1; i < argc; i++) {
        int f = !strcmp(argv[i], "--crash") ? FAULT_CRASH
              : !strcmp(argv[i], "--spin")  ? FAULT_SPIN : FAULT_NONE;
        if (f == FAULT_NONE)
            continue;
        double secs = 10;
        if (i + 1 < argc && argv[i + 1][0] != '-')
            secs = atof(argv[++i]);
        *fault = f;
        fprintf(stderr, "anomaly: will inject %s in %.1f s\n",
                f == FAULT_CRASH ? "a segfault" : "an infinite loop", secs);
        return now_ns() + (uint64_t)(secs * 1e9);
    }
    return 0;
}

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

    int planned_fault;
    uint64_t fault_at = parse_fault_args(argc, argv, &planned_fault);
    signal(SIGUSR1, on_fault_signal);
    signal(SIGUSR2, on_fault_signal);

    source_t src;
    source_init(&src, argc, argv);

    rpeak_t det;
    rpeak_init(&det);
    rules_t rules;
    rules_init(&rules);
    rules.use_model = 1;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--v1"))
            rules.use_model = 0;
    fprintf(stderr, "anomaly: AFib detector %s\n",
            rules.use_model ? "v2 (model.h)" : "v1 (rules)");

    events_start();
    report_rhythm(&rules);          /* once at start: "Learning" */
    if (vigil_hb_start("anomaly") != 0)
        return EXIT_FAILURE;

    uint64_t next  = now_ns() + VIGIL_PERIOD_NS;
    uint64_t last_seq = 0, lost = 0;
    unsigned ticks = 0, missing_ticks = 0;

    for (;;) {
        sleep_until(next);
        next += VIGIL_PERIOD_NS;
        vigil_hb_alive();           /* stuck below = no more heartbeats */

        if (g_fault != FAULT_NONE)
            do_fault(g_fault);
        if (fault_at && now_ns() >= fault_at)
            do_fault(planned_fault);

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
                /* Report on change only. */
                printf("anomaly: rhythm -> %s (confidence %.2f)\n",
                       rhythm_label(rules.state), rules.confidence);
                fflush(stdout);
                report_rhythm(&rules);
            }
        } else {
            lost++;
            if (++missing_ticks == STALE_AFTER_S * VIGIL_SAMPLE_HZ) {
                int was_known = rules.state != RHYTHM_UNKNOWN;
                rules_reset(&rules);
                if (was_known)
                    report_rhythm(&rules);   /* back to "Learning" */
            }
        }

        if (++ticks == VIGIL_SAMPLE_HZ) {
            ticks = 0;
            printf("anomaly: hr=%3u bpm  rr=%4u ms  beats=%llu  lost=%llu  "
                   "%s (%.2f)  nRMSSD=%.3f CV=%.3f P(AFib)=%.2f\n",
                   rpeak_hr_bpm(&det), (unsigned)rpeak_last_rr(&det),
                   (unsigned long long)det.beats, (unsigned long long)lost,
                   rhythm_label(rules.state), rules.confidence,
                   rules.f.nrmssd, rules.f.cv, rules.f.af_prob);
            fflush(stdout);
        }
    }
}
