# Demo video script (target: 2 min 45 s, hard limit < 3 min)

The video must be public on YouTube and shorter than three minutes.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:15 | Black screen, ECG beep, then a hospital monitor | "In an ICU, a patient monitor runs life-critical code next to AI, networking and UI. One bug in the wrong place, and an alarm is missed." |
| 0:15–0:35 | Architecture diagram (README) | "Vigil is a patient monitor on QNX OS 8.0. Every component is an isolated process. The sensor driver is a resource manager, and the vital-signs loop runs on a hard 4 ms period driven by QNX pulses." |
| 0:35–1:00 | Dashboard: ECG flowing, `jitter 40 µs`, `missed 0` | "Here's the system running. It samples at 250 Hz, measures its own jitter, and counts every missed deadline. Right now: zero." |
| 1:00–1:45 | Split screen: terminal running `chaos.sh demo`, dashboard reacting | "Now we try to break it. Kill the sensor driver: restarted in under a millisecond. Kill it fifty times. Flood the CPU. Crash the AI." *(restart timeline fills up, ECG keeps going)* "Missed deadlines: still zero." |
| 1:45–2:10 | Anomaly banner "AFib suspected" | "The AI detects arrhythmias on the device. It runs as a non-critical process, so it adds insight without ever putting the patient at risk." |
| 2:10–2:30 | *(stretch)* Jitter histogram, QNX vs Linux | "Same code, same CPU hog on Linux: the tail latency explodes. On QNX, it stays bounded." |
| 2:30–2:45 | Team + repo URL + "Built with QNX OS 8.0" | "Vigil is open source, with a codelab so anyone can learn these QNX patterns. Thank you." |

## Recording checklist

- [ ] 1080p, dark dashboard, terminal font size ≥ 18
- [ ] Clear audio (record the voice separately if needed)
- [ ] Captions in English
- [ ] QNX shown on screen: `uname -a` on the target, the `qcc` build
