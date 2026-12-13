/*
 * guardian — supervisor that keeps the system alive.
 *
 * Spawns every Vigil process at its priority (docs/PRIORITIES.md) and
 * restarts the ones that stop working, logging how long each restart took.
 * Two ways to notice:
 *
 *   - supervisor threads, one per process: waitpid() sees a process that
 *     died, at once;
 *   - watch thread: each process sends a heartbeat every 100 ms
 *     (include/vigil/heartbeat.h). Silent for 300 ms = hung (infinite loop,
 *     SIGSTOP...): kill -9, and its supervisor restarts it like any other
 *     dead process, with the cause "hang". watch.h decides when a silence
 *     has an innocent cause.
 *
 * They run at SCHED_FIFO 60, above everything they may have to kill. Two
 * more threads help them:
 *
 *   - event thread, below the critical loop: tells telemetry about each
 *     restart, for the dashboard. Nobody waits for it (outbox.h), so a dead
 *     or frozen telemetry cannot hold guardian back;
 *   - canary, at low priority: does nothing but run. When it stops running,
 *     the CPU is taken by something more important and the silence of the
 *     non-critical processes proves nothing.
 *
 * A process that keeps dying is restarted less and less often, then
 * declared FAILED (budget.h).
 *
 * TODO (team): slog2 logging.
 *
 * Usage: guardian [-r restarts] [-t hang_ms] <bin-dir>
 *   -r   restarts allowed per process in 10 s before slowing down (default
 *        5). For the chaos demo: -r 100
 *   -t   silence that means "hung", in ms (default 300); 0 turns hang
 *        detection off, e.g. to measure a process that spins for a minute
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"
#include "vigil/heartbeat.h"
#include "budget.h"
#include "outbox.h"
#include "watch.h"

extern char **environ;

/* The watch thread looks at the clock at least this often. */
#define CHECK_NS       WATCH_MS(20)
/* ... and if it could not for this long, it has missed heartbeats. */
#define SELF_LATE_NS   WATCH_MS(100)
#define CANARY_NS      WATCH_MS(50)
#define STARVED_NS     WATCH_MS(150)

/* docs/PRIORITIES.md. SCHED_OTHER has real priorities on QNX only. */
#define GUARDIAN_PRIORITY  60
#define EVENT_PRIORITY     49      /* just below the critical loop */
#ifdef __QNX__
#define LOW_PRIORITY       10
#else
#define LOW_PRIORITY       0
#endif

typedef struct child {
    const char *name;
    int         policy, priority;
    pid_t       pid;         /* -1: not running */
    int         hung;        /* killed by the watch thread: cause "hang" */
} child_t;

/* Start order matters: the sensor must exist before the core opens it. */
enum { SENSOR_RM, VITALS_CORE, ANOMALY, TELEMETRY, NCHILDREN };

/* pid, hung and the watches: shared by the supervisor and watch threads,
 * under g_lock. */
static child_t children[NCHILDREN] = {
    [SENSOR_RM]   = { "sensor-rm",   SCHED_FIFO,  52,           -1, 0 },
    [VITALS_CORE] = { "vitals-core", SCHED_FIFO,  50,           -1, 0 },
    [ANOMALY]     = { "anomaly",     SCHED_OTHER, LOW_PRIORITY, -1, 0 },
    [TELEMETRY]   = { "telemetry",   SCHED_FIFO,  30,           -1, 0 },
};
static watch_t watches[NCHILDREN] = {
    [SENSOR_RM]   = { .waits_on = -1,          .critical = 1 },
    [VITALS_CORE] = { .waits_on = SENSOR_RM,   .critical = 1 },
    [ANOMALY]     = { .waits_on = SENSOR_RM },
    [TELEMETRY]   = { .waits_on = VITALS_CORE },
};
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const char      *bin_dir = ".";
static int              g_realtime;         /* we may set priorities */
static unsigned         g_restart_limit = BUDGET_DEFAULT_LIMIT;
static uint64_t         g_hang_ns = WATCH_MS(VIGIL_HB_TIMEOUT_MS);   /* 0: off */
static _Atomic uint64_t g_canary_ns;        /* last time the canary ran */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static double ms_since(uint64_t t0)
{
    return (double)(now_ns() - t0) / 1e6;
}

/* ------------------------------------------------------------------ */
/* Heartbeats                                                          */
/* ------------------------------------------------------------------ */

#ifdef __QNX__
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

/*
 * Registers "vigil/guardian". Returns the channel, or -1 with errno.
 *
 * QNX: a channel of our own instead of the one name_attach() would create,
 * for _NTO_CHF_FIXED_PRIORITY. Without it, answering the name_open() of a
 * low-priority process would leave this thread at that priority, and a CPU
 * hog starting at that moment would blind guardian.
 */
static int hb_open(void)
{
    int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT
                             | _NTO_CHF_FIXED_PRIORITY);
    if (chid == -1)
        return -1;
    dispatch_t *dpp = dispatch_create_channel(chid, 0);
    if (dpp != NULL && name_attach(dpp, VIGIL_GUARDIAN_NAME, 0) != NULL)
        return chid;
    int e = errno;
    if (dpp != NULL)
        dispatch_destroy(dpp);
    ChannelDestroy(chid);
    errno = e;
    return -1;
}

/* Waits for one heartbeat, at most CHECK_NS. Returns the sender's pid, or
 * 0 if there was none. */
static pid_t hb_receive(int chid)
{
    union {
        uint16_t      type;
        struct _pulse pulse;
    } msg;

    uint64_t timeout = CHECK_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &timeout, NULL);
    rcvid_t rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
    if (rcvid == -1)
        return 0;                              /* ETIMEDOUT: nothing came  */
    if (rcvid != 0) {                          /* a message, not a pulse   */
        if (msg.type == _IO_CONNECT)
            MsgReply(rcvid, EOK, NULL, 0);     /* name_open() handshake    */
        else
            MsgError(rcvid, ENOSYS);
        return 0;
    }
    if (msg.pulse.code == _PULSE_CODE_DISCONNECT)
        ConnectDetach(msg.pulse.scoid);        /* a supervised process died */
    return msg.pulse.code == VIGIL_PULSE_HEARTBEAT ? (pid_t)msg.pulse.value.sival_int : 0;
}

#else /* host: datagrams, see include/vigil/heartbeat.h */
#include <sys/time.h>

static int hb_open(void)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd == -1)
        return -1;
    struct sockaddr_un a;
    socklen_t len = vigil_hb_host_addr(&a, getpid());
    struct timeval timeout = { 0, (suseconds_t)(CHECK_NS / 1000u) };
    if (bind(fd, (struct sockaddr *)&a, len) == -1
        || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == -1) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static pid_t hb_receive(int fd)
{
    int pid;
    return recv(fd, &pid, sizeof pid, 0) == (ssize_t)sizeof pid ? (pid_t)pid : 0;
}
#endif

static void *canary_thread(void *arg)
{
    (void)arg;
    struct sched_param sp = { .sched_priority = LOW_PRIORITY };
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
    const struct timespec period = { 0, (long)CANARY_NS };
    for (;;) {
        atomic_store(&g_canary_ns, now_ns());
        nanosleep(&period, NULL);
    }
    return NULL;
}

/* Receives the heartbeats and kills the processes that stopped sending
 * them. Their supervisor sees the death and does the rest. */
static void *watch_thread(void *arg)
{
    int ch = (int)(intptr_t)arg;
    uint64_t last_check = now_ns();

    for (;;) {
        pid_t from = hb_receive(ch);
        uint64_t now = now_ns();
        int self_late = now - last_check > SELF_LATE_NS;
        int starved   = now > atomic_load(&g_canary_ns) + STARVED_NS;
        last_check = now;

        const char *killed[NCHILDREN];
        double silence_ms[NCHILDREN];
        int n = 0;

        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < NCHILDREN; i++)       /* matched by pid: a late */
            if (from > 0 && children[i].pid == from)  /* pulse from a dead  */
                watch_beat(&watches[i], now);         /* one finds nobody   */
        for (int i = 0; i < NCHILDREN; i++) {
            child_t *c = &children[i];
            if (c->hung || !watch_check(watches, i, now, g_hang_ns, starved, self_late))
                continue;
            c->hung = 1;
            kill(c->pid, SIGKILL);
            killed[n] = c->name;
            silence_ms[n++] = (double)watch_silence(&watches[i], now) / 1e6;
        }
        pthread_mutex_unlock(&g_lock);

        for (int i = 0; i < n; i++)
            printf("guardian: %s hung (no heartbeat for %.0f ms), killed\n",
                   killed[i], silence_ms[i]);
        if (n)
            fflush(stdout);
    }
    return NULL;
}

/* Without heartbeats guardian still restarts what crashes: not fatal. */
static void watch_start(void)
{
    if (g_hang_ns == 0) {
        printf("guardian: hang detection off\n");
        return;
    }
    int ch = hb_open();
    if (ch == -1) {
        if (errno == EEXIST) {        /* two guardians would fight */
            fprintf(stderr, "guardian: %s exists, another guardian is running\n",
                    VIGIL_GUARDIAN_NAME);
            exit(EXIT_FAILURE);
        }
        fprintf(stderr, "guardian: %s: %s, hangs will not be detected\n",
                VIGIL_GUARDIAN_NAME, strerror(errno));
        return;
    }
    atomic_store(&g_canary_ns, now_ns());
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, canary_thread, NULL);
    if (rc == 0)
        rc = pthread_create(&tid, NULL, watch_thread, (void *)(intptr_t)ch);
    if (rc != 0)
        fprintf(stderr, "guardian: no watch thread (%s), hangs will not be detected\n",
                strerror(rc));
}

/* ------------------------------------------------------------------ */
/* Restart events to telemetry (docs/ARCHITECTURE.md §3.5)             */
/* ------------------------------------------------------------------ */

static outbox_t g_events = OUTBOX_INITIALIZER;

#ifdef __QNX__
/* telemetry takes a few ms to be back after a restart: 10 tries, 1 s. */
#define EVENT_TRIES     10
#define EVENT_RETRY_NS  100000000L

static void event_send(const vigil_event_restart_t *ev)
{
    static int coid = -1;
    for (int i = 0; i < EVENT_TRIES; i++) {
        /* Not bounded if telemetry is frozen: it waits until the watch
         * thread has killed it. Hence the thread of its own. */
        if (coid == -1 && (coid = name_open(VIGIL_TELEMETRY_NAME, 0)) == -1) {
            const struct timespec retry = { 0, EVENT_RETRY_NS };
            nanosleep(&retry, NULL);
            continue;
        }
        uint64_t timeout = VIGIL_EVENT_TIMEOUT_NS;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                     NULL, &timeout, NULL);
        if (MsgSend(coid, ev, sizeof *ev, NULL, 0) != -1)
            return;
        if (errno == ETIMEDOUT || errno == EAGAIN)
            return;              /* it may have it already: never send twice */
        /* This connection led to a telemetry that died since the last
         * event. The new one does not have this event: connect and send. */
        name_close(coid);
        coid = -1;
    }
}
#else
#include "../telemetry/json.h"

/* Host: no vigil/telemetry, print the line it would stream. */
static void event_send(const vigil_event_restart_t *ev)
{
    char line[256];
    if (json_restart(line, sizeof line, ev))
        printf("guardian: event %s", line);
    fflush(stdout);
}
#endif

static void *event_thread(void *arg)
{
    (void)arg;
    struct sched_param sp = { .sched_priority = EVENT_PRIORITY };
    if (g_realtime)
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    for (;;) {
        note_t n;
        outbox_take(&g_events, &n);
        event_send(&n.event);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Start and restart                                                   */
/* ------------------------------------------------------------------ */

/*
 * Spawns child i with its own policy and priority. Returns its pid, or -1.
 *
 * QNX: posix_spawn() returns once the child has initialised, and the child
 * initialises at *its* priority. Restarting anomaly (10) under a CPU hog
 * (20) therefore blocks the caller until the hog stops. That is why each
 * child has its own supervisor thread, and why g_lock is not held here:
 * a starved anomaly must not delay the restart of sensor-rm.
 */
static pid_t start(int i)
{
    child_t *c = &children[i];
    char path[512];
    snprintf(path, sizeof path, "%s/%s", bin_dir, c->name);
    char *argv[] = { path, NULL };
    pid_t pid;

    posix_spawnattr_t attr;
    struct sched_param sp = { .sched_priority = c->priority };
    posix_spawnattr_init(&attr);
    posix_spawnattr_setschedpolicy(&attr, c->policy);
    posix_spawnattr_setschedparam(&attr, &sp);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSCHEDULER);
    int rc = posix_spawn(&pid, path, NULL, g_realtime ? &attr : NULL, argv, environ);
    posix_spawnattr_destroy(&attr);
    if (rc == EPERM || rc == EINVAL) {
        /* Better a process at the wrong priority than no process: each one
         * also sets its own first thing in main(). */
        fprintf(stderr, "guardian: cannot give %s priority %d (%s)\n", c->name,
                c->priority, strerror(rc));
        rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    }
    if (rc != 0) {
        fprintf(stderr, "guardian: cannot spawn %s: %s\n", path, strerror(rc));
        return -1;
    }

    /* The watch thread must never see a pid without its watch. */
    pthread_mutex_lock(&g_lock);
    c->pid  = pid;
    c->hung = 0;
    watch_spawned(&watches[i], now_ns());
    pthread_mutex_unlock(&g_lock);
    return pid;
}

/* How a child ended. */
typedef struct death {
    vigil_restart_cause_t cause;   /* KILLED, EXITED or HANG */
    int                   code;    /* signal or exit status  */
    uint64_t              t_ns;
} death_t;

static const char *const cause_name[] = {
    [VIGIL_CAUSE_KILLED] = "killed",
    [VIGIL_CAUSE_EXITED] = "exited",
    [VIGIL_CAUSE_HANG]   = "hang",
};

/* Tells telemetry that the child is back as pid, or given up (pid 0). */
static void event_post(const char *name, const death_t *d, pid_t pid, unsigned restarts)
{
    note_t n = { .event = {
        .type  = VIGIL_MSG_EVENT_RESTART,
        .cause = (uint8_t)(pid ? d->cause : VIGIL_CAUSE_FAILED),
        .t_ns  = d->t_ns,
        .count = restarts,
        .pid   = (uint32_t)pid,
    } };
    if (pid) {
        n.event.detail     = d->cause == VIGIL_CAUSE_HANG ? 0 : d->code;
        n.event.restart_us = (uint32_t)((now_ns() - d->t_ns) / 1000u);
    }
    strncpy(n.event.proc, name, sizeof n.event.proc - 1);
    outbox_put(&g_events, &n);
}

/* Waits until child i, running as pid, is dead. */
static death_t wait_death(int i, pid_t pid)
{
    child_t *c = &children[i];
    int status = 0;
    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) {
            perror("guardian: waitpid");
            break;
        }
    }
    death_t d = { .t_ns = now_ns() };

    pthread_mutex_lock(&g_lock);
    int hung = c->hung;
    c->pid = -1;
    watches[i].running = 0;
    pthread_mutex_unlock(&g_lock);

    d.cause = hung ? VIGIL_CAUSE_HANG
            : WIFSIGNALED(status) ? VIGIL_CAUSE_KILLED : VIGIL_CAUSE_EXITED;
    d.code  = WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
    return d;
}

/* One thread per child: start it, wait for its death, start it again, as
 * long as its restart budget allows (budget.h). */
static void *supervisor_thread(void *arg)
{
    int i = (int)(intptr_t)arg;
    const char *name = children[i].name;
    budget_t budget = { .limit = g_restart_limit };
    unsigned restarts = 0;

    uint64_t started = now_ns();
    pid_t pid = start(i);
    if (pid != -1)
        printf("guardian: started %-12s pid=%d\n", name, (int)pid);
    fflush(stdout);

    for (;;) {
        /* A spawn that fails (missing binary) costs budget like a death;
         * 127 is what a shell would say. */
        death_t d = { VIGIL_CAUSE_EXITED, 127, now_ns() };
        if (pid != -1)
            d = wait_death(i, pid);

        do {
            uint64_t delay = budget_death(&budget, started, now_ns());
            if (delay == BUDGET_FAILED) {
                printf("guardian: %s FAILED: %s (%d) after %u restarts, giving up\n",
                       name, cause_name[d.cause], d.code, restarts);
                fflush(stdout);
                event_post(name, &d, 0, restarts);
                return NULL;
            }
            if (delay) {
                printf("guardian: %s %s (%d), over its restart budget: next try in %u ms\n",
                       name, cause_name[d.cause], d.code, (unsigned)(delay / 1000000u));
                fflush(stdout);
                struct timespec ts = { (time_t)(delay / 1000000000u),
                                       (long)(delay % 1000000000u) };
                nanosleep(&ts, NULL);
            }
            started = now_ns();
            pid = start(i);
        } while (pid == -1);

        event_post(name, &d, pid, ++restarts);
        printf("guardian: %s %s (%d) -> restarted pid=%d in %.3f ms [restarts=%u]\n",
               name, cause_name[d.cause], d.code, (int)pid, ms_since(d.t_ns), restarts);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "r:t:")) != -1) {
        char *end = NULL;
        unsigned long max = opt == 'r' ? BUDGET_MAX_LIMIT : 60000;
        unsigned long n = opt != '?' ? strtoul(optarg, &end, 10) : 0;
        if (end == NULL || end == optarg || *end != '\0' || n > max) {
            fprintf(stderr, "usage: %s [-r restarts, 0-%u] [-t hang_ms, 0-60000] <bin-dir>\n",
                    argv[0], BUDGET_MAX_LIMIT);
            return 2;
        }
        if (opt == 'r')
            g_restart_limit = (unsigned)n;
        else
            g_hang_ns = WATCH_MS(n);
    }
    if (optind < argc)
        bin_dir = argv[optind];

    /* Before any thread: they inherit it. */
    struct sched_param sp = { .sched_priority = GUARDIAN_PRIORITY };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    g_realtime = rc == 0;
    if (rc != 0)
        fprintf(stderr, "guardian: cannot set SCHED_FIFO %d (%s), everything runs at the "
                "default priority\n", GUARDIAN_PRIORITY, strerror(rc));

    printf("guardian: restart budget %u in 10 s\n", g_restart_limit);
    watch_start();                 /* before the processes that connect to it */

    pthread_t tid[NCHILDREN], events;
    rc = pthread_create(&events, NULL, event_thread, NULL);
    if (rc != 0)
        fprintf(stderr, "guardian: no event thread (%s), the dashboard will not show the "
                "restarts\n", strerror(rc));
    for (int i = 0; i < NCHILDREN; i++) {
        rc = pthread_create(&tid[i], NULL, supervisor_thread, (void *)(intptr_t)i);
        if (rc != 0) {
            fprintf(stderr, "guardian: no thread for %s (%s)\n", children[i].name, strerror(rc));
            return EXIT_FAILURE;
        }
        usleep(100000);
    }
    for (int i = 0; i < NCHILDREN; i++)
        pthread_join(tid[i], NULL);
    fprintf(stderr, "guardian: nothing left to supervise\n");
    return EXIT_FAILURE;
}
