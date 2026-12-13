/*
 * guardian — supervisor that keeps the system alive.
 *
 * Spawns every Vigil process and restarts the ones that stop working,
 * logging how long each restart took. Two ways to notice:
 *
 *   - main thread: waitpid() sees a process that died, at once;
 *   - watch thread: each process sends a heartbeat every 100 ms
 *     (include/vigil/heartbeat.h). Silent for 300 ms = hung (infinite loop,
 *     SIGSTOP...): kill -9, and the main thread restarts it like any other
 *     dead process, with the cause "hang". watch.h decides when a silence
 *     has an innocent cause.
 *
 * A third thread, the canary, does nothing but run at low priority. When
 * it stops running, the CPU is taken by something more important and the
 * silence of the non-critical processes proves nothing.
 *
 * TODO (team): restart budget / escalation, slog2 logging, report to
 * telemetry.
 *
 * Usage: guardian [-t hang_ms] <bin-dir>
 *   -t   silence that means "hung", in ms (default 300); 0 turns hang
 *        detection off, e.g. to measure a process that spins for a minute
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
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
#include "watch.h"

extern char **environ;

/* The watch thread looks at the clock at least this often. */
#define CHECK_NS       WATCH_MS(20)
/* ... and if it could not for this long, it has missed heartbeats. */
#define SELF_LATE_NS   WATCH_MS(100)
#define CANARY_NS      WATCH_MS(50)
#define STARVED_NS     WATCH_MS(150)

typedef struct child {
    const char *name;
    pid_t       pid;
    unsigned    restarts;
    int         hung;        /* killed by the watch thread: cause "hang" */
} child_t;

/* Start order matters: the sensor must exist before the core opens it. */
enum { SENSOR_RM, VITALS_CORE, ANOMALY, TELEMETRY, NCHILDREN };

/* Shared by the main and watch threads, under g_lock. */
static child_t children[NCHILDREN] = {
    [SENSOR_RM]   = { "sensor-rm",   -1, 0, 0 },
    [VITALS_CORE] = { "vitals-core", -1, 0, 0 },
    [ANOMALY]     = { "anomaly",     -1, 0, 0 },
    [TELEMETRY]   = { "telemetry",   -1, 0, 0 },
};
static watch_t watches[NCHILDREN] = {
    [SENSOR_RM]   = { .waits_on = -1,          .critical = 1 },
    [VITALS_CORE] = { .waits_on = SENSOR_RM,   .critical = 1 },
    [ANOMALY]     = { .waits_on = SENSOR_RM },
    [TELEMETRY]   = { .waits_on = VITALS_CORE },
};
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const char      *bin_dir = ".";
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
    const struct timespec period = { 0, (long)CANARY_NS };
    for (;;) {
        atomic_store(&g_canary_ns, now_ns());
        nanosleep(&period, NULL);
    }
    return NULL;
}

/* Receives the heartbeats and kills the processes that stopped sending
 * them. The main thread sees the death and does the rest. */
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
/* Start and restart                                                   */
/* ------------------------------------------------------------------ */

/* Under g_lock: the watch thread must never see a pid without its watch. */
static int start(int i)
{
    child_t *c = &children[i];
    char path[512];
    snprintf(path, sizeof path, "%s/%s", bin_dir, c->name);
    char *argv[] = { path, NULL };

    c->hung = 0;
    watches[i].running = 0;
    int rc = posix_spawn(&c->pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        fprintf(stderr, "guardian: cannot spawn %s: %s\n", path, strerror(rc));
        c->pid = -1;
        return -1;
    }
    watch_spawned(&watches[i], now_ns());
    return 0;
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "t:")) != -1) {
        char *end = NULL;
        unsigned long ms = opt == 't' ? strtoul(optarg, &end, 10) : 0;
        if (end == NULL || end == optarg || *end != '\0' || ms > 60000) {
            fprintf(stderr, "usage: %s [-t hang_ms] <bin-dir>\n", argv[0]);
            return 2;
        }
        g_hang_ns = WATCH_MS(ms);
    }
    if (optind < argc)
        bin_dir = argv[optind];

    watch_start();                 /* before the processes that connect to it */

    for (int i = 0; i < NCHILDREN; i++) {
        pthread_mutex_lock(&g_lock);
        int ok = start(i) == 0;
        pid_t pid = children[i].pid;
        pthread_mutex_unlock(&g_lock);
        if (ok)
            printf("guardian: started %-12s pid=%d\n", children[i].name, (int)pid);
        fflush(stdout);
        usleep(100000);
    }

    for (;;) {
        int status;
        pid_t dead = waitpid(-1, &status, 0);
        if (dead == -1) {
            if (errno == EINTR)
                continue;
            if (errno == ECHILD) {
                sleep(1);
                continue;
            }
            perror("waitpid");
            return EXIT_FAILURE;
        }

        uint64_t t0 = now_ns();
        for (int i = 0; i < NCHILDREN; i++) {
            child_t *c = &children[i];
            pthread_mutex_lock(&g_lock);
            if (c->pid != dead) {
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            const char *why = c->hung ? "hang" : WIFSIGNALED(status) ? "killed" : "exited";
            int code = WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
            int ok = start(i) == 0;
            if (ok)
                c->restarts++;
            pid_t pid = c->pid;
            unsigned restarts = c->restarts;
            pthread_mutex_unlock(&g_lock);

            if (ok)
                printf("guardian: %s %s (%d) -> restarted pid=%d in %.3f ms "
                       "[restarts=%u]\n", c->name, why, code, (int)pid,
                       ms_since(t0), restarts);
            fflush(stdout);
            break;
        }
    }
}
