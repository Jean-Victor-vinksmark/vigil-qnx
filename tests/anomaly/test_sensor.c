/*
 * test_sensor.c — anomaly against the real sensor signal (W2's generator).
 *
 * On the target, anomaly does not see synth.h: it reads the ECG that
 * sensor-rm makes with src/sensor-rm/scenario.h. This runs that exact
 * generator through anomaly's pipeline (rpeak.h -> rules.h) for each
 * scenario, with both detectors (v1 rules, v2 model), and checks what the
 * dashboard banner would show after 60 s, and that a switch from AFib
 * back to normal clears it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>

#include "vigil/protocol.h"
#include "../../src/sensor-rm/scenario.h"
#include "../../src/anomaly/rpeak.h"
#include "../../src/anomaly/rules.h"

static int failures;

#define CHECK(cond, ...) do {                                   \
        if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } \
    } while (0)

typedef struct { rhythm_t final; double first_afib_s; unsigned afib_beats; } out_t;

/* scenario a for split_s seconds, then scenario b until secs */
static out_t run(vigil_scenario_t a, vigil_scenario_t b, double split_s,
                 double secs, int model, uint64_t seed)
{
    scen_gen_t g;
    rpeak_t d;
    rules_t r;
    scen_init(&g, a, seed);
    rpeak_init(&d);
    rules_init(&r);
    r.use_model = model;
    out_t o = { RHYTHM_UNKNOWN, -1, 0 };
    for (uint64_t i = 1; i <= (uint64_t)(secs * VIGIL_SAMPLE_HZ); i++) {
        double t = (double)i / VIGIL_SAMPLE_HZ;
        if (t >= split_s && g.scenario != b)
            scen_set(&g, b);
        vigil_sample_t s;
        scen_sample(&g, t, &s);
        uint32_t rr;
        if (rpeak_feed(&d, i * VIGIL_PERIOD_NS, s.ecg_uv, &rr) && rr) {
            rules_feed(&r, rr);
            if (r.state == RHYTHM_AFIB) {
                o.afib_beats++;
                if (o.first_afib_s < 0) o.first_afib_s = t;
            }
        }
    }
    o.final = r.state;
    return o;
}

int main(void)
{
    static const struct { vigil_scenario_t sc; rhythm_t want; } cases[] = {
        { VIGIL_SCEN_NORMAL, RHYTHM_NORMAL },
        { VIGIL_SCEN_TACHY,  RHYTHM_TACHY  },
        { VIGIL_SCEN_BRADY,  RHYTHM_BRADY  },
        { VIGIL_SCEN_AFIB,   RHYTHM_AFIB   },
        { VIGIL_SCEN_DESAT,  RHYTHM_NORMAL },   /* SpO2 drop, regular rhythm */
    };
    for (int model = 0; model <= 1; model++) {
        for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            for (uint64_t seed = 1; seed <= 3; seed++) {
                out_t o = run(cases[i].sc, cases[i].sc, 0, 60, model, seed);
                if (seed == 1)
                    printf("%s  sensor %-8s -> %-15s afib_at=%5.1f s\n",
                           model ? "v2" : "v1", scen_name(cases[i].sc),
                           rhythm_label(o.final), o.first_afib_s);
                CHECK(o.final == cases[i].want, "%s %s seed %llu: %s",
                      model ? "v2" : "v1", scen_name(cases[i].sc),
                      (unsigned long long)seed, rhythm_label(o.final));
                if (cases[i].want == RHYTHM_AFIB)
                    CHECK(o.first_afib_s < 30, "%s afib seed %llu at %.1f s",
                          model ? "v2" : "v1", (unsigned long long)seed, o.first_afib_s);
                else
                    CHECK(o.afib_beats == 0, "%s %s seed %llu: %u beats flagged AFib",
                          model ? "v2" : "v1", scen_name(cases[i].sc),
                          (unsigned long long)seed, o.afib_beats);
            }
        }
        /* chaos.sh / dashboard switch: AFib for 60 s, then normal */
        out_t o = run(VIGIL_SCEN_AFIB, VIGIL_SCEN_NORMAL, 60, 120, model, 5);
        printf("%s  sensor afib -> normal -> %s\n", model ? "v2" : "v1", rhythm_label(o.final));
        CHECK(o.final == RHYTHM_NORMAL, "%s afib -> normal: %s", model ? "v2" : "v1",
              rhythm_label(o.final));
    }
    if (failures) {
        printf("test_sensor: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    printf("test_sensor: all checks passed\n");
    return EXIT_SUCCESS;
}
