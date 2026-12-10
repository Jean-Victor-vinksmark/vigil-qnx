/*
 * test_state.c — host checks for issue #7: the patient kept in shared memory
 * survives a "restart" of sensor-rm. The restarted generator must produce
 * exactly the samples an uninterrupted one would. Run: make test
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../src/sensor-rm/state.h"

#define FS VIGIL_SAMPLE_HZ

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

static char shm_name[64];

/* What sensor-rm's main() does at startup, minus the resource manager. */
static sensor_state_t *start_driver(int *resumed, vigil_scenario_t sc, int forced)
{
    sensor_state_t *st = state_map(shm_name, resumed);
    if (st == NULL)
        return NULL;
    if (!*resumed || forced) {
        st->magic = 0;
        scen_init(&st->gen, sc, 12345);
        state_mark_valid(st);
    }
    return st;
}

static void run(scen_gen_t *g, double from, double to, vigil_sample_t *last)
{
    for (int i = (int)(from * FS); i < (int)(to * FS); i++)
        scen_sample(g, (double)i / FS, last);
}

static void test_resume_is_seamless(void)
{
    int resumed;
    sensor_state_t *st = start_driver(&resumed, VIGIL_SCEN_AFIB, 1);
    CHECK(st != NULL, "shm_open/mmap failed");
    if (!st)
        return;

    vigil_sample_t a = {0}, b = {0};
    run(&st->gen, 100.0, 110.0, &a);
    /* switch at run time, as /dev/vigil/ctl would */
    scen_set(&st->gen, VIGIL_SCEN_DESAT);
    run(&st->gen, 110.0, 115.0, &a);

    /* Reference: an uninterrupted copy of the patient. */
    scen_gen_t ref = st->gen;

    /* "kill sensor-rm": the mapping goes away with the process. */
    munmap(st, sizeof *st);

    /* guardian restarts it without -s */
    st = start_driver(&resumed, VIGIL_SCEN_NORMAL, 0);
    CHECK(st != NULL && resumed, "restarted driver did not resume");
    if (!st)
        return;
    CHECK(st->gen.scenario == VIGIL_SCEN_DESAT, "scenario lost: %s",
          scen_name(st->gen.scenario));

    /* 30 ms of downtime (samples lost), then both must match exactly. */
    int mismatches = 0;
    for (int i = (int)(115.03 * FS); i < (int)(130.0 * FS); i++) {
        double t = (double)i / FS;
        scen_sample(&st->gen, t, &a);
        scen_sample(&ref, t, &b);
        /* seq and t_ns are the caller's job; compare what the patient made */
        if (a.ecg_uv != b.ecg_uv || a.spo2_x10 != b.spo2_x10
            || a.resp_rpm != b.resp_rpm || a.sys_mmhg != b.sys_mmhg
            || a.dia_mmhg != b.dia_mmhg)
            mismatches++;
    }
    printf("== resume after restart: scenario %s, %d mismatching samples, "
           "spo2 now %.1f\n", scen_name(st->gen.scenario), mismatches,
           a.spo2_x10 / 10.0);
    CHECK(mismatches == 0, "%d samples differ from the uninterrupted patient",
          mismatches);
    munmap(st, sizeof *st);
}

static void test_forced_scenario_wins(void)
{
    int resumed;
    sensor_state_t *st = start_driver(&resumed, VIGIL_SCEN_TACHY, 1);
    CHECK(st && resumed, "a valid state should exist from the previous test");
    if (!st)
        return;
    printf("== sensor-rm -s tachy over a saved patient -> %s\n",
           scen_name(st->gen.scenario));
    CHECK(st->gen.scenario == VIGIL_SCEN_TACHY, "-s did not override");
    munmap(st, sizeof *st);
}

static void test_corrupt_state_is_ignored(void)
{
    int resumed;
    sensor_state_t *st = state_map(shm_name, &resumed);
    if (!st)
        return;
    st->gen.beat_len_s = 0.0 / 0.0;       /* killed in the middle of an update */
    munmap(st, sizeof *st);

    st = state_map(shm_name, &resumed);
    printf("== corrupted state -> resumed=%d\n", resumed);
    CHECK(st && !resumed, "a corrupted state must not be resumed");
    if (st) {
        st->magic = 0x12345678;             /* another layout / version */
        munmap(st, sizeof *st);
    }
    st = state_map(shm_name, &resumed);
    CHECK(st && !resumed, "a bad magic must not be resumed");
    if (st)
        munmap(st, sizeof *st);
}

int main(void)
{
    snprintf(shm_name, sizeof shm_name, "/vigil-test-state-%d", (int)getpid());
    shm_unlink(shm_name);

    test_resume_is_seamless();
    test_forced_scenario_wins();
    test_corrupt_state_is_ignored();

    shm_unlink(shm_name);
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("all state checks passed\n");
    return EXIT_SUCCESS;
}
