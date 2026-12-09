/*
 * Vigil — shared definitions between all processes.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_PROTOCOL_H
#define VIGIL_PROTOCOL_H

#include <stdint.h>

#define VIGIL_SENSOR_PATH   "/dev/vigil/vitals"
#define VIGIL_SAMPLE_HZ     250u                 /* ECG sampling rate      */
#define VIGIL_PERIOD_NS     (1000000000ull / VIGIL_SAMPLE_HZ)

/* One snapshot of the patient's vitals, produced by sensor-rm. */
typedef struct vigil_sample {
    uint64_t seq;          /* monotonically increasing sample counter     */
    uint64_t t_ns;         /* CLOCK_MONOTONIC timestamp, nanoseconds      */
    int32_t  ecg_uv;       /* ECG lead II, microvolts                     */
    uint16_t spo2_x10;     /* SpO2 in tenths of a percent (985 = 98.5 %)  */
    uint16_t resp_rpm;     /* respiration rate, breaths per minute        */
    uint16_t sys_mmhg;     /* systolic blood pressure                     */
    uint16_t dia_mmhg;     /* diastolic blood pressure                    */
} vigil_sample_t;

/* Alarm levels computed by vitals-core (IEC 60601-1-8 style priorities). */
typedef enum vigil_alarm {
    VIGIL_ALARM_NONE   = 0,
    VIGIL_ALARM_LOW    = 1,
    VIGIL_ALARM_MEDIUM = 2,
    VIGIL_ALARM_HIGH   = 3,
} vigil_alarm_t;

/* Alarm conditions raised by vitals-core, as a bitmask. The overall level
 * (vigil_alarm_t) is the highest level among the active conditions.
 * Thresholds and delays: docs/VITALS-CORE.md, "Alarms". */
#define VIGIL_ALM_ASYSTOLE     (1u << 0)   /* HIGH: no R peak for > 4 s       */
#define VIGIL_ALM_SPO2_CRIT    (1u << 1)   /* HIGH: SpO2 < 85 %               */
#define VIGIL_ALM_HR_LOW       (1u << 2)   /* MEDIUM: HR < 40 bpm             */
#define VIGIL_ALM_HR_HIGH      (1u << 3)   /* MEDIUM: HR > 140 bpm            */
#define VIGIL_ALM_SPO2_LOW     (1u << 4)   /* MEDIUM: SpO2 < 90 %             */
#define VIGIL_ALM_SENSOR_LOST  (1u << 5)   /* LOW (technical): no sample > 250 ms */

#ifdef __QNX__
#include <devctl.h>
/* devctl() command: fetch the latest sample in binary form. */
#define DCMD_VIGIL_GET_SAMPLE  __DIOF(_DCMD_MISC, 0x01, vigil_sample_t)
#endif

#endif /* VIGIL_PROTOCOL_H */
