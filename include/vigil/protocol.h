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

/* Alarm conditions raised by vitals-core, as a bitmask. The overall level
 * (vigil_alarm_t) is the highest level among the active conditions.
 * Thresholds and delays: docs/VITALS-CORE.md, "Alarms". */
#define VIGIL_ALM_ASYSTOLE     (1u << 0)   /* HIGH: no R peak for > 4 s       */
#define VIGIL_ALM_SPO2_CRIT    (1u << 1)   /* HIGH: SpO2 < 85 %               */
#define VIGIL_ALM_HR_LOW       (1u << 2)   /* MEDIUM: HR < 40 bpm             */
#define VIGIL_ALM_HR_HIGH      (1u << 3)   /* MEDIUM: HR > 140 bpm            */
#define VIGIL_ALM_SPO2_LOW     (1u << 4)   /* MEDIUM: SpO2 < 90 %             */
#define VIGIL_ALM_SENSOR_LOST  (1u << 5)   /* LOW (technical): no sample > 250 ms */

/* ---- vitals-core state server (W1 #40, contract #19) -------------------
 *
 * vitals-core registers VIGIL_CORE_NAME with name_attach(). A client
 * (telemetry) does name_open(VIGIL_CORE_NAME, 0), then MsgSend()s a
 * vigil_core_msg_t and gets back a vigil_core_state_reply_t, truncated
 * after ecg_count samples. The server is stateless: each client says which
 * ECG samples it already has (ecg_after), so several clients never steal
 * samples from each other. Requests from threads above priority 49 are
 * refused (EPERM): nobody may preempt the critical loop through it.
 */
#define VIGIL_CORE_NAME        "vigil/core"

/* Message types: above _IO_MAX (0x1FF), the range QNX reserves for I/O. */
#define VIGIL_MSG_BASE         0x5600u
#define VIGIL_MSG_CORE_GET_STATE   (VIGIL_MSG_BASE + 0x01)
#define VIGIL_MSG_CORE_GET_HIST    (VIGIL_MSG_BASE + 0x02)

#define VIGIL_ECG_BATCH_MAX    500u          /* 2 s at 250 Hz              */
#define VIGIL_ECG_GAP          INT32_MIN     /* no sample on that tick     */

/* Snapshot of the critical loop, refreshed on every tick. */
typedef struct vigil_core_state {
    uint64_t seq;               /* tick number since vitals-core started    */
    uint64_t t_ns;              /* CLOCK_MONOTONIC at that tick             */
    uint64_t missed_total;      /* missed deadlines since start (must be 0) */
    uint64_t samples_lost;      /* ticks without a sample (sensor gone)     */
    uint64_t sensor_reconnects;
    uint64_t beats;             /* R peaks detected since start             */
    uint32_t worst_jitter_us;   /* worst lateness over the last second      */
    uint32_t max_jitter_us;     /* worst lateness since start               */
    uint32_t worst_exec_us;     /* worst tick execution time, last second   */
    uint32_t alarm_flags;       /* VIGIL_ALM_* currently active             */
    int32_t  ecg_uv;            /* last sample (held during a gap)          */
    uint32_t last_rr_ms;        /* last RR interval, 0 if none              */
    uint16_t hr_bpm;            /* heart rate, 0 if unknown                 */
    uint16_t spo2_x10;
    uint16_t resp_rpm;
    uint16_t sys_mmhg;
    uint16_t dia_mmhg;
    uint8_t  alarm;             /* vigil_alarm_t: highest active level      */
    uint8_t  sensor_ok;         /* 1 if this tick had a fresh sample        */
    uint32_t pid;               /* vitals-core pid: changes on a restart    */
    uint32_t reserved[2];
} vigil_core_state_t;

typedef struct vigil_core_msg {
    uint16_t type;              /* VIGIL_MSG_CORE_GET_STATE                 */
    uint16_t subtype;           /* 0                                        */
    uint32_t max_ecg;           /* at most this many ECG samples (<= 500)   */
    uint64_t ecg_after;         /* send samples of ticks > ecg_after; 0 =
                                   the last max_ecg samples                 */
} vigil_core_msg_t;

typedef struct vigil_core_state_reply {
    vigil_core_state_t state;
    uint64_t ecg_first;         /* tick seq of ecg[0]                       */
    uint32_t ecg_count;         /* valid entries in ecg[]                   */
    uint32_t ecg_dropped;       /* asked for but already overwritten        */
    int32_t  ecg[VIGIL_ECG_BATCH_MAX]; /* uV, or VIGIL_ECG_GAP              */
} vigil_core_state_reply_t;

/* Reply to VIGIL_MSG_CORE_GET_HIST (request: a vigil_core_msg_t whose other
 * fields are ignored). Cumulative histogram of the loop's lateness since
 * vitals-core started: count[i] = ticks that woke between i*10 and
 * (i+1)*10 us after their slot; the last bucket is ">= 4 ms". To measure
 * a time window, read it twice and subtract. */
#define VIGIL_HIST_BUCKET_US   10u
#define VIGIL_HIST_BUCKETS     401u          /* 400 x 10 us + ">= 4 ms"    */

typedef struct vigil_core_hist_reply {
    uint64_t ticks;             /* sum of count[]                           */
    uint64_t t_ns;              /* CLOCK_MONOTONIC when it was read         */
    uint32_t bucket_us;         /* VIGIL_HIST_BUCKET_US                     */
    uint32_t nbuckets;          /* VIGIL_HIST_BUCKETS                       */
    uint32_t max_late_us;       /* worst lateness since start               */
    uint32_t pid;               /* vitals-core pid                          */
    uint32_t count[VIGIL_HIST_BUCKETS];
    uint32_t reserved;
} vigil_core_hist_reply_t;

/* Bytes of a reply that carries n ECG samples. */
#define VIGIL_CORE_REPLY_SIZE(n) \
    (sizeof(vigil_core_state_reply_t) - sizeof(int32_t) * (VIGIL_ECG_BATCH_MAX - (n)))

/* ---- heartbeats to guardian (W3 #12, W1 #42) ---------------------------
 *
 * guardian registers VIGIL_GUARDIAN_NAME with name_attach(). Each process
 * it supervises connects with name_open() and sends a pulse every
 * VIGIL_HB_PERIOD_MS: code VIGIL_PULSE_HEARTBEAT, value = the sender's pid.
 * No pulse for VIGIL_HB_TIMEOUT_MS = hung: guardian kills and restarts it.
 * Processes other than vitals-core use the helper of vigil/heartbeat.h.
 */
#define VIGIL_GUARDIAN_NAME    "vigil/guardian"
#define VIGIL_PULSE_HEARTBEAT  0x48          /* 'H', in 0.._PULSE_CODE_MAXAVAIL */
#define VIGIL_HB_PERIOD_MS     100u
#define VIGIL_HB_TIMEOUT_MS    300u

/* ---- events to telemetry (W4 #19 #21, W3 #15, W5 #30) ------------------
 *
 * telemetry registers VIGIL_TELEMETRY_NAME with name_attach(). guardian
 * (restarts) and anomaly (detections) connect with name_open() and
 * MsgSend() one event; the reply is empty, status EOK.
 *
 * Rules for senders, so that a dead or hung telemetry never blocks them:
 *   - arm TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
 *     NULL, &VIGIL_EVENT_TIMEOUT_NS, NULL) right before each MsgSend();
 *   - on ETIMEDOUT: keep the connection and do not send the event again,
 *     telemetry may have taken it already;
 *   - on any other error (EBADF, ESRCH...: telemetry died): name_close()
 *     and name_open() again before the next event;
 *   - name_open() has NO bound: it waits for a frozen telemetry. A process
 *     that must never wait (guardian!) calls it, and better the whole
 *     sending, from a helper thread, like event_thread() of anomaly.
 * Events are best effort: the patient never depends on them.
 *
 * TimerTimeout() only works here because telemetry's channel has no
 * _NTO_CHF_UNBLOCK. A plain name_attach() sets that flag, and then a frozen
 * server holds its clients whatever their timeout (measured on QNX 8.0).
 *
 * telemetry replies (MsgReply) as soon as it has copied the message, before
 * any formatting: with priority inheritance its receive thread briefly
 * runs at the sender's priority (guardian: 60), so that work stays tiny.
 */
#define VIGIL_TELEMETRY_NAME   "vigil/telemetry"
#define VIGIL_TELEMETRY_PORT   7070          /* TCP, JSON lines to the host */
#define VIGIL_EVENT_TIMEOUT_NS 1000000ull    /* 1 ms max blocked in MsgSend */

#define VIGIL_MSG_EVENT_RESTART    (VIGIL_MSG_BASE + 0x10)
#define VIGIL_MSG_EVENT_ANOMALY    (VIGIL_MSG_BASE + 0x11)

#define VIGIL_PROC_NAME_MAX    16            /* "vitals-core" + NUL fits    */
#define VIGIL_LABEL_MAX        32

/* Why guardian restarted (or gave up on) a process. */
typedef enum vigil_restart_cause {
    VIGIL_CAUSE_KILLED = 0,     /* died on a signal (detail = signal)       */
    VIGIL_CAUSE_EXITED = 1,     /* exited by itself (detail = exit status)  */
    VIGIL_CAUSE_HANG   = 2,     /* no heartbeat for VIGIL_HB_TIMEOUT_MS     */
    VIGIL_CAUSE_FAILED = 3,     /* restart budget spent: guardian gave up,
                                   the process stays down (pid = 0)         */
} vigil_restart_cause_t;

/* guardian -> telemetry, once per restart (or once when giving up). */
typedef struct vigil_event_restart {
    uint16_t type;              /* VIGIL_MSG_EVENT_RESTART                  */
    uint16_t subtype;           /* 0                                        */
    uint8_t  cause;             /* vigil_restart_cause_t                    */
    uint8_t  reserved8[3];
    int32_t  detail;            /* signal number or exit status, else 0     */
    uint32_t restart_us;        /* death seen -> new process spawned        */
    uint64_t t_ns;              /* CLOCK_MONOTONIC when the death was seen  */
    uint32_t count;           /* restarts of this process since boot      */
    uint32_t pid;               /* new pid, 0 if not restarted              */
    char     proc[VIGIL_PROC_NAME_MAX]; /* "sensor-rm", NUL-terminated      */
} vigil_event_restart_t;

/* Rhythm classes of anomaly (same values as rhythm_t in src/anomaly). */
typedef enum vigil_rhythm {
    VIGIL_RHYTHM_UNKNOWN = 0,   /* not enough beats yet                     */
    VIGIL_RHYTHM_NORMAL  = 1,
    VIGIL_RHYTHM_AFIB    = 2,
    VIGIL_RHYTHM_TACHY   = 3,
    VIGIL_RHYTHM_BRADY   = 4,
} vigil_rhythm_t;

/* anomaly -> telemetry, only when the rhythm changes (plus once at start). */
typedef struct vigil_event_anomaly {
    uint16_t type;              /* VIGIL_MSG_EVENT_ANOMALY                  */
    uint16_t subtype;           /* 0                                        */
    uint8_t  rhythm;            /* vigil_rhythm_t                           */
    uint8_t  reserved8;
    uint16_t confidence_pm;     /* confidence in per mille (810 = 81 %)     */
    uint64_t t_ns;              /* CLOCK_MONOTONIC of the decision          */
    uint16_t hr_bpm;            /* anomaly's own HR estimate, 0 if unknown  */
    uint16_t reserved16;
    uint32_t reserved32;
    char     label[VIGIL_LABEL_MAX]; /* "AFib suspected", NUL-terminated    */
} vigil_event_anomaly_t;

#ifdef __QNX__
#include <devctl.h>
/* devctl() command: fetch the latest sample in binary form. */
#define DCMD_VIGIL_GET_SAMPLE  __DIOF(_DCMD_MISC, 0x01, vigil_sample_t)
/* devctl() command: switch scenario (uint32_t vigil_scenario_t). Only on a
 * file descriptor opened for writing on VIGIL_CTL_PATH; EINVAL if unknown. */
#define DCMD_VIGIL_SET_SCENARIO __DIOT(_DCMD_MISC, 0x02, uint32_t)
#endif

#endif /* VIGIL_PROTOCOL_H */
