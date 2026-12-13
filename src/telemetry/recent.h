/*
 * recent.h — the last restarts, for the clients that connect later (#21).
 *
 * guardian reports a restart of telemetry to the new telemetry about 0.1 s
 * after the death, before any client has reconnected. Without this, nobody
 * would ever see that line. Main loop only: no lock.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_TELEMETRY_RECENT_H
#define VIGIL_TELEMETRY_RECENT_H

#include "vigil/protocol.h"

#define RECENT_MAX 32u                     /* 6 KB of lines: fits STREAM_OUT_MAX */

typedef struct recent {
    vigil_event_restart_t ev[RECENT_MAX];
    unsigned              head, count;     /* oldest event, number kept */
} recent_t;

/* Keeps ev. When full, forgets the oldest. */
static inline void recent_add(recent_t *r, const vigil_event_restart_t *ev)
{
    r->ev[(r->head + r->count) % RECENT_MAX] = *ev;
    if (r->count < RECENT_MAX)
        r->count++;
    else
        r->head = (r->head + 1) % RECENT_MAX;
}

/* Event i, 0 = oldest, i < count. */
static inline const vigil_event_restart_t *recent_get(const recent_t *r, unsigned i)
{
    return &r->ev[(r->head + i) % RECENT_MAX];
}

#endif /* VIGIL_TELEMETRY_RECENT_H */
