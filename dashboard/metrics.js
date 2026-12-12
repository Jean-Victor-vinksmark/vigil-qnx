/*
 * metrics.js — what the numbers of the dashboard say (W4 #25).
 *
 * Plain logic, no DOM: index.html displays what these functions return,
 * dashboard/test/metrics.test.js checks them. One rule runs through all of
 * it: a value that is not live is never shown as if it were.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

(function (root) {
    const DEADLINE_US = 4000;              /* the loop period is the deadline */
    const WARN_US = 2000;                  /* vitals-core reads the sensor in
                                              the middle of a 4 ms slot: past
                                              2 ms it reads the wrong slot    */
    const GAUGE_US = 4400;                 /* end of the gauge: leaves room to
                                              see the bar cross the limit     */
    const STALE_MS = 1000;                 /* 20 lines missing: not live      */
    const NONE = '--';

    /*
     * Patient values of a "core" line, as text. held = the sensor is gone,
     * vitals-core keeps the last values it knew: show them dimmed.
     */
    function vitals(m) {
        const held = m.alarms.includes('SENSOR_LOST');
        /* Without a heartbeat, hr is the rate from before the arrest. */
        const hr = m.alarms.includes('ASYSTOLE') ? null : m.hr;
        return {
            held,
            hr: hr == null ? NONE : String(Math.round(hr)),
            /* Rounded down: 84.9 raises the "< 85" alarm, it must not read 85. */
            spo2: m.spo2 == null ? NONE : String(Math.floor(m.spo2)),
            bp: m.sys == null || m.dia == null ? NONE : `${Math.round(m.sys)}/${Math.round(m.dia)}`,
        };
    }

    /* 59 -> "59 µs", 1234 -> "1.23 ms", 1523000 -> "1523 ms" */
    function duration(us) {
        return us < 1000 ? `${us} µs` : `${(us / 1000).toFixed(us < 10000 ? 2 : 0)} ms`;
    }

    /* Worst lateness over 1 s against the deadline. Positions are % of the
     * gauge; the scale is linear, so the empty part is the real margin. */
    function jitter(m) {
        const at = (us) => Math.min(100, us / GAUGE_US * 100);
        const share = m.jitter_us / DEADLINE_US * 100;
        return {
            text: duration(m.jitter_us),
            share: `${share < 10 ? share.toFixed(1) : Math.round(share)} % of the 4 ms limit`,
            max: duration(m.jitter_max_us),
            bar: at(m.jitter_us),
            maxAt: at(m.jitter_max_us),
            level: m.jitter_us >= DEADLINE_US ? 'bad' : m.jitter_us >= WARN_US ? 'warn' : 'ok',
        };
    }

    /* missed restarts from 0 with vitals-core, and so does seq (ticks done):
     * giving both shows over how long the count holds. */
    function missed(m) {
        return {
            text: m.missed.toLocaleString('en-US'),
            of: `in ${m.seq.toLocaleString('en-US')} ticks`,
            level: m.missed === 0 ? 'ok' : 'bad',
        };
    }

    /*
     * Header, and whether the numbers are live.
     *   ws      browser <-> bridge.js
     *   target  bridge.js <-> telemetry
     *   core    false after a "link" line: vitals-core does not answer;
     *           null after a (re)connection, until the first "core" line
     *   age     ms since the last "core" line, Infinity if none yet
     */
    function link({ ws, target, core, age, mode }) {
        const off = (text, level = 'bad') => ({ text, level, live: false });
        if (!ws)
            return off('Disconnected · bridge not running');
        if (!target)
            return off('Disconnected · waiting for telemetry');
        if (core === false)
            return off('vitals-core not answering', 'warn');
        if (core !== true || age === Infinity)
            return off('Connected · waiting for data', 'warn');
        if (age > STALE_MS)
            return off(`No data for ${Math.floor(age / 1000)} s`);
        return { text: mode === 'mock' ? 'Connected · simulated data' : 'Connected · QNX OS 8.0',
                 level: 'ok', live: true };
    }

    const api = { vitals, jitter, missed, link, duration, NONE, DEADLINE_US, GAUGE_US };
    if (typeof module !== 'undefined')
        module.exports = api;
    else
        root.Metrics = api;
})(this);
