/*
 * Vigil — shared definitions between all processes.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_PROTOCOL_H
#define VIGIL_PROTOCOL_H

#include <stdint.h>

#define VIGIL_SENSOR_PATH   "/dev/vigil/vitals"
#define VIGIL_CTL_PATH      "/dev/vigil/ctl"     /* scenario control (W2)  */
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

/* Clinical scenario played by sensor-rm. Text names for /dev/vigil/ctl:
 * normal, tachy, brady, afib, desat, asystole. */
typedef enum vigil_scenario {
    VIGIL_SCEN_NORMAL   = 0,   /* sinus rhythm, 72 bpm                       */
    VIGIL_SCEN_TACHY    = 1,   /* sinus tachycardia, ~150 bpm                */
    VIGIL_SCEN_BRADY    = 2,   /* sinus bradycardia, ~35 bpm                 */
    VIGIL_SCEN_AFIB     = 3,   /* irregular RR, no P wave                    */
    VIGIL_SCEN_DESAT    = 4,   /* SpO2 drifts down to 85 %                   */
    VIGIL_SCEN_ASYSTOLE = 5,   /* flat line                                  */
    VIGIL_SCEN_COUNT
} vigil_scenario_t;

/* Alarm levels computed by vitals-core (IEC 60601-1-8 style priorities). */
typedef enum vigil_alarm {
    VIGIL_ALARM_NONE   = 0,
    VIGIL_ALARM_LOW    = 1,
    VIGIL_ALARM_MEDIUM = 2,
    VIGIL_ALARM_HIGH   = 3,
} vigil_alarm_t;

#ifdef __QNX__
#include <devctl.h>
/* devctl() command: fetch the latest sample in binary form. */
#define DCMD_VIGIL_GET_SAMPLE  __DIOF(_DCMD_MISC, 0x01, vigil_sample_t)
/* devctl() command: switch scenario (uint32_t vigil_scenario_t). Only on a
 * file descriptor opened for writing on VIGIL_CTL_PATH; EINVAL if unknown. */
#define DCMD_VIGIL_SET_SCENARIO __DIOT(_DCMD_MISC, 0x02, uint32_t)
#endif

#endif /* VIGIL_PROTOCOL_H */
