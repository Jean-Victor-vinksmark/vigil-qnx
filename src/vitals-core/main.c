/*
 * vitals-core — the safety-critical loop.
 *
 * A QNX timer fires a pulse every 4 ms (250 Hz). On each pulse we fetch a
 * sample from sensor-rm via devctl(), then measure how late we woke up and
 * how long the work took. Every second we print the worst-case jitter and
 * the number of missed deadlines: these numbers are the core of the demo
 * ("the heart keeps beating on time, even while we break everything around
 * it").
 *
 * The loop never waits for anything but its own timer and one devctl():
 *
 *   - devctl() to sensor-rm is armed with TimerTimeout(). Known limit: that
 *     does not bound the wait if the driver is frozen as a whole (SIGSTOP),
 *     see sensor_fetch(). A dead driver is not a problem.
 *   - When sensor-rm dies, the loop does not reopen the device itself
 *     (open() and close() talk to the path manager and to the driver, and
 *     can block). It hands the dead fd to the "link" thread with a pulse
 *     and carries on, holding the last sample. The link thread reconnects
 *     as soon as guardian has restarted the driver.
 *
 * Ticks without a sample are counted in samples_lost: they are not missed
 * deadlines, the loop ran on time.
 *
 * At the end of each tick the loop publishes its state and the ECG sample
 * (publish.h: sequence lock and ring buffer, no lock the loop could wait
 * on). Two lower-priority threads read them:
 *
 *   - server: answers GET_STATE on the QNX name "vigil/core" (telemetry);
 *   - report: prints one status line per second and every alarm change on
 *     the console. printf() can block on the console driver, so it has no
 *     business in the critical loop.
 *
 * Heartbeat: every 25 ticks (100 ms) the loop itself sends a pulse to
 * guardian. Sending from the loop, rather than from a timer thread, means
 * guardian sees the heartbeats stop if the loop is really stuck. The pulse
 * is asynchronous; connecting to guardian (name_open(), which can block)
 * is done by the "guardian link" thread.
 *
 * The signal processing itself (heart rate, ...) is in core.h and the
 * headers it includes: plain C, tested on the host with `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>

#include "vigil/protocol.h"
#include "timing.h"
#include "core.h"
#include "publish.h"

#define PULSE_CODE_TICK    (_PULSE_CODE_MINAVAIL + 0)
#define PULSE_CODE_WAKE    (_PULSE_CODE_MINAVAIL + 1)
#define HB_TICKS           (VIGIL_HB_PERIOD_MS * VIGIL_SAMPLE_HZ / 1000u)   /* 25 */
#define GUARDIAN_RETRY_NS  500000000ull

#define CORE_PRIORITY      50
/* The link thread only works while the loop is blocked between two ticks.
 * Same priority as the loop (FIFO: it never preempts it), so nothing that
 * cannot starve the loop can starve the reconnection either. */
#define LINK_PRIORITY      CORE_PRIORITY

/* Console report: below the loop. printf() may block on the console. */
#define REPORT_PRIORITY    (CORE_PRIORITY - 1)
/* The vigil/core server thread runs at the priority of each client
 * (QNX priority inheritance): telemetry's requests are served at
 * telemetry's priority. Clients above this one are refused, so nobody can
 * get work done above the critical loop through this channel. */
#define SERVER_IDLE_PRIORITY  10
#define SERVER_MAX_CLIENT_PRIO (CORE_PRIORITY - 1)

/* sensor-rm answers a devctl in tens of microseconds. Past 1 ms it is hung:
 * give up on this tick's sample, the period is 4 ms. */
#define SENSOR_TIMEOUT_NS  1000000ull
#define LINK_RETRY_NS      1000000ull      /* reopen attempts while absent  */

/* Shared between the loop and the link thread. The loop only reads
 * g_sensor_fd and, on failure, swaps it for -1 and hands the dead fd over
 * in g_sensor_stale. The link thread closes the stale fd before it opens a
 * new one, so g_sensor_stale is always free when the loop needs it. */
static _Atomic int      g_sensor_fd    = -1;
static _Atomic int      g_sensor_stale = -1;
static _Atomic uint64_t g_reconnects;
static int              g_link_coid    = -1;

/* Connection to guardian for the heartbeats: opened by the guardian link
 * thread, used by the loop, handed back on failure (same scheme as the
 * sensor fd). */
static _Atomic int      g_guardian_coid  = -1;
static _Atomic int      g_guardian_stale = -1;
static int              g_glink_coid     = -1;
static _Atomic uint64_t g_hb_sent;

/* Written by the loop only, read by the server and report threads. */
static pub_t            g_pub;

static uint64_t ts_to_ns(const struct timespec *ts)
{
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts_to_ns(&ts);
}

static struct timespec ns_to_ts(uint64_t ns)
{
    struct timespec ts = {
        .tv_sec  = (time_t)(ns / 1000000000ull),
        .tv_nsec = (long)(ns % 1000000000ull),
    };
    return ts;
}

/* Fetch the latest sample. Returns EOK or an errno value. */
static int sensor_fetch(int fd, vigil_sample_t *s)
{
    /* QNX: TimerTimeout() bounds how long the *next* kernel call may stay
     * SEND- or REPLY-blocked. devctl() is a single MsgSendv() to sensor-rm,
     * so a driver that is late but alive costs us 1 ms (ETIMEDOUT).
     * Known limit: a resource manager's channel has _NTO_CHF_UNBLOCK, so on
     * timeout the kernel only sends the driver a pulse asking it to let us
     * go. A frozen driver (SIGSTOP) never reads it and holds the loop until
     * it resumes or dies: 1.5 s frozen = 381 missed ticks, measured on QNX
     * 8.0 (docs/VITALS-CORE.md section 5). */
    uint64_t timeout = SENSOR_TIMEOUT_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                 NULL, &timeout, NULL);
    return devctl(fd, DCMD_VIGIL_GET_SAMPLE, s, sizeof *s, NULL);
}

/* The loop drops a dead connection and wakes the link thread. Never blocks:
 * MsgSendPulse() is asynchronous. */
static void sensor_drop(int fd)
{
    atomic_store_explicit(&g_sensor_fd, -1, memory_order_release);
    atomic_store_explicit(&g_sensor_stale, fd, memory_order_release);
    MsgSendPulse(g_link_coid, CORE_PRIORITY, PULSE_CODE_WAKE, 0);
}

/*
 * Link thread: (re)connects to sensor-rm. Everything that can block lives
 * here, out of the critical loop.
 */
static void *link_thread(void *arg)
{
    int chid = (int)(intptr_t)arg;
    uint64_t lost_at = 0;
    int warned = 0;

    for (;;) {
        int stale = atomic_exchange_explicit(&g_sensor_stale, -1, memory_order_acquire);
        if (stale >= 0) {
            close(stale);
            lost_at = now_ns();
            fprintf(stderr, "vitals-core: sensor lost, reconnecting\n");
        }

        if (atomic_load_explicit(&g_sensor_fd, memory_order_acquire) < 0) {
            int fd = open(VIGIL_SENSOR_PATH, O_RDONLY);
            if (fd >= 0) {
                atomic_store_explicit(&g_sensor_fd, fd, memory_order_release);
                if (lost_at) {
                    uint64_t n = atomic_fetch_add(&g_reconnects, 1) + 1;
                    fprintf(stderr, "vitals-core: sensor back after %.3f ms "
                            "[reconnects=%llu]\n",
                            (double)(now_ns() - lost_at) / 1e6,
                            (unsigned long long)n);
                } else
                    fprintf(stderr, "vitals-core: connected to %s\n",
                            VIGIL_SENSOR_PATH);
                lost_at = 0;
                warned  = 0;
                continue;
            }
            if (!warned) {
                fprintf(stderr, "vitals-core: waiting for %s (%s)\n",
                        VIGIL_SENSOR_PATH, strerror(errno));
                warned = 1;
            }
            struct timespec retry = ns_to_ts(LINK_RETRY_NS);
            nanosleep(&retry, NULL);
            continue;
        }

        /* Connected: sleep until the loop reports a failure. */
        struct _pulse pulse;
        MsgReceivePulse(chid, &pulse, sizeof pulse, NULL);
    }
    return NULL;
}

/*
 * Server thread: answers VIGIL_MSG_CORE_GET_STATE and _GET_HIST on
 * "vigil/core".
 * Stateless: each request says which ECG samples the client already has.
 */
static void *server_thread(void *arg)
{
    (void)arg;
    /* QNX: name_attach() creates a channel and registers it under
     * /dev/name/local/vigil/core, so clients find it with name_open(). */
    name_attach_t *att = name_attach(NULL, VIGIL_CORE_NAME, 0);
    if (att == NULL) {
        perror("vitals-core: name_attach " VIGIL_CORE_NAME);
        return NULL;
    }
    fprintf(stderr, "vitals-core: serving %s\n", VIGIL_CORE_NAME);

    static vigil_core_state_reply_t reply;     /* only this thread uses it */
    for (;;) {
        union {
            uint16_t         type;
            struct _pulse    pulse;
            vigil_core_msg_t req;
        } msg;
        struct _msg_info info;

        rcvid_t rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1)
            continue;
        if (rcvid == 0) {                        /* pulse from the kernel */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT)
                ConnectDetach(msg.pulse.scoid);  /* a client went away     */
            continue;
        }
        if (msg.type == _IO_CONNECT) {           /* name_open() handshake  */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);             /* other I/O: not a file  */
            continue;
        }
        if (info.priority > SERVER_MAX_CLIENT_PRIO) {
            MsgError(rcvid, EPERM);
            continue;
        }
        if (info.msglen < sizeof msg.req) {
            MsgError(rcvid, EINVAL);
            continue;
        }
        if (msg.type == VIGIL_MSG_CORE_GET_HIST) {
            static vigil_core_hist_reply_t hist;
            pub_read_hist(&g_pub, &hist);
            hist.t_ns = now_ns();
            hist.pid  = (uint32_t)getpid();
            MsgReply(rcvid, EOK, &hist, sizeof hist);
            continue;
        }
        if (msg.type != VIGIL_MSG_CORE_GET_STATE) {
            MsgError(rcvid, EINVAL);
            continue;
        }
        if (pub_read_state(&g_pub, &reply.state) != 0) {
            MsgError(rcvid, EAGAIN);
            continue;
        }
        reply.ecg_count = pub_read_ecg(&g_pub, msg.req.ecg_after, msg.req.max_ecg,
                                       reply.ecg, &reply.ecg_first, &reply.ecg_dropped);
        MsgReply(rcvid, EOK, &reply, VIGIL_CORE_REPLY_SIZE(reply.ecg_count));
    }
    return NULL;
}

static const char *const alarm_names[] = {
    "ASYSTOLE", "SPO2_CRIT", "HR_LOW", "HR_HIGH", "SPO2_LOW", "SENSOR_LOST"
};

/* Report thread: console output, away from the critical loop. */
static void *report_thread(void *arg)
{
    (void)arg;
    uint32_t prev_flags = 0;
    uint64_t next_line  = 0;
    uint64_t t = now_ns();

    for (;;) {
        t += 100000000ull;                            /* every 100 ms */
        struct timespec ts = ns_to_ts(t);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);

        vigil_core_state_t st;
        if (pub_read_state(&g_pub, &st) != 0 || st.seq == 0)
            continue;

        uint32_t changed = st.alarm_flags ^ prev_flags;
        for (unsigned i = 0; i < sizeof alarm_names / sizeof alarm_names[0]; i++) {
            if (!(changed & (1u << i)))
                continue;
            printf("vitals-core: ALARM %-11s %s  (hr=%u spo2=%u.%u%%)\n", alarm_names[i],
                   (st.alarm_flags & (1u << i)) ? "RAISED " : "cleared",
                   st.hr_bpm, st.spo2_x10 / 10, st.spo2_x10 % 10);
        }
        prev_flags = st.alarm_flags;

        if (st.t_ns >= next_line) {
            next_line = st.t_ns + 1000000000ull;
            printf("vitals-core: hr=%3u bpm  spo2=%u.%u%%  alarm=%-6s  "
                   "worst_jitter=%5u us  exec=%4u us  missed=%llu  lost=%llu  "
                   "reconnects=%llu  hb=%llu\n",
                   st.hr_bpm, st.spo2_x10 / 10, st.spo2_x10 % 10,
                   alarms_level_name(st.alarm), st.worst_jitter_us, st.worst_exec_us,
                   (unsigned long long)st.missed_total,
                   (unsigned long long)st.samples_lost,
                   (unsigned long long)st.sensor_reconnects,
                   (unsigned long long)atomic_load(&g_hb_sent));
        }
        fflush(stdout);
    }
    return NULL;
}

/* Everything the loop knows, for the readers. */
static void build_state(vigil_core_state_t *st, uint64_t seq, uint64_t t_ns,
                        const tick_timing_t *tt, const core_t *c, int fresh)
{
    st->seq               = seq;
    st->t_ns              = t_ns;
    st->missed_total      = tt->missed;
    st->samples_lost      = c->samples_lost;
    st->sensor_reconnects = atomic_load_explicit(&g_reconnects, memory_order_relaxed);
    st->beats             = c->rpeak.beats;
    st->worst_jitter_us   = tt->last_late_ns / 1000u;
    st->max_jitter_us     = tt->max_late_ns / 1000u;
    st->worst_exec_us     = tt->last_exec_ns / 1000u;
    st->alarm_flags       = c->alarms.flags;
    st->ecg_uv            = c->last.ecg_uv;
    st->last_rr_ms        = c->last_rr_ms;
    st->hr_bpm            = c->hr_bpm;
    st->spo2_x10          = c->last.spo2_x10;
    st->resp_rpm          = c->last.resp_rpm;
    st->sys_mmhg          = c->last.sys_mmhg;
    st->dia_mmhg          = c->last.dia_mmhg;
    st->alarm             = c->alarms.level;
    st->sensor_ok         = (uint8_t)(fresh != 0);
}

/*
 * Guardian link thread: keeps a connection to "vigil/guardian" for the
 * loop's heartbeats. name_open() and name_close() talk to guardian and
 * can block (guardian hung or restarting): that must happen here, never in
 * the loop. Without guardian (vitals-core run by hand) it just retries
 * every 500 ms; the loop does not care.
 */
static void *guardian_link_thread(void *arg)
{
    int chid = (int)(intptr_t)arg;
    int warned = 0;

    for (;;) {
        int stale = atomic_exchange_explicit(&g_guardian_stale, -1, memory_order_acquire);
        if (stale >= 0) {
            name_close(stale);
            fprintf(stderr, "vitals-core: lost guardian, reconnecting\n");
        }

        if (atomic_load_explicit(&g_guardian_coid, memory_order_acquire) < 0) {
            int coid = name_open(VIGIL_GUARDIAN_NAME, 0);
            if (coid >= 0) {
                atomic_store_explicit(&g_guardian_coid, coid, memory_order_release);
                fprintf(stderr, "vitals-core: heartbeats to %s every %u ms\n",
                        VIGIL_GUARDIAN_NAME, VIGIL_HB_PERIOD_MS);
                warned = 0;
                continue;
            }
            if (!warned) {
                fprintf(stderr, "vitals-core: no %s yet (%s), no heartbeats\n",
                        VIGIL_GUARDIAN_NAME, strerror(errno));
                warned = 1;
            }
            struct timespec retry = ns_to_ts(GUARDIAN_RETRY_NS);
            nanosleep(&retry, NULL);
            continue;
        }

        struct _pulse pulse;                  /* wait for the loop to report */
        MsgReceivePulse(chid, &pulse, sizeof pulse, NULL);
    }
    return NULL;
}

/* Called by the loop every HB_TICKS. Never blocks. */
static void heartbeat(int pid)
{
    int coid = atomic_load_explicit(&g_guardian_coid, memory_order_acquire);
    if (coid < 0)
        return;
    /* QNX: a pulse is a fixed-size, non-blocking message. If guardian is
     * gone, the call fails at once and the link thread reconnects. */
    if (MsgSendPulse(coid, CORE_PRIORITY, VIGIL_PULSE_HEARTBEAT, pid) == -1) {
        atomic_store_explicit(&g_guardian_coid, -1, memory_order_release);
        atomic_store_explicit(&g_guardian_stale, coid, memory_order_release);
        MsgSendPulse(g_glink_coid, CORE_PRIORITY, PULSE_CODE_WAKE, 0);
        return;
    }
    atomic_fetch_add_explicit(&g_hb_sent, 1, memory_order_relaxed);
}

static int start_thread(void *(*fn)(void *), void *arg, int prio)
{
    pthread_attr_t attr;
    struct sched_param sp = { .sched_priority = prio };
    pthread_t tid;

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &sp);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

int main(void)
{
    struct sched_param sp = { .sched_priority = CORE_PRIORITY };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "vitals-core: cannot set SCHED_FIFO %d\n", CORE_PRIORITY);

    /* Private channels: only this process talks to them. */
    int chid      = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid      = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    int link_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    g_link_coid   = ConnectAttach(0, 0, link_chid, _NTO_SIDE_CHANNEL, 0);
    int glink_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    g_glink_coid   = ConnectAttach(0, 0, glink_chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1 || link_chid == -1 || g_link_coid == -1
        || glink_chid == -1 || g_glink_coid == -1) {
        perror("vitals-core: channel");
        return EXIT_FAILURE;
    }

    pub_init(&g_pub);
    int rc = start_thread(link_thread, (void *)(intptr_t)link_chid, LINK_PRIORITY);
    if (rc != EOK) {
        fprintf(stderr, "vitals-core: link thread: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    /* Not fatal: without them the loop still protects the patient. */
    if ((rc = start_thread(guardian_link_thread, (void *)(intptr_t)glink_chid,
                           LINK_PRIORITY)) != EOK)
        fprintf(stderr, "vitals-core: guardian link thread: %s\n", strerror(rc));
    if ((rc = start_thread(server_thread, NULL, SERVER_IDLE_PRIORITY)) != EOK)
        fprintf(stderr, "vitals-core: server thread: %s\n", strerror(rc));
    if ((rc = start_thread(report_thread, NULL, REPORT_PRIORITY)) != EOK)
        fprintf(stderr, "vitals-core: report thread: %s\n", strerror(rc));

    struct _clockperiod cp;
    if (ClockPeriod(CLOCK_REALTIME, NULL, &cp, 0) == 0)
        fprintf(stderr, "vitals-core: system clock period %u us, loop period %llu us\n",
                cp.nsec / 1000, (unsigned long long)(VIGIL_PERIOD_NS / 1000));

    /* QNX: the timer delivers a pulse to our channel every period. The
     * pulse carries the loop's priority, so the kernel wakes us at 50. */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, CORE_PRIORITY, PULSE_CODE_TICK, 0);

    timer_t timer;
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) {
        perror("vitals-core: timer_create");
        return EXIT_FAILURE;
    }
    /* sensor-rm serves one sample per 4 ms slot of CLOCK_MONOTONIC. Tick in
     * the middle of each slot, so up to 2 ms of jitter either way still
     * reads each sample exactly once. */
    uint64_t first = (now_ns() / VIGIL_PERIOD_NS + 1) * VIGIL_PERIOD_NS
                   + VIGIL_PERIOD_NS / 2;
    struct itimerspec its = {
        .it_value    = ns_to_ts(first),
        .it_interval = ns_to_ts(VIGIL_PERIOD_NS),
    };
    if (timer_settime(timer, TIMER_ABSTIME, &its, NULL) == -1) {
        perror("vitals-core: timer_settime");
        return EXIT_FAILURE;
    }

    tick_timing_t tt;
    core_t core;
    vigil_core_state_t st;
    tt_init(&tt, VIGIL_PERIOD_NS, VIGIL_SAMPLE_HZ);
    core_init(&core);
    memset(&st, 0, sizeof st);
    int pid = getpid();
    st.pid = (uint32_t)pid;
    uint64_t seq = 0;
    unsigned hb_ticks = 0;

    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(chid, &pulse, sizeof pulse, NULL) == -1)
            continue;
        if (pulse.code != PULSE_CODE_TICK)
            continue;

        uint64_t wake = now_ns();
        int over = timer_getoverrun(timer);
        pub_hist_add(&g_pub, tt_wake(&tt, wake, over > 0 ? (uint64_t)over : 0));

        vigil_sample_t s;
        const vigil_sample_t *got = NULL;
        int fd = atomic_load_explicit(&g_sensor_fd, memory_order_acquire);
        if (fd >= 0) {
            if (sensor_fetch(fd, &s) == EOK)
                got = &s;
            else
                sensor_drop(fd);   /* dead or hung: the link thread takes over */
        }
        core_tick(&core, got);

        /* Publish: one ECG value per tick (a gap or a repeated sample is
         * marked), then the snapshot. Neither can block. */
        seq++;
        pub_push_ecg(&g_pub, seq, core_ecg(&core));
        build_state(&st, seq, wake, &tt, &core, got != NULL);
        pub_write_state(&g_pub, &st);

        if (++hb_ticks >= HB_TICKS) {
            hb_ticks = 0;
            heartbeat(pid);
        }

        tt_done(&tt, wake, now_ns());
    }
}
