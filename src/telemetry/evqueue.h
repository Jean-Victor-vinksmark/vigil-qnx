/*
 * evqueue.h — events on their way from the receive thread to the main
 * loop of telemetry (W4 #21).
 *
 * Why a queue: on QNX the thread that received a message keeps running at
 * the sender's priority until its next MsgReceive(), even after it has
 * replied. guardian sends at 49, just below the critical loop (50). So the
 * receive thread only copies the event here, replies and goes back to
 * MsgReceive(); the main loop formats and streams it at telemetry's own
 * priority.
 *
 * Full queue: the newest event is refused and counted. Events are best
 * effort, and 64 of them in 50 ms means something else is very wrong.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_TELEMETRY_EVQUEUE_H
#define VIGIL_TELEMETRY_EVQUEUE_H

#include <pthread.h>
#include <stdint.h>

#include "vigil/protocol.h"

#define EVQ_LEN 64u

typedef union event {
    uint16_t              type;        /* VIGIL_MSG_EVENT_* */
    vigil_event_restart_t restart;
    vigil_event_anomaly_t anomaly;
} event_t;

typedef struct evqueue {
    pthread_mutex_t lock;              /* held for one copy, never longer */
    event_t         ev[EVQ_LEN];
    unsigned        head, count;       /* oldest event, number waiting    */
    unsigned        refused;
} evqueue_t;

#define EVQUEUE_INITIALIZER { .lock = PTHREAD_MUTEX_INITIALIZER }

static inline int evq_push(evqueue_t *q, const event_t *ev)
{
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    if (q->count < EVQ_LEN) {
        q->ev[(q->head + q->count) % EVQ_LEN] = *ev;
        q->count++;
        ok = 1;
    } else {
        q->refused++;
    }
    pthread_mutex_unlock(&q->lock);
    return ok;
}

static inline int evq_pop(evqueue_t *q, event_t *out)
{
    int ok = 0;
    pthread_mutex_lock(&q->lock);
    if (q->count > 0) {
        *out = q->ev[q->head];
        q->head = (q->head + 1) % EVQ_LEN;
        q->count--;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);
    return ok;
}

#endif /* VIGIL_TELEMETRY_EVQUEUE_H */
