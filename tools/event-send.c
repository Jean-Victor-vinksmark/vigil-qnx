/*
 * event-send — send one event to telemetry, like guardian or anomaly do
 * (QNX, W4 #21).
 *
 *   event-send restart <proc> killed|exited|hang|failed [detail] [us] [count]
 *   event-send anomaly unknown|normal|afib|tachy|brady [confidence %] [hr]
 *
 * The event must show up as a line on TCP 7070. Also the reference for the
 * sender's side of the contract (docs/ARCHITECTURE.md §3.5): once connected,
 * at most 1 ms blocked, whatever state telemetry is in. name_open() has no
 * such limit: a real sender connects ahead of time, outside its critical
 * path. Prints how long the send took; exit status 1 if the event was not
 * delivered.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "vigil/protocol.h"

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: event-send restart <proc> killed|exited|hang|failed [detail] [us] [count]\n"
        "       event-send anomaly unknown|normal|afib|tachy|brady [confidence %%] [hr]\n");
    exit(2);
}

static int find(const char *const *names, int n, const char *s)
{
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], s) == 0)
            return i;
    usage();
    return -1;
}

static int send_event(const void *ev, size_t size)
{
    int coid = name_open(VIGIL_TELEMETRY_NAME, 0);
    if (coid == -1) {
        fprintf(stderr, "event-send: %s: %s\n", VIGIL_TELEMETRY_NAME, strerror(errno));
        return EXIT_FAILURE;
    }
    uint64_t t0 = now_ns();
    uint64_t timeout = VIGIL_EVENT_TIMEOUT_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                 NULL, &timeout, NULL);
    long rc = MsgSend(coid, ev, size, NULL, 0);
    int err = errno;
    printf("event-send: %s in %llu us\n", rc == -1 ? strerror(err) : "delivered",
           (unsigned long long)((now_ns() - t0) / 1000u));
    name_close(coid);
    return rc == -1 ? EXIT_FAILURE : EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    static const char *const causes[]  = { "killed", "exited", "hang", "failed" };
    static const char *const rhythms[] = { "unknown", "normal", "afib", "tachy", "brady" };
    static const char *const labels[]  = { "Learning", "Normal rhythm", "AFib suspected",
                                           "Tachycardia", "Bradycardia" };

    if (argc >= 4 && strcmp(argv[1], "restart") == 0) {
        vigil_event_restart_t ev = { .type = VIGIL_MSG_EVENT_RESTART, .t_ns = now_ns() };
        strncpy(ev.proc, argv[2], sizeof ev.proc - 1);
        ev.cause      = (uint8_t)find(causes, 4, argv[3]);
        ev.detail     = argc > 4 ? atoi(argv[4]) : 0;
        ev.restart_us = argc > 5 ? (uint32_t)atoi(argv[5]) : 0;
        ev.count      = argc > 6 ? (uint32_t)atoi(argv[6]) : 1;
        ev.pid        = ev.cause == VIGIL_CAUSE_FAILED ? 0 : (uint32_t)getpid();
        return send_event(&ev, sizeof ev);
    }
    if (argc >= 3 && strcmp(argv[1], "anomaly") == 0) {
        vigil_event_anomaly_t ev = { .type = VIGIL_MSG_EVENT_ANOMALY, .t_ns = now_ns() };
        int r = find(rhythms, 5, argv[2]);
        ev.rhythm        = (uint8_t)r;
        ev.confidence_pm = argc > 3 ? (uint16_t)(atoi(argv[3]) * 10) : 0;
        ev.hr_bpm        = argc > 4 ? (uint16_t)atoi(argv[4]) : 0;
        strncpy(ev.label, labels[r], sizeof ev.label - 1);
        return send_event(&ev, sizeof ev);
    }
    usage();
}
