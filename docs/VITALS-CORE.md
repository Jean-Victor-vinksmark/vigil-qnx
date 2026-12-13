# vitals-core: the critical loop

`vitals-core` is the only process in Vigil whose timing is a safety requirement. Every 4 ms (250 Hz) it reads one sample from `sensor-rm`, and it must never miss a tick, whatever happens to the other processes. This page explains how it is built, what each number it reports means, and how to check it.

Code: [`src/vitals-core/`](../src/vitals-core/). Workstream W1, issue #36.

## 1. Files

| File | What it holds | QNX API? | Tested on the host |
|---|---|---|---|
| `main.c` | Timer, pulses, threads, `devctl()` to `sensor-rm` | yes | syntax only |
| `timing.h` | Deadline bookkeeping: lateness, execution time, missed ticks | no | `tests/vitals-core/test_timing.c` |
| `core.h` | What happens to each tick's sample: hold, loss accounting, heart rate | no | `tests/vitals-core/test_core.c` |
| `rpeak.h` | R-peak detection (simplified Pan-Tompkins) and heart rate | no | `tests/vitals-core/test_rpeak.c` |
| `alarms.h` | Clinical and technical alarms, three levels | no | `tests/vitals-core/test_alarms.c` |
| `publish.h` | Lock-free hand-over of the state, the ECG and the histogram to slower threads | no | `tests/vitals-core/test_publish.c` |
| `jitter.h` | Lateness histogram: buckets, percentiles, CSV | no | `tests/vitals-core/test_jitter.c` |
| `../../tools/jitter-plot.py` | Draws one or more histogram CSV files as an SVG (and PNG) chart | n/a | by hand |
| `../../tools/linux-compare/main.c` | The same loop on stock Linux, for the comparison | no (Linux) | runs on any Linux host |
| `../../tools/measure-priorities.sh` | On-target load test for the priorities ([PRIORITIES.md](PRIORITIES.md)) | yes | `sh -n` |
| `../../tools/core-probe.c` | On-target test client for the `vigil/core` server | yes | syntax only |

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
| report | `SCHED_FIFO` 49 | `clock_nanosleep()`, the console | One status line per second, and every alarm change |
| server | priority of each client (inheritance) | `MsgReceive()` on `vigil/core` | Answers `GET_STATE` and `GET_HIST` |
| guardian link | `SCHED_FIFO` 50 | `name_open()`, `name_close()`, `MsgReceivePulse()` | Keeps the connection to `guardian` for the heartbeats |

The link thread has the same priority as the loop. Under `SCHED_FIFO`, a thread never preempts another one of the same priority, so the link thread only runs while the loop is waiting for its next tick. Anything that cannot starve the loop cannot starve the reconnection either.

The loop itself never calls `printf()`: writing to the console is a message to the console driver and can block. It publishes its state (§8) and the report thread prints it.

## 3. One tick

1. The QNX timer (`timer_create()` + `SIGEV_PULSE_INIT`, armed with `TIMER_ABSTIME`) delivers a pulse at priority 50. The kernel wakes the loop. The timer is armed in the middle of a 4 ms slot of `CLOCK_MONOTONIC`, because `sensor-rm` serves one sample per slot: with 2 ms of margin on each side, jitter never makes the loop read the same sample twice (if it ever does, the duplicate is counted as `stale`, ignored, and published as a gap in the ECG).
2. `tt_wake()` records the lateness of the wake-up, and the timer overruns if the kernel merged expirations (`timer_getoverrun()`).
3. `devctl(DCMD_VIGIL_GET_SAMPLE)` fetches the sample. It is preceded by `TimerTimeout()`, which gives up after **1 ms** if the driver is late. A driver frozen as a whole is the exception, see §5.
4. `core_tick()` processes the sample (or its absence).
5. The ECG value and the state snapshot are published (`publish.h`), without any lock.
6. `tt_done()` records the execution time, counts a missed deadline if the work ended after the next tick was due, and closes the 1 s reporting window.

## 4. What the numbers mean

The report thread prints one line per second, plus one line per alarm change:

```
vitals-core: hr= 72 bpm  spo2=98.5%  alarm=none    worst_jitter=   41 us  exec=  18 us  missed=0  lost=4  reconnects=2
vitals-core: ALARM HR_HIGH     RAISED   (hr=143 spo2=96.0%)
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

**Now:** a dead driver never makes the loop wait.

| Situation | What the loop does | Cost to the loop |
|---|---|---|
| `sensor-rm` killed | `devctl()` fails at once. The loop hands the dead fd to the link thread (an atomic store and a `MsgSendPulse()`, which is asynchronous) and carries on. | a few µs |
| `sensor-rm` late, but still reading its messages | `devctl()` returns `ETIMEDOUT` after 1 ms thanks to `TimerTimeout()`. Same hand-over. | 1 ms once, well inside the 4 ms period |
| `sensor-rm` frozen (`SIGSTOP`) | **Known limit:** the loop can stay blocked in `devctl()` until the driver resumes or dies. `guardian` kills it after 300 ms without a heartbeat. | about 60 to 70 missed ticks, in 4 freezes out of 8 (none in the others) |
| No sensor (gap) | The last valid sample is held, so nothing downstream sees a fake zero. Each tick counts one `lost`. | none |
| `sensor-rm` back | The link thread, which retries `open()` every 1 ms, publishes the new fd. The next tick uses it. | none |

`open()` and `close()` stay out of the loop on purpose: they go through the path manager and through the driver itself, so they can block (for example `close()` on a hung driver). In the link thread, that blocking is harmless.

**Why a frozen driver still blocks the loop** (measured on QNX 8.0 while testing `telemetry`, #75). The channel of a resource manager has the `_NTO_CHF_UNBLOCK` flag. When our timeout expires, the kernel does not free us: it sends the driver a pulse asking it to let us go, and a frozen driver never reads it. `telemetry` avoids this by creating its channel without the flag, but the QNX documentation of `dispatch_create_channel()` says a resource manager's channel should have it. The clean fix is on our side: read the sensor in a helper thread, so the loop only picks up the latest sample. Killing the driver (`chaos.sh kill`, `storm`) is not affected.

Measured on QNX 8.0 on 13 Dec 2026, eight freezes of 1.5 s in a row each time:

| | Freezes that blocked the loop | Missed ticks for each of them |
|---|---|---|
| Without hang detection | 5 of 8 | about 378: the whole freeze |
| With `guardian`'s hang detection (#12) | 4 of 8 | 57 to 68: until `guardian` kills the driver |

In the other freezes `devctl()` did time out: `missed` did not move and the ticks were counted in `lost`. Probably the request had not been received yet: the kernel frees a `SEND`-blocked client by itself, the flag only matters once the client is `REPLY`-blocked.

Expected result of `chaos.sh kill sensor-rm` and `chaos.sh storm 50`: `missed=0`, and `lost` grows by a few samples per kill (guardian's restart time plus up to 1 ms of retry).

## 6. Heart rate (issue #38)

`rpeak.h` is a simplified Pan-Tompkins (IEEE Trans. Biomed. Eng., 1985), written in integers with O(1) work per sample:

| Step | Formula | Why |
|---|---|---|
| Low-pass | `l[n] = x[n] + … + x[n-4]` | 5 samples at 250 Hz is exactly one period of 50 Hz: mains hum cancels out. |
| Slope | `d[n] = 2l[n] + l[n-1] - l[n-3] - 2l[n-4]` | The Pan-Tompkins derivative. Also removes the baseline wander from breathing. |
| Energy | `e[n] = d[n]²` | The QRS is by far the steepest part of the ECG. |
| Window | `w[n] = e[n-37] + … + e[n]` (150 ms) | One smooth bump per QRS. |
| Threshold | `thr = npk + (spk - npk) / 4` | `spk` and `npk` follow the heights of QRS bumps and noise bumps (1/8 new, 7/8 old). Floors: 3 × `npk`, and an absolute level equal to a ~0.1 mV QRS, so a flat line never makes a beat. |
| Refractory | 200 ms | No T wave is counted as a beat. |

The beat is timed at the steepest sample of the QRS, using the samples' own timestamps (`t_ns`). A gap in the input therefore does not shift anything, and an RR interval that spans a gap longer than 100 ms is thrown away. After such a gap the filters are refilled (190 ms) and a QRS already in progress is skipped, because its start was lost.

**Heart rate** = mean of the last 8 RR intervals, limited to the last 5 s of rhythm. Without the 5 s cap, 8 beats at 35 bpm would be 14 s of history, and a bradycardia would take that long to show.

Results of `make test` (120 s per run, 20 s warm-up, 5 random seeds, against `sensor-rm`'s own generator `src/sensor-rm/scenario.h` when it is in the tree, otherwise against the fallback in `tests/vitals-core/patient.h`):

| Scenario | Clean signal | With noise (breathing, 50 Hz, white noise) | Criterion |
|---|---|---|---|
| normal | 72 bpm | 72 bpm | 72 ± 2 |
| tachy | 149–151 bpm | 149–151 bpm | 150 ± 2 |
| brady | 35 bpm | 35 bpm | 35 ± 2 |
| afib | 85–122 bpm, irregular | 85–122 bpm, irregular | stays near ~100 |
| asystole | 0 beats in 5 × 300 s | 0 beats in 5 × 300 s | no false beat |
| normal → brady | measured HR < 40 3.9 s after the patient's true HR | | < 7 s |
| normal → tachy | measured HR > 140 2.8 s after the patient's true HR | | < 5 s |
| 2 samples lost every 0.5 s (`chaos.sh storm`) | HR unchanged | | 72 / 150 / 35 ± 2 |
| 300 ms outage every 5 s | HR unchanged | | 72 ± 2 |

Cost: about 8 ns per sample on a laptop (x86_64, -O2). Even 100 times slower on the target, that is under 1 µs of the 4 ms period. The loop's `exec` figure shows the real cost on the target.

## 7. Alarms (issue #39)

A patient monitor exists to raise alarms, so the alarms come from the critical loop and never from the AI: `anomaly` may be dead or slow at any time. The conditions are a bitmask (`VIGIL_ALM_*` in `include/vigil/protocol.h`); the overall level is the highest level among the active ones.

| Condition | Raised when | Level | Confirmation | Clears when (for 3 s) |
|---|---|---|---|---|
| `ASYSTOLE` | no R peak for more than 4 s of signal | HIGH | none (the 4 s is the confirmation) | 2 beats |
| `SPO2_CRIT` | SpO2 < 85.0 % | HIGH | 1 s | SpO2 ≥ 86.0 % |
| `HR_LOW` | HR < 40 bpm | MEDIUM | 2 s | HR ≥ 45 bpm |
| `HR_HIGH` | HR > 140 bpm | MEDIUM | 2 s | HR ≤ 135 bpm |
| `SPO2_LOW` | SpO2 < 90.0 % | MEDIUM | 1 s | SpO2 ≥ 91.0 % |
| `SENSOR_LOST` | no sample for more than 250 ms | LOW (technical) | none | a sample arrives |

Design choices:

- **Confirmation delays** keep a single odd beat or reading from raising an alarm.
- **Hysteresis**: the clear threshold sits away from the raise threshold and must hold for 3 s, so an alarm never blinks.
- **Signal time**: every delay counts the time covered by samples, with each step capped at 100 ms. While the sensor is gone, the clinical alarms are frozen (we learn nothing new about the patient) and only `SENSOR_LOST` can change. So a `sensor-rm` restart never raises a clinical alarm, and a 6 s outage is not mistaken for an asystole when the signal comes back.
- **HR alarms are held during an asystole**: the HR is then the last known value and means nothing.
- **AFib raises nothing here**: spotting an irregular rhythm is the job of the AI (`anomaly`), which is non-critical by design.

Results of `make test` (5 random seeds each, with noise, against `sensor-rm`'s generator). Delays are counted from the moment the patient's *true* value crosses the threshold: how fast the generator ramps the HR after a scenario switch is physiology, not monitor latency.

| Check | Result | Criterion |
|---|---|---|
| normal → tachy | `HR_HIGH` (MEDIUM) 5.0 s at worst after the true HR passes 140 | < 10 s |
| normal → brady | `HR_LOW` (MEDIUM) 6.4 s at worst after the true HR drops below 40 | < 10 s |
| normal → desat | `SPO2_LOW` (MEDIUM) 1.1 s at worst after the true SpO2 drops below 90 %. Never `SPO2_CRIT`: the scenario stops at 85.0 %. | < 10 s |
| normal → asystole | `ASYSTOLE` (HIGH) after 3.8 s at worst | 4 s after the last beat |
| normal → afib, 2 min | no alarm | |
| normal with noise | no alarm in 5 × 5 min | none for 5 min |
| tachy → normal | cleared after 5.3 s, raised exactly once (no blinking) | |
| `chaos.sh storm 50` (2 samples lost per kill) | no alarm | no clinical alarm |
| 1 s outage | `SENSOR_LOST` (LOW) only, cleared at the first sample | |
| 6 s outage | no false asystole afterwards | |

## 8. Publishing the state: `vigil/core` (issue #40)

`telemetry` polls the loop's state at 20 Hz. That must never delay a tick, so the loop and its readers never share a lock.

**In the process** (`publish.h`):

- The **state snapshot** (`vigil_core_state_t`) is behind a sequence lock. The loop bumps a generation counter to an odd value, writes, then bumps it to the next even value. A reader copies, and retries if the counter was odd or moved. The loop never waits; a reader retries at most once or twice in practice, since the loop writes only every 4 ms.
- The **ECG** goes into a ring of 1024 values (4 s), one per tick, indexed by tick number and published by a `head` counter. A reader copies the range it wants, then re-reads `head` and drops anything the loop might have overwritten meanwhile. A tick without a sample is marked `VIGIL_ECG_GAP`, so the dashboard can show the gap.

A lock would be wrong here: a reader preempted while holding it would block the loop (priority inversion), and even with priority inheritance the loop would wait for a reader's copy.

**Between processes** (`include/vigil/protocol.h`): the server thread registers `vigil/core` with `name_attach()`. A client does `name_open("vigil/core", 0)`, then `MsgSend()`s a `vigil_core_msg_t` and receives a `vigil_core_state_reply_t`:

| Field of the request | Meaning |
|---|---|
| `type` | `VIGIL_MSG_CORE_GET_STATE` |
| `max_ecg` | At most this many ECG samples (≤ 500, i.e. 2 s) |
| `ecg_after` | Send the samples of ticks after this one. `0` = the last `max_ecg`. |

| Field of the reply | Meaning |
|---|---|
| `state` | The snapshot: HR, SpO2, BP, alarm level and flags, worst jitter (last second and since start), worst execution time, `missed_total`, `samples_lost`, `sensor_reconnects`, beats, pid |
| `ecg_first`, `ecg_count` | Tick number of `ecg[0]`, number of samples. The reply is cut after `ecg_count` samples (`VIGIL_CORE_REPLY_SIZE(n)`). |
| `ecg_dropped` | Samples the client asked for but that were already overwritten (the client was more than 4 s late) |

The server is **stateless**: each client says which samples it already has, so two clients (telemetry and `core-probe`) never steal samples from each other. A client should pass `ecg_after` = `ecg_first + ecg_count - 1` of its previous reply, and start over with `ecg_after = 0` when `state.pid` changes (vitals-core restarted, the tick numbers start again at 1).

**Priorities.** The server thread runs at the priority of the client it serves (QNX priority inheritance on message passing): `telemetry`'s requests are served at `telemetry`'s priority, so a busy or spamming client only spends its own priority's CPU time. Requests from threads above priority 49 are refused with `EPERM`, so nobody can get work done above the critical loop through this channel.

**Testing it on the target** with `core-probe` (built by `make`):

```sh
./core-probe -t 60          # 20 Hz like telemetry, for 60 s: holes=0 dropped=0
./core-probe -s -t 30       # spam GET_STATE flat out for 30 s
```

Criterion: with `core-probe -s` running, and with `chaos.sh kill telemetry`, the `missed` counter does not move and `worst_jitter` stays in its usual range. `core-probe` exits with status 1 if it ever saw a hole in the ECG.

## 9. Jitter histogram (issue #41)

"Worst jitter over the last second" shows an instant. The histogram shows the whole distribution, which is the stronger proof for the judges and the base of the QNX vs Linux comparison.

- 400 buckets of 10 µs cover 0 to 4 ms (one full period), plus one bucket for "≥ 4 ms" (`VIGIL_HIST_BUCKETS` = 401).
- The loop adds each tick's lateness to the histogram (one atomic counter per bucket, single writer, so a plain load and store, no locked instruction).
- The histogram is cumulative since start. It is served by `VIGIL_MSG_CORE_GET_HIST` on `vigil/core` (`vigil_core_hist_reply_t` in `protocol.h`). To measure a time window, read it twice and subtract: `core-probe -H` does exactly that.

**Recording the charts** (on the target, then on the host):

```sh
# target: 60 s at rest, then 60 s with the CPU hog of #17 running
# (core-probe at 45: at its default priority, 10, the hog would starve it)
./core-probe -p 45 -H 60 -l rest > /tmp/qnx-rest.csv
./chaos.sh hog 70 &  ./core-probe -p 45 -H 60 -l "CPU hog" > /tmp/qnx-hog.csv

# host
scp root@<vm-ip>:/tmp/qnx-*.csv docs/jitter/
tools/jitter-plot.py docs/jitter/qnx-rest.csv docs/jitter/qnx-hog.csv \
    -o docs/jitter/qnx.svg --title "vitals-core lateness on QNX 8.0" --png
```

`core-probe -H` also prints p50 / p99 / p99.9 / max on stderr. `jitter-plot.py` needs only the Python standard library. It draws one step line per file on a log scale (so the rare late ticks stay visible), puts the same percentiles in a table under the chart, and prints them as a Markdown table to paste into the docs. `--png` uses `rsvg-convert` or ImageMagick if one is installed; GitHub shows the SVG directly in the README.

The CSV format (`hist_write_csv()` in `jitter.h`) is shared with the Linux comparison tool (§10), so both systems line up bucket for bucket:

```
# vigil jitter histogram
# system=qnx label=rest ticks=15000 seconds=60.0 max_us=70
lower_us,upper_us,count
0,10,14210
...
4000,,0
```

## 10. Heartbeats to guardian (issue #42)

`guardian` only sees a process die through `waitpid()`. A process stuck in an infinite loop, or stopped, would go unnoticed. ARCHITECTURE §3.4 adds heartbeats: a pulse every 100 ms, and a process silent for 300 ms is killed and restarted.

`vitals-core` sends its heartbeat **from the critical loop itself**, every 25 ticks, rather than from a timer thread. A timer thread would keep beating while the loop is stuck; this way, the heartbeats stop exactly when the loop stops.

| Step | Who | Can it block? |
|---|---|---|
| `name_open("vigil/guardian")` | guardian link thread, retried every 500 ms | yes (guardian hung or restarting), so not in the loop |
| `MsgSendPulse(coid, 50, VIGIL_PULSE_HEARTBEAT, pid)` | the loop, every 100 ms | no: a pulse is asynchronous |
| Send fails (guardian died) | the loop hands the connection back to the link thread, like the sensor fd | no |

Without `guardian` (vitals-core started by hand), the link thread just keeps retrying and the loop runs normally. The status line shows the number of heartbeats sent (`hb=`).

**Wire format** (`include/vigil/protocol.h`): name `vigil/guardian`, pulse code `VIGIL_PULSE_HEARTBEAT` (0x48), value = sender's pid, period `VIGIL_HB_PERIOD_MS` (100), timeout `VIGIL_HB_TIMEOUT_MS` (300). guardian identifies the sender by the pid it spawned.

**Cost to the loop:** one `MsgSendPulse()` every 100 ms, a few µs, visible in `exec` once every 25 ticks. The pulse is sent at priority 50, so guardian's receiving thread handles it without being delayed by anything below the loop.

**Test on the target:**

```sh
slay -s STOP vitals-core     # what "chaos.sh hang vitals-core" will do
# guardian: no heartbeat for 300 ms -> kill -9 + restart, cause "hang"
```

## 11. QNX vs Linux (issue #44, bonus)

The goal is to show the same loop and the same CPU hog on stock Linux, with the two histograms side by side. The tool is ready, but no valid Linux run has been recorded yet, so the comparison is not in the demo video.

`tools/linux-compare` is the vitals-core loop on Linux, as close as it gets: same 4 ms period, same tick phase (middle of the slot), same per-tick work (`core_tick()`: R-peak detection and alarms on a synthetic ECG), same `timing.h` bookkeeping, same 10 µs buckets and the same CSV as `core-probe -H`. Only the wake-up differs: `clock_nanosleep(TIMER_ABSTIME)` under `SCHED_FIFO` 50, the textbook periodic real-time loop on Linux. It can start its own CPU hogs (`-g n`, `SCHED_FIFO` 20 by default, like the QNX demo hog).

```sh
make linux-compare
sudo ./build/host/linux-compare -t 60 -l rest                > docs/jitter/linux-rest.csv
sudo ./build/host/linux-compare -t 60 -l "CPU hog" -g "$(nproc)" > docs/jitter/linux-hog.csv
tools/jitter-plot.py docs/jitter/qnx-rest.csv docs/jitter/qnx-hog.csv \
    docs/jitter/linux-rest.csv docs/jitter/linux-hog.csv \
    -o docs/jitter/qnx-vs-linux.svg --png --title "Same loop, same CPU hog: QNX 8.0 vs Linux"
```

**For a fair comparison** (the judges will ask):

- Run as root (or with `CAP_SYS_NICE`), so the loop really gets `SCHED_FIFO`. Otherwise the tool says so, and the CSV header records `policy=SCHED_OTHER`.
- Same machine conditions on both sides: ideally a Linux VM in QEMU with the same number of vCPUs as the QNX VM, or both on the same Raspberry Pi 5. A laptop running Linux natively against QNX in QEMU compares hardware, not operating systems.
- Same hog: as many busy loops as CPUs, at the same priority (20) on both sides.
- Note the kernel in the chart title (`uname -r`): a stock Linux kernel and a `PREEMPT_RT` one behave very differently. The point of the comparison is stock Linux.

A smoke run of the tool on a laptop (Linux 6.5, 20 CPUs, without root so under `SCHED_OTHER`, 10 s each) gave p99 ≤ 180 µs at rest, and with 20 busy loops: 31 missed deadlines and a worst lateness of 12.5 ms. That run is not a valid comparison (wrong policy, different hardware), so it is not committed; it only shows that the tool and the chart work.

## 12. Checking it on the target

```sh
# on the QNX target, with the binaries in /tmp
cd /tmp && ./guardian -r 100 /tmp &     # -r 100: allow the kill storm
# in another shell
./chaos.sh kill sensor-rm      # one kill
./chaos.sh storm 50            # 50 kills, 0.5 s apart
```

Watch the `vitals-core:` lines: `missed` must stay at 0, `lost` must grow by only a few samples per kill, and `worst_jitter` must stay in the same range as at rest.

To test the hung-driver path: `./chaos.sh hang sensor-rm`, several times. `guardian` restarts the driver after 300 ms; today `missed` can grow by up to about 70 each time (known limit, §5). Once the loop reads the sensor from a helper thread, it must stay at 0.
