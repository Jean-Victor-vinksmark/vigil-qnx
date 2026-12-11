# Proof: the AI can never hurt the critical path

Architecture goal **G4** says that `anomaly` (on-device AI) adds value without adding risk. This page proves it with numbers instead of claiming it: we break `anomaly` on purpose and measure `vitals-core`.

## Why it should hold on QNX

| Mechanism | Effect |
|---|---|
| `anomaly` is its own process (microkernel isolation) | A segfault kills `anomaly` only. `vitals-core` and `sensor-rm` keep their own address spaces. |
| `anomaly` runs `SCHED_OTHER` at priority 10, `vitals-core` runs `SCHED_FIFO` at 50 | Whenever the 4 ms timer pulse arrives, the kernel preempts `anomaly` immediately, even if it never yields. |
| Each process has its own `devctl()` connection to `sensor-rm` | The critical loop never waits on the AI. `sensor-rm` serves each request at the client's priority (priority inheritance), so the core's requests are not queued behind the AI's. |
| `guardian` restarts `anomaly` | The AI comes back without anyone touching the critical loop. |

## Fault injection

Built into `anomaly` (`src/anomaly/main.c`):

| Command | Fault |
|---|---|
| `anomaly --crash [s]` | Segfault on purpose after `s` seconds (default 10) |
| `anomaly --spin [s]` | After `s` seconds, an infinite loop on **every** CPU (one thread per core), so the hog cannot just land on a free core |
| `slay -s USR1 anomaly` | Same as `--crash`, on the running instance |
| `slay -s USR2 anomaly` | Same as `--spin`, on the running instance |

Use the signals on the target. `guardian` restarts `anomaly` without arguments, so the signals are how you break the supervised instance.

## Protocol

On the QNX target, with everything started by `guardian`:

```sh
cd /tmp && ./guardian /tmp > /tmp/run.log 2>&1 &
pidin -p anomaly -p vitals-core     # check the priorities: 10o vs 50f
```

`vitals-core` prints `worst_jitter` (the worst over the last second) and `missed` (the total) once per second. For each scenario, wait 60 s, then note the largest `worst_jitter` and the last `missed` value.

1. **Baseline.** Do nothing for 60 s.
2. **Infinite loop.** Run `slay -s USR2 anomaly` and wait 60 s. Then run `slay -s KILL anomaly`: guardian restarts it.
3. **Crash.** Run `slay -s USR1 anomaly`, wait for guardian to restart it, and repeat 10 times.
4. **Crash loop.** Run `slay -s USR1 anomaly` every second for 60 s.

The same scenarios can be added to `chaos.sh demo` (W3, #18).

### All of it in one command

`tools/isolation.sh` runs the four scenarios one after the other (60 s each by default) while `core-probe` (W1) records `vitals-core`'s state every second. It prints the results table below ready to paste: missed deadlines during the scenario, worst jitter, and `anomaly`'s pid before and after (a new pid means guardian restarted it).

```sh
# on the target, guardian already running, core-probe copied next to it
cd /tmp && PROBE=./core-probe sh isolation.sh 60 | tee isolation.md
```

Raw logs are kept in `/tmp/isolation/*.log`: copy them to `docs/logs/`.

## Results

Measured on 2026-12-10, QEMU 8.2.2 with KVM, 4 vCPUs, 1 GB, `-overcommit cpu-pm=on`, QNX 8.0.0 (`QNX vigil 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`). `tools/isolation.sh 60`, everything started by `guardian`. Raw logs: [docs/logs/isolation/](logs/isolation/).

| Scenario | Duration | `missed` | Worst jitter (µs) | Median of the per-second worst (µs) | `anomaly` restarted | Samples read by the core |
|---|---|---|---|---|---|---|
| Baseline | 60 s | **0** | 798 | 59 | n/a | 250/s, 0 holes |
| Infinite loop on all 4 CPUs | 60 s | **0** | 661 | 39 | yes, after the kill | 250/s, 0 holes |
| Crash ×10 (segfault) | 60 s | **0** | 1 272 | 84 | 10 times | 250/s, 0 holes |
| Crash every 1 s (segfault) | 60 s | **0** | 2 897 | 97 | 56 times | 250/s, 0 holes |

- `guardian` restarted `anomaly` 67 times (66 segfaults + 1 kill). Restart time: median 0.87 ms, max 1.69 ms.
- During the infinite loop, `anomaly` burns all 4 CPUs at priority 10. `vitals-core` (`SCHED_FIFO` 50) preempts it on every tick: jitter is even lower than the baseline, because the vCPUs never go idle.
- `core-probe` (W1) saw `vitals-core` publish 250 ECG samples per second in every scenario, with 0 holes and 0 dropped samples.
- The period is 4 ms, so a worst jitter of 2.9 ms still leaves every tick inside its slot.

### Bonus: killing the driver

`slay -s KILL sensor-rm` 10 times, 6 s apart, same VM and build. `guardian` restarted `sensor-rm` in 0.86 ms median (0.79-1.14 ms). Each kill cost `vitals-core` 1 or 2 samples (16 in total), published as gap markers, and no missed deadline (`missed` stayed at 3 through the 10 kills: those 3 come from one VM timer step before the test, see below). Logs: `sensor-kill9-*.log`.

### Caveat: timer phase steps in the VM

The run above uses a `vitals-core` built with `TT_RESYNC_PERIODS` set to 1 instead of 50 in `src/vitals-core/timing.h`. No other change. This value is now the default on `main`. With that value, a tick more than one period late counts the skipped slots as `missed` and restarts the grid. `missed` stayed at 0, so no such step happened during this run.

Why it matters: in QEMU/KVM the guest sometimes receives a timer interrupt several ms late (host scheduling, host suspend). QNX then keeps the periodic timer on the new phase, without reporting an overrun (`timer_getoverrun()` = 0). A standalone 4 ms timer test saw steps of 2 to 39 ms, and one of 588 s when the laptop went to sleep. With the old value (50 periods = 200 ms), `timing.h` keeps measuring against the old grid after such a step. Every later tick then looks ~8 ms late and is counted as missed (≈ 250/s), although `core-probe` still sees 250 samples/s and 0 holes. Three runs with the default build hit this, and their `missed` column is meaningless.

On real hardware the timer interrupt is not ms late, so this should not happen. Fix adopted by W1: `timing.h` now resyncs after one period instead of 50, and `test_phase_step` in `tests/vitals-core/test_timing.c` checks that a 6 ms phase step costs exactly one missed slot.
