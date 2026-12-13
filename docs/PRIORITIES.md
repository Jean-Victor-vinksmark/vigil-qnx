# Priorities and CPU budget

Issue #43 (W1). This page fixes the priority of every thread in Vigil, explains why, and records the decision on CPU partitions. The measurements are made on the target with `tools/measure-priorities.sh`.

## 1. The rule

**Anything that protects the patient runs above anything that does not.** On QNX, with `SCHED_FIFO`, a ready thread at a higher priority always preempts a lower one, at once and whatever the lower one is doing. So the safety of the critical loop does not depend on the good behaviour of the other processes, only on its own priority and on its own bounded execution time.

## 2. Final table

| Priority | Policy | Thread | Why there |
|---|---|---|---|
| 60 | FIFO | `guardian` supervisor threads (one per process) and watch thread | Must be able to kill and restart anything, including a runaway process above the loop. |
| 52 | FIFO | `sensor-rm` | Just above the loop: when the loop sends its `devctl()`, the driver is never preempted by it while answering. (With priority inheritance it would be served at 50 anyway, see §4; 52 also covers the moments when it is not receive-blocked.) |
| 50 | FIFO | `vitals-core` loop | The critical path. Wakes up every 4 ms from a timer pulse at priority 50. |
| 50 | FIFO | `vitals-core` link and guardian link threads | Equal to the loop: under FIFO they never preempt it, they only run while it waits. Nothing that cannot starve the loop can starve the reconnection. |
| 49 | FIFO | `vitals-core` report thread, `guardian` console thread | Below the loop: `printf()` can block on the console. |
| 49 | FIFO | `guardian` event thread (`vigil/telemetry`) | Below the loop: the dashboard can wait, and `telemetry` works at the sender's priority while it takes an event. |
| client's | (inherited) | `vitals-core` server thread (`vigil/core`) | Runs at the priority of whoever asks (QNX priority inheritance). Clients above 49 are refused. |
| 30 | FIFO | `telemetry` main loop | Above the demo CPU hog, so the dashboard stays live during the "flood the CPU" sequence. Still far below the loop. |
| sender's | (inherited) | `telemetry` event thread (`vigil/telemetry`) | Runs at the priority of whoever sends (`guardian`: 49) until its next `MsgReceive()`: it only copies the event and replies. |
| 20 | FIFO | CPU hog of `chaos.sh` (`tools/chaos/hog.c`, #17) | Above the AI, below telemetry: during the demo the AI stops, the dashboard keeps updating, the heart loop does not notice. The `hog` binary alone defaults to 49, the worst legal case, and refuses more. |
| 10 | OTHER | `anomaly` (AI) | Non-critical by design. It can be starved or killed without consequence. |
| 10 | OTHER | `guardian` canary thread | Must be starved exactly when `anomaly` is: that is how `guardian` tells a starved process from a hung one ([ARCHITECTURE](ARCHITECTURE.md) §3.4). |
| the process's | (inherited) | Heartbeat thread of `sensor-rm`, `anomaly`, `telemetry` | Never more important than the process it speaks for. Its pulses go out at 50, so they do not drag `guardian`'s watch thread down. |
| 10 | FIFO | `core-probe` (test tool) | Default; `-p` to change it. `measure-priorities.sh` runs it at 45. |

`guardian` spawns each process with its policy and priority (`children[]` in `src/guardian/main.c`, #13), at start and after every restart. Each process also sets its own, for when it is started by hand. ARCHITECTURE §2 points here.

To check on the target, before and after `chaos.sh kill <process>`:

```sh
pidin | grep -E 'guardian|sensor-rm|vitals-core|anomaly|telemetry'
```

**Why one supervisor thread per process.** On QNX, `posix_spawn()` returns when the child has initialised, and the child initialises at its own priority. Restarting `anomaly` (10) while a hog runs at 20 blocks the caller until the hog stops. With a single thread, a `sensor-rm` killed at that moment would stay dead for as long.

## 3. CPU partitions: not used

The roadmap asked whether QNX 8.0 offers CPU budget isolation (partitions) we could use.

**Decision: no partitions. The guarantee comes from fixed priorities plus the loop's bounded and measured execution time.**

- The Adaptive Partitioning Scheduler (APS) of QNX 6.x/7.x, which guaranteed a minimum CPU budget to a group of threads, is not part of QNX OS 8.0. A QNX staff answer on the QNX community forum explains that it does not fit the new scheduler design, which guarantees constant-time, low-latency scheduling, and points to sporadic scheduling and per-thread runtime clocks instead. We found no APS reference in the 8.0 documentation.
- Partitions mainly protect against a *high-priority* thread going rogue. In Vigil nothing non-critical runs above the loop: the only threads above it are `guardian` and `sensor-rm`, both small and critical themselves.
- What we can do on 8.0, and do: measure. The loop reports its worst execution time per second (`exec`), and its lateness histogram ([VITALS-CORE.md](VITALS-CORE.md) §9) shows that nothing delays it.
- Possible next step, not needed for the demo: run `sensor-rm` under `SCHED_SPORADIC` with a budget, so that a bug making the driver spin at 52 could not starve the loop; or have `guardian` watch the per-thread runtime clocks (`pthread_getcpuclockid()`) of the processes above the loop.

## 4. Priority inheritance, and how to see it

QNX message passing carries the sender's priority: when `vitals-core` (50) sends its `devctl()` to `sensor-rm`, the driver's receiving thread runs at 50 for that request, whatever its own priority. The same goes for `telemetry` (30) asking `vigil/core`: the server thread works at 30. That is why a low-priority client can never delay the loop through a shared server, and why a high-priority client is never served late by a low-priority server.

To see it on the target: before #13, guardian starts `sensor-rm` at the default priority 10. Run `measure-priorities.sh`: in the "CPU hog prio 20" run, a driver at 10 would be starved by the hog if inheritance did not exist, and `lost` would explode. With inheritance, the driver answers the loop at 50 and `lost` stays at 0. (`pidin` in the summary shows the priority each process actually had.)

## 5. Measurements

```sh
# on the target, guardian running the whole system
sh /tmp/measure-priorities.sh 30 /tmp/vigil-measure
# on the host
scp -r root@<vm-ip>:/tmp/vigil-measure/* docs/jitter/
tools/jitter-plot.py docs/jitter/qnx-{rest,hog20,hog49,spam,storm}.csv -o docs/jitter/qnx-priorities.svg --png \
    --title "vitals-core lateness on QNX 8.0 under load"
```

The script runs five loads for 30 s each and records a histogram for each: rest, CPU hog at 20 (one per CPU), CPU hog at 49 (the worst legal case: just below the loop), `GET_STATE` spam, and a `sensor-rm` kill storm. It notes `missed` and `lost` before and after each run. Note that the hog at 49 also starves the report thread (49) and every client of `vigil/core` below 49 while it runs: the console line and the dashboard pause, the loop does not.

Results, 13 Dec 2026, QNX 8.0 in QEMU/KVM with 4 CPUs, 4 hogs, 7500 ticks per row ([raw data](jitter/summary.txt)):

| Load | p50 | p99 | p99.9 | max | `missed` | `lost` |
|---|---|---|---|---|---|---|
| rest | ≤ 60 µs | ≤ 90 µs | ≤ 110 µs | < 230 µs | 0 | 0 |
| CPU hog, prio 20 | ≤ 10 µs | ≤ 70 µs | ≤ 90 µs | < 120 µs | 0 | 0 |
| CPU hog, prio 49 | ≤ 10 µs | ≤ 80 µs | ≤ 100 µs | < 240 µs | 0 | 0 |
| `GET_STATE` spam | ≤ 10 µs | ≤ 80 µs | ≤ 100 µs | < 220 µs | 0 | 0 |
| `sensor-rm` kill storm | ≤ 60 µs | ≤ 100 µs | ≤ 120 µs | < 320 µs | 0 | 57 |

![Lateness of the loop under each load](jitter/qnx-priorities.png)

The worst tick of the five runs is 320 µs late, 8 % of the period. The median is lower under load than at rest, probably because a busy virtual CPU does not have to be woken up.

In other, longer runs `missed` went to 1 twice, each time during the `GET_STATE` spam, with one tick just over 4 ms late. Another 13 minutes of the same spam gave 0. The cause is not established; the VM being paused by its host is a candidate.

Criterion: `missed` = 0 in every row, and the percentiles of the loaded rows in the same range as at rest.

## Sources

- QNX community forum, *Adaptive Partitioning Scheduler availability in QNX 8.0?*: <https://community.qnx.com/sf/go/post122569>
- QNX 8.0, *Priority inheritance and messages*: <https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Priority_inheritance_messages.html>
- QNX 8.0, `pthread_getcpuclockid()` and *Monitoring execution times*: <https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/timing_execution_times.html>
- QNX 8.0, `on` utility (`-p priority[policy]`): <https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/o/on.html>
