# vitals-core: the critical loop

`vitals-core` is the only process in Vigil whose timing is a safety requirement. Every 4 ms (250 Hz) it reads one sample from `sensor-rm`, and it must never miss a tick, whatever happens to the other processes. This page explains how it is built, what each number it reports means, and how to check it.

Code: [`src/vitals-core/`](../src/vitals-core/). Workstream W1, issue #36.

## 1. Files

| File | What it holds | QNX API? | Tested on the host |
|---|---|---|---|
| `main.c` | Timer, pulses, threads, `devctl()` to `sensor-rm` | yes | syntax only |
| `timing.h` | Deadline bookkeeping: lateness, execution time, missed ticks | no | `tests/vitals-core/test_timing.c` |
| `core.h` | What happens to each tick's sample: hold, loss accounting | no | `tests/vitals-core/test_core.c` |

Everything that decides something (timing, and later heart rate and alarms) is plain C in a header, with no allocation and a bounded cost per tick. `main.c` only moves data in and out. This is what lets `make test` replay hours of signal on a laptop without QNX.

```sh
make test     # host unit tests, no QNX needed
make          # QNX build (source qnxsdp-env.sh first)
```

## 2. Threads

| Thread | Policy / priority | Blocks on | Job |
|---|---|---|---|
| loop (main) | `SCHED_FIFO` 50 | `MsgReceivePulse()` on its private channel, nothing else | One tick every 4 ms |
| link | `SCHED_FIFO` 50 | `open()`, `close()`, `MsgReceivePulse()` | (Re)connects to `sensor-rm` |

The link thread has the same priority as the loop. Under `SCHED_FIFO`, a thread never preempts another one of the same priority, so the link thread only runs while the loop is waiting for its next tick. Anything that cannot starve the loop cannot starve the reconnection either.

## 3. One tick

1. The QNX timer (`timer_create()` + `SIGEV_PULSE_INIT`, armed with `TIMER_ABSTIME`) delivers a pulse at priority 50. The kernel wakes the loop.
2. `tt_wake()` records the lateness of the wake-up, and the timer overruns if the kernel merged expirations (`timer_getoverrun()`).
3. `devctl(DCMD_VIGIL_GET_SAMPLE)` fetches the sample. It is preceded by `TimerTimeout()`, so it can stay blocked for **1 ms at most**.
4. `core_tick()` processes the sample (or its absence).
5. `tt_done()` records the execution time, counts a missed deadline if the work ended after the next tick was due, and closes the 1 s reporting window.

## 4. What the numbers mean

The loop prints one line per second:

```
vitals-core: ecg=   812 uV  worst_jitter=    41 us  exec=  18 us  missed=0  lost=4  reconnects=2
```

| Field | Definition |
|---|---|
| `worst_jitter` | Worst lateness over the last second: wake-up time minus the tick's slot on the 4 ms grid. |
| `exec` | Worst execution time of one tick over the last second (wake-up to end of work). |
| `missed` | Since start: ticks whose work ended after the next tick was due, plus ticks the kernel never delivered (overruns), plus slots skipped during a stall. **This is the number that must stay at 0.** |
| `lost` | Since start: ticks that ran on time but had no sample to read (`sensor-rm` dead, restarting or hung). Not a deadline miss. |
| `reconnects` | Times the link thread reconnected to `sensor-rm` after losing it. |

The 4 ms grid is anchored on the first wake-up, not on the time the timer was armed. The timer fires on the system clock's own phase (the loop prints the clock period at start-up), and measuring against another phase would add a constant offset that is not jitter. If a wake-up ever comes earlier than its slot, the grid moves to it.

## 5. Losing the sensor (issue #37)

**Before:** when `devctl()` failed, the loop called `open()` in a loop with `sleep(1)` until `/dev/vigil/vitals` came back. Each `chaos.sh kill sensor-rm` cost about 250 ticks, and `missed` exploded at the first kill of the demo.

**Now:** the loop never waits for anything but its timer.

| Situation | What the loop does | Cost to the loop |
|---|---|---|
| `sensor-rm` killed | `devctl()` fails at once. The loop hands the dead fd to the link thread (an atomic store and a `MsgSendPulse()`, which is asynchronous) and carries on. | a few µs |
| `sensor-rm` hung (`SIGSTOP`, infinite loop) | `devctl()` returns `ETIMEDOUT` after 1 ms thanks to `TimerTimeout()`. Same hand-over. | 1 ms once, well inside the 4 ms period |
| No sensor (gap) | The last valid sample is held, so nothing downstream sees a fake zero. Each tick counts one `lost`. | none |
| `sensor-rm` back | The link thread, which retries `open()` every 1 ms, publishes the new fd. The next tick uses it. | none |

`open()` and `close()` stay out of the loop on purpose: they go through the path manager and through the driver itself, so they can block (for example `close()` on a hung driver). In the link thread, that blocking is harmless.

Expected result of `chaos.sh kill sensor-rm` and `chaos.sh storm 50`: `missed=0`, and `lost` grows by a few samples per kill (guardian's restart time plus up to 1 ms of retry).

## 6. Checking it on the target

```sh
# on the QNX target, with the binaries in /tmp
cd /tmp && ./guardian /tmp &
# in another shell
./chaos.sh kill sensor-rm      # one kill
./chaos.sh storm 50            # 50 kills, 0.5 s apart
```

Watch the `vitals-core:` lines: `missed` must stay at 0, `lost` must grow by only a few samples per kill, and `worst_jitter` must stay in the same range as at rest.

To test the hung-driver path: `kill -STOP <pid of sensor-rm>`, wait 2 s, `kill -CONT <pid>`. The loop logs `sensor lost` and keeps `missed=0`; once the driver resumes, the link thread reconnects.
