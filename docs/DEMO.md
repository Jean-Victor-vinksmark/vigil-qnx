# Demo video script (target: 2 min 45 s, hard limit < 3 min)

The video must be public on YouTube and shorter than three minutes. The voice-over is in English, with English captions. About 330 words fit at a calm pace: the lines below hold about 300.

**Rule:** film only what really runs on the 12th. If a part is not ready, cut its row and give the time to the chaos part, which is the heart of the video.

## Script

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Black, an ECG beep, then the dashboard fading in | "In an ICU, one box runs life-critical code next to AI, networking and a UI. If the wrong part crashes, an alarm can be missed." |
| 0:12–0:32 | Architecture diagram (README), each process lighting up as it is named | "Vigil is a patient monitor on QNX OS 8.0. Every part is its own process. The sensor driver is a resource manager. The vital-signs loop wakes on a QNX timer pulse every 4 milliseconds, at the highest priority." |
| 0:32–0:40 | Terminal: `uname -a` on the target, then `make` with `qcc` | "Everything you'll see runs on QNX 8.0, built with qcc." |
| 0:40–1:00 | Dashboard: ECG flowing, HR 72, jitter gauge, **missed 0** | "Here it is running: 250 samples a second. The loop measures its own lateness and counts every missed deadline. Right now: zero." |
| 1:00–1:45 | Split screen: terminal running `chaos.sh demo`, dashboard on the right. Restart timeline fills up, ECG keeps going, missed counter in close-up | "Now we try to break it. Kill the sensor driver: guardian restarts it in *[measured]* milliseconds, and the patient's data picks up where it was. Kill it fifty times. Flood the CPU. The ECG keeps flowing. Missed deadlines: still zero." |
| 1:45–2:05 | Switch the scenario to AFib (`echo afib > /dev/vigil/ctl`), then the banner **"AFib suspected"** appears | "Now the patient goes into atrial fibrillation. The AI spots it on the device in about fifteen seconds. It runs a small model we trained and exported to plain C." |
| 2:05–2:20 | Terminal: `slay -s USR2 anomaly`, then `slay -s USR1 anomaly`. Dashboard: AI restart in the timeline, missed still 0 | "And because the AI is not critical, we can make it spin on every core, or crash it. guardian brings it back. The heartbeat never noticed." |
| 2:20–2:35 | *(if measured)* Jitter histogram, QNX vs Linux, same code and same load | "Same loop, same load on Linux: the worst case explodes. On QNX it stays bounded." |
| 2:35–2:45 | Team, repo URL, "Built with QNX OS 8.0", codelab link | "Vigil is open source, with a codelab to learn these QNX patterns step by step. Thank you." |

## What each shot needs

| Shot | Depends on | Owner |
|---|---|---|
| Dashboard live (ECG, jitter, missed, alarms) | W4 #27 final dashboard, #20/#21 telemetry | W4 |
| `chaos.sh demo` sequence | W3 #18 | W3 |
| Driver restart time on screen | W3 guardian timing + W4 restart events | W3, W4 |
| AFib banner | `anomaly` events (#30, PR #68) + W4 #21 banner | W5, W4 |
| AI crash / spin | `anomaly` fault injection (#31, PR #47) | W5 |
| Jitter QNX vs Linux | W1 #44 (`make linux-compare`, `tools/jitter-plot.py`) | W1 |

## Recording checklist

- [ ] 1080p, dark dashboard, terminal font size ≥ 18, nothing personal on screen (notifications off)
- [ ] QNX shown on screen: `uname -a` on the target and the `qcc` build
- [ ] For the chaos shot: `./guardian -r 100 /tmp > /tmp/guardian.log 2>&1 &`, wait for the AI to say "Normal rhythm", then `./chaos.sh demo`. It takes about 40 s and ends with a summary (kills, slowest restart, missed deadlines). It exits with status 1 if anything went wrong: do another take
- [ ] Record each shot separately (screen capture of the dashboard and of the terminal at the same time), then edit
- [ ] Voice recorded separately in a quiet room, read from this script
- [ ] Captions in English (burned in or uploaded as `.srt`)
- [ ] Every number said aloud is one measured in the recording
- [ ] Final length checked: **< 3:00**
- [ ] Uploaded as **public** (not unlisted) on YouTube; link in the README and on Devpost
