# Jitter measurements

CSV histograms and charts of the critical loop's lateness, recorded with `core-probe -H` (QNX) and `tools/linux-compare` (Linux), drawn with `tools/jitter-plot.py`.

How to record them: [VITALS-CORE.md](../VITALS-CORE.md) §9 (QNX) and §10 (Linux comparison).

Only real measurements go in this folder. Every file says, in its header line, the system, the label (rest, CPU hog, ...), the number of ticks and the duration.
