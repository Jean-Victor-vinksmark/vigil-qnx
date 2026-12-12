# anomaly v2: a small model exported to C

`anomaly` (W5) flags atrial fibrillation (AFib) from the RR intervals, on the device, at low priority. v1 decides with hand-tuned rules. v2 (#32) replaces that one decision with a small model trained on data, exported as plain C constants. Everything else stays the same: R-peak detector, features, hysteresis, tachy/brady trends, events.

| | v1 rules | v2 model |
|---|---|---|
| Input | nRMSSD, CV, pNN50 on the last 32 RR | the same three features |
| Decision | weighted ramps, score ≥ 0.70 | logistic regression, P(AFib) ≥ 0.925 |
| Turns off | score < 0.40 | P(AFib) < 0.50 |
| Code | `rules.h` | `model.h` (generated), 4 constants per feature |
| Runtime cost | a few multiplications | 3 multiply-adds and one `exp()` per beat |
| Dependencies | none | none: no library, no allocation, no file to load |

`anomaly` uses v2 by default. `anomaly --v1` goes back to the rules, and both are tested by `make test` with the same acceptance criteria.

## Data

There is no patient data in this project, so the model learns from synthetic ECG run through the **real pipeline**: `synth.h` generates the signal, `rpeak.h` finds the beats, `rules.h` computes the features. The training set is deliberately harder than the unit tests:

- heart rate 45 to 150 bpm, noise 5 to 80 µV, baseline wander;
- sinus rhythm with 1 to 7 % RR variability, and in half of the recordings up to 10 % ectopic beats (a premature beat followed by a pause);
- AFib with an RR spread from ±20 % (mildly irregular) to ±45 %.

One sample is one full window of 32 RR, taken every 8 beats. Training uses 400 recordings of 90 s (about 5,900 windows). The test uses **200 other recordings** with different seeds that the model never saw (about 2,800 windows).

## Method

1. Standardise the three features, then fit a logistic regression by full-batch gradient descent (4,000 steps, small L2).
2. **Threshold.** A monitor must not cry wolf, so the threshold is not 0.5. It is the lowest value that keeps v2's false alarms at or below v1's on the training windows. Both detectors spend the same false-alarm budget, and the comparison is about how much AFib each one finds with it.
3. Write the weights and the threshold to `src/anomaly/model.h`.

All of this is about 250 lines of C in `tools/anomaly-train/main.c`, runs in about a second, and is deterministic:

```sh
make model     # retrain and rewrite src/anomaly/model.h
make test      # v1 and v2 against the same criteria
```

## Results

On the 200 test recordings (`make model` prints this table):

| Detector | Accuracy | Sensitivity (AFib found) | Specificity (no false alarm) | Windows |
|---|---|---|---|---|
| v1 rules, all | 78.5 % | 62.0 % | 98.4 % | 2829 |
| **v2 model, all** | **89.5 %** | **82.0 %** | **98.7 %** | 2829 |
| v1 rules, hard cases | 55.4 % | 11.3 % | 96.6 % | 1132 |
| **v2 model, hard cases** | **76.0 %** | **53.4 %** | **97.1 %** | 1132 |

"Hard cases" means mild AFib (spread under ±28 %), or a lively sinus rhythm (variability above 5 %, or more than 5 % ectopic beats).

With the same false-alarm rate, v2 finds a third more AFib windows than v1, and almost five times more in the hard cases. These numbers are per window, before the hysteresis. The banner itself is steadier, as the tests below show.

From `make test`:

| Test | v1 | v2 |
|---|---|---|
| AFib 70 / 90 / 120 bpm (`synth.h`) | found at 19.8 / 15.7 / 11.4 s | found at 19.8 / 15.7 / 11.4 s |
| Normal rhythm, 5 × 5 min | no false alarm | no false alarm |
| Single ectopic beat, AFib → sinus conversion | correct | correct |
| **Mild AFib ±25 %, 90 bpm, 3 seeds** | never / 42.4 s / 113.1 s | **15.7 / 15.4 / 16.4 s** |
| W2's sensor generator (`scenario.h`): normal, tachy, brady, AFib, desat, 3 seeds each | all correct, AFib at 14.6 s | all correct, AFib at 14.6 s |
| Sensor AFib → normal | banner cleared | banner cleared |

The last two rows matter most. On the target, `anomaly` reads the ECG that `sensor-rm` generates with W2's `scenario.h`, not `synth.h`, so `tests/anomaly/test_sensor.c` runs that exact generator through the pipeline.

## Limits

- The data is synthetic. The numbers compare v1 and v2 on the same data. They are not a clinical accuracy. A real device would be trained and validated on annotated recordings (for example the PhysioNet AFDB) and certified.
- Three features and a linear model are a deliberate choice. They fit the CPU budget of a low-priority process, and a reviewer can read the four constants per feature.
- `anomaly` is decision support. Clinical alarms come only from `vitals-core`.
