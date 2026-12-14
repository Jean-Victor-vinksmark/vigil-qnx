# Roadmap and task split

**Devpost deadline: December 15, 2026, 2:00 pm EST (8:00 pm in Cotonou).** We aim for a complete submission on **December 13**, to keep a 2-day margin for the video and surprises.

## Milestones

| Date | Milestone | Success criterion |
|---|---|---|
| Nov 23 | **J0: setup** | All 5 members build and run `sensor-rm` on QEMU (see [SETUP.md](SETUP.md)) |
| Nov 30 | **J1: critical chain** | `sensor-rm` → `vitals-core` at 250 Hz, jitter measured, `guardian` restarts the sensor, `chaos.sh kill` works |
| Dec 6 | **J2: complete system** | HR computation + alarms, live dashboard, anomaly v1 (rules), guardian heartbeats |
| Dec 10 | **J3: polish** | Linux comparison (bonus), Raspberry Pi 5 if available, codelab written |
| Dec 13 | **J4: submission** | Video < 3 min on YouTube, Devpost filled in, public repo, final README |
| Dec 15 | Deadline | We submit on the evening of the 14th at the latest |

## Workstreams (to be assigned in a meeting)

Each workstream has **one owner**. Other members can help, but the owner decides and merges.

### W1: Real-time core (`vitals-core`)
**Owner:** Jean-Victor (details: [VITALS-CORE.md](VITALS-CORE.md))
- [x] R-peak detection (simplified Pan-Tompkins) → HR
- [x] Alarm logic (HR < 40 / > 140, SpO2 < 90 %, asystole > 4 s), with three priority levels
- [x] Jitter histogram (10 µs buckets) exposed to telemetry (QNX charts to be recorded on the target)
- [x] `name_attach("vigil/core")` server for `GET_STATE` (see ARCHITECTURE §3.2)
- [x] Choose and document the final priorities; check whether QNX 8.0 offers a usable CPU budget isolation (partitions) → [PRIORITIES.md](PRIORITIES.md) (measurements to be made on the target)

### W2: Driver and sensor (`sensor-rm`)
**Owner:** Darel
- [x] Replay scenarios: normal rhythm, tachycardia, bradycardia, AFib (atrial fibrillation), desaturation (selected with `devctl` or by writing to `/dev/vigil/ctl`)
- [x] Add realistic noise and breathing
- [ ] Bonus: real MAX30102 sensor over I2C on a Raspberry Pi 5 (not done: listed in "What's next")
- [x] Tests: `cat`, `devctl`, several clients in parallel → [SENSOR-TESTS.md](SENSOR-TESTS.md)

### W3: Resilience (`guardian` + `chaos`)
**Owner:** Raoul
- [x] Heartbeats with pulses → detection of hung processes (ARCHITECTURE §3.4)
- [x] Restart budget and escalation
- [x] Logs through `slog2`
- [x] CPU hog in C (configurable priority) instead of the shell loop
- [x] `chaos.sh demo` scenario that chains every fault for the video

### W4: Telemetry and dashboard
**Owner:** Shalom
- [x] `telemetry`: aggregation + JSON lines over TCP 7070
- [x] Small host bridge (WebSocket) if needed
- [x] `dashboard/`: scrolling ECG trace, jitter gauge, `missed` counter, restart timeline, alarm banner
- [x] Clean look for the video (dark, readable in 1080p)

### W5: AI, docs and pitch (`anomaly` + Devpost)
**Owner:** Yanis
- [x] `anomaly` v1: rules on RR intervals (irregularity → suspected AFib)
- [x] `anomaly` v2 (bonus): small model trained offline on synthetic data, exported to C
- [x] Codelab ([CODELAB.md](CODELAB.md)), aiming for the *Best Codelab* bonus
- [x] Video script ([DEMO.md](DEMO.md)), editing, Devpost text ([SUBMISSION.md](SUBMISSION.md))

## Team rules

- One branch per task (`w1/r-peak`, `w4/dashboard-ecg`, …), PR to `main`, with at least one review.
- `include/vigil/protocol.h` is the shared contract: announce any change to the whole team.
- A 15-minute team check-in every two days: what is done, what is blocked.
