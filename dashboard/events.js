/*
 * events.js — what the dashboard says about alarms, the AI result and
 * restarts (W4 #26).
 *
 * Plain logic, no DOM: index.html displays it, dashboard/test/events.test.js
 * checks it. The alarms come from vitals-core, the critical loop; the rhythm
 * comes from anomaly, which is not critical. They are never mixed.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

(function (root) {
    const WINDOW_S = 120;                  /* length of the timeline         */
    const PROCS = ['sensor-rm', 'vitals-core', 'anomaly', 'telemetry'];
    const LEVELS = ['none', 'low', 'medium', 'high'];

    /* Conditions of include/vigil/protocol.h (VIGIL_ALM_*), worst first.
     * of: the number on screen that the alarm is about. */
    const ALARMS = {
        ASYSTOLE:    { level: 3, of: 'hr',   text: 'Asystole: no heartbeat' },
        SPO2_CRIT:   { level: 3, of: 'spo2', text: 'SpO₂ below 85 %' },
        HR_LOW:      { level: 2, of: 'hr',   text: 'Heart rate below 40 bpm' },
        HR_HIGH:     { level: 2, of: 'hr',   text: 'Heart rate above 140 bpm' },
        SPO2_LOW:    { level: 2, of: 'spo2', text: 'SpO₂ below 90 %' },
        SENSOR_LOST: { level: 1, of: null,   text: 'Sensor lost: last known values' },
    };

    /*
     * Alarm banner for a "core" line, or null when the data is not live.
     * The level is the one vitals-core computed, never ours. Returns also
     * the level of each number: { level, text, hr, spo2 }.
     */
    function alarms(m) {
        if (!m)
            return { level: 'off', text: 'Alarms unavailable: no live data', hr: 'none', spo2: 'none' };
        const order = Object.keys(ALARMS);
        const known = order.filter((n) => m.alarms.includes(n)
                                       && !(n === 'SPO2_LOW' && m.alarms.includes('SPO2_CRIT')));
        const texts = known.map((n) => ALARMS[n].text);
        for (const n of m.alarms)
            if (!ALARMS[n])
                texts.push(n);             /* newer vitals-core: still show it */
        const worst = (of) => LEVELS[Math.max(0, ...known.filter((n) => ALARMS[n].of === of)
                                                         .map((n) => ALARMS[n].level))];
        return {
            level: LEVELS[m.alarm] || 'high',
            text: texts.join(' · ') || (m.alarm ? 'Alarm' : 'No alarm'),
            hr: worst('hr'),
            spo2: worst('spo2'),
        };
    }

    /* AI banner for the last "anomaly" line (null if none yet). restarted =
     * the last "restart" line of that process: what it said before dying is
     * not a result any more. */
    function rhythm(m, restarted) {
        if (restarted && restarted.cause === 'failed')
            return { level: 'failed', text: 'AI stopped' };
        if (!m || (restarted && restarted.t > m.t))
            return { level: 'quiet', text: 'No result yet' };
        if (m.rhythm === 'unknown')
            return { level: 'quiet', text: m.label };
        return {
            level: m.rhythm === 'normal' ? 'quiet' : 'found',
            text: `${m.label} – ${Math.round(m.confidence * 100)} %`,
        };
    }

    const SIGNALS = { 1: 'SIGHUP', 2: 'SIGINT', 4: 'SIGILL', 6: 'SIGABRT', 8: 'SIGFPE', 9: 'SIGKILL',
                      10: 'SIGBUS', 11: 'SIGSEGV', 15: 'SIGTERM' };

    function cause(e) {
        switch (e.cause) {
        case 'killed': return `killed (${SIGNALS[e.detail] || `signal ${e.detail}`})`;
        case 'exited': return `exited (${e.detail})`;
        case 'hang':   return 'hung (no heartbeat)';
        case 'failed': return 'FAILED (gave up)';
        case 'stream': return 'stream lost';
        default:       return String(e.cause);
        }
    }

    /*
     * Restarts, by process. Time is the target's clock (t of the lines), so
     * events sent again when the page reconnects fall on themselves.
     */
    class Timeline {
        constructor() {
            this.boot = null;
            this.clear();
        }

        clear() {
            this.events = [];              /* the last WINDOW_S, oldest first */
            this.last = new Map();         /* process -> its last event       */
            this.count = new Map();        /* process -> restarts since boot  */
        }

        /* When the target booted (Unix seconds, from bridge.js). If it
         * changes, the old restarts are about the previous boot: forget
         * them and return true. 5 s: the bridge estimates it. */
        setBoot(boot) {
            const rebooted = this.boot != null && boot != null && Math.abs(boot - this.boot) > 5;
            if (rebooted)
                this.clear();
            if (boot != null)
                this.boot = boot;
            return rebooted;
        }

        /* One "restart" line. False if we already have it: the page was
         * reconnected, or guardian sent it twice. */
        add(m) {
            const same = (e) => e && e.proc === m.proc && e.cause === m.cause
                             && e.count === m.count && e.t === m.t;
            if (same(this.last.get(m.proc)) || this.events.some(same))
                return false;
            if (m.proc === 'telemetry' && m.cause !== 'stream')
                this.forgetStreamLost(m);
            this.events.push(m);
            this.events.sort((a, b) => a.t - b.t);
            const newest = this.events[this.events.length - 1].t;
            this.events = this.events.filter((e) => e.t > newest - WINDOW_S);
            if (!this.last.has(m.proc) || m.t >= this.last.get(m.proc).t)
                this.last.set(m.proc, m);
            if (m.count != null)
                this.count.set(m.proc, Math.max(m.count, this.count.get(m.proc) || 0));
            return true;
        }

        /*
         * The stream came back after s seconds. If telemetry restarted,
         * guardian says so and its line replaces this one, whichever comes
         * first. Otherwise (network, bridge) it is not proof of a restart:
         * it gets its own cause and does not touch the restart count.
         */
        streamLost(t, s) {
            const lost = { t, proc: 'telemetry', cause: 'stream', detail: 0, ms: s * 1000, count: null };
            if (!this.events.some((e) => e.proc === 'telemetry' && explains(e, lost)))
                this.add(lost);
        }

        /* Removes the lost streams that restart m explains. */
        forgetStreamLost(m) {
            this.events = this.events.filter((e) => !explains(m, e));
            if (this.last.has(m.proc) && explains(m, this.last.get(m.proc)))
                this.last.delete(m.proc);
        }

        /* One row per process. at = position on the axis, 0 (old) to 1 (now). */
        rows(now) {
            const names = [...PROCS];
            for (const proc of this.last.keys())
                if (!names.includes(proc))
                    names.push(proc);
            return names.map((proc) => {
                const last = this.last.get(proc);
                return {
                    proc,
                    count: this.count.get(proc) || 0,
                    failed: !!last && last.cause === 'failed',
                    cause: last ? cause(last) : 'no restart',
                    ms: !last || last.ms == null ? '' : `${last.ms.toFixed(last.ms < 100 ? 2 : 0)} ms`,
                    t: last ? last.t : null,
                    marks: this.events.filter((e) => e.proc === proc && e.t > now - WINDOW_S && e.t <= now + 1)
                               .map((e) => ({ at: Math.min(1, 1 - (now - e.t) / WINDOW_S),
                                              kind: e.cause === 'failed' ? 'failed'
                                                  : e.cause === 'stream' ? 'stream' : 'restart' })),
                };
            });
        }
    }

    /* Restart m is why the stream was lost. 1 s: the page estimates when. */
    function explains(m, lost) {
        return lost.cause === 'stream' && m.cause !== 'stream'
            && m.t > lost.t - 1 && m.t < lost.t + lost.ms / 1000 + 1;
    }

    const api = { alarms, rhythm, cause, Timeline, WINDOW_S, PROCS };
    if (typeof module !== 'undefined')
        module.exports = api;
    else
        root.Events = api;
})(this);
