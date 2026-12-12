/*
 * events.h — anomaly's detections as vigil_event_anomaly_t (W5 #30).
 *
 * The portable half of the event path: build the message that anomaly
 * sends to telemetry (format in include/vigil/protocol.h), and format it
 * as the JSON line of docs/ARCHITECTURE.md §3.3, which is what telemetry
 * streams on TCP 7070 and what the host build prints.
 *
 * The QNX half (name_open + TimerTimeout + MsgSend, in its own thread so
 * a dead telemetry never stalls the detector) lives in main.c.
 *
 * Header-only, no allocation, tested by `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_ANOMALY_EVENTS_H
#define VIGIL_ANOMALY_EVENTS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vigil/protocol.h"
#include "rules.h"

/* rules.h and the wire format must agree on the numbers. */
_Static_assert((int)RHYTHM_UNKNOWN == VIGIL_RHYTHM_UNKNOWN, "rhythm values");
_Static_assert((int)RHYTHM_NORMAL  == VIGIL_RHYTHM_NORMAL,  "rhythm values");
_Static_assert((int)RHYTHM_AFIB    == VIGIL_RHYTHM_AFIB,    "rhythm values");
_Static_assert((int)RHYTHM_TACHY   == VIGIL_RHYTHM_TACHY,   "rhythm values");
_Static_assert((int)RHYTHM_BRADY   == VIGIL_RHYTHM_BRADY,   "rhythm values");

/* JSON name of a rhythm ("rhythm" field). */
static inline const char *rhythm_key(unsigned r)
{
    switch (r) {
    case VIGIL_RHYTHM_NORMAL: return "normal";
    case VIGIL_RHYTHM_AFIB:   return "afib";
    case VIGIL_RHYTHM_TACHY:  return "tachy";
    case VIGIL_RHYTHM_BRADY:  return "brady";
    default:                  return "unknown";
    }
}

/*
 * Fill one event. confidence is clamped to 0..1 and sent in per mille;
 * hr_bpm <= 0 (unknown) is sent as 0, which telemetry turns into null.
 */
static inline void event_anomaly_make(vigil_event_anomaly_t *ev, rhythm_t rhythm,
                                      double confidence, double hr_bpm,
                                      uint64_t t_ns)
{
    memset(ev, 0, sizeof *ev);
    ev->type    = VIGIL_MSG_EVENT_ANOMALY;
    ev->subtype = 0;
    ev->rhythm  = (uint8_t)rhythm;
    if (confidence < 0) confidence = 0;
    if (confidence > 1) confidence = 1;
    ev->confidence_pm = (uint16_t)(confidence * 1000.0 + 0.5);
    ev->t_ns   = t_ns;
    ev->hr_bpm = (hr_bpm > 0 && hr_bpm < 65535) ? (uint16_t)(hr_bpm + 0.5) : 0;
    /* label is NUL-terminated: copy at most VIGIL_LABEL_MAX - 1 bytes */
    strncpy(ev->label, rhythm_label(rhythm), VIGIL_LABEL_MAX - 1);
}

/*
 * The JSON line for an event, without the trailing '\n':
 *   {"type":"anomaly","t":123.500,"rhythm":"afib","label":"AFib suspected",
 *    "confidence":0.81,"hr":118}
 * Returns what snprintf returns (length, or >= n if truncated).
 * The label comes from rhythm_label(): plain ASCII, nothing to escape.
 */
static inline int event_anomaly_json(const vigil_event_anomaly_t *ev,
                                     char *buf, size_t n)
{
    char label[VIGIL_LABEL_MAX];
    memcpy(label, ev->label, VIGIL_LABEL_MAX);
    label[VIGIL_LABEL_MAX - 1] = '\0';

    char hr[8];
    if (ev->hr_bpm)
        snprintf(hr, sizeof hr, "%u", (unsigned)ev->hr_bpm);
    else
        strcpy(hr, "null");

    unsigned centi = (ev->confidence_pm + 5u) / 10u;   /* 0..100 */
    return snprintf(buf, n,
                    "{\"type\":\"anomaly\",\"t\":%llu.%03u,\"rhythm\":\"%s\","
                    "\"label\":\"%s\",\"confidence\":%u.%02u,\"hr\":%s}",
                    (unsigned long long)(ev->t_ns / 1000000000ull),
                    (unsigned)(ev->t_ns % 1000000000ull / 1000000u),
                    rhythm_key(ev->rhythm), label,
                    centi / 100u, centi % 100u, hr);
}

#endif /* VIGIL_ANOMALY_EVENTS_H */
