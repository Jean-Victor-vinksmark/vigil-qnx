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

> To be filled from a QEMU run (QNX SDP 8.0, x86_64). Copy the raw `vitals-core` lines into `docs/logs/`.

| Scenario | Duration | `missed` | Worst jitter (µs) | `anomaly` restarted | Notes |
|---|---|---|---|---|---|
| Baseline | 60 s | | | n/a | |
| Infinite loop on all CPUs | 60 s | | | yes, after the kill | |
| Crash ×10 | ~10 restarts | | | | |
| Crash every 1 s | 60 s | | | | |

**Expected:** `missed = 0` in every row. Jitter should stay in the same order of magnitude as the baseline.

Target: QEMU, ___ vCPU(s), QNX 8.0 build ___ (`uname -a`).
