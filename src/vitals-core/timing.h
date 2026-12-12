/*
 * timing.h — deadline bookkeeping for the 250 Hz critical loop.
 *
 * Plain C with no QNX API: vitals-core uses it on QNX, the Linux comparison
 * tool uses the very same code, and `make test` checks it on the host.
 *
 * For every tick the loop calls:
 *
 *   tt_wake(&tt, now, overrun)   when the timer pulse is received
 *   tt_done(&tt, wake, end)      once the tick's work is finished
 *
 * Definitions (they are what the dashboard and the README talk about):
 *
 *   lateness  = wake-up time - the tick's slot on the period grid.
 *               This is the scheduling jitter of the loop.
 *   exec      = end - wake-up: how long the tick's work took.
 *   missed    = ticks whose work ended after the next tick was due
 *               (end > slot + period), plus ticks the kernel never delivered
 *               (timer overruns). A missed tick is a broken real-time promise.
 *
 * The grid is anchored on the first wake-up, not on the time the timer was
 * armed: the timer fires on the system clock's own phase, and measuring
 * against another phase would add a constant offset that is not jitter. If
 * a wake-up ever comes *earlier* than its slot, the grid is re-anchored on
 * it, so the reference is always the earliest phase actually observed. After
 * a missed tick the grid restarts from that tick's wake-up: the miss is
 * counted once, and the next ticks are not charged for it again. If the timer
 * had not moved, the next wake-up is early and puts the grid back.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_CORE_TIMING_H
#define VIGIL_CORE_TIMING_H

#include <stdint.h>
#include <string.h>

/* A tick this many periods late means its slot is gone: the loop was stopped
 * (debugger, SIGSTOP) or the timer moved to a later phase without reporting
 * an overrun (seen in QEMU/KVM when the host delivers the interrupt ms late,
 * docs/ISOLATION.md). Count the skipped slots as missed once and restart the
 * grid from now. Waiting longer (it was 50) kept measuring against the old
 * phase after such a step, so every following tick was counted as missed. */
#define TT_RESYNC_PERIODS  1u

typedef struct tick_timing {
    uint64_t period_ns;
    unsigned window_ticks;         /* ticks per reporting window (1 s)       */

    uint64_t slot_ns;              /* slot of the tick being processed       */
    int      started;

    uint64_t ticks;                /* ticks processed                        */
    uint64_t missed;               /* see the definition above               */
    uint64_t overruns;             /* expirations merged by the kernel       */
    uint64_t resyncs;              /* grid restarted after a long stall      */
    uint64_t reanchors;            /* grid moved earlier (early wake-up)     */

    uint32_t max_late_ns;          /* worst lateness since start             */
    uint32_t max_exec_ns;          /* worst execution time since start       */

    /* current window, and the last complete one (what gets reported) */
    unsigned win_n;
    uint32_t win_late_ns, win_exec_ns;
    uint32_t last_late_ns, last_exec_ns;
    uint64_t win_missed_at_start, last_missed;
} tick_timing_t;

static inline uint32_t tt_clamp32(uint64_t v)
{
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

static inline void tt_init(tick_timing_t *t, uint64_t period_ns, unsigned window_ticks)
{
    memset(t, 0, sizeof *t);
    t->period_ns    = period_ns;
    t->window_ticks = window_ticks ? window_ticks : 1;
}

/*
 * A tick's pulse was received at now_ns. `overrun` is the number of extra
 * expirations the kernel reported for this pulse (timer_getoverrun(), 0 if
 * unknown). Returns the lateness of this tick in ns.
 */
static inline uint64_t tt_wake(tick_timing_t *t, uint64_t now_ns, uint64_t overrun)
{
    if (!t->started) {
        t->started = 1;
        t->slot_ns = now_ns;
        return 0;
    }

    /* Expirations merged into this pulse: those slots were never run. */
    if (overrun) {
        t->overruns += overrun;
        t->missed   += overrun;
        t->slot_ns  += overrun * t->period_ns;
    }

    if (now_ns < t->slot_ns) {             /* earlier than the grid: re-anchor */
        t->slot_ns = now_ns;
        t->reanchors++;
        return 0;
    }

    uint64_t late = now_ns - t->slot_ns;
    if (late >= (uint64_t)TT_RESYNC_PERIODS * t->period_ns) {
        uint64_t skipped = late / t->period_ns;
        t->missed  += skipped;
        t->resyncs++;
        t->slot_ns  = now_ns;
        return late;
    }
    return late;
}

/*
 * The tick woken at wake_ns finished its work at end_ns. Advances the grid.
 * Returns 1 when a reporting window just completed (the last_* fields are
 * then fresh), 0 otherwise.
 */
static inline int tt_done(tick_timing_t *t, uint64_t wake_ns, uint64_t end_ns)
{
    uint64_t late = wake_ns > t->slot_ns ? wake_ns - t->slot_ns : 0;
    uint64_t exec = end_ns > wake_ns ? end_ns - wake_ns : 0;

    /* tt_wake() resyncs from one full period late. A timer step just under
     * that (3.93 to 3.99 ms seen in QEMU) ends here instead: without moving
     * the grid, nearly every later tick would be counted as missed too. */
    if (end_ns > t->slot_ns + t->period_ns) {
        t->missed++;
        if (wake_ns > t->slot_ns)
            t->slot_ns = wake_ns;
    }

    t->ticks++;
    t->slot_ns += t->period_ns;

    uint32_t l = tt_clamp32(late), e = tt_clamp32(exec);
    if (l > t->max_late_ns) t->max_late_ns = l;
    if (e > t->max_exec_ns) t->max_exec_ns = e;
    if (l > t->win_late_ns) t->win_late_ns = l;
    if (e > t->win_exec_ns) t->win_exec_ns = e;

    if (++t->win_n < t->window_ticks)
        return 0;
    t->last_late_ns = t->win_late_ns;
    t->last_exec_ns = t->win_exec_ns;
    t->last_missed  = t->missed - t->win_missed_at_start;
    t->win_missed_at_start = t->missed;
    t->win_n = 0;
    t->win_late_ns = t->win_exec_ns = 0;
    return 1;
}

#endif /* VIGIL_CORE_TIMING_H */
