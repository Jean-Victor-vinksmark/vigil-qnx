/*
 * alarms.h — clinical and technical alarms, computed in the critical loop.
 *
 * Alarms come from vitals-core and never from the AI: the AI (anomaly) is
 * a non-critical process that may be dead or slow at any time.
 *
 *   condition      raised when                       level    confirm  clears when (for 3 s)
 *   ASYSTOLE       no R peak for > 4 s of signal     HIGH     -        2 beats
 *   SPO2_CRIT      SpO2 < 85.0 %                     HIGH     1 s      SpO2 >= 86.0 %
 *   HR_LOW         HR < 40 bpm                       MEDIUM   2 s      HR >= 45 bpm
 *   HR_HIGH        HR > 140 bpm                      MEDIUM   2 s      HR <= 135 bpm
 *   SPO2_LOW       SpO2 < 90.0 %                     MEDIUM   1 s      SpO2 >= 91.0 %
 *   SENSOR_LOST    no sample for > 250 ms            LOW      -        a sample arrives
 *
 * - "confirm": the condition must hold that long before the alarm sounds,
 *   so a single odd beat or reading never raises it.
 * - The clear thresholds sit away from the raise thresholds (hysteresis)
 *   and must hold for 3 s, so an alarm never blinks on and off.
 * - All delays count *signal time*: the time covered by samples, with each
 *   step capped at 100 ms. While the sensor is gone, the clinical alarms
 *   are frozen (we know nothing new about the patient) and only the
 *   technical SENSOR_LOST alarm can change. A sensor-rm restart (a few ms)
 *   therefore never raises a clinical alarm, and a long outage does not
 *   count as asystole when the signal comes back.
 * - HR alarms are not evaluated while ASYSTOLE is active (the HR value is
 *   then the last known one and means nothing).
 *
 * Plain C with no QNX API, O(1) per tick. Tested on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_ALARMS_H
#define VIGIL_CORE_ALARMS_H

#include <stdint.h>
#include <string.h>

#include "vigil/protocol.h"

#define ALM_ASYSTOLE_MS     4000u
#define ALM_HR_LOW          40u
#define ALM_HR_LOW_CLEAR    45u
#define ALM_HR_HIGH         140u
#define ALM_HR_HIGH_CLEAR   135u
#define ALM_SPO2_LOW_X10    900u
#define ALM_SPO2_LOW_CLR    910u
#define ALM_SPO2_CRIT_X10   850u
#define ALM_SPO2_CRIT_CLR   860u
#define ALM_HR_CONFIRM_MS   2000u
#define ALM_SPO2_CONFIRM_MS 1000u
#define ALM_CLEAR_MS        3000u
#define ALM_ASYS_CLEAR_BEATS 2u
#define ALM_SENSOR_LOST_MS  250u
#define ALM_MAX_STEP_MS     100u   /* longer steps are gaps, not signal time */

/* One alarm condition with a raise delay and a clear delay. */
typedef struct alm_cond {
    int      active;
    uint64_t raise_us;             /* signal time the raise test has held    */
    uint64_t clear_us;             /* signal time the clear test has held    */
} alm_cond_t;

typedef struct alarms {
    alm_cond_t hr_low, hr_high, spo2_low, spo2_crit;
    int        asystole;
    unsigned   asys_beats;         /* beats since asystole was raised        */
    uint64_t   no_beat_us;         /* signal time since the last beat        */
    int        sensor_lost;

    uint64_t   t_prev;             /* t_ns of the previous sample            */
    uint32_t   flags;              /* VIGIL_ALM_* currently active           */
    uint8_t    level;              /* vigil_alarm_t                          */
    uint32_t   raised[6];          /* times each condition was raised        */
} alarms_t;

static inline void alarms_init(alarms_t *a)
{
    memset(a, 0, sizeof *a);
}

/* Advance one condition by dt_us of signal time. Returns 1 if it was just
 * raised. */
static inline int alm_step(alm_cond_t *c, int raise_test, int clear_test,
                           uint64_t dt_us, uint32_t confirm_ms)
{
    if (!c->active) {
        c->raise_us = raise_test ? c->raise_us + dt_us : 0;
        if (raise_test && c->raise_us >= confirm_ms * 1000ull) {
            c->active = 1;
            c->clear_us = 0;
            return 1;
        }
        return 0;
    }
    c->clear_us = clear_test ? c->clear_us + dt_us : 0;
    if (c->clear_us >= ALM_CLEAR_MS * 1000ull) {
        c->active = 0;
        c->raise_us = 0;
    }
    return 0;
}

static inline void alm_summarize(alarms_t *a)
{
    uint32_t f = 0;
    if (a->asystole)          f |= VIGIL_ALM_ASYSTOLE;
    if (a->spo2_crit.active)  f |= VIGIL_ALM_SPO2_CRIT;
    if (a->hr_low.active)     f |= VIGIL_ALM_HR_LOW;
    if (a->hr_high.active)    f |= VIGIL_ALM_HR_HIGH;
    if (a->spo2_low.active)   f |= VIGIL_ALM_SPO2_LOW;
    if (a->sensor_lost)       f |= VIGIL_ALM_SENSOR_LOST;
    a->flags = f;

    if (f & (VIGIL_ALM_ASYSTOLE | VIGIL_ALM_SPO2_CRIT))
        a->level = VIGIL_ALARM_HIGH;
    else if (f & (VIGIL_ALM_HR_LOW | VIGIL_ALM_HR_HIGH | VIGIL_ALM_SPO2_LOW))
        a->level = VIGIL_ALARM_MEDIUM;
    else if (f & VIGIL_ALM_SENSOR_LOST)
        a->level = VIGIL_ALARM_LOW;
    else
        a->level = VIGIL_ALARM_NONE;
}

/*
 * A fresh sample at t_ns. `ready` is 0 while the R-peak detector is still
 * learning (no rhythm verdict yet); `beat` is 1 if a beat was confirmed on
 * this sample; hr_bpm is the current HR (0 = unknown).
 */
static inline void alarms_on_sample(alarms_t *a, uint64_t t_ns, int ready, int beat,
                                    unsigned hr_bpm, unsigned spo2_x10)
{
    /* Signal time since the previous sample, in µs. A step longer than
     * 100 ms is a sensor gap: it adds no signal time. */
    uint64_t dt = 0;
    if (a->t_prev && t_ns > a->t_prev && t_ns - a->t_prev <= ALM_MAX_STEP_MS * 1000000ull)
        dt = (t_ns - a->t_prev) / 1000u;
    a->t_prev = t_ns;
    a->sensor_lost = 0;

    /* Asystole */
    if (ready) {
        if (beat) {
            a->no_beat_us = 0;
            if (a->asystole && ++a->asys_beats >= ALM_ASYS_CLEAR_BEATS)
                a->asystole = 0;
        } else {
            a->no_beat_us += dt;
        }
        if (!a->asystole && a->no_beat_us > ALM_ASYSTOLE_MS * 1000ull) {
            a->asystole = 1;
            a->asys_beats = 0;
            a->raised[0]++;
        }
    }

    /* Heart rate (meaningless during asystole: hold the HR conditions) */
    if (ready && !a->asystole && hr_bpm > 0) {
        a->raised[2] += (uint32_t)alm_step(&a->hr_low, hr_bpm < ALM_HR_LOW,
                                           hr_bpm >= ALM_HR_LOW_CLEAR, dt, ALM_HR_CONFIRM_MS);
        a->raised[3] += (uint32_t)alm_step(&a->hr_high, hr_bpm > ALM_HR_HIGH,
                                           hr_bpm <= ALM_HR_HIGH_CLEAR, dt, ALM_HR_CONFIRM_MS);
    }

    /* SpO2 (0 = no reading) */
    if (spo2_x10 > 0) {
        a->raised[1] += (uint32_t)alm_step(&a->spo2_crit, spo2_x10 < ALM_SPO2_CRIT_X10,
                                           spo2_x10 >= ALM_SPO2_CRIT_CLR, dt, ALM_SPO2_CONFIRM_MS);
        a->raised[4] += (uint32_t)alm_step(&a->spo2_low, spo2_x10 < ALM_SPO2_LOW_X10,
                                           spo2_x10 >= ALM_SPO2_LOW_CLR, dt, ALM_SPO2_CONFIRM_MS);
    }

    alm_summarize(a);
}

/* A tick without a sample. gap_ms is how long the sensor has been silent. */
static inline void alarms_on_gap(alarms_t *a, uint32_t gap_ms)
{
    if (!a->sensor_lost && gap_ms > ALM_SENSOR_LOST_MS) {
        a->sensor_lost = 1;
        a->raised[5]++;
    }
    alm_summarize(a);
}

static inline const char *alarms_level_name(unsigned level)
{
    static const char *const names[] = { "none", "LOW", "MEDIUM", "HIGH" };
    return level < 4 ? names[level] : "?";
}

#endif /* VIGIL_CORE_ALARMS_H */
