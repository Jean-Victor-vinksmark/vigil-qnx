/* Codelab step 4: a 250 Hz loop driven by timer pulses (docs/CODELAB.md). */
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>

#define PERIOD_NS   4000000ull                  /* 4 ms = 250 Hz */
#define PULSE_TICK  (_PULSE_CODE_MINAVAIL + 0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(void)
{
    /* 1. A channel to receive on, and a connection to it for the timer. */
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    /* 2. A timer that sends a pulse to that connection. */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, PULSE_TICK, 0);
    timer_t timer;
    timer_create(CLOCK_MONOTONIC, &ev, &timer);

    struct itimerspec its = {
        .it_value    = { 0, PERIOD_NS },
        .it_interval = { 0, PERIOD_NS },
    };
    timer_settime(timer, 0, &its, NULL);
    uint64_t expected = 0;                      /* set by the first tick */

    /* 3. Wait for each tick and measure the lateness. */
    uint64_t worst = 0, missed = 0;
    for (unsigned ticks = 1;; ticks++) {
        struct _pulse p;
        MsgReceivePulse(chid, &p, sizeof p, NULL);
        if (p.code != PULSE_TICK)
            continue;

        uint64_t t = now_ns();
        if (expected == 0)                   /* anchor on the first tick: the */
            expected = t;                    /* timer fires on the clock's phase */
        int over = timer_getoverrun(timer);  /* expirations merged into */
        if (over > 0) {                      /* this pulse: never run    */
            missed   += (uint64_t)over;
            expected += (uint64_t)over * PERIOD_NS;
        }
        if (t < expected)                    /* earlier than the grid: the */
            expected = t;                    /* grid was late, move it back */
        uint64_t late = t - expected;
        if (late > worst)  worst = late;
        if (late > PERIOD_NS) {              /* a whole period late: count */
            missed  += late / PERIOD_NS;     /* the skipped slots once and */
            expected = t;                    /* restart the grid from here */
        }
        expected += PERIOD_NS;

        if (ticks % 250 == 0) {              /* once per second */
            printf("worst_jitter=%llu us missed=%llu\n",
                   (unsigned long long)(worst / 1000),
                   (unsigned long long)missed);
            worst = 0;
        }
    }
}
