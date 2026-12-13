/*
 * sensor-rm — QNX resource manager exposing simulated patient vitals.
 *
 *   sensor-rm [-s normal|tachy|brady|afib|desat|asystole] [-n gain]
 *
 *   cat /dev/vigil/vitals                 -> human-readable snapshot
 *   devctl(fd, DCMD_VIGIL_GET_SAMPLE, ...)-> binary vigil_sample_t
 *   echo afib > /dev/vigil/ctl            -> switch scenario on the fly
 *   cat /dev/vigil/ctl                    -> active scenario
 *   devctl(fd, DCMD_VIGIL_SET_SCENARIO, ...) same as echo, in binary
 *
 * The patient is synthetic (see scenario.h) so the demo runs on QEMU
 * without hardware. Its state lives in shared memory (see state.h): when
 * guardian restarts a killed sensor-rm, the patient carries on unchanged.
 * -s forces a fresh patient in the given scenario; without -s we resume the
 * saved one, or start "normal". -n scales the realistic noise (breathing,
 * 50 Hz hum, white noise): 0 gives a clean trace for tests, default 1. A real I2C sensor (e.g. MAX30102 on a Raspberry Pi 5) can
 * replace vigil_fill_sample() later.
 *
 * Samples sit on a fixed 250 Hz grid derived from CLOCK_MONOTONIC: every
 * client asking during the same 4 ms period gets the same sample and seq.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "vigil/protocol.h"
#include "vigil/heartbeat.h"
#include "scenario.h"
#include "state.h"

/* One resource manager, two paths: each resmgr_attach() gets its own I/O
 * handlers and attributes (permissions), but they share this process. */
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;       /* /dev/vigil/vitals          */
static resmgr_io_funcs_t      ctl_io_funcs;   /* /dev/vigil/ctl             */
static iofunc_attr_t          dev_attr;
static iofunc_attr_t          ctl_attr;
static vigil_sample_t         g_last;     /* sample of the current period */
/* No lock needed: a single thread runs dispatch_block()/dispatch_handler(),
 * so read and devctl handlers never run at the same time. Points into the
 * shared state, or to g_local_patient if shared memory is unavailable. */
static scen_gen_t            *g_patient;
static scen_gen_t             g_local_patient;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ARCHITECTURE §2: just above vitals-core (50), so the core's request is
 * served without delay. */
#define SENSOR_PRIO 52

/*
 * seq is the index of the current 4 ms period on CLOCK_MONOTONIC, not a
 * request counter: vitals-core and anomaly can both read without making
 * holes in each other's seq. CLOCK_MONOTONIC counts from boot for the whole
 * system, so seq also keeps counting across a restart of sensor-rm.
 */
static void vigil_fill_sample(vigil_sample_t *s)
{
    uint64_t seq = now_ns() / VIGIL_PERIOD_NS;
    if (seq != g_last.seq) {
        g_last.seq  = seq;
        g_last.t_ns = seq * VIGIL_PERIOD_NS;
        scen_sample(g_patient, (double)g_last.t_ns / 1e9, &g_last);
    }
    *s = g_last;
}

static int reply_line(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb,
                      const char *line, int len);

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    vigil_sample_t s;
    vigil_fill_sample(&s);

    char line[160];
    int len = snprintf(line, sizeof line,
                       "seq=%llu ecg_uv=%d spo2=%u.%u%% resp=%u bp=%u/%u\n",
                       (unsigned long long)s.seq, s.ecg_uv,
                       s.spo2_x10 / 10, s.spo2_x10 % 10, s.resp_rpm,
                       s.sys_mmhg, s.dia_mmhg);
    return reply_line(ctp, msg, ocb, line, len);
}

/* Reply with one text line per open(): `cat` prints it, then sees EOF. */
static int reply_line(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb,
                      const char *line, int len)
{
    if (ocb->offset >= len) {
        MsgReply(ctp->rcvid, 0, NULL, 0);
        return _RESMGR_NOREPLY;
    }
    size_t nbytes = (size_t)len - (size_t)ocb->offset;
    if (nbytes > msg->i.nbytes)
        nbytes = msg->i.nbytes;

    MsgReply(ctp->rcvid, (long)nbytes, line + ocb->offset, nbytes);
    ocb->offset += nbytes;
    return _RESMGR_NOREPLY;
}

/* /dev/vigil/vitals is read-only. Mode 0444 does not stop root, and the
 * default handler would accept the data and drop it: refuse it instead. */
static int vitals_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    (void)ctp; (void)msg; (void)ocb;
    return EPERM;
}

static void set_scenario(vigil_scenario_t sc)
{
    if (sc != g_patient->scenario)
        fprintf(stderr, "sensor-rm: scenario %s -> %s\n",
                scen_name(g_patient->scenario), scen_name(sc));
    scen_set(g_patient, sc);
}

/* cat /dev/vigil/ctl: the active scenario. */
static int ctl_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    char line[32];
    int len = snprintf(line, sizeof line, "%s\n", scen_name(g_patient->scenario));
    return reply_line(ctp, msg, ocb, line, len);
}

/* echo afib > /dev/vigil/ctl. The scenario name is read from the client's
 * message; an unknown name fails the write() with EINVAL. */
static int ctl_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char buf[32];
    if (nbytes == 0 || nbytes >= sizeof buf)
        return EINVAL;
    /* The data follows the io_write_t header; it may not all be in the
     * receive buffer, so fetch it from the client explicitly. */
    if (resmgr_msgget(ctp, buf, nbytes, sizeof msg->i) != (ssize_t)nbytes)
        return EIO;
    buf[nbytes] = '\0';
    buf[strcspn(buf, " \t\r\n")] = '\0';

    int sc = scen_from_name(buf);
    if (sc < 0)
        return EINVAL;
    set_scenario((vigil_scenario_t)sc);

    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;

    switch (msg->i.dcmd) {
    case DCMD_VIGIL_GET_SAMPLE: {
        memset(&msg->o, 0, sizeof msg->o);
        vigil_sample_t *out = _DEVCTL_DATA(msg->o);
        vigil_fill_sample(out);
        msg->o.nbytes = sizeof *out;
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof *out);
    }
    case DCMD_VIGIL_SET_SCENARIO: {
        /* Same rule as write(): only through a descriptor opened for
         * writing, i.e. on /dev/vigil/ctl (vitals is read-only). */
        if (!(ocb->ioflag & _IO_FLAG_WR))
            return EPERM;
        if (msg->i.nbytes < sizeof(uint32_t))
            return EINVAL;
        uint32_t sc;
        memcpy(&sc, _DEVCTL_DATA(msg->i), sizeof sc);
        if (sc >= VIGIL_SCEN_COUNT)
            return EINVAL;
        set_scenario((vigil_scenario_t)sc);
        memset(&msg->o, 0, sizeof msg->o);
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
    }
    default:
        return ENOSYS;
    }
}

/* Wakes the dispatch loop when no client does. Nothing to do: the loop
 * calls vigil_hb_alive() at every turn. */
static int on_turn_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    return 0;
}

/*
 * The main loop sleeps in dispatch_block() until a client asks something.
 * Without clients (vitals-core just died) it would look stuck to guardian.
 * QNX: a timer pulse, received by the same loop as the clients' messages,
 * makes it turn at least every half heartbeat period. It goes through the
 * loop on purpose: a handler stuck in an infinite loop stops it too.
 */
static int start_turn_timer(dispatch_t *dpp)
{
    int code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_turn_pulse, NULL);
    int coid = code == -1 ? -1 : message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (coid == -1)
        return -1;

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SENSOR_PRIO, code, 0);
    timer_t timer;
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1)
        return -1;
    const struct timespec half = { 0, VIGIL_HB_PERIOD_MS * 1000000L / 2 };
    struct itimerspec its = { .it_value = half, .it_interval = half };
    return timer_settime(timer, 0, &its, NULL);
}

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [-s scenario] [-n noise_gain]\n  scenarios:", prog);
    for (int i = 0; i < VIGIL_SCEN_COUNT; i++)
        fprintf(stderr, " %s", scen_name((vigil_scenario_t)i));
    fprintf(stderr, "\n");
}

int main(int argc, char **argv)
{
    vigil_scenario_t scenario = VIGIL_SCEN_NORMAL;
    int forced = 0;
    double noise = -1.0;                       /* < 0: keep the saved gain */
    int opt;
    while ((opt = getopt(argc, argv, "s:n:h")) != -1) {
        int sc;
        switch (opt) {
        case 's':
            if ((sc = scen_from_name(optarg)) < 0) {
                fprintf(stderr, "sensor-rm: unknown scenario '%s'\n", optarg);
                usage(argv[0]);
                return 2;
            }
            scenario = (vigil_scenario_t)sc;
            forced   = 1;
            break;
        case 'n': {
            char *end;
            noise = strtod(optarg, &end);
            if (*end != '\0' || !(noise >= 0.0 && noise <= 10.0)) {
                fprintf(stderr, "sensor-rm: noise gain must be 0..10\n");
                usage(argv[0]);
                return 2;
            }
            break;
        }
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return 2;
        }
    }

    /* Before resmgr_attach(): the first client must already get the
     * resumed patient. */
    int resumed = 0;
    sensor_state_t *st = state_map(VIGIL_STATE_SHM, &resumed);
    if (st == NULL) {
        fprintf(stderr, "sensor-rm: no shared memory (%s), the patient will "
                "not survive a restart\n", strerror(errno));
        g_patient = &g_local_patient;
    } else {
        g_patient = &st->gen;
    }
    if (resumed && !forced) {
        scenario = g_patient->scenario;
        fprintf(stderr, "sensor-rm: resuming patient (scenario: %s)\n",
                scen_name(scenario));
    } else {
        if (st)
            st->magic = 0;
        scen_init(g_patient, scenario, now_ns());
        if (st)
            state_mark_valid(st);
    }
    if (noise >= 0.0)
        g_patient->noise_gain = noise;

    /*
     * Real-time priority. While it serves a message, QNX runs the thread at
     * the client's priority and boosts it if a higher-priority client is
     * waiting (priority inheritance): a request from the low-priority
     * anomaly cannot hold vitals-core back.
     */
    struct sched_param sp = { .sched_priority = SENSOR_PRIO };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0)
        fprintf(stderr, "sensor-rm: cannot switch to SCHED_FIFO %d: %s\n",
                SENSOR_PRIO, strerror(rc));

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read   = io_read;
    io_funcs.write  = vitals_write;
    io_funcs.devctl = io_devctl;
    iofunc_attr_init(&dev_attr, S_IFCHR | 0444, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, VIGIL_SENSOR_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &dev_attr) == -1) {
        perror("resmgr_attach " VIGIL_SENSOR_PATH);
        return EXIT_FAILURE;
    }

    /* Control path: owner (root, who runs the demo) may write. */
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &ctl_io_funcs);
    ctl_io_funcs.read   = ctl_read;
    ctl_io_funcs.write  = ctl_write;
    ctl_io_funcs.devctl = io_devctl;
    iofunc_attr_init(&ctl_attr, S_IFCHR | 0644, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, VIGIL_CTL_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &ctl_io_funcs, &ctl_attr) == -1) {
        perror("resmgr_attach " VIGIL_CTL_PATH);
        return EXIT_FAILURE;
    }

    if (start_turn_timer(dpp) == -1) {
        perror("sensor-rm: heartbeat timer");
        return EXIT_FAILURE;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    fprintf(stderr, "sensor-rm: serving %s and %s (scenario: %s)\n",
            VIGIL_SENSOR_PATH, VIGIL_CTL_PATH, scen_name(scenario));
    if (vigil_hb_start("sensor-rm") != 0)
        return EXIT_FAILURE;
    for (;;) {
        vigil_hb_alive();
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
