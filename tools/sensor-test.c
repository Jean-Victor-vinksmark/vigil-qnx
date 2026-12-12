/*
 * sensor-test — hammer sensor-rm with DCMD_VIGIL_GET_SAMPLE and report the
 * devctl() round-trip latency (min / avg / p99 / max) and seq consistency.
 *
 *   sensor-test [-d seconds] [-r rate_hz] [-q]
 *
 *   -d  how long to run (default 5 s)
 *   -r  calls per second, paced on an absolute CLOCK_MONOTONIC timeline;
 *       0 = as fast as possible (default 250, the vitals-core rate)
 *   -q  one summary line only (for parallel runs)
 *
 * Each devctl() is a synchronous QNX message: MsgSend() to the resource
 * manager, which replies with the sample. The latency measured here is that
 * whole round trip, timed with ClockCycles() (the CPU's free-running cycle
 * counter, much finer than the system tick).
 *
 * Exit status: 0 if every call succeeded and seq never went backwards.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "vigil/protocol.h"

#define MAX_CALLS     (16u * 1000u * 1000u)   /* hard cap: 64 MB of latencies */
#define FAST_CALLS_HZ 200000u                 /* sizing guess for -r 0        */

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    double secs = 5.0;
    unsigned rate = VIGIL_SAMPLE_HZ;
    int quiet = 0, opt;

    while ((opt = getopt(argc, argv, "d:r:q")) != -1) {
        switch (opt) {
        case 'd': secs = atof(optarg); break;
        case 'r': rate = (unsigned)atoi(optarg); break;
        case 'q': quiet = 1; break;
        default:
            fprintf(stderr, "usage: %s [-d seconds] [-r rate_hz] [-q]\n", argv[0]);
            return 2;
        }
    }

    int fd = open(VIGIL_SENSOR_PATH, O_RDONLY);
    if (fd == -1) {
        fprintf(stderr, "sensor-test: open %s: %s\n", VIGIL_SENSOR_PATH,
                strerror(errno));
        return 1;
    }

    double want = secs * (rate ? rate : FAST_CALLS_HZ) + 16.0;
    unsigned cap = want < MAX_CALLS ? (unsigned)want : MAX_CALLS;
    uint32_t *lat_ns = malloc((size_t)cap * sizeof *lat_ns);
    if (lat_ns == NULL) {
        perror("malloc");
        return 1;
    }
    const double ns_per_cycle = 1e9 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    struct timespec next, end;
    clock_gettime(CLOCK_MONOTONIC, &next);
    end = next;
    end.tv_sec += (time_t)secs;
    end.tv_nsec += (long)((secs - (double)(time_t)secs) * 1e9);
    if (end.tv_nsec >= 1000000000L) {
        end.tv_sec++;
        end.tv_nsec -= 1000000000L;
    }
    const long step_ns = rate ? (long)(1000000000L / rate) : 0;

    unsigned n = 0, errors = 0, backwards = 0, repeats = 0, gaps = 0;
    uint64_t last_seq = 0;
    int first_err = EOK;

    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > end.tv_sec
            || (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec)
            || n >= cap)
            break;

        vigil_sample_t s;
        uint64_t c0 = ClockCycles();
        int rc = devctl(fd, DCMD_VIGIL_GET_SAMPLE, &s, sizeof s, NULL);
        uint64_t c1 = ClockCycles();

        if (rc != EOK) {
            if (errors++ == 0)
                first_err = rc;
        } else {
            lat_ns[n++] = (uint32_t)((double)(c1 - c0) * ns_per_cycle);
            if (last_seq) {
                if (s.seq < last_seq)
                    backwards++;
                else if (s.seq == last_seq)
                    repeats++;          /* normal when faster than 250 Hz   */
                else if (s.seq > last_seq + 1)
                    gaps++;             /* normal when slower than 250 Hz   */
            }
            last_seq = s.seq;
        }

        if (step_ns) {
            /* Absolute deadlines: no drift even if a call runs late. */
            next.tv_nsec += step_ns;
            while (next.tv_nsec >= 1000000000L) {
                next.tv_sec++;
                next.tv_nsec -= 1000000000L;
            }
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        }
    }
    close(fd);

    if (n == 0) {
        fprintf(stderr, "sensor-test: no successful call (%u errors, first: %s)\n",
                errors, strerror(first_err));
        return 1;
    }
    uint64_t sum = 0;
    for (unsigned i = 0; i < n; i++)
        sum += lat_ns[i];
    qsort(lat_ns, n, sizeof *lat_ns, cmp_u32);
    double avg_us = (double)sum / n / 1000.0;
    double min_us = lat_ns[0] / 1000.0;
    double p99_us = lat_ns[(size_t)((n - 1) * 0.99)] / 1000.0;
    double max_us = lat_ns[n - 1] / 1000.0;

    if (!quiet) {
        printf("sensor-test: %u calls in %.1f s at %s\n", n, secs,
               rate ? "the requested rate" : "full speed");
        if (rate)
            printf("  rate            %u Hz\n", rate);
        printf("  devctl latency  min %.1f us  avg %.1f us  p99 %.1f us  max %.1f us\n",
               min_us, avg_us, p99_us, max_us);
        printf("  errors          %u%s%s\n", errors, errors ? "  first: " : "",
               errors ? strerror(first_err) : "");
        printf("  seq             backwards %u  repeats %u  gaps %u\n",
               backwards, repeats, gaps);
    } else {
        printf("pid=%d calls=%u errors=%u backwards=%u min_us=%.1f avg_us=%.1f "
               "p99_us=%.1f max_us=%.1f\n", (int)getpid(), n, errors, backwards,
               min_us, avg_us, p99_us, max_us);
    }
    free(lat_ns);
    return (errors == 0 && backwards == 0) ? 0 : 1;
}
