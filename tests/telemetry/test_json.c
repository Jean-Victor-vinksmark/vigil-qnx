/*
 * Host tests for src/telemetry/json.h: every line type against the exact
 * text of the contract (docs/ARCHITECTURE.md §3.3), the limits, and
 * hostile text from another process.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>

#include "../../src/telemetry/json.h"
#include "../vitals-core/check.h"

static char buf[JSON_LINE_MAX];

/* Number of values in the last array of the line in buf. */
static unsigned last_array_len(size_t len)
{
    unsigned n = 0;
    for (size_t i = len; i > 0 && buf[i - 1] != '['; i--)
        n += buf[i - 1] == ',';
    return n + 1;
}

#define LINE(call, expected)                                                \
    do {                                                                    \
        size_t n_ = (call);                                                 \
        CHECK(n_ == strlen(expected) && memcmp(buf, expected, n_) == 0,     \
              "\n  got      %.*s\n  expected %s", (int)n_, buf, expected);  \
    } while (0)

int main(void)
{
    LINE(json_hello(buf, sizeof buf, 120002000000ull),
         "{\"type\":\"hello\",\"t\":120.002,\"v\":1,\"sample_hz\":250,\"period_us\":4000}\n");
    LINE(json_link(buf, sizeof buf, 130100000000ull, 0),
         "{\"type\":\"link\",\"t\":130.100,\"core\":false}\n");

    /* core: the example of §3.3 */
    static vigil_core_state_reply_t r = {
        .state = { .seq = 30864, .t_ns = 123456000000ull, .samples_lost = 3,
                   .sensor_reconnects = 1, .worst_jitter_us = 41, .max_jitter_us = 63,
                   .worst_exec_us = 12, .alarm_flags = VIGIL_ALM_HR_HIGH, .hr_bpm = 72,
                   .spo2_x10 = 985, .resp_rpm = 14, .sys_mmhg = 120, .dia_mmhg = 80,
                   .alarm = VIGIL_ALARM_MEDIUM, .sensor_ok = 1, .pid = 4100 },
        .ecg_first = 30852, .ecg_count = 5,
        .ecg = { 812, -790, VIGIL_ECG_GAP, VIGIL_ECG_GAP, 640 },
    };
    LINE(json_core(buf, sizeof buf, &r),
         "{\"type\":\"core\",\"t\":123.456,\"pid\":4100,\"seq\":30864,"
         "\"hr\":72,\"spo2\":98.5,\"resp\":14,\"sys\":120,\"dia\":80,"
         "\"alarm\":2,\"alarms\":[\"HR_HIGH\"],"
         "\"jitter_us\":41,\"jitter_max_us\":63,\"exec_us\":12,"
         "\"missed\":0,\"lost\":3,\"reconnects\":1,\"sensor_ok\":true,"
         "\"ecg_first\":30852,\"ecg_dropped\":0,\"ecg\":[812,-790,null,null,640]}\n");

    /* nothing known yet: null, not 0; several alarms; no sample */
    static vigil_core_state_reply_t empty = {
        .state = { .alarm_flags = VIGIL_ALM_ASYSTOLE | VIGIL_ALM_SENSOR_LOST, .alarm = 3 } };
    json_core(buf, sizeof buf, &empty);
    CHECK(strstr(buf, "\"hr\":null,\"spo2\":null,\"resp\":null,\"sys\":null,\"dia\":null"), "%s", buf);
    CHECK(strstr(buf, "\"alarms\":[\"ASYSTOLE\",\"SENSOR_LOST\"]"), "%s", buf);
    CHECK(strstr(buf, "\"ecg\":[]}\n"), "%s", buf);

    /* the biggest line possible must fit in JSON_LINE_MAX */
    static vigil_core_state_reply_t big;
    memset(&big, 0xff, sizeof big);
    for (unsigned i = 0; i < VIGIL_ECG_BATCH_MAX; i++)
        big.ecg[i] = INT32_MIN + 1;
    size_t n = json_core(buf, sizeof buf, &big);       /* ecg_count is absurd too */
    CHECK(n > 6000 && buf[n - 1] == '\n', "biggest core line: %zu bytes", n);
    CHECK(last_array_len(n) == VIGIL_ECG_BATCH_MAX, "every sample is there (%u)", last_array_len(n));
    /* and a buffer that is too small gives no line rather than half of one */
    CHECK(json_core(buf, 200, &r) == 0, "truncated line");
    CHECK(json_core(buf, 0, &r) == 0, "no room at all");

    vigil_event_restart_t rs = { .cause = VIGIL_CAUSE_KILLED, .detail = 9, .restart_us = 420,
                                 .t_ns = 123460000000ull, .count = 3, .pid = 4213,
                                 .proc = "sensor-rm" };
    LINE(json_restart(buf, sizeof buf, &rs),
         "{\"type\":\"restart\",\"t\":123.460,\"proc\":\"sensor-rm\",\"cause\":\"killed\","
         "\"detail\":9,\"ms\":0.420,\"count\":3,\"pid\":4213}\n");
    vigil_event_restart_t failed = { .cause = VIGIL_CAUSE_FAILED, .t_ns = 140020000000ull,
                                     .count = 10, .proc = "anomaly" };
    LINE(json_restart(buf, sizeof buf, &failed),
         "{\"type\":\"restart\",\"t\":140.020,\"proc\":\"anomaly\",\"cause\":\"failed\","
         "\"detail\":0,\"ms\":null,\"count\":10,\"pid\":null}\n");

    vigil_event_anomaly_t an = { .rhythm = VIGIL_RHYTHM_AFIB, .confidence_pm = 810,
                                 .t_ns = 123500000000ull, .hr_bpm = 118,
                                 .label = "AFib suspected" };
    LINE(json_anomaly(buf, sizeof buf, &an),
         "{\"type\":\"anomaly\",\"t\":123.500,\"rhythm\":\"afib\",\"label\":\"AFib suspected\","
         "\"confidence\":0.810,\"hr\":118}\n");

    /* out-of-range values, text without NUL, quotes, control and 8-bit bytes */
    memset(an.label, 'x', sizeof an.label);
    memcpy(an.label, "a\"b\\c\n\xff", 7);
    an.rhythm = 200;
    an.confidence_pm = 65535;
    an.hr_bpm = 0;
    LINE(json_anomaly(buf, sizeof buf, &an),
         "{\"type\":\"anomaly\",\"t\":123.500,\"rhythm\":\"unknown\","
         "\"label\":\"a\\\"b\\\\c??xxxxxxxxxxxxxxxxxxxxxxxxx\","
         "\"confidence\":1.000,\"hr\":null}\n");

    /* histogram: the window is the difference, trailing zeros trimmed */
    static vigil_core_hist_reply_t a = { .t_ns = 123000000000ull, .bucket_us = 10,
                                         .count = { 100, 5, 0, 7 } };
    static vigil_core_hist_reply_t c = { .t_ns = 124000000000ull, .bucket_us = 10,
                                         .count = { 330, 23, 2, 7 } };
    LINE(json_hist(buf, sizeof buf, &a, &c),
         "{\"type\":\"hist\",\"t\":124.000,\"bucket_us\":10,\"window_s\":1.000,"
         "\"counts\":[230,18,2]}\n");
    for (unsigned i = 0; i < VIGIL_HIST_BUCKETS; i++)
        c.count[i] = UINT32_MAX;
    n = json_hist(buf, sizeof buf, &a, &c);
    CHECK(n > 0 && last_array_len(n) == VIGIL_HIST_BUCKETS, "full histogram fits (%u)", last_array_len(n));

    return check_report("test_json");
}
