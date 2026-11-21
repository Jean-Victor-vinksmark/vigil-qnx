/*
 * guardian — supervisor that keeps the system alive.
 *
 * Spawns every Vigil process, waits for any of them to die and restarts
 * it immediately, logging how long the restart took. Plain POSIX for now
 * so it also builds on Linux for quick testing.
 *
 * TODO (team): heartbeat pulses to detect hangs (not just crashes),
 * restart budget / escalation, slog2 logging, report to telemetry.
 *
 * Usage: guardian <bin-dir>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef struct child {
    const char *name;
    pid_t       pid;
    unsigned    restarts;
} child_t;

/* Start order matters: the sensor must exist before the core opens it. */
static child_t children[] = {
    { "sensor-rm",   -1, 0 },
    { "vitals-core", -1, 0 },
    { "anomaly",     -1, 0 },
    { "telemetry",   -1, 0 },
};
#define NCHILDREN (sizeof children / sizeof children[0])

static const char *bin_dir = ".";

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int start(child_t *c)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", bin_dir, c->name);
    char *argv[] = { path, NULL };

    int rc = posix_spawn(&c->pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        fprintf(stderr, "guardian: cannot spawn %s: %s\n", path, strerror(rc));
        c->pid = -1;
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1)
        bin_dir = argv[1];

    for (size_t i = 0; i < NCHILDREN; i++) {
        if (start(&children[i]) == 0)
            printf("guardian: started %-12s pid=%d\n",
                   children[i].name, (int)children[i].pid);
        usleep(100000);
    }

    for (;;) {
        int status;
        pid_t dead = waitpid(-1, &status, 0);
        if (dead == -1) {
            if (errno == EINTR)
                continue;
            if (errno == ECHILD) {
                sleep(1);
                continue;
            }
            perror("waitpid");
            return EXIT_FAILURE;
        }

        double t0 = now_ms();
        for (size_t i = 0; i < NCHILDREN; i++) {
            child_t *c = &children[i];
            if (c->pid != dead)
                continue;
            const char *why = WIFSIGNALED(status) ? "killed" : "exited";
            int code = WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
            if (start(c) == 0) {
                c->restarts++;
                printf("guardian: %s %s (%d) -> restarted pid=%d in %.3f ms "
                       "[restarts=%u]\n", c->name, why, code, (int)c->pid,
                       now_ms() - t0, c->restarts);
            }
            fflush(stdout);
        }
    }
}
