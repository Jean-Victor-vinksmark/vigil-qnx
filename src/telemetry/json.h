/*
 * json.h — the JSON lines telemetry streams (W4 #20 #21 #22).
 *
 * One function per line type of docs/ARCHITECTURE.md §3.3: it formats a
 * message of include/vigil/protocol.h into a caller-supplied buffer, with
 * the trailing '\n'. Returns the length, or 0 if the buffer is too small:
 * a line is either complete or not sent at all.
 *
 * Header-only, no allocation, no QNX API: tested on the host by `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_TELEMETRY_JSON_H
#define VIGIL_TELEMETRY_JSON_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "vigil/protocol.h"

#define JSON_FORMAT_VERSION 1
/* Longest line: a core line with 500 samples of up to 12 characters. */
#define JSON_LINE_MAX       8192

typedef struct json_buf {
    char  *p;
    size_t size, len;
    int    overflow;
} json_buf_t;

__attribute__((format(printf, 2, 3)))
static inline void json_put(json_buf_t *b, const char *fmt, ...)
{
    if (b->overflow)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->size - b->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= b->size - b->len)
        b->overflow = 1;
    else
        b->len += (size_t)n;
}

/* Starts a line: {"type":"...","t":seconds */
static inline json_buf_t json_begin(char *buf, size_t size, const char *type, uint64_t t_ns)
{
    json_buf_t b = { .p = buf, .size = size, .overflow = size == 0 };
    json_put(&b, "{\"type\":\"%s\",\"t\":%llu.%03u", type,
             (unsigned long long)(t_ns / 1000000000ull),
             (unsigned)(t_ns % 1000000000ull / 1000000u));
    return b;
}

static inline size_t json_end(json_buf_t *b)
{
    json_put(b, "}\n");
    return b->overflow ? 0 : b->len;
}

/* ,"key":value, or null when the value is 0 = not known yet. */
static inline void json_known(json_buf_t *b, const char *key, unsigned v)
{
    if (v)
        json_put(b, ",\"%s\":%u", key, v);
    else
        json_put(b, ",\"%s\":null", key);
}

/* A fixed-size text field sent by another process: it may lack its NUL or
 * hold anything, and must never break the line. Non-ASCII becomes '?'. */
static inline void json_text(json_buf_t *b, const char *key, const char *s, size_t max)
{
    json_put(b, ",\"%s\":\"", key);
    for (size_t i = 0; i < max && s[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\')
            json_put(b, "\\%c", c);
        else
            json_put(b, "%c", c >= 0x20 && c < 0x7f ? c : '?');
    }
    json_put(b, "\"");
}

static inline size_t json_hello(char *buf, size_t size, uint64_t t_ns)
{
    json_buf_t b = json_begin(buf, size, "hello", t_ns);
    json_put(&b, ",\"v\":%d,\"sample_hz\":%u,\"period_us\":%u", JSON_FORMAT_VERSION,
             VIGIL_SAMPLE_HZ, (unsigned)(VIGIL_PERIOD_NS / 1000u));
    return json_end(&b);
}

static inline size_t json_link(char *buf, size_t size, uint64_t t_ns, int core_up)
{
    json_buf_t b = json_begin(buf, size, "link", t_ns);
    json_put(&b, ",\"core\":%s", core_up ? "true" : "false");
    return json_end(&b);
}

static inline size_t json_core(char *buf, size_t size, const vigil_core_state_reply_t *r)
{
    static const struct { uint32_t flag; const char *name; } alarms[] = {
        { VIGIL_ALM_ASYSTOLE,    "ASYSTOLE"    },
        { VIGIL_ALM_SPO2_CRIT,   "SPO2_CRIT"   },
        { VIGIL_ALM_HR_LOW,      "HR_LOW"      },
        { VIGIL_ALM_HR_HIGH,     "HR_HIGH"     },
        { VIGIL_ALM_SPO2_LOW,    "SPO2_LOW"    },
        { VIGIL_ALM_SENSOR_LOST, "SENSOR_LOST" },
    };
    const vigil_core_state_t *s = &r->state;

    json_buf_t b = json_begin(buf, size, "core", s->t_ns);
    json_put(&b, ",\"pid\":%u,\"seq\":%llu", s->pid, (unsigned long long)s->seq);
    json_known(&b, "hr", s->hr_bpm);
    if (s->spo2_x10)
        json_put(&b, ",\"spo2\":%u.%u", s->spo2_x10 / 10u, s->spo2_x10 % 10u);
    else
        json_put(&b, ",\"spo2\":null");
    json_known(&b, "resp", s->resp_rpm);
    json_known(&b, "sys", s->sys_mmhg);
    json_known(&b, "dia", s->dia_mmhg);

    json_put(&b, ",\"alarm\":%u,\"alarms\":[", s->alarm);
    const char *sep = "";
    for (size_t i = 0; i < sizeof alarms / sizeof alarms[0]; i++) {
        if (s->alarm_flags & alarms[i].flag) {
            json_put(&b, "%s\"%s\"", sep, alarms[i].name);
            sep = ",";
        }
    }
    json_put(&b, "],\"jitter_us\":%u,\"jitter_max_us\":%u,\"exec_us\":%u",
             s->worst_jitter_us, s->max_jitter_us, s->worst_exec_us);
    json_put(&b, ",\"missed\":%llu,\"lost\":%llu,\"reconnects\":%llu,\"sensor_ok\":%s",
             (unsigned long long)s->missed_total, (unsigned long long)s->samples_lost,
             (unsigned long long)s->sensor_reconnects, s->sensor_ok ? "true" : "false");

    json_put(&b, ",\"ecg_first\":%llu,\"ecg_dropped\":%u,\"ecg\":[",
             (unsigned long long)r->ecg_first, r->ecg_dropped);
    uint32_t n = r->ecg_count <= VIGIL_ECG_BATCH_MAX ? r->ecg_count : VIGIL_ECG_BATCH_MAX;
    for (uint32_t i = 0; i < n; i++) {
        if (r->ecg[i] == VIGIL_ECG_GAP)
            json_put(&b, "%snull", i ? "," : "");
        else
            json_put(&b, "%s%d", i ? "," : "", (int)r->ecg[i]);
    }
    json_put(&b, "]");
    return json_end(&b);
}

static inline size_t json_restart(char *buf, size_t size, const vigil_event_restart_t *ev)
{
    static const char *const causes[] = { "killed", "exited", "hang", "failed" };

    json_buf_t b = json_begin(buf, size, "restart", ev->t_ns);
    json_text(&b, "proc", ev->proc, sizeof ev->proc);
    json_put(&b, ",\"cause\":\"%s\",\"detail\":%d",
             ev->cause < 4 ? causes[ev->cause] : "unknown", (int)ev->detail);
    if (ev->cause == VIGIL_CAUSE_FAILED)
        json_put(&b, ",\"ms\":null");
    else
        json_put(&b, ",\"ms\":%u.%03u", ev->restart_us / 1000u, ev->restart_us % 1000u);
    json_put(&b, ",\"count\":%u", ev->count);
    json_known(&b, "pid", ev->pid);
    return json_end(&b);
}

static inline size_t json_anomaly(char *buf, size_t size, const vigil_event_anomaly_t *ev)
{
    static const char *const rhythms[] = { "unknown", "normal", "afib", "tachy", "brady" };

    unsigned pm = ev->confidence_pm <= 1000 ? ev->confidence_pm : 1000;
    json_buf_t b = json_begin(buf, size, "anomaly", ev->t_ns);
    json_put(&b, ",\"rhythm\":\"%s\"", ev->rhythm < 5 ? rhythms[ev->rhythm] : "unknown");
    json_text(&b, "label", ev->label, sizeof ev->label);
    json_put(&b, ",\"confidence\":%u.%03u", pm / 1000u, pm % 1000u);
    json_known(&b, "hr", ev->hr_bpm);
    return json_end(&b);
}

/*
 * Jitter histogram between two GET_HIST replies of the same vitals-core.
 * The counters are cumulative: the window is b - a. Trailing zeros are
 * trimmed.
 */
static inline size_t json_hist(char *buf, size_t size, const vigil_core_hist_reply_t *a,
                               const vigil_core_hist_reply_t *c)
{
    uint64_t ms = (c->t_ns - a->t_ns) / 1000000u;
    unsigned end = VIGIL_HIST_BUCKETS;
    while (end > 0 && c->count[end - 1] == a->count[end - 1])
        end--;

    json_buf_t b = json_begin(buf, size, "hist", c->t_ns);
    json_put(&b, ",\"bucket_us\":%u,\"window_s\":%llu.%03u,\"counts\":[", c->bucket_us,
             (unsigned long long)(ms / 1000u), (unsigned)(ms % 1000u));
    for (unsigned i = 0; i < end; i++)
        json_put(&b, "%s%u", i ? "," : "", c->count[i] - a->count[i]);
    json_put(&b, "]");
    return json_end(&b);
}

#endif /* VIGIL_TELEMETRY_JSON_H */
