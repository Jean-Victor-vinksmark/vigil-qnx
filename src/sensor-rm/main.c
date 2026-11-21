/*
 * sensor-rm — QNX resource manager exposing simulated patient vitals.
 *
 *   cat /dev/vigil/vitals                 -> human-readable snapshot
 *   devctl(fd, DCMD_VIGIL_GET_SAMPLE, ...)-> binary vigil_sample_t
 *
 * The waveform is synthetic (sum of Gaussians per heartbeat) so the demo
 * runs on QEMU without hardware. A real I2C sensor (e.g. MAX30102 on a
 * Raspberry Pi 5) can replace vigil_fill_sample() later.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "vigil/protocol.h"

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          dev_attr;
static uint64_t               g_seq;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static double gauss(double x, double mu, double sigma, double amp)
{
    double d = (x - mu) / sigma;
    return amp * exp(-0.5 * d * d);
}

/* Synthetic ECG: P wave, QRS complex and T wave inside each beat. */
static void vigil_fill_sample(vigil_sample_t *s)
{
    const double hr_bpm = 72.0;
    const double beat_s = 60.0 / hr_bpm;

    s->seq  = ++g_seq;
    s->t_ns = now_ns();

    double t     = (double)s->t_ns / 1e9;
    double phase = fmod(t, beat_s) / beat_s;      /* 0..1 within the beat */
    double mv    = gauss(phase, 0.20, 0.025, 0.15)    /* P   */
                 - gauss(phase, 0.36, 0.008, 0.12)    /* Q   */
                 + gauss(phase, 0.38, 0.010, 1.20)    /* R   */
                 - gauss(phase, 0.40, 0.008, 0.25)    /* S   */
                 + gauss(phase, 0.65, 0.050, 0.35);   /* T   */

    s->ecg_uv   = (int32_t)(mv * 1000.0);
    s->spo2_x10 = 985;
    s->resp_rpm = 16;
    s->sys_mmhg = 120;
    s->dia_mmhg = 80;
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

int main(void)
{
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
    fprintf(stderr, "sensor-rm: serving %s\n", VIGIL_SENSOR_PATH);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
