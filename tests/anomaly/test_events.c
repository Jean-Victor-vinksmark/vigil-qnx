/*
 * test_events.c — host tests for anomaly's telemetry events (#30).
 *
 *   - the message matches include/vigil/protocol.h (type, rhythm values,
 *     confidence in per mille, hr 0 when unknown, NUL-terminated label);
 *   - the JSON line is exactly the format of docs/ARCHITECTURE.md §3.3;
 *   - on an AFib run, events go out only on change: Learning, then AFib,
 *     and nothing else (no flicker to flood telemetry).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "vigil/protocol.h"
#include "../../src/anomaly/rpeak.h"
#include "../../src/anomaly/rules.h"
#include "../../src/anomaly/events.h"
#include "../../src/anomaly/synth.h"

static int failures;

#define CHECK(cond, ...) do {                                   \
        if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } \
    } while (0)

static void json_of(rhythm_t r, double conf, double hr, uint64_t t_ns,
                    const char *want)
{
    vigil_event_anomaly_t ev;
    char line[192];
    event_anomaly_make(&ev, r, conf, hr, t_ns);
    int n = event_anomaly_json(&ev, line, sizeof line);
    CHECK(n > 0 && (size_t)n < sizeof line, "json length %d", n);
    CHECK(!strcmp(line, want), "json\n    got  %s\n    want %s", line, want);
}

static void test_message(void)
{
    vigil_event_anomaly_t ev;
    event_anomaly_make(&ev, RHYTHM_AFIB, 0.8149, 117.6, 123500000000ull);
    CHECK(ev.type == VIGIL_MSG_EVENT_ANOMALY, "type 0x%x", ev.type);
    CHECK(ev.subtype == 0, "subtype");
    CHECK(ev.rhythm == VIGIL_RHYTHM_AFIB, "rhythm %u", ev.rhythm);
    CHECK(ev.confidence_pm == 815, "confidence_pm %u", ev.confidence_pm);
    CHECK(ev.hr_bpm == 118, "hr %u", ev.hr_bpm);
    CHECK(ev.t_ns == 123500000000ull, "t_ns");
    CHECK(!strcmp(ev.label, "AFib suspected"), "label '%s'", ev.label);
    CHECK(ev.reserved8 == 0 && ev.reserved16 == 0 && ev.reserved32 == 0,
          "reserved fields not zero");

    event_anomaly_make(&ev, RHYTHM_UNKNOWN, -3, -1, 0);
    CHECK(ev.confidence_pm == 0 && ev.hr_bpm == 0, "clamp low");
    event_anomaly_make(&ev, RHYTHM_NORMAL, 7, 1e9, 0);
    CHECK(ev.confidence_pm == 1000 && ev.hr_bpm == 0, "clamp high");
    CHECK(ev.label[VIGIL_LABEL_MAX - 1] == '\0', "label terminated");
}

static void test_json(void)
{
    /* the example line of docs/ARCHITECTURE.md §3.3 */
    json_of(RHYTHM_AFIB, 0.81, 118, 123500000000ull,
            "{\"type\":\"anomaly\",\"t\":123.500,\"rhythm\":\"afib\","
            "\"label\":\"AFib suspected\",\"confidence\":0.81,\"hr\":118}");
    json_of(RHYTHM_UNKNOWN, 0, 0, 5000000ull,
            "{\"type\":\"anomaly\",\"t\":0.005,\"rhythm\":\"unknown\","
            "\"label\":\"Learning\",\"confidence\":0.00,\"hr\":null}");
    json_of(RHYTHM_NORMAL, 0.996, 72, 61999999999ull,
            "{\"type\":\"anomaly\",\"t\":61.999,\"rhythm\":\"normal\","
            "\"label\":\"Normal rhythm\",\"confidence\":1.00,\"hr\":72}");
    json_of(RHYTHM_TACHY, 1, 150, 1000000000ull,
            "{\"type\":\"anomaly\",\"t\":1.000,\"rhythm\":\"tachy\","
            "\"label\":\"Tachycardia\",\"confidence\":1.00,\"hr\":150}");
    json_of(RHYTHM_BRADY, 0.5, 40, 2000000000ull,
            "{\"type\":\"anomaly\",\"t\":2.000,\"rhythm\":\"brady\","
            "\"label\":\"Bradycardia\",\"confidence\":0.50,\"hr\":40}");

    /* a too small buffer truncates, never overflows */
    vigil_event_anomaly_t ev;
    char small[16];
    memset(small, 'x', sizeof small);
    event_anomaly_make(&ev, RHYTHM_AFIB, 0.5, 100, 0);
    int n = event_anomaly_json(&ev, small, sizeof small);
    CHECK(n >= (int)sizeof small && small[sizeof small - 1] == '\0', "truncation");
}

/* Same as main.c: one event at start, then one per rules_feed() change. */
static void test_on_change_only(void)
{
    synth_t s;
    rpeak_t d;
    rules_t r;
    synth_init(&s, 90, SYNTH_AFIB, 20, 7);
    rpeak_init(&d);
    rules_init(&r);

    unsigned events = 1;            /* the start event ("Learning") */
    rhythm_t last = RHYTHM_UNKNOWN;
    for (uint64_t i = 1; i <= 120ull * VIGIL_SAMPLE_HZ; i++) {
        uint32_t rr;
        if (rpeak_feed(&d, i * VIGIL_PERIOD_NS,
                       synth_step(&s, 1.0 / VIGIL_SAMPLE_HZ), &rr)
            && rr && rules_feed(&r, rr)) {
            events++;
            last = r.state;
        }
    }
    printf("  AFib 90 bpm, 2 min: %u events, last %s\n", events, rhythm_label(last));
    CHECK(last == RHYTHM_AFIB, "last event %s", rhythm_label(last));
    CHECK(events <= 3, "%u events in 2 min (flicker)", events);
}

int main(void)
{
    test_message();
    test_json();
    test_on_change_only();
    if (failures) {
        printf("test_events: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_events: all checks passed\n");
    return 0;
}
