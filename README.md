# Vigil

**A bedside patient monitor that keeps beating when everything around it breaks. Built on QNX OS 8.0.**

> QNX Global Hackathon 2026: *Robotics & Medical* category.
> Also aiming for the *Best use of QNX-specific technologies* and *Best Codelab / Tutorial* bonus prizes.

**▶ Demo video (2 min 26 s, filmed on QNX OS 8.0): https://youtu.be/ON2o95Gel6g**

**🖱 [Break it yourself in your browser](https://jean-victor-vinksmark.github.io/vigil-qnx/dashboard/?demo)**: the same dashboard with buttons to kill the driver or crash the AI. Simulated data, nothing to install. The measured runs are in the video and in [Results](#results).

---

## The problem

A patient monitor runs two very different kinds of software side by side:

- **Life-critical code.** It samples the ECG, computes the heart rate and raises alarms. It has to run on time, every time.
- **"Nice-to-have" code.** It runs AI anomaly detection, the UI, networking and logging. This code is bigger, changes often and is more likely to crash or hog the CPU.

On a monolithic OS, a bug in the nice-to-have code can delay or crash the critical loop. A missed alarm in an ICU can cost a life. In the United States, software problems cause [about 20 medical device recalls a month](https://spectrum.ieee.org/medical-device-recalls).

## The idea

Vigil is a reference patient-monitor architecture that shows, **live and with numbers**, how QNX keeps the critical path safe:

1. **Every component is its own process.** The sensor driver is a QNX **resource manager** (`/dev/vigil/vitals`). The vital-signs loop, the AI and the telemetry run as separate processes that talk over **message passing** (`devctl`, pulses).
2. **The critical loop runs on a hard 250 Hz period.** A QNX timer delivers a **pulse** every 4 ms. The loop measures its own jitter and counts every missed deadline.
3. **A guardian restarts anything that dies**, in well under a millisecond, while the critical loop keeps running.
4. **A chaos tool breaks things on purpose during the demo.** It kills the sensor driver, floods the CPU and crashes the AI. The dashboard shows the ECG still flowing, `missed deadlines = 0` and every restart time.
5. **On-device AI** (arrhythmia detection) runs as a *non-critical* process. It adds value, but it can never put the patient at risk.

**Pitch in one line:** *"We tried to kill our heart monitor more than 50 times during the demo. The heartbeat never skipped."*

![Vigil dashboard on QNX 8.0 after 54 kills: every process restarted, AFib suspected by the on-device AI, 0 missed deadlines](docs/img/dashboard.png)

*The dashboard, live from QNX OS 8.0 in QEMU: the on-device AI has just flagged an atrial fibrillation (synthetic patient).*

## Architecture

```
            ┌─────────────────────────── QNX OS 8.0 target (QEMU or Raspberry Pi 5) ──────────────────────────┐
            │                                                                                                   │
            │   ┌──────────────┐   devctl(DCMD_VIGIL_GET_SAMPLE)   ┌───────────────┐                              │
            │   │  sensor-rm   │ ◄──────────────────────────────── │  vitals-core  │  SCHED_FIFO prio 50          │
            │   │ resource mgr │                                   │ 250 Hz pulses │  jitter + deadline misses    │
            │   │/dev/vigil/...│ ◄───────┐                         └───────┬───────┘                              │
            │   └──────────────┘         │ read()                          │ state                                │
            │          ▲                 │                                 ▼                                      │
            │          │ spawn/restart ┌─┴────────────┐            ┌───────────────┐      TCP / JSON         ┌────┴─────────┐
            │   ┌──────┴───────┐       │   anomaly    │ ─────────► │   telemetry   │ ──────────────────────► │  dashboard   │
            │   │   guardian   │──────►│ (AI, low prio│  findings  └───────────────┘                         │ (host, web)  │
            │   │  supervisor  │       │ non-critical)│                                                      └──────────────┘
            │   └──────────────┘       └──────────────┘                                                           │
            │          ▲                                                                                          │
            │          └──── chaos.sh: kill / CPU hog / crash storm                                               │
            └───────────────────────────────────────────────────────────────────────────────────────────────────┘
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the full design. It covers the IPC contract, priorities, failure modes and what each QNX feature proves.

## Repository layout

| Path | What it is | Status |
|---|---|---|
| `include/vigil/protocol.h` | Shared types: `vigil_sample_t`, `vigil_scenario_t`, `DCMD_VIGIL_GET_SAMPLE` / `SET_SCENARIO`, `vigil/core` messages, constants | ✅ v0 |
| `src/sensor-rm/` | Resource manager serving `/dev/vigil/vitals` (synthetic ECG with clinical scenarios, realistic noise and breathing, SpO2, BP) and `/dev/vigil/ctl` (switch scenario live); keeps the patient across restarts in shared memory | ✅ v1 (host-tested) |
| `src/vitals-core/` | 250 Hz critical loop: timer pulses, `devctl`, R-peak / HR, alarms, jitter histogram, `vigil/core` server, heartbeats ([details](docs/VITALS-CORE.md)) | ✅ v1 (host-tested, measured on QNX 8.0 in QEMU) |
| `src/guardian/` | Supervisor: spawns every process at its priority, restarts the dead ones (`waitpid`) and the hung ones (heartbeats), restart budget, restart events to `telemetry`, `slog2` log | ✅ v1 (tested on QNX) |
| `src/anomaly/` | On-device AFib / tachy / brady detection at low priority: own `devctl` connection, R peaks, RR features, a small model exported to C ([details](docs/ANOMALY-MODEL.md)), events to `telemetry`, fault injection ([isolation proof](docs/ISOLATION.md)) | ✅ v2 (host-tested) |
| `src/telemetry/` | Streams the state, the ECG, restarts and AI detections to the dashboard: JSON lines on TCP 7070 ([format](docs/ARCHITECTURE.md)) | ✅ v1 (tested on QNX) |
| `dashboard/` | Live web dashboard (`index.html`) and its host bridge `bridge.js`: TCP 7070 → WebSocket, `--mock` mode without QNX | ✅ v1 (tested on QNX) |
| `tools/chaos/` | Fault injection: `chaos.sh` (kill, hang, storm, hog, and `demo`, the sequence of the video) and `hog.c`, a real-time CPU hog | ✅ v1 (tested on QNX) |
| `tools/core-probe.c`, `tools/jitter-plot.py`, `tools/linux-compare/`, `tools/measure-priorities.sh` | `vigil/core` client, jitter charts, QNX vs Linux comparison, load test | ✅ |
| `tools/anomaly-train/`, `tools/isolation.sh` | Trains the anomaly model and writes `model.h`; measures the isolation scenarios on target | ✅ |
| `tools/sensor-test.c`, `tools/test-sensor.sh` | Driver tests on the target: `devctl` latency, parallel clients, control path, restart ([results](docs/SENSOR-TESTS.md)) | ✅ run on QNX 8.0 |
| `docs/` | Architecture, setup, roadmap, demo script, codelab, submission checklist | ✅ |

## Quick start

Full instructions for installing the QNX SDP and booting the target are in [docs/SETUP.md](docs/SETUP.md).

```sh
# 1. Load the QNX 8.0 toolchain
source ~/qnx800/qnxsdp-env.sh

# 2. Build
make                    # x86_64 target (QEMU)
make ARCH=aarch64le     # Raspberry Pi 5

# 3. Copy build/<arch>/* to the target, then on the target:
./guardian -r 100 /path/to/bins &   # -r 100: allow the kill storm below
cat /dev/vigil/vitals   # human-readable snapshot from the resource manager

# 4. Break things and watch "missed=0"
./chaos.sh kill sensor-rm
./chaos.sh storm 50
./chaos.sh hang anomaly            # frozen, not dead: found by its heartbeats
```

To work on the portable parts without QNX, run `make host`. It builds `guardian` and the stubs with your Linux compiler.

To work on the dashboard without QNX, run `node dashboard/bridge.js --mock` and open <http://localhost:8080/> (see [dashboard/README.md](dashboard/README.md)).

## Results

> Measured on QNX OS 8.0 (QEMU x86_64, see [docs/ISOLATION.md](docs/ISOLATION.md) and [docs/jitter/](docs/jitter/README.md)). The timing numbers come from runs on the target, never from estimates.

| What | Result |
|---|---|
| Missed deadlines of the 250 Hz loop during `chaos.sh demo` | **0**, in 3 runs out of 3 (54 kills and 54 restarts each, 37 s) |
| Worst jitter of the critical loop, idle / `anomaly` spinning on all 4 CPUs | 3 546 µs (one VM spike; median 55 µs) / 1 220 µs (median 47 µs), period 4 ms |
| `devctl()` round trip to `sensor-rm`, 250 Hz | 66 µs average, 0.29 ms max with 1 client; 0.39 ms max with 3 clients for 60 s, no error ([details](docs/SENSOR-TESTS.md#results)) |
| `sensor-rm` restart time after `kill -9` | 0.55 ms median, 0.86 ms max (10 kills); 11 ECG samples marked as a gap in total, no missed deadline |
| `anomaly` crashed or spinning on every CPU: effect on `vitals-core` | **`missed = 0`** in all 4 scenarios, 67 restarts in 0.34 ms median ([details](docs/ISOLATION.md#results)) |
| AFib detection on the device (synthetic data, held-out recordings) | 82 % of AFib windows found at a 98.7 % specificity (rules alone: 62 %), see [docs/ANOMALY-MODEL.md](docs/ANOMALY-MODEL.md) |
| AFib banner after the scenario switch | 5 to 7 s from a normal rhythm (3 switches); 20 s for the first result after a start (needs 20 beats of evidence) |

## QNX technologies used

| QNX feature | Where | Why it matters |
|---|---|---|
| Resource manager (`resmgr_attach`, `iofunc_*`, `dispatch_*`) | `sensor-rm` | The driver is a normal unprivileged process with its own path. If it crashes, the kernel survives. |
| `devctl()` custom commands | `sensor-rm` ↔ `vitals-core` | A typed, synchronous binary interface with no parsing in the hot loop. |
| Synchronous message passing and pulses (`ChannelCreate`, `MsgReceivePulse`) | `vitals-core` | Deterministic wake-ups with priority inheritance. |
| POSIX timers delivering pulses (`timer_create` + `SIGEV_PULSE_INIT`) | `vitals-core` | A hard 4 ms period, measured and reported. |
| Real-time scheduling (`SCHED_FIFO`, priorities) | `vitals-core`, `anomaly` | The critical loop beats the AI and the UI, by design. |
| Microkernel process isolation and fast restart | `guardian` | A fault stays contained, and recovery takes milliseconds. |
| Named channels (`name_attach` / `name_open`), `MsgSend` / `MsgReply` | `vitals-core` (`vigil/core` server), `telemetry`, `anomaly` events | Typed request/reply between processes, no shared memory to corrupt. |
| `TimerTimeout()` on kernel calls | `vitals-core` (`sensor_fetch`), `anomaly` (events) | A late server costs the caller about 1 ms. Event senders are safe even if `telemetry` is frozen; a frozen `sensor-rm` is a [known limit](docs/VITALS-CORE.md#5-losing-the-sensor-issue-37). |
| Shared memory (`shm_open` + `mmap`) | `sensor-rm` (`state.h`) | The simulated patient survives a driver restart. |
| System log (`slog2_register`, `slog2c`) | `guardian` (`log.h`) | Never blocks the supervisor, and every death, hang and restart can still be read after a crash: `slog2info -b guardian`. |
| *(planned)* Raspberry Pi 5 I2C sensor | see roadmap | A real sensor |

### Where to look (for the judges)

| File | Function | QNX API |
|---|---|---|
| `src/sensor-rm/main.c` | `main` | `dispatch_create`, `iofunc_func_init`, two `resmgr_attach` (`/dev/vigil/vitals`, `/dev/vigil/ctl`) |
| `src/sensor-rm/main.c` | `io_devctl`, `io_read`, `ctl_write` | resource manager handlers, `MsgReply` |
| `src/vitals-core/main.c` | `main` | `ChannelCreate`, `SIGEV_PULSE_INIT`, `timer_create` (4 ms), `MsgReceivePulse` loop, `SCHED_FIFO` |
| `src/vitals-core/main.c` | `sensor_fetch` | `devctl(DCMD_VIGIL_GET_SAMPLE)` with `TimerTimeout` |
| `src/vitals-core/main.c` | `server_thread`, `heartbeat` | `name_attach("vigil/core")`, `MsgReply`, `MsgSendPulse` to `guardian` |
| `src/vitals-core/main.c` | `sensor_drop`, `link_thread` | the loop never calls `open()`: a dead fd goes to the link thread by `MsgSendPulse`, which reconnects off the critical path |
| `src/vitals-core/timing.h` | `tt_wake`, `tt_done` | deadline bookkeeping fed by `timer_getoverrun()`: jitter, `missed`, resync after a timer step (host-tested) |
| `src/anomaly/main.c` | `source_read`, `event_thread` | its own `devctl` connection; `name_open("vigil/telemetry")` + `TimerTimeout` + `MsgSend` |
| `src/telemetry/main.c` | `event_channel`, `event_thread` | `vigil/telemetry` on its own channel without `_NTO_CHF_UNBLOCK`: a sender's `TimerTimeout` works even if the server is frozen |
| `src/guardian/main.c` | `start`, `supervisor_thread` | `posix_spawn` with the policy and priority of each process, `waitpid`, restart timing |
| `src/guardian/log.h` | `log_start`, `say` | `slog2_register`, `slog2c` |
| `src/guardian/main.c` | `hb_open`, `hb_receive`, `watch_thread` | heartbeat pulses on `vigil/guardian`, a channel with `_NTO_CHF_FIXED_PRIORITY`; `TimerTimeout` on `MsgReceive` |

## Tools and third-party software

| Tool | Used for | License |
|---|---|---|
| QNX Software Development Platform 8.0 (`qcc`, `mkqnximage`) | Building and running everything on the target | QNX non-commercial license |
| [Node.js](https://nodejs.org/) ≥ 18 | `dashboard/bridge.js`: TCP → WebSocket bridge and mock stream, on the host. Standard library only, no npm package. | MIT |

## Team

Built by five students from Epitech Bénin:

- Jean-Victor BRUN
- Yanis LOKOSSA
- Shalom AHOUANVOEBLA
- Darel DAH-ZOUNDJI
- Raoul PRINCE AGBODJAN

## Docs

- [**Guide for judges**: the evidence for each criterion, and where to start](docs/JUDGES.md)
- [Architecture](docs/ARCHITECTURE.md)
- [vitals-core: the critical loop in detail](docs/VITALS-CORE.md)
- [Priorities and CPU budget](docs/PRIORITIES.md)
- [Setup: QNX SDP 8.0, QEMU, Raspberry Pi 5](docs/SETUP.md)
- [Roadmap and task split](docs/ROADMAP.md)
- [Demo video script](docs/DEMO.md)
- [Codelab: build Vigil step by step](docs/CODELAB.md)
- [anomaly v2: the model exported to C](docs/ANOMALY-MODEL.md)
- [Isolation proof: breaking the AI on purpose](docs/ISOLATION.md)
- [Devpost text](docs/DEVPOST.md)
- [Submission checklist](docs/SUBMISSION.md)
- [Contributing](CONTRIBUTING.md)

## Disclaimer

Vigil is a hackathon prototype for educational purposes. It is **not** a certified medical device and must not be used on patients. All physiological signals are synthetic.

## License

[Apache License 2.0](LICENSE)
