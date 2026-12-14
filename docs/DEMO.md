# Demo video script (target: 2 min 45 s, hard limit < 3 min)

The video must be public on YouTube and shorter than three minutes. The voice-over is in English, with English captions. About 330 words fit at a calm pace: the lines below hold about 300.

**Rule:** film only what really runs. Every time and number below was measured in a full rehearsal on QNX on 13 December. If a take shows something else, say what the take shows.

## Final cut (13 December)

**2 min 26 s** ([watch it on YouTube](https://youtu.be/ON2o95Gel6g)), 1080p, English voice-over and English captions (`.srt`, uploaded to YouTube rather than burned in, so they do not hide the restart table). Every shot was filmed on QNX 8.0 in QEMU, one take each, `missed = 0` in all of them:

| Shot | What the take shows |
|---|---|
| `uname -a`, then `make` | `QNX vigil 8.0.0 … x86pc x86_64`, every binary built with `qcc -Vgcc_ntox86_64` |
| Dashboard live | Normal rhythm, 72 bpm, `missed 0` in 11,487 ticks, no restart |
| `chaos.sh demo` | First driver restart 0.74 ms. Summary: **54 kills, 54 restarts by guardian, slowest restart 1.15 ms (sensor-rm), missed 0**, exit 0. The dashboard stays live through the 15 s CPU flood |
| AFib | "AFib suspected – 98 %" about 5 s after `echo afib > /dev/vigil/ctl`, `missed 0` in 24,078 ticks |

The voice-over is synthetic (Kokoro TTS, voice `am_puck`), read from the lines below with small wording changes for speech ("let's", "Right now? Zero."). The hog lines in the final cut: "Flood every CPU with a real-time task, for fifteen seconds. The AI is starved, and that's by design. The screen stays live, and the heart loop stays on time. … The flood is over. The counter hasn't moved."

## Script

Total: 2 min 42 s. These are times in the **edited** video. The shots are recorded one by one, so the waits between them (such as the 16 s before the AFib switch) are cut and don't count here.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Black, an ECG beep, then the dashboard fading in | "In an ICU, one box runs life-critical code next to AI, networking and a user interface. If the wrong part crashes, an alarm can be missed." |
| 0:12–0:32 | Architecture diagram (README), each process lighting up as it is named | "Vigil is a patient monitor on QNX OS 8.0. Every part is its own process. The sensor driver is a resource manager. The vital-signs loop wakes on a QNX timer pulse every four milliseconds, at a real-time priority far above the AI and the screen." |
| 0:32–0:40 | Terminal: `uname -a` on the target, then `make` with `qcc` | "Everything you'll see runs on QNX 8.0, in a virtual machine, built with qcc." |
| 0:40–0:58 | Dashboard full screen: ECG flowing, HR 72, "Normal rhythm", jitter, **missed 0** | "Here it is, with a simulated patient: 250 ECG samples a second. The loop measures its own lateness, and counts every missed deadline. Right now: zero. Now, let us try to break it." |
| 0:58–1:40 | Split screen: dashboard on the left, terminal running `./chaos.sh demo` on the right. One take, no cut | See the next table |
| 1:40–2:02 | Dashboard full screen. `echo afib > /dev/vigil/ctl`, then the violet banner **"AFib suspected"** | "Now the patient goes into atrial fibrillation. Within seconds, the AI spots it, on the device, with a small model we trained and exported to plain C. It adds insight, and the heart loop never waits for it." |
| 2:02–2:22 | Chart [qnx-priorities.png](jitter/qnx-priorities.png) | "We measured the loop under five loads, even with a real-time task on every CPU, just below its priority. The worst tick was 0.32 milliseconds late, on a four millisecond period." |
| 2:22–2:42 | Team, repo URL, "Built with QNX OS 8.0", codelab link | "Software will fail. On QNX, the failure stays where it happens, and the heart loop keeps its time. Vigil is open source, with a codelab to learn these patterns step by step. Thank you." |

### The chaos shot, second by second

`chaos.sh demo` takes 37.6 s, always in the same order. Time 0 is when you press Enter.

| Time | On screen | Voice-over |
|---|---|---|
| 0–4 s | Driver killed at 1.5 s. First mark in the timeline, "Back in" shows its restart time | "Kill the sensor driver: it is back in under a millisecond." (it can run over the next step) |
| 4–13 s | 50 kills. The `sensor-rm` count climbs to 51, the ECG goes on | "Kill it fifty times in a row. The ECG keeps flowing." |
| 13–30 s | CPU hog on every core. The AI stops, nothing else does | "Flood every CPU with a real-time task, for fifteen seconds. The AI is starved, and that is by design. The heart loop stays on time." |
| 30–35 s | `anomaly`: "killed (SIGSEGV)", then "hung (no heartbeat)" | "Crash the AI. Freeze it: no heartbeat, so guardian restarts it." |
| 35–42 s | "Disconnected" for half a second, then `telemetry` 1. The summary appears in the terminal at 37.6 s: hold it, with **missed 0** in close-up | "Kill telemetry: the screen reconnects by itself. Fifty-four kills. Missed deadlines: still zero." |

### Cut from the earlier script

- **The AI spinning on every core** (`slay -s USR2 anomaly`): `guardian` now kills it after 0.3 s, so there is nothing to see. The crash and the freeze are in `chaos.sh demo`.
- **QNX vs Linux:** there is no Linux measurement in `docs/jitter`. If we make one under the conditions of [VITALS-CORE.md](VITALS-CORE.md) §11, it takes the place of the chart at 2:02.

## What each shot needs

| Shot | What it needs | State |
|---|---|---|
| Dashboard live | `telemetry`, `bridge.js`, the page opened **before** the chaos shot | ready |
| `chaos.sh demo` | `guardian -r 100`, its log in `/tmp/guardian.log` | ready, 11 runs in a row with `missed = 0` |
| AFib banner | "Normal rhythm" on screen first: after the chaos shot, wait about 16 s before the switch (cut in the edit) | ready, 5 to 7 s after the switch |
| Chart | [qnx-priorities.svg](jitter/qnx-priorities.svg) | ready |
| Beep, diagram, end card, captions | editing | done |

## Recording checklist

- [x] 1080p, dark dashboard, terminal font size ≥ 18, nothing personal on screen (notifications off)
- [x] QNX shown on screen: `uname -a` on the target and the `qcc` build
- [x] **Before each take**, a fresh start, so that every counter is at 0: stop `guardian` and its processes, start `./guardian -r 100 /tmp > /tmp/guardian.log 2>&1 &`, restart `bridge.js`, reload the page
- [x] Wait for the AI to say "Normal rhythm" (20 s after the start), then run `./chaos.sh demo`. It ends with a summary (kills, slowest restart, missed deadlines). It exits with status 1 if anything went wrong: do another take
- [x] **Feed the dashboard through QEMU's port forward** (`hostfwd=…7070-:7070`, as in [SETUP.md](SETUP.md)), **not an SSH tunnel** (`ssh -L 7070:…`). `sshd` runs at priority 10 in the VM, below the hog: through a tunnel the screen froze for the whole 15 s flood (longest gap 15.04 s), against 0.05 s with the port forward, measured during the same `chaos.sh hog 15 20`. The heart loop is not affected either way
- [x] Nothing heavy on the host during a take. The target is a VM: if its CPUs are taken away, `missed` can move. Give the VM its own CPUs if you can (`taskset`)
- [x] Record each shot separately (screen capture of the dashboard and of the terminal at the same time), then edit
- [x] Voice generated separately from this script (synthetic, see Final cut)
- [x] Captions in English (burned in or uploaded as `.srt`)
- [x] Every number said aloud is one measured in the recording
- [x] Final length checked: **< 3:00**
- [x] Uploaded as **public** (not unlisted) on YouTube: https://youtu.be/ON2o95Gel6g. Link in the README and on Devpost
