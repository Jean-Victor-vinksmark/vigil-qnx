/*
 * telemetry — bridge between the QNX target and the host dashboard (W4).
 *
 *   vitals-core --GET_STATE, 20 Hz--> +-----------+
 *   guardian ----EVENT_RESTART------> | telemetry | --TCP 7070, JSON lines--> host
 *   anomaly -----EVENT_ANOMALY------> +-----------+
 *
 * The line format is docs/ARCHITECTURE.md §3.3.
 *
 * Two threads:
 *   - main loop, every 50 ms: streams the events that arrived, asks
 *     "vigil/core" for its state and the new ECG samples, and serves the
 *     TCP clients until the next round. It never waits for anyone more
 *     than a few ms;
 *   - event thread: the "vigil/telemetry" server. Copies, replies, done.
 *
 * telemetry is not critical: it can be killed at any time. Nobody waits
 * for it, and a client that connects first gets the last restarts and the
 * last 2 s of ECG, so a restart of telemetry shows on the dashboard and
 * leaves no hole in the trace.
 *
 * Usage: telemetry [-v]      -v: also print every line on the console
 *
 * On Linux (make host) there is no vitals-core to ask: the TCP server runs
 * and reports {"type":"link","core":false}.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"
#include "vigil/heartbeat.h"
#include "evqueue.h"
#include "json.h"
#include "recent.h"
#include "stream.h"

/* Above the demo's CPU hog (20), so the dashboard stays live while the CPU
 * is flooded; far below the critical loop (50). See docs/PRIORITIES.md. */
#define TELEMETRY_PRIORITY 30

#define POLL_NS            50000000ull     /* 20 Hz                          */
#define HIST_NS            1000000000ull   /* jitter histogram: 1 Hz         */
#define RETRY_NS           500000000ull    /* listen() or name_attach() failed */
#define CORE_TIMEOUT_NS    5000000ull      /* longest wait for vigil/core    */
#define LINK_LOST_POLLS    3               /* unanswered polls before link:false */

static stream_t  g_stream;
static evqueue_t g_events = EVQUEUE_INITIALIZER;
static int       g_verbose;

/* Last anomaly line. anomaly speaks only when the rhythm changes, so a
 * client that connects later needs it to know the current rhythm. */
static char   g_anomaly[512];
static size_t g_anomaly_len;

static recent_t g_restarts;                /* same for the last restarts */

static uint64_t g_last_tick;               /* newest ECG tick streamed */
static int      g_have_hist;               /* a previous histogram to compare with */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void emit(const char *line, size_t len)
{
    if (g_verbose && len)
        fwrite(line, 1, len, stdout);
    stream_broadcast(&g_stream, line, len);
}

/* ------------------------------------------------------------------ */
/* vitals-core: state, ECG, jitter histogram (#20)                     */
/* ------------------------------------------------------------------ */

#ifdef __QNX__
#include <sys/dispatch.h>
#include <sys/neutrino.h>

static int g_core = -1;                    /* connection to vigil/core */

/* One request to vigil/core. 0, or -1 if there is no answer this time. */
static int core_ask(const vigil_core_msg_t *req, void *reply, size_t size)
{
    if (g_core == -1 && (g_core = name_open(VIGIL_CORE_NAME, 0)) == -1)
        return -1;

    /* The server works at our priority for this request (QNX priority
     * inheritance), so asking never delays the loop. TimerTimeout() bounds
     * the wait. One exception: while vitals-core is frozen as a whole, its
     * channel (_NTO_CHF_UNBLOCK, see event_channel()) holds us until
     * guardian kills it; there is no state to show in the meantime. */
    uint64_t timeout = CORE_TIMEOUT_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                 NULL, &timeout, NULL);
    if (MsgSend(g_core, req, sizeof *req, reply, size) != -1)
        return 0;

    /* Late, or no tick published yet: the connection is still good. Keep
     * it: name_open() on a hung process would block with no bound. */
    if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
        return -1;
    name_close(g_core);                    /* it died: reopen next time */
    g_core = -1;
    return -1;
}
#else
static int core_ask(const vigil_core_msg_t *req, void *reply, size_t size)
{
    (void)req; (void)reply; (void)size;
    return -1;
}
#endif

/* Streams the state and every ECG sample since the previous call. */
static int poll_core(char *line)
{
    static vigil_core_state_reply_t r;
    static uint32_t pid;

    vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_STATE,
                             .max_ecg = VIGIL_ECG_BATCH_MAX, .ecg_after = g_last_tick };
    if (core_ask(&req, &r, sizeof r) != 0)
        return -1;
    if (r.state.pid != pid || r.state.seq < g_last_tick) {
        /* First answer, or vitals-core restarted: its ticks start again at
         * 1, so ask again for all it has (up to 2 s). The second test is
         * for a new vitals-core that got the pid of the dead one. */
        pid = r.state.pid;
        g_last_tick = req.ecg_after = 0;
        g_have_hist = 0;
        if (core_ask(&req, &r, sizeof r) != 0)
            return -1;
    }
    if (r.state.seq == 0)
        return -1;                         /* started, no tick yet */
    if (r.ecg_count)
        g_last_tick = r.ecg_first + r.ecg_count - 1;
    emit(line, json_core(line, JSON_LINE_MAX, &r));
    return 0;
}

/* One client only: the last 2 s of ECG that were already streamed. */
static void send_backlog(stream_client_t *c, char *line)
{
    static vigil_core_state_reply_t r;
    vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_STATE, .max_ecg = VIGIL_ECG_BATCH_MAX,
                             .ecg_after = g_last_tick > VIGIL_ECG_BATCH_MAX
                                              ? g_last_tick - VIGIL_ECG_BATCH_MAX : 0 };
    if (g_last_tick == 0 || core_ask(&req, &r, sizeof r) != 0)
        return;
    /* Newer ticks go to everybody in the next round: stop before them. */
    if (r.ecg_count == 0 || r.ecg_first > g_last_tick)
        return;
    uint64_t n = g_last_tick - r.ecg_first + 1;
    if (r.ecg_count > n)
        r.ecg_count = (uint32_t)n;
    stream_send(&g_stream, c, line, json_core(line, JSON_LINE_MAX, &r));
}

/* Streams the jitter histogram since the previous call. */
static void poll_hist(char *line)
{
    static vigil_core_hist_reply_t h[2];   /* previous and current reply */
    static int cur;

    vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_HIST };
    if (core_ask(&req, &h[cur], sizeof h[cur]) != 0)
        return;
    const vigil_core_hist_reply_t *prev = &h[!cur];
    if (g_have_hist && prev->pid == h[cur].pid)
        emit(line, json_hist(line, JSON_LINE_MAX, prev, &h[cur]));
    g_have_hist = 1;
    cur = !cur;
}

/* ------------------------------------------------------------------ */
/* Events from guardian and anomaly (#21)                              */
/* ------------------------------------------------------------------ */

#ifdef __QNX__
/*
 * Registers "vigil/telemetry" on a channel of our own.
 *
 * QNX: the channel name_attach() creates by itself has _NTO_CHF_UNBLOCK.
 * With that flag, when a client's TimerTimeout() expires, the kernel only
 * sends the server a pulse asking it to let the client go. A frozen server
 * (SIGSTOP, every thread stuck) never reads it, and the client stays
 * REPLY-blocked whatever its timeout. Without the flag the kernel frees the
 * client itself: guardian and anomaly wait 1 ms, even if we are frozen.
 */
static name_attach_t *event_channel(void)
{
    int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT);
    if (chid == -1)
        return NULL;
    dispatch_t *dpp = dispatch_create_channel(chid, 0);
    name_attach_t *att = dpp ? name_attach(dpp, VIGIL_TELEMETRY_NAME, 0) : NULL;
    if (att == NULL) {
        int e = errno;
        if (dpp)
            dispatch_destroy(dpp);
        ChannelDestroy(chid);
        errno = e;
    }
    return att;
}

/*
 * The "vigil/telemetry" server. Between MsgReceive() and the next one this
 * thread runs at the sender's priority (guardian: 49, just below the critical
 * loop), so it only copies and replies. See evqueue.h.
 */
static void *event_thread(void *arg)
{
    (void)arg;
    name_attach_t *att;
    while ((att = event_channel()) == NULL) {
        perror("telemetry: name_attach " VIGIL_TELEMETRY_NAME);
        struct timespec retry = { 0, (long)RETRY_NS };
        nanosleep(&retry, NULL);
    }
    fprintf(stderr, "telemetry: serving %s\n", VIGIL_TELEMETRY_NAME);

    for (;;) {
        union {
            uint16_t      type;
            struct _pulse pulse;
            event_t       ev;
        } msg;
        struct _msg_info info;

        rcvid_t rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1)
            continue;
        if (rcvid == 0) {                          /* pulse from the kernel */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT)
                ConnectDetach(msg.pulse.scoid);    /* a sender went away    */
            continue;
        }
        if (msg.type == _IO_CONNECT) {             /* name_open() handshake */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }

        size_t want = msg.type == VIGIL_MSG_EVENT_RESTART ? sizeof msg.ev.restart
                    : msg.type == VIGIL_MSG_EVENT_ANOMALY ? sizeof msg.ev.anomaly
                    : 0;
        if (want == 0)
            MsgError(rcvid, ENOSYS);
        else if ((size_t)info.msglen < want)
            MsgError(rcvid, EINVAL);
        else if (!evq_push(&g_events, &msg.ev))
            MsgError(rcvid, EAGAIN);
        else
            MsgReply(rcvid, EOK, NULL, 0);
    }
    return NULL;
}
#endif

static void stream_events(char *line)
{
    event_t ev;
    while (evq_pop(&g_events, &ev)) {
        if (ev.type == VIGIL_MSG_EVENT_RESTART) {
            recent_add(&g_restarts, &ev.restart);
            emit(line, json_restart(line, JSON_LINE_MAX, &ev.restart));
        } else {
            g_anomaly_len = json_anomaly(g_anomaly, sizeof g_anomaly, &ev.anomaly);
            emit(g_anomaly, g_anomaly_len);
        }
    }
}

/* ------------------------------------------------------------------ */

/* Accepts the waiting connections and tells each one where we are. */
static void welcome(char *line, int core_up)
{
    stream_client_t *c;
    while ((c = stream_accept(&g_stream)) != NULL) {
        uint64_t t = now_ns();
        stream_send(&g_stream, c, line, json_hello(line, JSON_LINE_MAX, t));
        stream_send(&g_stream, c, line, json_link(line, JSON_LINE_MAX, t, core_up));
        stream_send(&g_stream, c, g_anomaly, g_anomaly_len);
        for (unsigned i = 0; i < g_restarts.count; i++)
            stream_send(&g_stream, c, line,
                        json_restart(line, JSON_LINE_MAX, recent_get(&g_restarts, i)));
        send_backlog(c, line);
    }
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "v")) != -1) {
        if (opt != 'v') {
            fprintf(stderr, "usage: %s [-v]\n", argv[0]);
            return EXIT_FAILURE;
        }
        g_verbose = 1;
    }
    signal(SIGPIPE, SIG_IGN);              /* a client that leaves is not fatal */
    stream_init(&g_stream);

    struct sched_param sp = { .sched_priority = TELEMETRY_PRIORITY };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0)
        fprintf(stderr, "telemetry: cannot set SCHED_FIFO %d (%s)\n", TELEMETRY_PRIORITY,
                strerror(rc));

#ifdef __QNX__
    pthread_t tid;                         /* inherits our priority */
    rc = pthread_create(&tid, NULL, event_thread, NULL);
    if (rc != 0) {
        /* Without it the dashboard would look fine and show no restart and
         * no AI result, ever. Better to die: guardian starts us again. */
        fprintf(stderr, "telemetry: no event thread (%s)\n", strerror(rc));
        return EXIT_FAILURE;
    }
#endif

    static char line[JSON_LINE_MAX];
    int core_up = 0, unanswered = 0, warned = 0;
    uint64_t next = now_ns(), next_hist = next, next_listen = next;
    if (vigil_hb_start("telemetry") != 0)
        return EXIT_FAILURE;

    for (;;) {
        vigil_hb_alive();
        uint64_t t = now_ns();
        if (g_stream.listen_fd == -1 && t >= next_listen) {
            if (stream_listen(&g_stream, VIGIL_TELEMETRY_PORT) == 0) {
                fprintf(stderr, "telemetry: listening on TCP %d\n", VIGIL_TELEMETRY_PORT);
            } else {
                if (!warned)
                    fprintf(stderr, "telemetry: TCP %d: %s, will retry\n",
                            VIGIL_TELEMETRY_PORT, strerror(errno));
                warned = 1;
                next_listen = t + RETRY_NS;
            }
        }

        stream_events(line);

        if (poll_core(line) == 0) {
            unanswered = 0;
            if (!core_up) {
                core_up = 1;
                fprintf(stderr, "telemetry: connected to %s\n", VIGIL_CORE_NAME);
                emit(line, json_link(line, sizeof line, t, 1));
            }
            if (t >= next_hist) {
                poll_hist(line);
                next_hist = t + HIST_NS;
            }
        } else if (++unanswered == LINK_LOST_POLLS && core_up) {
            core_up = 0;
            fprintf(stderr, "telemetry: no answer from %s\n", VIGIL_CORE_NAME);
            emit(line, json_link(line, sizeof line, t, 0));
        }
        if (g_verbose)
            fflush(stdout);

        /* Serve the sockets until the next round. If we are late (starved
         * by something above us), skip the missed rounds: the next
         * GET_STATE brings all their ECG samples. */
        next += POLL_NS;
        t = now_ns();
        if (next < t)
            next = t;
        do {
            if (stream_wait(&g_stream, (int)((next - t + 999999u) / 1000000u)))
                welcome(line, core_up);
            t = now_ns();
        } while (t < next);
    }
}
