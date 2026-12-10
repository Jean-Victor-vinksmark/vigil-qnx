/*
 * state.h — keep the synthetic patient alive across sensor-rm restarts.
 *
 * The whole generator state (scenario, current beat, lagged SpO2 / BP, RNG)
 * lives in a POSIX shared memory object instead of the process heap. When
 * guardian restarts a killed sensor-rm, the new process maps the same object
 * and carries on: same scenario, same beat phase, a desaturation keeps
 * drifting from where it was. Beat times are on CLOCK_MONOTONIC, which keeps
 * running across the restart, so only the samples of the gap are lost.
 *
 * On QNX the object is /dev/shmem/vigil-sensor-state: RAM only, it survives
 * the process but not a reboot. `rm /dev/shmem/vigil-sensor-state` resets
 * the patient. Plain POSIX, so `make test` checks it on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_SENSOR_STATE_H
#define VIGIL_SENSOR_STATE_H

#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "scenario.h"

#define VIGIL_STATE_SHM     "/vigil-sensor-state"
#define VIGIL_STATE_MAGIC   0x56494731u            /* "VIG1"               */
#define VIGIL_STATE_VERSION 2u                 /* 2: noise fields  */

typedef struct sensor_state {
    uint32_t   magic;       /* written last: a half-initialised object is  */
    uint32_t   version;     /* never taken for a valid one                 */
    uint32_t   size;        /* sizeof(sensor_state_t), catches layout drift */
    uint32_t   reserved;
    scen_gen_t gen;
} sensor_state_t;

/* Sanity check of a state left by a previous process (it may have been
 * killed in the middle of an update). */
static inline int state_gen_valid(const scen_gen_t *g)
{
    return (unsigned)g->scenario < VIGIL_SCEN_COUNT
        && g->started
        && isfinite(g->hr_bpm) && g->hr_bpm > 0 && g->hr_bpm < 400
        && isfinite(g->spo2) && isfinite(g->resp_rpm)
        && isfinite(g->sys_mmhg) && isfinite(g->dia_mmhg)
        && isfinite(g->t_s) && isfinite(g->beat_start_s)
        && isfinite(g->beat_len_s) && g->beat_len_s > 0 && g->beat_len_s <= 5.0
        && isfinite(g->noise_gain) && g->noise_gain >= 0
        && isfinite(g->resp_phase)
        && g->rng != 0 && g->noise_rng != 0;
}

/*
 * Map (and create if needed) the shared state. *resumed is set to 1 when it
 * already held a valid patient that the caller can carry on with. Returns
 * NULL if shared memory is not available.
 */
static inline sensor_state_t *state_map(const char *name, int *resumed)
{
    *resumed = 0;
    int fd = shm_open(name, O_RDWR | O_CREAT, 0600);
    if (fd == -1)
        return NULL;

    struct stat st;
    int had_data = fstat(fd, &st) == 0 && st.st_size == (off_t)sizeof(sensor_state_t);
    if (!had_data && ftruncate(fd, sizeof(sensor_state_t)) == -1) {
        close(fd);
        return NULL;
    }
    sensor_state_t *s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, 0);
    close(fd);                         /* the mapping keeps the object open */
    if (s == MAP_FAILED)
        return NULL;

    *resumed = had_data
            && s->magic == VIGIL_STATE_MAGIC
            && s->version == VIGIL_STATE_VERSION
            && s->size == sizeof *s
            && state_gen_valid(&s->gen);
    return s;
}

/* Call once the generator in s->gen has been initialised. */
static inline void state_mark_valid(sensor_state_t *s)
{
    s->version = VIGIL_STATE_VERSION;
    s->size    = sizeof *s;
    __atomic_store_n(&s->magic, VIGIL_STATE_MAGIC, __ATOMIC_RELEASE);
}

#endif /* VIGIL_SENSOR_STATE_H */
