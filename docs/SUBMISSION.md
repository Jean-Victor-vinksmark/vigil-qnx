# Devpost submission checklist

**Deadline: December 15, 2026, 2:00 pm EST.** The project must be created (or significantly updated) between November 2 and December 15, 2026.

## Required

- [ ] Project runs on or targets **QNX OS 8.0**. Show it in the video: `uname -a` on the target, the `qcc` build.
- [ ] **Public** code repository with an open-source license (Apache-2.0, `LICENSE` at the root and shown in the GitHub About box).
- [ ] The repository proves the project builds for or runs on QNX 8.0 (Makefile with `qcc`, build instructions, screenshots or logs in `docs/`).
- [ ] **Demo video under 3 minutes**, public on YouTube. Script in [DEMO.md](DEMO.md).
- [ ] The description tells judges **where the QNX-specific code is** (files and functions). Use the "QNX technologies used" table in the README.
- [ ] Category selected: **Robotics & Medical**.
- [ ] Every team member has joined the Devpost project (done: 5/5).

## Judging criteria, and where we answer each

Official names, equally weighted ([rules](https://qnx.devpost.com/rules), section 6). The detailed answers are in [JUDGES.md](JUDGES.md).

| Criterion | Our answer |
|---|---|
| Technological Implementation (quality, use of QNX 8.0; also the first tie-breaker) | Resource manager, devctl, pulses, timers, SCHED_FIFO, supervision, with measured jitter |
| Potential Impact (real problem in a QNX market) | Medical devices: software faults must never block life-critical alarms |
| Innovation & AI Creativity | Chaos engineering live on a medical monitor, with numbers on screen; AI isolated by design |
| Design (a complete product, not only a proof of concept) | Live dashboard, clean architecture, a codelab anyone can follow |

## Bonus prizes we target

- [ ] **Best use of QNX-specific technologies.** Point to `sensor-rm` (resmgr + devctl) and `vitals-core` (pulses + timers).
- [ ] **Best Codelab / Tutorial.** Publish [CODELAB.md](CODELAB.md), polished, with step-by-step code.

The full Devpost text is drafted in [DEVPOST.md](DEVPOST.md).

## Devpost form fields (draft)

- **Name:** Vigil
- **Tagline:** A patient monitor that keeps beating when everything around it breaks, on QNX OS 8.0.
- **Built with:** QNX OS 8.0, QNX SDP, C, QEMU, Raspberry Pi 5 *(if used)*, JavaScript
