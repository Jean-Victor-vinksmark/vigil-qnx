/*
 * vitals-core — the safety-critical loop.
 *
 * A QNX timer fires a pulse every 4 ms (250 Hz). On each pulse we fetch a
 * sample from sensor-rm via devctl(), then measure how late we woke up.
 * Every second we print the worst-case jitter and the number of missed
 * deadlines: these numbers are the core of the demo ("the heart keeps
 * beating on time, even while we break everything around it").
 *
 * TODO (team): R-peak detection -> heart rate, alarm logic, publish state
 * to telemetry, heartbeat to guardian.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>

#include "vigil/protocol.h"

#define PULSE_CODE_TICK  (_PULSE_CODE_MINAVAIL + 0)
#define CORE_PRIORITY    50

static uint64_t ts_to_ns(const struct timespec *ts)
{
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}

static int open_sensor(void)
{
    int fd;
    while ((fd = open(VIGIL_SENSOR_PATH, O_RDONLY)) == -1) {
        fprintf(stderr, "vitals-core: waiting for %s (%s)\n",
                VIGIL_SENSOR_PATH, strerror(errno));
        sleep(1);
    }
    return fd;
}

int main(void)
{
    struct sched_param sp = { .sched_priority = CORE_PRIORITY };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "vitals-core: cannot set SCHED_FIFO %d\n", CORE_PRIORITY);

    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) {
        perror("channel");
        return EXIT_FAILURE;
    }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, CORE_PRIORITY, PULSE_CODE_TICK, 0);

    timer_t timer;
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) {
        perror("timer_create");
        return EXIT_FAILURE;
    }
    struct itimerspec its = {
        .it_value    = { 0, (long)VIGIL_PERIOD_NS },
        .it_interval = { 0, (long)VIGIL_PERIOD_NS },
    };

    int fd = open_sensor();

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    timer_settime(timer, 0, &its, NULL);

    uint64_t expected   = ts_to_ns(&start) + VIGIL_PERIOD_NS;
    uint64_t worst_ns   = 0;
    uint64_t missed     = 0;
    unsigned ticks      = 0;

    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(chid, &pulse, sizeof pulse, NULL) == -1)
            continue;
        if (pulse.code != PULSE_CODE_TICK)
            continue;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t t    = ts_to_ns(&now);
        uint64_t late = t > expected ? t - expected : 0;
        if (late > worst_ns)
            worst_ns = late;
        if (late > VIGIL_PERIOD_NS)          /* woke up a full period late */
            missed++;
        expected += VIGIL_PERIOD_NS;

        vigil_sample_t s;
        int rc = devctl(fd, DCMD_VIGIL_GET_SAMPLE, &s, sizeof s, NULL);
        if (rc != EOK) {
            /* sensor-rm died: guardian will restart it, we reconnect. */
            close(fd);
            fd = open_sensor();
            continue;
        }

        if (++ticks == VIGIL_SAMPLE_HZ) {
            printf("vitals-core: ecg=%6d uV  worst_jitter=%6llu us  missed=%llu\n",
                   s.ecg_uv, (unsigned long long)(worst_ns / 1000),
                   (unsigned long long)missed);
            fflush(stdout);
            ticks    = 0;
            worst_ns = 0;
        }
    }
}
