/*
 * fake.c — stands in for the four supervised processes in run.sh and
 * demo.sh, which cannot all run on Linux. Beats like the real ones
 * (heartbeat.h). As vitals-core, it also prints a status line per second.
 *
 *   SIGUSR2                      main loop stuck in an infinite loop, like
 *                                anomaly's
 *   FAKE_EXIT=<name> in the env  that process exits with status 1 as soon
 *                                as it starts
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vigil/heartbeat.h"

static volatile sig_atomic_t g_spin;

static void on_spin(int sig)
{
    (void)sig;
    g_spin = 1;
}

int main(int argc, char **argv)
{
    const char *slash = argc > 0 ? strrchr(argv[0], '/') : NULL;
    const char *name  = slash ? slash + 1 : "fake";
    const char *bad   = getenv("FAKE_EXIT");
    if (bad && strcmp(bad, name) == 0)
        return EXIT_FAILURE;

    signal(SIGUSR2, on_spin);
    if (vigil_hb_start(name) != 0)
        return EXIT_FAILURE;
    const struct timespec turn = { 0, 10000000L };
    for (unsigned n = 0;; n++) {
        vigil_hb_alive();
        nanosleep(&turn, NULL);
        if (n % 100 == 0 && strcmp(name, "vitals-core") == 0) {
            printf("vitals-core: hr= 72 bpm  missed=0  lost=0\n");
            fflush(stdout);
        }
        while (g_spin)
            ;
    }
}
