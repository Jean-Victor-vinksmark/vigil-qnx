# Vigil architecture

## 1. Goals

| # | Goal | How we prove it in the demo |
|---|---|---|
| G1 | The critical loop never misses its 4 ms deadline | `vitals-core` prints and streams `worst_jitter` and `missed`. The dashboard shows `missed = 0` during the chaos. |
| G2 | Any non-kernel component can crash without hurting the patient | `chaos.sh` kills the sensor, the AI and telemetry. The ECG keeps flowing. |
| G3 | Recovery is fast and measured | `guardian` logs each restart in milliseconds. The dashboard shows a timeline. |
| G4 | AI adds value without adding risk | `anomaly` runs at low priority and is never on the critical path. |
| G5 | Anyone can reproduce it | It runs on QEMU with no hardware. A codelab explains each QNX concept. |

## 2. Processes

| Process | Role | Priority / policy | Criticality | Talks to |
|---|---|---|---|---|
| `sensor-rm` | Resource manager at `/dev/vigil/vitals`. Produces samples (synthetic now; MAX30102 over I2C on the Pi later). | SCHED_FIFO 52 (just above the core, so it answers the core's request without delay) | Critical | Served to `vitals-core` and `anomaly` |
| `vitals-core` | 250 Hz loop: fetches a sample, detects R-peaks, computes HR, evaluates alarms, measures jitter. Helper threads: link (50), guardian link (50), report (49), `vigil/core` server (client's priority) | SCHED_FIFO 50 | **Critical** | `sensor-rm` (devctl), `telemetry` (state), `guardian` (heartbeats) |
| `guardian` | Spawns everything, detects death or hang, restarts, logs restart latency | SCHED_FIFO 60 | Critical | All processes |
| `telemetry` | Aggregates state and streams JSON to the host | SCHED_FIFO 30 (above the demo CPU hog, so the dashboard stays live) | Non-critical | Everyone → host dashboard |
| CPU hog (`chaos.sh`) | Demo load | SCHED_FIFO 20 | Non-critical | - |
| `anomaly` | On-device arrhythmia detection (rules, then a tiny model) | SCHED_OTHER 10 | Non-critical | `sensor-rm` (read), `telemetry` |
| `dashboard` | Web UI on the host: ECG trace, jitter gauge, restarts, alarms | n/a (host) | n/a | `telemetry` over TCP |

> Final values, reasons, the decision on CPU partitions (not available in QNX 8.0, not needed) and the measurements under load: [PRIORITIES.md](PRIORITIES.md).

## 3. Interfaces

### 3.1 `sensor-rm` → clients

- `open("/dev/vigil/vitals", O_RDONLY)`
- `read()` returns **one human-readable line** per `open()`. This is useful for `cat` during the demo.
- `devctl(fd, DCMD_VIGIL_GET_SAMPLE, &sample, sizeof sample, NULL)` returns the latest `vigil_sample_t` in binary form. This is the hot path.

`vigil_sample_t` is defined in `include/vigil/protocol.h`. **Any change to it must be agreed by the whole team** because every process depends on it.

### 3.2 `vitals-core` → `telemetry` (W1 #40, contract #19)

`vitals-core` registers the name `vigil/core` with `name_attach()`. `telemetry` sends a `VIGIL_MSG_CORE_GET_STATE` message at 20 Hz and gets back the state snapshot plus every ECG sample since its previous request (up to 2 s):

```c
vigil_core_msg_t req = { .type = VIGIL_MSG_CORE_GET_STATE,
                         .max_ecg = VIGIL_ECG_BATCH_MAX,
                         .ecg_after = last_tick_received };
MsgSend(coid, &req, sizeof req, &reply, sizeof reply);
/* reply.state: hr_bpm, spo2_x10, alarm, alarm_flags, worst_jitter_us,
 *              missed_total, samples_lost, ...
 * reply.ecg[0 .. ecg_count-1]: one value per tick from tick ecg_first,
 *              VIGIL_ECG_GAP where the sensor was gone */
```

The structures are in `include/vigil/protocol.h`; the field-by-field description and the client rules are in [VITALS-CORE.md](VITALS-CORE.md) §8. The loop hands its state to the server thread through a sequence lock and a ring buffer, so a slow or spamming client can never delay a tick.

### 3.3 `telemetry` → `dashboard` (W4 #19, #22)

`telemetry` listens on **TCP port 7070** (`VIGIL_TELEMETRY_PORT`) and streams **one JSON object per line** (`\n`-terminated, UTF-8) to every connected client. The host bridge (`dashboard/`) turns it into a WebSocket for the browser.

The port has no authentication and no encryption, and it listens on every interface (QEMU and a Raspberry Pi are both reached from outside the target). That is fine here because the patient is synthetic and the stream is read-only: nothing a client sends is ever used. With real patients it would need TLS and client authentication.

Common rules:

- Every line has `type` and `t`. `t` is the target's `CLOCK_MONOTONIC` in seconds (float). All target processes share that clock, so lines from different processes can be ordered by `t`.
- Units are in the field names when they are not obvious (`_us`, `ms`, `hr` in bpm, `spo2` in %, blood pressure in mmHg, ECG in µV).
- A value that is not known yet is `null`, never `0`.
- Clients **ignore unknown types and unknown fields**: we add fields without breaking anyone.

| `type` | When | Comes from |
|---|---|---|
| `hello` | Once, right after a client connects. `link`, the last `anomaly`, the last `restart` lines and one `core` line with the last 2 s of ECG follow. | `telemetry` |
| `core` | 20 Hz | `vitals-core` (`GET_STATE`, §3.2) |
| `link` | When `telemetry` loses or finds `vigil/core` again | `telemetry` |
| `restart` | Each restart, or when `guardian` gives up | `guardian` (§3.5) |
| `anomaly` | Each change of rhythm | `anomaly` (§3.5) |
| `hist` | 1 Hz | `vitals-core` (`GET_HIST`) |

**`hello`**

```json
{"type":"hello","t":120.002,"v":1,"sample_hz":250,"period_us":4000}
```

`v` is the version of this format (1). `period_us` is the loop period, which is also the deadline the jitter gauge is drawn against.

**`core`**

```json
{"type":"core","t":123.456,"pid":4100,"seq":30864,
 "hr":72,"spo2":98.5,"resp":14,"sys":120,"dia":80,
 "alarm":2,"alarms":["HR_HIGH"],
 "jitter_us":41,"jitter_max_us":63,"exec_us":12,
 "missed":0,"lost":3,"reconnects":1,"sensor_ok":true,
 "ecg_first":30852,"ecg_dropped":0,"ecg":[812,790,null,null,640]}
```

| Field | Meaning | From `vigil_core_state_reply_t` |
|---|---|---|
| `pid` | `vitals-core` pid. When it changes, the core restarted and its ticks start again at 1: place the samples by `t`, so the time it was away shows. | `state.pid` |
| `seq` | Tick of this snapshot | `state.seq` |
| `hr`, `spo2`, `resp`, `sys`, `dia` | bpm, % (one decimal), breaths/min, mmHg, mmHg; `null` if 0 | `state.hr_bpm`, `spo2_x10 / 10`, ... |
| `alarm` | 0 none, 1 LOW, 2 MEDIUM, 3 HIGH | `state.alarm` |
| `alarms` | Active conditions: `ASYSTOLE`, `SPO2_CRIT`, `HR_LOW`, `HR_HIGH`, `SPO2_LOW`, `SENSOR_LOST` | `state.alarm_flags` (`VIGIL_ALM_*`) |
| `jitter_us` | Worst lateness over the last second | `state.worst_jitter_us` |
| `jitter_max_us` | Worst lateness since start | `state.max_jitter_us` |
| `exec_us` | Worst tick execution time over the last second | `state.worst_exec_us` |
| `missed` | Missed deadlines since start. **The number of the demo: must stay 0.** | `state.missed_total` |
| `lost` | Ticks without a sensor sample (sensor killed). Not a missed deadline. | `state.samples_lost` |
| `reconnects` | Sensor reconnections | `state.sensor_reconnects` |
| `sensor_ok` | The last tick had a fresh sample | `state.sensor_ok` |
| `ecg_first` | Tick of `ecg[0]`; `ecg[i]` is tick `ecg_first + i` | `ecg_first` |
| `ecg` | ECG in µV, one value per tick (250 Hz). `null` = no sample on that tick: **draw a gap, don't interpolate.** | `ecg[]`, `VIGIL_ECG_GAP` → `null` |
| `ecg_dropped` | Samples `telemetry` was too late to get (> 4 s behind) | `ecg_dropped` |

A batch holds every tick since the previous line (about 12 at 20 Hz, at most 500). If `ecg_first` of a line is not the last tick of the previous line + 1 (same `pid`), ticks were lost between `telemetry` and the core: also draw a gap.

The first `core` line after `hello` carries the last 2 s of ECG. A client that was connected before (telemetry restarted) has already seen most of these ticks: **skip the ticks you already have**, and the trace continues without a hole.

**`link`**

```json
{"type":"link","t":130.100,"core":false}
```

`core:false`: `telemetry` got no answer from `vigil/core` for 3 polls (150 ms). A normal restart of the core is faster than that: it only shows as a new `pid`. `core:true` when it answers again. The dashboard shows the WebSocket state separately.

**`restart`**

```json
{"type":"restart","t":123.460,"proc":"sensor-rm","cause":"killed","detail":9,"ms":0.42,"count":3,"pid":4213}
{"type":"restart","t":140.020,"proc":"anomaly","cause":"failed","detail":0,"ms":null,"count":10,"pid":null}
```

| Field | Meaning |
|---|---|
| `proc` | Process name: `sensor-rm`, `vitals-core`, `anomaly`, `telemetry` |
| `cause` | `killed` (signal), `exited`, `hang` (no heartbeat), `failed` (restart budget spent: guardian gave up, show it in red) |
| `detail` | Signal number for `killed`, exit status for `exited`, else 0 |
| `ms` | Death seen → new process spawned, in ms (float). `null` for `failed`. |
| `count` | Restarts of this process since boot |
| `pid` | New pid, `null` for `failed` |

A client that connects gets the last restarts again (up to 32), right after `hello`, `link` and `anomaly`. This is how a restart of `telemetry` itself is seen: its event reaches the new `telemetry` before any client has reconnected. A client may therefore receive the same line twice: **skip the ones you already have**.

**`anomaly`**

```json
{"type":"anomaly","t":123.500,"rhythm":"afib","label":"AFib suspected","confidence":0.81,"hr":118}
```

`rhythm` is one of `unknown`, `normal`, `afib`, `tachy`, `brady`. `confidence` is 0..1. `label` is ready to display. `hr` is anomaly's own estimate (`null` if unknown). Sent only when the rhythm changes, so the dashboard keeps the last one until the next.

**`hist`**

```json
{"type":"hist","t":124.000,"bucket_us":10,"window_s":1.0,"counts":[230,18,2]}
```

Jitter histogram of the last `window_s` seconds: `counts[i]` = ticks that woke between `i*bucket_us` and `(i+1)*bucket_us` µs late. Trailing zeros are trimmed; index 400 is "≥ 4 ms" (a missed deadline).

### 3.4 `guardian` heartbeats (W3)

Each supervised process sends a pulse to `guardian` every 100 ms. If no pulse arrives for 300 ms, the process is considered hung, killed and restarted, with the cause `hang`. This complements `waitpid()`, which only catches crashes. A new process has 3 s to send its first pulse.

**The pulse proves that the main loop runs, not only that the process exists.** `vitals-core` sends it from the critical loop. The others use `include/vigil/heartbeat.h`: the main loop calls `vigil_hb_alive()` at every turn, and a helper thread sends the pulse only if it did. So an infinite loop is caught like a `SIGSTOP`, up to 100 ms later.

**Silence is not always a hang.** `guardian` excuses it (`src/guardian/watch.h`) when:

| Innocent cause | How `guardian` knows | What it does |
|---|---|---|
| A CPU hog starves the non-critical processes | Its own canary thread, at low priority, does not run either | Waits. `sensor-rm` and `vitals-core` are above any hog: never excused |
| The process waits for a frozen server (`vitals-core` and `anomaly` for `sensor-rm`, `telemetry` for `vitals-core`) | The server is late too | Judges the server only |
| `guardian` itself could not run (VM suspended) | It missed its own 20 ms check by far | Gives everybody 300 ms again |

Hang detection can be changed or turned off: `guardian -t <ms>`, `-t 0` = off.

**Restart budget** (`src/guardian/budget.h`, #14). A dead or hung process is restarted at once, up to 5 times in 10 s. Beyond that, `guardian` waits 100 ms before the next try, then 200, 400, up to 3 200 ms. If the process still dies after the 6th wait, it is declared `FAILED`: it stays down, and the dashboard shows it in red (`"cause":"failed"`, §3.3). A process that lives for 10 s gets its full budget back.

The chaos demo kills `sensor-rm` 50 times on purpose. Start `guardian` with a larger budget for it: `guardian -r 100 <bin-dir>`.

### 3.5 Events to `telemetry` (W4 #21, W3 #15, W5 #30)

`telemetry` registers `vigil/telemetry` with `name_attach()`. `guardian` sends a `vigil_event_restart_t` after each restart, and `anomaly` sends a `vigil_event_anomaly_t` when the rhythm changes. Both are defined in `include/vigil/protocol.h`.

```c
static int coid = -1;
if (coid == -1)
    coid = name_open(VIGIL_TELEMETRY_NAME, 0);
if (coid != -1) {
    uint64_t timeout = VIGIL_EVENT_TIMEOUT_NS;      /* 1 ms */
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                 NULL, &timeout, NULL);
    if (MsgSend(coid, &ev, sizeof ev, NULL, 0) == -1 && errno != ETIMEDOUT) {
        name_close(coid);                           /* telemetry died:     */
        coid = -1;                                  /* reconnect next time */
    }                                               /* in all cases: event dropped */
}
```

Why it is safe for the sender:

- **`MsgSend()` never blocks more than 1 ms** (1.3 to 1.7 ms measured with the timer granularity). If `telemetry` is dead or hung (`SIGSTOP`), the event is dropped. Events are best effort: no patient-side decision depends on them.
- **This depends on the server's channel.** The channel that `name_attach()` creates by itself has `_NTO_CHF_UNBLOCK`: when a client's timeout expires, the kernel only asks the server, with a pulse, to let the client go. A frozen server never reads the pulse, and the client stays `REPLY`-blocked as long as the freeze lasts, whatever its `TimerTimeout()`. So `telemetry` creates its own channel without the flag and hands it to `name_attach()` (`event_channel()` in `src/telemetry/main.c`).
- **`name_open()` is not bounded**: it waits for a frozen `telemetry`. Keep the connection open after a timeout, and in a process that must never wait (`guardian`), do all this in a helper thread, as `anomaly` does in `event_thread()`.
- **Reply first.** The receive thread of `telemetry` copies the message into a queue, `MsgReply()`s and goes back to `MsgReceive()`; the main loop formats the JSON. A QNX server thread runs at its client's priority until its next `MsgReceive()` (`guardian`: 49, just below the critical loop), so the work done at that priority is a copy of under 64 bytes.

**`guardian`'s side** (`event_thread()` in `src/guardian/main.c`, #15): the threads that restart processes drop the event in a queue and go on, and one thread at priority 49 sends it. If `telemetry` died since the last event, that thread reconnects (it tries for 1 s) and sends, so the restart right after a `chaos.sh kill telemetry` is not lost. After a timeout it drops the event, as required above.

To try it on the target: `./event-send restart sensor-rm killed 9 420 3`, or `./event-send anomaly afib 81 118` (`tools/event-send.c`).

## 4. Failure modes we demonstrate

| Fault injected | Expected behaviour |
|---|---|
| `kill -9 sensor-rm` | `vitals-core` gets an error from `devctl`, holds the last sample and hands the reconnection to its link thread, so the loop never blocks. `guardian` restarts the driver in under 1 ms. A few samples are counted in `samples_lost` (not in `missed`), and the gap is shown on the dashboard. See [VITALS-CORE.md](VITALS-CORE.md) §5. |
| `sensor-rm` frozen (`SIGSTOP`) | **Known limit, not part of the demo:** `vitals-core` can stay blocked in `devctl` until `guardian` kills the driver, after 300 ms without a heartbeat, and `missed` grows by up to about 70. `TimerTimeout()` does not help, for the reason given in §3.5. See [VITALS-CORE.md](VITALS-CORE.md) §5. |
| Sensor crash storm (50 kills) | Same as `kill -9 sensor-rm`, repeated. `missed` stays at 0 for the core's own timing. |
| CPU hog in a non-critical process | `vitals-core` jitter stays bounded thanks to its priority. The AI slows down, the heart loop doesn't. |
| `anomaly` crash / infinite loop / freeze (`chaos.sh hang anomaly`) | Restarted by `guardian`: at once after a crash, in about 400 ms otherwise (§3.4). The alarms from `vitals-core` are unaffected. |
| `telemetry` crash | The bridge reconnects in about half a second and gets the last 2 s of ECG: the trace has no hole. The patient-side loop is unaffected. |
| `telemetry` hung (`SIGSTOP`) | The stream stops. Senders of events are released after 1 ms (§3.5), the loop is unaffected. |

**Stretch goal: Linux comparison.** Run the same loop on stock Linux under the same CPU hog and show the jitter histogram side by side.

## 5. Why QNX (judging: technological implementation)

- **The microkernel**: drivers are user-space processes, so a driver crash is a process restart, not a kernel panic.
- **Message passing with priority inheritance** avoids priority inversion between the critical loop and the driver.
- **Pulses from timers** are the idiomatic deterministic periodic loop on QNX.
- **Resource managers** give us a clean POSIX path (`/dev/vigil/vitals`) that any tool (`cat`, scripts) can use, plus a fast binary `devctl` path.
