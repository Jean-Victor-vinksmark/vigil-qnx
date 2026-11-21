/*
 * telemetry — bridge between the QNX target and the host dashboard.
 *
 * TODO (team): collect state from vitals-core, guardian and anomaly, and
 * stream it as JSON lines over TCP (port 7070) or a WebSocket so that
 * dashboard/ can draw the ECG, jitter, restarts and alarms live.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    fprintf(stderr, "telemetry: stub running (TODO)\n");
    for (;;)
        pause();
}
