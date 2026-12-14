# Devpost text (draft, to paste into the form)

> Fill every *to measure* from the final QNX run before submitting, and update anything that changed. Never paste an estimate as a measurement. Checklist: [SUBMISSION.md](SUBMISSION.md).

## Form fields

- **Project name:** Vigil
- **Tagline (≤ 200 chars):** A bedside patient monitor that keeps beating when everything around it breaks: isolated processes, a 250 Hz real-time loop and on-device AI, on QNX OS 8.0.
- **Category:** Robotics & Medical
- **Bonus prizes:** Best use of QNX-specific technologies; Best Codelab / Tutorial
- **Built with:** `qnx` `qnx-os-8.0` `qnx-sdp` `c` `qemu` `posix` `javascript` `node.js` `websocket`
- **Repository:** https://github.com/Jean-Victor-vinksmark/vigil-qnx
- **Video:** https://youtu.be/ON2o95Gel6g (2 min 26 s)

## In 30 seconds

**We kill the processes around a heart monitor 54 times while it runs. The heart loop never misses a deadline.**

- **54 kills, 54 restarts, 0 missed deadlines**, in 3 full runs out of 3 on QNX OS 8.0 (QEMU).
- **What QNX changes:** the same 250 Hz loop, with every CPU flooded. Only the priority is different.

| Loop priority | Worst delay (2 runs) | Missed deadlines |
|---|---|---|
| Default (10, round-robin) | 3,043 and 4,006 µs | 0 and 1 |
| `SCHED_FIFO` 50 | 61 and 382 µs | 0 and 0 |

Measured on QNX OS 8.0 in QEMU with 4 vCPUs. You can reproduce it in step 5 of our [codelab](https://github.com/Jean-Victor-vinksmark/vigil-qnx/blob/main/docs/CODELAB.md).

## Inspiration

In an intensive care unit, one box runs two very different kinds of software. Life-critical code samples the ECG and raises alarms, and it has to run on time, every time. Next to it, a growing pile of "nice-to-have" code handles the UI, networking, logging and now AI. On a monolithic system, a crash or a CPU hog in the nice-to-have part can delay the critical part. A missed alarm can cost a life. And software does fail: in the United States, software problems cause about 20 medical device recalls a month ([IEEE Spectrum](https://spectrum.ieee.org/medical-device-recalls)). In 2021, a bedside patient monitor was corrected because a software error could make it reboot at random; after three reboots in 10 minutes it stopped and had to be set up again by hand ([FDA recall record](https://www.accessdata.fda.gov/scripts/cdrh/cfdocs/cfRES/res.cfm?id=185487)). When the whole monitor is one unit of failure, one bug means seconds or minutes without monitoring.

We wanted to show, live and with numbers instead of slides, how a microkernel changes that: in Vigil the unit of failure is one process, restarted within a few milliseconds of a crash while the heart loop keeps its deadlines. Teams building monitors, infusion pumps or ventilators keep adding non-critical software next to the critical path; Vigil is a reference architecture they can run, break and measure.

## What it does

Vigil is a reference patient-monitor architecture on QNX OS 8.0:

- **`sensor-rm`**, a QNX resource manager, serves synthetic vital signs at `/dev/vigil/vitals`: ECG at 250 Hz, SpO2, respiration and blood pressure. Clinical scenarios (tachycardia, bradycardia, atrial fibrillation, desaturation, asystole) can be switched live through `/dev/vigil/ctl`.
- **`vitals-core`** is the critical loop. A QNX timer pulse wakes it every 4 ms (`SCHED_FIFO` priority 50). It fetches a sample with a typed `devctl()`, detects R peaks, computes the heart rate, raises three-level clinical alarms, and measures its own jitter and every missed deadline.
- **`guardian`** spawns everything and restarts any process that dies or hangs, and it times every restart.
- **`anomaly`** is on-device AI. It detects AFib, tachycardia and bradycardia from RR intervals, using a small model trained by us and exported to plain C. It runs at **low priority** on its own `devctl()` connection, as a non-critical process that adds insight but can never put the patient at risk.
- **`telemetry`** streams the state as JSON lines to a **live web dashboard**: ECG trace, vitals, alarms, jitter, restarts and the AFib banner.
- **`chaos.sh`** breaks things on purpose during the demo. It kills the sensor driver dozens of times, floods the CPU, crashes the AI and makes it spin on every core. Meanwhile the dashboard shows the heartbeat still flowing and the **missed-deadline counter staying at 0**.

## How we built it

We wrote everything in C for QNX OS 8.0 with the QNX SDP (`qcc`), and ran it on QEMU x86_64. Five people worked in five workstreams around one shared header (`include/vigil/protocol.h`) that freezes every message, `devctl` command and priority. The QNX features we rely on:

| QNX feature | Where | What it buys us |
|---|---|---|
| Resource manager (`resmgr_attach`, `iofunc_*`, `dispatch_*`) | `sensor-rm` | The driver is an ordinary process with its own path. A crash costs a restart, not the system. |
| Custom `devctl()` commands | `sensor-rm` ↔ `vitals-core`, `anomaly` | A typed binary interface, with no parsing in the hot loop. |
| Timer pulses (`timer_create` + `SIGEV_PULSE_INIT`, `MsgReceivePulse`) | `vitals-core` | A hard 4 ms period, measured. |
| `SCHED_FIFO` priorities and priority inheritance | all | The critical loop always preempts the AI, the UI and the network. |
| `name_attach` / `MsgSend` / `MsgReply`, with `TimerTimeout()` | `vitals-core`, `telemetry`, `anomaly` | A dead server never blocks its callers. Event senders are released in under 2 ms even if `telemetry` is frozen. |
| Pulses as heartbeats | `vitals-core` → `guardian` | Hangs are detected, not only crashes. |
| Shared memory (`shm_open`) | `sensor-rm` | The simulated patient survives a driver restart. |

**Where the QNX-specific code is:** see the "Where to look" table in the README. It lists files and functions, for example `src/sensor-rm/main.c: main / io_devctl` and `src/vitals-core/main.c: main / sensor_fetch`.

**The AI.** `anomaly` uses a simplified Pan-Tompkins R-peak detector in integer C. It computes three classic irregularity features over the last 32 RR intervals (nRMSSD, CV, pNN50), and feeds them to a logistic regression. We trained the model in C on synthetic recordings run through the same pipeline. Its threshold is calibrated so that it raises no more false alarms than our hand-written rules. The result is four constants per feature in a header: no library, no allocation, nothing to load on the target. On recordings it never saw, it finds **82 %** of AFib windows against **62 %** for the rules, at a similar specificity (98.7 % against 98.4 %).

All the logic that does not need QNX (signal generation, detection, alarms, jitter statistics, the model) is header-only C with host unit tests (`make test`). That let five people work in parallel before everyone had a QNX target.

## Challenges we ran into

- **Never blocking the critical loop.** Our first sensor reconnection logic slept inside the 4 ms loop. Restarting `sensor-rm` cost missed deadlines. We moved every blocking call (open, `name_open`, reconnects) to helper threads, and armed the loop's `devctl()` with `TimerTimeout()`.
- **A timeout that does not time out.** By freezing processes with `SIGSTOP`, we found that `TimerTimeout()` does not free a client if the server's channel has `_NTO_CHF_UNBLOCK`: the kernel asks the server to let go, and a frozen server never answers. `telemetry` now uses its own channel without the flag. A frozen (not killed) `sensor-rm` still blocks the loop: it is a known limit, and reading the sensor from a helper thread is the next step.
- **Measuring honestly.** Jitter, missed deadlines and restart times come from the target itself (`core-probe`, the loop's own histogram), not from estimates.
- **AI that is useful but harmless.** It had to read the sensor without slowing it and report without depending on `telemetry`. When we make it crash or spin on every CPU, it must leave no trace on the critical path.
- **A virtual machine that lies about time.** Our first isolation runs counted hundreds of missed deadlines per second with nothing running. We wrote a small probe to log every timer tick and found that the host sometimes delivers the VM's timer late: the QNX timer's phase shifts by several milliseconds without reporting any overrun, and our loop waited 50 periods before trusting the new phase, counting every tick in between as missed. Resyncing after one period (and restarting the grid after a missed tick) means only the ticks really skipped are counted, instead of hundreds, and we document the remaining VM spikes instead of hiding them.
- **A CPU hog that hogged nothing.** Our first "flood the CPU" was a shell loop: it kept one CPU busy out of four, which proved little. We rewrote the hog in C, with a configurable real-time priority and one hog per CPU, so the demo stresses the scheduler for real.

## Accomplishments that we're proud of

- `missed = 0` while the AI spins on all 4 CPUs or crashes 66 times in a row (QEMU, docs/ISOLATION.md). Full `chaos.sh demo` on QNX 8.0: also 0, in 3 runs out of 3, with 54 kills and 54 restarts each
- Worst-case jitter of the 250 Hz loop: 1 220 µs with the AI hogging every CPU, median 47 µs (4 ms period, QEMU). The worst spike of the run, 3 546 µs, came from the VM with nothing running
- Driver restart time after `kill -9`: 0.55 ms median (10 kills), about 1 ECG sample lost per kill
- An on-device model that beats our own rules, exported to 4 lines of constants.
- A codelab that takes a newcomer from "hello world on QNX" to a supervised real-time system in 7 steps.

## What we learned

- Message passing makes isolation the default. The hard part is making sure nobody waits on anybody who could die.
- Priorities are a design decision, written down (`docs/PRIORITIES.md`), not a tuning knob.
- On a medical device, false alarms are a cost too. That is why the AI is tuned to a false-alarm budget.

## What's next for Vigil

- A real sensor on the Raspberry Pi 5 (MAX30102 over I2C) instead of the synthetic one.
- A CPU budget for the sensor driver (`SCHED_SPORADIC`), so that a driver bug spinning above the critical loop cannot starve it.
- Training the model on annotated real recordings (for example PhysioNet AFDB).
- Reading the sensor from a helper thread, so that a frozen (not only a killed) driver can never block the loop.
- Measurements on real hardware, and System Profiler traces that show the preemption during the chaos demo.

## Disclaimer

Vigil is a hackathon prototype for education. It is not a certified medical device, and all signals are synthetic.
