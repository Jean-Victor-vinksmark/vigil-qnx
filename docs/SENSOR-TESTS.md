# sensor-rm tests

`sensor-rm` is the base of the whole chain, so it has two layers of tests.

## 1. Host unit tests (no QNX needed)

```sh
make test
```

They check the synthetic patient (`src/sensor-rm/scenario.h`) and its shared-memory state (`state.h`). Both are plain C with no QNX API, so they run on any Linux machine:

| Check | Result |
|---|---|
| `normal` / `tachy` / `brady` heart rate | 72 / 150 / 35 bpm |
| RR change from one beat to the next, sinus rhythm | ≤ 3.4 % (must be < 5 %) |
| RR change from one beat to the next, `afib` | ≥ 17.5 % (must be ≥ 15 %) |
| `asystole` | no R peak, flat line plus noise |
| `normal → desat` | SpO2 below 90 % after ~8 s, never below 85 %, no jump |
| Scenario switch | first R peak of the new rhythm within 1 s |
| Restart (state kept in shared memory) | resumed patient identical, sample for sample, to an uninterrupted one |
| `-n 0` | clean trace (asystole = exactly 0 µV) |

All criteria are checked with the default noise on.

## 2. On-target driver tests (QEMU)

```sh
make test-sensor TARGET=root@<vm-ip>
```

This builds `sensor-rm` and `tools/sensor-test.c`, copies them with `tools/test-sensor.sh` to `/tmp/vigil-test` on the target, and runs:

1. `cat /dev/vigil/vitals` prints one well-formed line
2. `echo tachy > /dev/vigil/ctl` switches the scenario, `cat /dev/vigil/ctl` reads it back
3. `echo bogus > /dev/vigil/ctl` is rejected (`EINVAL`) and the driver keeps serving; `/dev/vigil/vitals` refuses writes
4. `sensor-test`: `DCMD_VIGIL_GET_SAMPLE` in a loop at 250 Hz, then at full speed, timing each `devctl()` round trip with `ClockCycles()`
5. three `sensor-test` clients in parallel for 60 s: no error, no blocking, `seq` never goes backwards
6. `pidin` shows `sensor-rm` at priority `52f`
7. with `guardian` running: `afib`, then `slay -s KILL sensor-rm`, and the restarted driver is still in `afib`

The output is also saved to `/tmp/vigil-sensor-tests.txt` on the target.

### Results

> **To fill in on QEMU.** Paste the numbers from `/tmp/vigil-sensor-tests.txt`. The codelab and the Devpost text use them.

Target: _QEMU x86_64, QNX 8.0, host CPU …_

| Run | min | avg | p99 | max | errors |
|---|---|---|---|---|---|
| 1 client, 250 Hz | … µs | … µs | … µs | … µs | … |
| 1 client, full speed | … µs | … µs | … µs | … µs | … |
| 3 clients, 250 Hz, 60 s (worst of the 3) | … µs | … µs | … µs | … µs | … |

| Check | Result |
|---|---|
| `cat`, `ctl`, bad command | … |
| Priority in `pidin` | … |
| Scenario kept after `slay -s KILL sensor-rm` | … |
