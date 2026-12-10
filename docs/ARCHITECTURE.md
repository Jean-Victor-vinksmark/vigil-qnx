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

### 3.3 `telemetry` → `dashboard` (W4)

`telemetry` streams newline-delimited JSON over TCP port 7070 (or WebSocket):

```json
{"t":123.456,"type":"core","hr":72,"alarm":0,"jitter_us":41,"missed":0,"ecg":[812,790,...]}
{"t":123.460,"type":"restart","proc":"sensor-rm","signal":9,"ms":0.42,"count":3}
{"t":123.500,"type":"anomaly","label":"AFib suspected","confidence":0.81}
```

### 3.4 `guardian` heartbeats (W3)

Each supervised process sends a pulse to `guardian` every 100 ms. If no pulse arrives for 300 ms, the process is considered hung, killed and restarted. This complements `waitpid()`, which only catches crashes.

## 4. Failure modes we demonstrate

| Fault injected | Expected behaviour |
|---|---|
| `kill -9 sensor-rm` | `vitals-core` gets an error from `devctl`, holds the last sample and hands the reconnection to its link thread, so the loop never blocks. `guardian` restarts the driver in under 1 ms. A few samples are counted in `samples_lost` (not in `missed`), and the gap is shown on the dashboard. See [VITALS-CORE.md](VITALS-CORE.md) §5. |
| `sensor-rm` hung (`SIGSTOP`) | `devctl` is bounded by `TimerTimeout()` and returns `ETIMEDOUT` after 1 ms. Same path as above. |
| Sensor crash storm (50 kills) | Same as above, repeated. `missed` stays at 0 for the core's own timing. |
| CPU hog in a non-critical process | `vitals-core` jitter stays bounded thanks to its priority. The AI slows down, the heart loop doesn't. |
| `anomaly` crash / infinite loop | Restarted by `guardian`. The alarms from `vitals-core` are unaffected. |
| `telemetry` crash | The dashboard freezes briefly, then reconnects. The patient-side loop is unaffected. |

**Stretch goal: Linux comparison.** Run the same loop on stock Linux under the same CPU hog and show the jitter histogram side by side.

## 5. Why QNX (judging: technological implementation)

- **The microkernel**: drivers are user-space processes, so a driver crash is a process restart, not a kernel panic.
- **Message passing with priority inheritance** avoids priority inversion between the critical loop and the driver.
- **Pulses from timers** are the idiomatic deterministic periodic loop on QNX.
- **Resource managers** give us a clean POSIX path (`/dev/vigil/vitals`) that any tool (`cat`, scripts) can use, plus a fast binary `devctl` path.
