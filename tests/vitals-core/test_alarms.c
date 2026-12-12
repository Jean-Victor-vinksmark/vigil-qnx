/*
 * test_alarms.c — host tests for the alarms (alarms.h), run through the
 * whole per-tick pipeline (core.h) on synthetic patients.
 *
 * Criteria from issue #39:
 *   - each scenario raises the right alarm, at the right level, within
 *     10 s (asystole: 4 s after the last beat);
 *   - normal rhythm with noise: no alarm for 5 minutes;
 *   - `chaos.sh kill sensor-rm` raises no clinical alarm.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>

#include "../../src/vitals-core/core.h"
#include "check.h"
#include "patient.h"

#define HZ        VIGIL_SAMPLE_HZ
#define CLINICAL  (VIGIL_ALM_ASYSTOLE | VIGIL_ALM_SPO2_CRIT | VIGIL_ALM_HR_LOW | \
                   VIGIL_ALM_HR_HIGH | VIGIL_ALM_SPO2_LOW)

typedef struct {
    patient_t p;
    core_t    c;
    uint64_t  k;                   /* sample index                           */
    uint32_t  seen;                /* union of every flag seen               */
    uint32_t  seen_after;          /* union of flags seen after `mark`       */
    uint64_t  mark;
    uint32_t  raises;              /* number of 0 -> 1 flag transitions      */
} sim_t;

static void sim_init(sim_t *s, int scen, uint64_t seed)
{
    patient_init(&s->p, scen, seed, 1.0);
    core_init(&s->c);
    s->k = 0;
    s->seen = s->seen_after = s->raises = 0;
    s->mark = 0;
}

/* Run n ticks. lost: 1 = the sensor is gone during these ticks. */
static void sim_run(sim_t *s, uint64_t n, int lost)
{
    for (uint64_t i = 0; i < n; i++, s->k++) {
        vigil_sample_t smp;
        patient_tick(&s->p, 100.0, s->k, &smp);
        uint32_t before = s->c.alarms.flags;
        core_tick(&s->c, lost ? NULL : &smp);
        uint32_t f = s->c.alarms.flags;
        s->raises += (uint32_t)__builtin_popcount(f & ~before);
        s->seen |= f;
        if (s->k >= s->mark)
            s->seen_after |= f;
    }
}

/* Has the patient's true value crossed the alarm threshold? How fast the
 * generator ramps HR or SpO2 after a scenario switch is the patient's
 * physiology, not the monitor's latency, so alarm delays are measured from
 * the moment the true value crosses the threshold. */
static int crossed(const sim_t *s, uint32_t flag)
{
    switch (flag) {
    case VIGIL_ALM_HR_HIGH:  return patient_hr(&s->p) > 140.0;
    case VIGIL_ALM_HR_LOW:   return patient_hr(&s->p) < 40.0;
    case VIGIL_ALM_SPO2_LOW: return patient_spo2(&s->p) < 90.0;
    default:                 return 1;     /* asystole: from the switch     */
    }
}

/* Seconds from the threshold crossing until `flag` is raised, 1e9 if it is
 * not raised within `max_s` of the crossing (or the value never crosses
 * within 60 s). */
static double sim_until(sim_t *s, uint32_t flag, double max_s)
{
    uint64_t cross = UINT64_MAX;
    for (uint64_t i = 0; i < (uint64_t)(60 * HZ); i++) {
        sim_run(s, 1, 0);
        if (cross == UINT64_MAX && crossed(s, flag))
            cross = i;
        if (s->c.alarms.flags & flag)
            return cross == UINT64_MAX ? 0 : (double)(i + 1 - cross) / HZ;
        if (cross != UINT64_MAX && i - cross > (uint64_t)(max_s * HZ))
            break;
    }
    return 1e9;
}

struct expect {
    int         scen;
    uint32_t    flag;
    unsigned    level;
    double      max_s;             /* after the true value crosses the threshold */
    uint32_t    allowed;           /* other flags that may come with it      */
};

static void test_scenarios(void)
{
    static const struct expect ex[] = {
        { P_TACHY,    VIGIL_ALM_HR_HIGH,  VIGIL_ALARM_MEDIUM, 10, 0 },
        { P_BRADY,    VIGIL_ALM_HR_LOW,   VIGIL_ALARM_MEDIUM, 10, 0 },
        { P_DESAT,    VIGIL_ALM_SPO2_LOW, VIGIL_ALARM_MEDIUM, 10, 0 },
        /* asystole: 4 s after the last beat, plus up to one RR (0.83 s) */
        { P_ASYSTOLE, VIGIL_ALM_ASYSTOLE, VIGIL_ALARM_HIGH,   5.0,
          VIGIL_ALM_SPO2_LOW | VIGIL_ALM_SPO2_CRIT },
    };
    for (unsigned i = 0; i < sizeof ex / sizeof ex[0]; i++) {
        double worst = 0;
        for (uint64_t seed = 1; seed <= 5; seed++) {
            sim_t s;
            sim_init(&s, P_NORMAL, seed);
            sim_run(&s, 30 * HZ, 0);
            CHECK(s.c.alarms.flags == 0, "%s seed %llu: alarm 0x%x before the switch",
                  p_names[ex[i].scen], (unsigned long long)seed, s.c.alarms.flags);
            patient_set(&s.p, ex[i].scen);
            s.mark = s.k;
            double t = sim_until(&s, ex[i].flag, ex[i].max_s);
            if (t > worst)
                worst = t;
            CHECK(t <= ex[i].max_s, "%s seed %llu: alarm after %.1f s (max %.1f)",
                  p_names[ex[i].scen], (unsigned long long)seed, t, ex[i].max_s);
            sim_run(&s, 30 * HZ, 0);
            CHECK(s.c.alarms.level == ex[i].level, "%s seed %llu: level %u want %u",
                  p_names[ex[i].scen], (unsigned long long)seed, s.c.alarms.level,
                  ex[i].level);
            uint32_t extra = s.seen_after & ~(ex[i].flag | ex[i].allowed);
            CHECK(extra == 0, "%s seed %llu: unexpected flags 0x%x",
                  p_names[ex[i].scen], (unsigned long long)seed, extra);
        }
        printf("  normal -> %-8s  %-6s alarm %.1f s after the threshold at worst (5 seeds, max %.0f s)\n",
               p_names[ex[i].scen], alarms_level_name(ex[i].level), worst, ex[i].max_s);
    }

    /* AFib: irregular, but no rate or SpO2 alarm from the critical loop
     * (detecting AFib is the AI's job). */
    sim_t s;
    sim_init(&s, P_NORMAL, 9);
    sim_run(&s, 30 * HZ, 0);
    patient_set(&s.p, P_AFIB);
    sim_run(&s, 120 * HZ, 0);
    CHECK((s.seen & CLINICAL) == 0, "afib: flags 0x%x", s.seen);
}

/* Starting directly in a scenario must work too (sensor-rm -s brady). */
static void test_start_in(void)
{
    sim_t s;
    sim_init(&s, P_BRADY, 4);
    double t = sim_until(&s, VIGIL_ALM_HR_LOW, 15);
    CHECK(t < 12, "start in brady: HR_LOW after %.1f s", t);
    sim_run(&s, 30 * HZ, 0);
    CHECK((s.seen & ~VIGIL_ALM_HR_LOW) == 0, "start in brady: flags 0x%x", s.seen);

    sim_init(&s, P_ASYSTOLE, 4);
    t = sim_until(&s, VIGIL_ALM_ASYSTOLE, 10);
    CHECK(t <= 6.5, "start in asystole: alarm after %.1f s", t);

    sim_init(&s, P_NORMAL, 4);
    sim_run(&s, 30 * HZ, 0);
    CHECK(s.seen == 0, "start in normal: flags 0x%x", s.seen);
    printf("  starting in brady / asystole / normal: as expected\n");
}

/* Normal rhythm with noise, 5 minutes, 5 patients: silence. */
static void test_no_false_alarm(void)
{
    for (uint64_t seed = 1; seed <= 5; seed++) {
        sim_t s;
        sim_init(&s, P_NORMAL, seed);
        sim_run(&s, 300 * HZ, 0);
        CHECK(s.seen == 0, "normal seed %llu: flags 0x%x", (unsigned long long)seed, s.seen);
    }
    printf("  normal with noise: no alarm in 5 x 5 min\n");
}

/* Back to normal: the alarm clears once, without blinking. */
static void test_clear(void)
{
    sim_t s;
    sim_init(&s, P_NORMAL, 5);
    sim_run(&s, 30 * HZ, 0);
    patient_set(&s.p, P_TACHY);
    sim_run(&s, 30 * HZ, 0);
    CHECK(s.c.alarms.flags == VIGIL_ALM_HR_HIGH, "tachy flags 0x%x", s.c.alarms.flags);
    patient_set(&s.p, P_NORMAL);
    double cleared = 1e9;
    for (uint64_t i = 0; i < 30 * HZ; i++) {
        sim_run(&s, 1, 0);
        if (s.c.alarms.flags == 0) {
            cleared = (double)(i + 1) / HZ;
            break;
        }
    }
    sim_run(&s, 60 * HZ, 0);
    CHECK(cleared < 12, "tachy cleared after %.1f s", cleared);
    CHECK(s.raises == 1, "raised %u times (blinking?)", s.raises);
    CHECK(s.c.alarms.flags == 0, "flags 0x%x after recovery", s.c.alarms.flags);

    /* Asystole then rhythm back */
    sim_init(&s, P_NORMAL, 6);
    sim_run(&s, 20 * HZ, 0);
    patient_set(&s.p, P_ASYSTOLE);
    sim_run(&s, 10 * HZ, 0);
    CHECK(s.c.alarms.flags & VIGIL_ALM_ASYSTOLE, "asystole flags 0x%x", s.c.alarms.flags);
    patient_set(&s.p, P_NORMAL);
    sim_run(&s, 5 * HZ, 0);
    CHECK(!(s.c.alarms.flags & VIGIL_ALM_ASYSTOLE), "asystole not cleared: 0x%x",
          s.c.alarms.flags);
    printf("  alarms clear once the patient recovers (tachy after %.1f s), no blinking\n",
           cleared);
}

/* Sensor-rm killed: no clinical alarm. */
static void test_sensor_loss(void)
{
    sim_t s;
    sim_init(&s, P_NORMAL, 8);
    sim_run(&s, 20 * HZ, 0);
    for (int kill = 0; kill < 50; kill++) {          /* chaos.sh storm 50 */
        sim_run(&s, 2, 1);
        sim_run(&s, 123, 0);
    }
    CHECK(s.seen == 0, "storm: flags 0x%x", s.seen);

    /* A 1 s outage: technical alarm only, gone when samples are back. */
    sim_run(&s, HZ, 1);
    CHECK(s.c.alarms.flags == VIGIL_ALM_SENSOR_LOST, "outage flags 0x%x", s.c.alarms.flags);
    CHECK(s.c.alarms.level == VIGIL_ALARM_LOW, "outage level %u", s.c.alarms.level);
    sim_run(&s, 1, 0);
    CHECK(s.c.alarms.flags == 0, "after outage flags 0x%x", s.c.alarms.flags);

    /* A 6 s outage is not an asystole when the signal comes back. */
    sim_run(&s, 6 * HZ, 1);
    s.mark = s.k;
    sim_run(&s, 20 * HZ, 0);
    CHECK((s.seen_after & CLINICAL) == 0, "after 6 s outage: flags 0x%x", s.seen_after);

    /* 200 ms is under the 250 ms limit: not even a technical alarm. */
    s.seen = 0;
    sim_run(&s, HZ / 5, 1);
    sim_run(&s, 5 * HZ, 0);
    CHECK(s.seen == 0, "200 ms gap: flags 0x%x", s.seen);
    printf("  kill storm: no alarm; 1 s outage: SENSOR_LOST (LOW) only; "
           "6 s outage: no false asystole\n");
}

int main(void)
{
    printf("test_alarms: signal from %s\n", PATIENT_SOURCE);
    test_scenarios();
    test_start_in();
    test_no_false_alarm();
    test_clear();
    test_sensor_loss();
    return check_report("test_alarms");
}
