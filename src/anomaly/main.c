/*
 * anomaly — on-device arrhythmia / deterioration detection (NON-critical).
 *
 * Runs at low priority on purpose: if it hogs the CPU or crashes, the
 * safety-critical vitals-core must not notice. That isolation is the point
 * of the demo.
 *
 * TODO (team): read ECG from /dev/vigil/vitals, extract RR intervals,
 * run a small classifier (rules first, then a tiny model exported to C),
 * send findings to telemetry.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    fprintf(stderr, "anomaly: stub running (TODO)\n");
    for (;;)
        pause();
}
