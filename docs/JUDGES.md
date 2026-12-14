# Vigil: a guide for judges

One page to find the evidence quickly. Every claim links to a file, a measurement or a source.

**In one sentence:** Vigil is a bedside patient monitor on QNX OS 8.0 whose 250 Hz heart loop keeps its deadlines while we kill its sensor driver, crash and freeze its AI, and flood the CPU.

## The four criteria

### Technological implementation

- **The QNX features are the design, not a port.** A resource manager with its own `devctl()` commands, timer pulses, message passing with priority inheritance, `SCHED_FIFO`, pulses as heartbeats, `TimerTimeout()`, `slog2`. Files and functions: [README, "Where to look"](../README.md#where-to-look-for-the-judges).
- **It runs on QNX 8.0, and we measured it there.** In `chaos.sh demo`: 54 faults injected, 54 restarts by `guardian`, 0 missed deadlines, in 3 runs out of 3 ([test report](https://github.com/Jean-Victor-vinksmark/vigil-qnx/pull/90#pullrequestreview-6318911853), in French). Under five 30 s loads, the worst tick was less than 0.32 ms late, on a 4 ms period ([PRIORITIES §5](PRIORITIES.md#5-measurements), [raw data](jitter/summary.txt)).
- **We publish what does not work yet:** see [Known limits](#known-limits).

### Design

- **A complete product, from sensor to screen:** driver, critical loop, alarms, on-device AI, supervisor, telemetry and a live dashboard made to be read from 2 m ([dashboard/README.md](../dashboard/README.md)).
- **Missing data is shown as missing.** Without live data, the numbers become `--` and the alarm banner says "Alarms unavailable", never "No alarm". A lost ECG sample is drawn as a gap, never smoothed over.

### Potential impact

See [Why it matters](#why-it-matters) below.

### Innovation & AI creativity

- **Chaos engineering on a medical monitor.** We do not ask anyone to trust the architecture: one command attacks it, and the missed-deadline counter stays on screen.
- **AI that is useful but cannot do harm.** `anomaly` runs at low priority, on its own connection. We crashed it 66 times and made it spin on every CPU: `missed` stayed at 0 ([ISOLATION.md](ISOLATION.md)).
- **A model small enough to read.** A logistic regression on three rhythm features, trained by us and exported to a C header. On synthetic recordings it never saw, it finds 82 % of AFib windows, against 62 % for our hand-written rules, with a similar specificity (98.7 % against 98.4 %) ([ANOMALY-MODEL.md](ANOMALY-MODEL.md)).

## Where to start, depending on what you look for

| You care about | Read | Then |
|---|---|---|
| Real-time and kernel work | [VITALS-CORE.md](VITALS-CORE.md): the loop, its deadlines, losing the sensor | [PRIORITIES.md](PRIORITIES.md), `src/vitals-core/main.c` |
| Drivers and middleware | [ARCHITECTURE §3](ARCHITECTURE.md#3-interfaces): every interface between processes | `src/sensor-rm/main.c` |
| Fault tolerance | [ARCHITECTURE §4](ARCHITECTURE.md#4-failure-modes-we-demonstrate): each fault and what happens | [ISOLATION.md](ISOLATION.md), `src/guardian/main.c`, `tools/chaos/chaos.sh` |
| Product and market | [Why it matters](#why-it-matters) | The video, then the [dashboard](../dashboard/README.md) |
| Developer experience and teaching | [CODELAB.md](CODELAB.md): seven steps of about 10 minutes, no hardware | [SETUP.md](SETUP.md) |
| Open source | [LICENSE](../LICENSE) (Apache-2.0), [third-party software](../README.md#tools-and-third-party-software) | `tests/`, `make test` |
| AI on the device | [ANOMALY-MODEL.md](ANOMALY-MODEL.md): data, method, limits | `tools/anomaly-train/`, `src/anomaly/` |

**With nothing to install:** [break it yourself in your browser](https://jean-victor-vinksmark.github.io/vigil-qnx/dashboard/?demo). It is the real dashboard on simulated data, with buttons for the faults of `chaos.sh`. It shows the product; the proof is in the video and the measurements.

**Without a QNX target,** from the root of the repository:

```sh
node dashboard/bridge.js --mock    # the dashboard with simulated data, on http://localhost:8080/
make test                          # unit tests of the portable code, on Linux
```

**With QNX 8.0:** [SETUP.md](SETUP.md), then the [quick start](../README.md#quick-start).

## Why it matters

**The problem is real.**

- IEEE Spectrum, from FDA records: more than 2,500 medical device recalls in an average year in the United States, and about 20 a month caused by software [1].
- A bedside example: in 2021, Dräger corrected its Infinity M540 patient monitor because a software error could make it **reboot at random**. The monitor was back within 30 seconds. After three reboots in 10 minutes it stopped in a fail state and had to be set up again by hand. The FDA lists the cause as software design, with 19,802 systems concerned [2].

**What Vigil changes.** When the whole monitor is one unit of failure, one software error means a reboot and seconds without monitoring. In Vigil, the unit of failure is one process. When the sensor driver is killed, `guardian` restarts it in 0.55 ms (median of 10 kills), about one ECG sample is lost, and the heart loop misses no deadline. We do not claim that Vigil would have prevented that recall: we do not know the internals of that product.

**Why a real-time microkernel.** Monitors keep gaining software that is not critical: networking, user interface, AI. On QNX, drivers and services are ordinary processes, and fixed priorities decide who runs. So a team can add AI next to a life-critical loop and show, with numbers, that the loop stays on time.

**Who it is for.** Teams that build patient monitors, infusion pumps or ventilators, and who need to add features without putting the critical path at risk. Vigil is a reference architecture they can run, break and measure.

**From prototype to product.** QNX sells safety-certified variants of QNX OS 8.0, certified to IEC 62304 Class C, the standard for medical device software life cycles [3]. Vigil itself is not certified. A product would still need its own risk analysis, clinical validation and certification.

## Known limits

- **A virtual machine, not a medical board.** All our timing and fault-injection numbers come from QNX in QEMU/KVM. The host can delay the VM's timer: in one 60 s run with nothing else running, a tick came 3.5 ms late ([caveat](ISOLATION.md#caveat-timer-phase-steps-in-the-vm)).
- **`missed` is not always 0.** It went to 1 twice in longer runs, while a client flooded the loop's server with requests. We have not found the cause ([PRIORITIES §5](PRIORITIES.md#5-measurements)).
- **A frozen sensor driver can block the loop** for up to about 70 ticks, until `guardian` kills it. A killed driver does not. The fix is known: read the sensor from a helper thread ([VITALS-CORE §5](VITALS-CORE.md#5-losing-the-sensor-issue-37)).
- **The patient is synthetic.** The AI results compare two detectors on the same simulated recordings, computed on a Linux PC. They are not a clinical accuracy.

## Sources

1. Stephen Cass, "The Biggest Causes of Medical Device Recalls", IEEE Spectrum, 29 November 2025. <https://spectrum.ieee.org/medical-device-recalls>
2. FDA, medical device recall database, Dräger Infinity M540. <https://www.accessdata.fda.gov/scripts/cdrh/cfdocs/cfRES/res.cfm?id=185487>
3. QNX, "Medical Devices". <https://qnx.software/en/industries/medical-devices>
