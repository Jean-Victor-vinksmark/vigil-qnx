/*
 * heartbeat.h — "I am alive" pulses to guardian (W3 #12).
 *
 * For every supervised process whose main loop is not the critical one
 * (vitals-core sends its own heartbeats from its loop, see its main.c):
 *
 *   vigil_hb_start("anomaly");        right before the main loop
 *   for (;;) {
 *       vigil_hb_alive();             at least every 100 ms
 *       ...
 *   }
 *
 * A helper thread sends one pulse every VIGIL_HB_PERIOD_MS, but only if
 * the main loop called vigil_hb_alive() since the previous one. Without
 * that condition the thread would keep beating next to a main loop stuck
 * in an infinite loop, and guardian would never know. It also does the
 * name_open(), which can block, so the main loop never waits for guardian.
 *
 * The thread runs at the priority of the caller: no process gets a thread
 * more important than itself through this header.
 *
 * Without guardian (process started by hand) it retries every 500 ms.
 *
 * On Linux (make host) there are no pulses: the same beat is a datagram on
 * a Unix socket named after the parent's pid, so that hang detection can be
 * tested without QNX.
 *
 * Include it from one .c file per process (the state is static).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_HEARTBEAT_H
#define VIGIL_HEARTBEAT_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vigil/protocol.h"

#ifdef __QNX__
#include <sys/dispatch.h>
#include <sys/neutrino.h>

/*
 * QNX: the thread that receives a pulse runs at the pulse's priority until
 * its next MsgReceive(). A pulse sent at anomaly's own priority (10) would
 * bring guardian's thread down to 10, below a CPU hog, and guardian would
 * stop watching everybody. So every heartbeat goes out at the same priority
 * as those of vitals-core.
 */
#define VIGIL_HB_PULSE_PRIO 50

static inline int vigil_hb_send(void)
{
    static int coid = -1;
    if (coid == -1 && (coid = name_open(VIGIL_GUARDIAN_NAME, 0)) == -1)
        return -1;
    if (MsgSendPulse(coid, VIGIL_HB_PULSE_PRIO, VIGIL_PULSE_HEARTBEAT, getpid()) != -1)
        return 0;
    name_close(coid);                      /* guardian is gone */
    coid = -1;
    return -1;
}
#else
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>

/* Abstract socket address of the guardian with this pid. */
static inline socklen_t vigil_hb_host_addr(struct sockaddr_un *a, pid_t guardian)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "%s.%d",
                     VIGIL_GUARDIAN_NAME, (int)guardian);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}

static inline int vigil_hb_send(void)
{
    static int fd = -1;
    if (fd == -1 && (fd = socket(AF_UNIX, SOCK_DGRAM, 0)) == -1)
        return -1;
    struct sockaddr_un a;
    socklen_t len = vigil_hb_host_addr(&a, getppid());
    int pid = (int)getpid();
    return sendto(fd, &pid, sizeof pid, MSG_DONTWAIT,
                  (struct sockaddr *)&a, len) == (ssize_t)sizeof pid ? 0 : -1;
}
#endif

static _Atomic unsigned vigil_hb_turns;    /* turns of the main loop */

/* Called by the main loop: one atomic increment, never blocks. */
static inline void vigil_hb_alive(void)
{
    atomic_fetch_add_explicit(&vigil_hb_turns, 1, memory_order_relaxed);
}

static inline void *vigil_hb_thread(void *arg)
{
    const char *name = arg;
    const struct timespec period = { 0, VIGIL_HB_PERIOD_MS * 1000000L };
    const struct timespec retry  = { 0, 500000000L };
    unsigned seen = 0;
    int first = 1, connected = 0;

    for (;;) {
        unsigned turns = atomic_load_explicit(&vigil_hb_turns, memory_order_relaxed);
        if (first || turns != seen) {
            if (vigil_hb_send() != 0) {
                if (first || connected)
                    fprintf(stderr, "%s: no %s, no heartbeats\n", name, VIGIL_GUARDIAN_NAME);
                first = connected = 0;
                nanosleep(&retry, NULL);
                continue;
            }
            if (!connected)
                fprintf(stderr, "%s: heartbeats to %s every %u ms\n", name,
                        VIGIL_GUARDIAN_NAME, VIGIL_HB_PERIOD_MS);
            first = 0;
            connected = 1;
            seen = turns;
        }
        nanosleep(&period, NULL);
    }
    return NULL;
}

/* name: for the messages, must stay valid. Returns 0 or an errno value;
 * a process that cannot beat should exit: guardian would kill it anyway. */
static inline int vigil_hb_start(const char *name)
{
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, vigil_hb_thread, (void *)name);
    if (rc != 0)
        fprintf(stderr, "%s: no heartbeat thread (%s)\n", name, strerror(rc));
    else
        pthread_detach(tid);
    return rc;
}

#endif /* VIGIL_HEARTBEAT_H */
