/*
 * outbox.h — what the supervising threads hand over to a slower one (W3 #15).
 *
 * The supervisor and watch threads run at 60 and must never wait for
 * telemetry or the console. They drop a note here and go on; one thread per
 * outbox takes the notes out and does the part that can block.
 *
 * Full outbox: the newest note is lost. 64 notes waiting means that the
 * reader has been stuck for a long time, and nothing that keeps the patient
 * safe goes through here.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_GUARDIAN_OUTBOX_H
#define VIGIL_GUARDIAN_OUTBOX_H

#include <pthread.h>

#include "vigil/protocol.h"

#define OUTBOX_LEN 64u

typedef union note {
    vigil_event_restart_t event;           /* to telemetry   */
    char                  line[200];       /* to the console */
} note_t;

typedef struct outbox {
    pthread_mutex_t lock;                  /* held for one copy, never longer */
    pthread_cond_t  filled;
    note_t          ring[OUTBOX_LEN];
    unsigned        head, count;           /* oldest note, number waiting     */
} outbox_t;

#define OUTBOX_INITIALIZER \
    { .lock = PTHREAD_MUTEX_INITIALIZER, .filled = PTHREAD_COND_INITIALIZER }

static inline void outbox_put(outbox_t *o, const note_t *n)
{
    pthread_mutex_lock(&o->lock);
    if (o->count < OUTBOX_LEN) {
        o->ring[(o->head + o->count) % OUTBOX_LEN] = *n;
        o->count++;
        pthread_cond_signal(&o->filled);
    }
    pthread_mutex_unlock(&o->lock);
}

/* Waits for a note. */
static inline void outbox_take(outbox_t *o, note_t *n)
{
    pthread_mutex_lock(&o->lock);
    while (o->count == 0)
        pthread_cond_wait(&o->filled, &o->lock);
    *n = o->ring[o->head];
    o->head = (o->head + 1) % OUTBOX_LEN;
    o->count--;
    pthread_mutex_unlock(&o->lock);
}

#endif /* VIGIL_GUARDIAN_OUTBOX_H */
