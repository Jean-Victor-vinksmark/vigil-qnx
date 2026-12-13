/*
 * hog — burn the CPU in real time, to prove that the critical loop does
 * not notice (W3 #17).
 *
 *   hog [-p priority] [-t seconds] [-n threads]
 *
 *   -p   SCHED_FIFO priority, 1 to 49 (default 49: just below the critical
 *        loop of vitals-core, the worst legal case). More is refused: above
 *        the loop, the hog would prove the opposite of what we want.
 *   -t   how long, in seconds (default 10)
 *   -n   busy threads (default: one per CPU, so that no CPU is left free)
 *
 * Who still runs under it: everything above its priority. At 49 that is
 * only the critical path (sensor-rm, vitals-core, guardian). The demo uses
 * 20 (chaos.sh hog), so that telemetry (30) keeps the dashboard live.
 *
 * QNX: under SCHED_FIFO a thread that never blocks is never preempted by
 * a thread of its own priority or less. There is no safety net like the
 * real-time throttling of Linux, hence the fixed end: every thread checks
 * the clock itself and stops alone.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_PRIORITY 49
#define MAX_THREADS  256

static uint64_t g_end_ns;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *burn(void *arg)
{
    while (now_ns() < g_end_ns)
        for (volatile unsigned n = 0; n < 100000; n++)
            ;                              /* never sleeps, never yields */
    return arg;
}

static long number(const char *s, long min, long max)
{
    char *end;
    long n = strtol(s, &end, 10);
    return end != s && *end == '\0' && n >= min && n <= max ? n : -1;
}

int main(int argc, char **argv)
{
    long prio = MAX_PRIORITY, secs = 10, threads = sysconf(_SC_NPROCESSORS_ONLN);
    if (threads < 1)
        threads = 1;

    int opt, bad = 0;
    while ((opt = getopt(argc, argv, "p:t:n:")) != -1) {
        switch (opt) {
        case 'p': bad |= (prio    = number(optarg, 1, MAX_PRIORITY)) < 0; break;
        case 't': bad |= (secs    = number(optarg, 1, 3600)) < 0;         break;
        case 'n': bad |= (threads = number(optarg, 1, MAX_THREADS)) < 0;  break;
        default:  bad = 1;
        }
    }
    if (bad || optind < argc) {
        fprintf(stderr, "usage: %s [-p priority, 1-%d] [-t seconds] [-n threads]\n",
                argv[0], MAX_PRIORITY);
        return 2;
    }

    /* Before the priority: once the hog runs, the terminal may be starved. */
    printf("hog: %ld thread(s) at priority %ld for %ld s\n", threads, prio, secs);
    fflush(stdout);

    g_end_ns = now_ns() + (uint64_t)secs * 1000000000ull;
    struct sched_param sp = { .sched_priority = (int)prio };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0)
        fprintf(stderr, "hog: cannot set SCHED_FIFO %ld (%s), default priority\n", prio,
                strerror(rc));

    pthread_t tid[MAX_THREADS];
    long n = 0;
    while (n < threads - 1 && pthread_create(&tid[n], NULL, burn, NULL) == 0)
        n++;                               /* they inherit the priority */
    if (n < threads - 1)
        fprintf(stderr, "hog: only %ld thread(s)\n", n + 1);
    burn(NULL);
    while (n > 0)
        pthread_join(tid[--n], NULL);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
