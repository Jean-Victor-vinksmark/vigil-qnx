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
cd /tmp && ./guardian -r 100 -t 0 /tmp > /tmp/run.log 2>&1 &
pidin -p anomaly -p vitals-core     # check the priorities: 10o vs 50f
```

Both options are there for the measurement only. `-t 0` turns hang detection off: since #12, `guardian` finds a spinning `anomaly` and restarts it in about 400 ms, and scenario 2 needs it to spin for a whole minute. `-r 100` allows 100 restarts in 10 s: with the default budget (#14), `guardian` would slow down, then give up on `anomaly` in the crash loop of scenario 4.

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

Measured on 2026-12-11 with the binaries of `main` (after #72), QEMU 8.2.2 with KVM, 4 vCPUs, 1 GB, `-overcommit cpu-pm=on`, QNX 8.0.0 (`QNX vigil 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`). `tools/isolation.sh 60`, everything started by `guardian`. Raw logs: [docs/logs/isolation/](logs/isolation/).

| Scenario | Duration | `missed` | Worst jitter (µs) | Median of the per-second worst (µs) | `anomaly` restarted | Samples read by the core |
|---|---|---|---|---|---|---|
| Baseline | 60 s | **0** | 3 546 | 55 | n/a | 250/s, 0 holes |
| Infinite loop on all 4 CPUs | 60 s | **0** | 1 220 | 47 | yes, after the kill | 250/s, 0 holes |
| Crash ×10 (segfault) | 60 s | **0** | 672 | 64 | 10 times | 250/s, 0 holes |
| Crash every 1 s (segfault) | 60 s | **0** | 859 | 63 | 56 times | 250/s, 0 holes |

- `guardian` restarted `anomaly` 67 times (66 segfaults + 1 kill). Restart time: median 0.34 ms, max 0.59 ms.
- During the infinite loop, `anomaly` burns all 4 CPUs at priority 10. `vitals-core` (`SCHED_FIFO` 50) preempts it on every tick: the median jitter is the same as the baseline.
- The worst value of the whole run, 3 546 µs, happened in the baseline, with nothing running: a late timer interrupt from the VM (see the caveat below). It is still inside the 4 ms slot, so no deadline was missed.
- `core-probe` (W1) saw `vitals-core` publish 250 ECG samples per second in every scenario, with 0 holes and 0 dropped samples.

A first run on 2026-12-10, with a local build that already had the #72 fix, gave the same picture: `missed = 0` everywhere, worst jitter 661 to 2 897 µs.

### Bonus: killing the driver

`slay -s KILL sensor-rm` 10 times, 6 s apart, same VM and binaries. `guardian` restarted `sensor-rm` in 0.55 ms median (0.49-0.86 ms). The 10 kills cost `vitals-core` 11 samples in total, published as gap markers, with `missed` at 0 and a worst jitter of 817 µs. Logs: `sensor-kill9-*.log`.

### Caveat: timer phase steps in the VM

In QEMU/KVM the guest sometimes receives a timer interrupt several ms late (host scheduling, host suspend). QNX then keeps the periodic timer on the new phase, without reporting an overrun (`timer_getoverrun()` = 0). A standalone 4 ms timer test saw steps of 2 to 39 ms, and one of 588 s when the laptop went to sleep.

With the old `TT_RESYNC_PERIODS` (50 periods = 200 ms), `timing.h` kept measuring against the old grid after such a step. Every later tick then looked ~8 ms late and was counted as missed (≈ 250/s), although `core-probe` still saw 250 samples/s and 0 holes. Three runs on 2026-12-10 hit this, and their `missed` column was meaningless.

Fix adopted by W1 (#72): `timing.h` now resyncs after one period instead of 50, and `test_phase_step` in `tests/vitals-core/test_timing.c` checks that a 6 ms phase step costs exactly one missed slot. A step just under one period (3.93 to 3.99 ms, seen while testing the dashboard: `missed` went up to 105) slipped below that limit, so the grid now also restarts after any missed tick (`test_phase_step_under_period`). On real hardware the timer interrupt is not ms late, so this should not happen at all. Two more things keep the VM honest: start QEMU with `-overcommit cpu-pm=on`, and keep the host awake during a measurement (`systemd-inhibit`).
