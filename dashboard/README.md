# Dashboard

Live web view of the Vigil monitor: ECG trace, heart rate, jitter, missed deadlines, restarts, alarms.

```
QNX target                      host (your PC)
telemetry ──TCP 7070, JSON lines──► bridge.js ──WebSocket /ws──► browser (index.html)
```

`telemetry` streams one JSON object per line (format: [ARCHITECTURE.md §3.3](../docs/ARCHITECTURE.md)). A browser cannot read raw TCP, so `bridge.js` connects to it, forwards every line over a WebSocket, and serves `index.html` on the same port.

## Run it

You only need **Node.js 18 or later**. There is nothing to install: `bridge.js` uses no npm package.

```sh
# Without QNX: a realistic fake stream (60 s scenario that loops)
node dashboard/bridge.js --mock

# With the QNX target (QEMU forwards port 7070 to the host)
node dashboard/bridge.js --target 127.0.0.1:7070
```

Then open <http://localhost:8080/>.

| Option | Default | |
|---|---|---|
| `--mock` | off | Generate a fake stream, no target needed |
| `--target host:port` | `127.0.0.1:7070` | Where `telemetry` listens |
| `--port n` | `8080` | HTTP + WebSocket port for the browser |
| `--bind addr` | `127.0.0.1` | Use `0.0.0.0` to open the dashboard from another machine |
| `--quiet` | off | No log lines |

## What the bridge does

- **Reconnects on its own** every 500 ms when `telemetry` is gone (`chaos.sh kill telemetry`): the dashboard is back in well under 2 s.
- **Drops bad lines**: anything that is not a JSON object with a `type` never reaches the browser.
- **Replays to late browsers** the last `hello`, the last `anomaly` (sent only when the rhythm changes), the `restart` lines of the last 2 minutes and the last one of each process, so reloading the page keeps the AFib banner and the timeline. If the target reboots, they are forgotten.
- **Adds its own status line**: `{"type":"bridge","mode":"tcp"|"mock","target":true|false,"boot":1765560000,"endpoint":"127.0.0.1:7070"}`. `boot` is an estimate of the Unix time the target booted (host clock minus `t`), `null` until known.
- **Accepts only its own page**: a browser lets any web site connect to `localhost`, so a WebSocket opened by another site is refused.

## The ECG trace

`ecg.js` draws the last 8 seconds on a canvas, like a bedside monitor: a bar sweeps from left to right and replaces the previous pass.

- **The sweep follows the clock, not the packets.** If the stream stops, the bar keeps moving and leaves a blank, so a dead link never looks like a healthy heart. Samples that arrive late (`telemetry` restarts, then sends the last 2 s) are drawn where they belong.
- **A lost sample is never smoothed over.** The line is cut, with an amber mark under it. One sample (4 ms) is about one pixel, so a cut is drawn at least 8 px wide: its width is not the real duration for very short losses.
- **The scale is fixed** (-0.6 to 1.6 mV), so the amplitude can be compared from one moment to the next.
- The bar runs 160 ms behind the newest sample to hide network jitter.

## For the video

- **Full screen:** press `F` or double-click. The pointer hides after 2 s without moving. To start without any browser bar: `google-chrome --kiosk http://localhost:8080/`.
- **Split screen:** put the window on the left or right half of a 1080p screen.
- **QEMU and the browser on the same PC:** give them different CPUs, or the load of the browser can delay the timer of the VM and `missed` leaves 0 (see the caveat in [ISOLATION.md](../docs/ISOLATION.md)). For 12 CPUs:

  ```sh
  taskset -c 8-11 qemu-system-x86_64 ...
  taskset -c 0-7 google-chrome --kiosk http://localhost:8080/
  ```

  This makes it rarer, not impossible: check `missed` before each shot, and restart `guardian` if it is not 0.

## The numbers

`metrics.js` decides what the numbers say, `index.html` only displays it.

- **Not live means not shown.** If `bridge.js`, `telemetry` or `vitals-core` is gone, or if no data came for 1 s, every number becomes `--` and the header says which link is broken.
- **Sensor lost:** `vitals-core` keeps the last known patient values, so they are shown in grey. During an asystole the heart rate is `--`: the last known rate means nothing.
- **SpO2 is rounded down**, so the screen never reads 85 while the "below 85 %" alarm is on.
- **Jitter gauge:** linear scale with the 4 ms deadline as a red mark. Amber from 2 ms, where `vitals-core` starts to read the wrong sensor slot; red from 4 ms, a missed deadline.
- **Missed deadlines:** green at 0, otherwise the whole panel is red. The count starts again at 0 when `vitals-core` restarts, so it is always shown with the number of ticks done since.

The page is designed for a 1920 × 1080 screen read from 2 m. Everything follows the size of the window, so it never scrolls, and half a screen (960 px wide, next to a terminal) gets its own layout.

## Alarms, AI and restarts

`events.js` decides what they say.

- **Alarm banner:** the level and the conditions computed by `vitals-core`. LOW is a blue outline, MEDIUM is amber, HIGH is red and blinks (1.4 Hz). The number concerned takes the same color. Without live data it says "Alarms unavailable", never "No alarm".
- **AI banner:** the last result of `anomaly`, for example "AFib suspected – 81 %". It has its own place and its own color (violet), because it is not an alarm: the AI is not critical. When `anomaly` restarts, its previous result is withdrawn until it has a new one.
- **Restarts timeline:** one row per process, with its restart count, the last cause, the time it took and the time of day, then every restart of the last 2 minutes. A process that `guardian` gave up on is red.
- **`telemetry`**: its own restart arrives when the page is connected again. If the stream was lost for another reason (network, VM paused), the page shows "stream lost" in amber, with the time until data came back, and does not count it as a restart.

## The web demo

`index.html?demo` needs no bridge and no target: `demo.js` runs the mock stream in the browser and adds buttons to kill the driver, crash or freeze the AI, and change the patient. A bar says at all times that the data is simulated. Online: <https://jean-victor-vinksmark.github.io/vigil-qnx/dashboard/?demo>.

To try it on your PC, serve the repository with any static server, for example `python3 -m http.server 8000`, then open <http://localhost:8000/dashboard/?demo>.

## The mock scenario

The stream of `bridge.js --mock` comes from `mock.js`.

Same format as the real `telemetry`, ECG at 250 Hz in batches at 20 Hz:

| Time in the loop | What happens |
|---|---|
| 0 s | Normal sinus rhythm, 72 bpm |
| 8 s | `sensor-rm` killed: `restart` event and a short gap (`null`) in the ECG |
| 14 s | `anomaly` killed: `restart` event, the ECG is unaffected; the AI learns again until 18 s |
| 20–34 s | AFib: irregular RR, no P wave, `anomaly` banner "AFib suspected" (from 22 s) |
| 38–48 s | Desaturation: SpO2 falls to 83 %, `SPO2_LOW` (MEDIUM) then `SPO2_CRIT` (HIGH) |
| 52 s | Crash storm: `sensor-rm` killed 3 times in a row |

`missed` stays at 0 and the `vitals-core` pid never changes, as in the demo.

## Tests

```sh
node --test dashboard/test/*.test.js
```

`mock.test.js` checks the mock without its script, as the web demo uses it.

`bridge.test.js` checks the mock against the §3.3 format (no hole between ECG batches, ~250 samples/s), forwarding from a fake `telemetry` (lines split across TCP packets, bad lines, a message over 64 KiB), and reconnection in under 2 s.

`ecg.test.js` checks the logic of the trace without a browser: where each sample goes, lost and late samples, restarts of `vitals-core`, and the speed of the bar.

`metrics.test.js` checks the numbers: unknown and last known values, agreement with the alarm thresholds, gauge levels, and each way the link can be broken.

`events.test.js` checks the alarm levels, the AI banner, and the timeline: repeated events, 50 restarts in a row, a process that failed, a reboot of the target.
