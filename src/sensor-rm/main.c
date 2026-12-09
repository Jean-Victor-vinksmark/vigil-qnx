/*
 * sensor-rm — QNX resource manager exposing simulated patient vitals.
 *
 *   sensor-rm [-s normal|tachy|brady|afib|desat|asystole]
 *
 *   cat /dev/vigil/vitals                 -> human-readable snapshot
 *   devctl(fd, DCMD_VIGIL_GET_SAMPLE, ...)-> binary vigil_sample_t
 *
 * The patient is synthetic (see scenario.h) so the demo runs on QEMU
 * without hardware. -s picks the clinical scenario at startup (default:
 * normal). A real I2C sensor (e.g. MAX30102 on a Raspberry Pi 5) can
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
#include "scenario.h"

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          dev_attr;
static vigil_sample_t         g_last;     /* sample of the current period */
/* No lock needed: a single thread runs dispatch_block()/dispatch_handler(),
 * so read and devctl handlers never run at the same time. */
static scen_gen_t             g_patient;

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
        scen_sample(&g_patient, (double)g_last.t_ns / 1e9, &g_last);
    }
    *s = g_last;
}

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

    /* One snapshot per open(): `cat` prints a line then sees EOF. */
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
    default:
        return ENOSYS;
    }
}

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [-s scenario]\n  scenarios:", prog);
    for (int i = 0; i < VIGIL_SCEN_COUNT; i++)
        fprintf(stderr, " %s", scen_name((vigil_scenario_t)i));
    fprintf(stderr, "\n");
}

int main(int argc, char **argv)
{
    vigil_scenario_t scenario = VIGIL_SCEN_NORMAL;
    int opt;
    while ((opt = getopt(argc, argv, "s:h")) != -1) {
        int sc;
        switch (opt) {
        case 's':
            if ((sc = scen_from_name(optarg)) < 0) {
                fprintf(stderr, "sensor-rm: unknown scenario '%s'\n", optarg);
                usage(argv[0]);
                return 2;
            }
            scenario = (vigil_scenario_t)sc;
            break;
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return 2;
        }
    }
    scen_init(&g_patient, scenario, now_ns());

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
    io_funcs.devctl = io_devctl;
    iofunc_attr_init(&dev_attr, S_IFCHR | 0444, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, VIGIL_SENSOR_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &dev_attr) == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    fprintf(stderr, "sensor-rm: serving %s (scenario: %s)\n",
            VIGIL_SENSOR_PATH, scen_name(scenario));
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
