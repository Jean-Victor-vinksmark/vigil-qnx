/*
 * Tests of dashboard/metrics.js (W4 #25):
 *   node --test dashboard/test/metrics.test.js
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { vitals, jitter, missed, link, DEADLINE_US, GAUGE_US } = require('../metrics.js');

const core = (extra = {}) => ({
    seq: 30864, hr: 72, spo2: 98.5, sys: 120, dia: 80, alarms: [],
    jitter_us: 41, jitter_max_us: 63, missed: 0, ...extra,
});

test('vitals: normal values, and -- for what is not known yet', () => {
    assert.deepEqual(vitals(core()), { held: false, hr: '72', spo2: '98', bp: '120/80' });
    assert.deepEqual(vitals(core({ hr: null, spo2: null, sys: null, dia: null })),
                     { held: false, hr: '--', spo2: '--', bp: '--' });
});

test('vitals: the screen agrees with the alarms', () => {
    assert.equal(vitals(core({ spo2: 84.9, alarms: ['SPO2_CRIT'] })).spo2, '84');
    assert.equal(vitals(core({ spo2: 85.0 })).spo2, '85');
    assert.equal(vitals(core({ hr: 72, alarms: ['ASYSTOLE'] })).hr, '--', 'no beat: no old rate');
    assert.deepEqual(vitals(core({ alarms: ['SENSOR_LOST'] })), { held: true, hr: '72', spo2: '98', bp: '120/80' },
                     'last known values kept');
});

test('jitter: bar, limit and levels', () => {
    const j = jitter(core());
    assert.equal(j.text, '41 µs');
    assert.equal(j.share, '1.0 % of the 4 ms limit');
    assert.equal(j.level, 'ok');
    assert.equal(j.bar, 41 / GAUGE_US * 100);
    assert.equal(j.maxAt, 63 / GAUGE_US * 100);
    assert.equal(jitter(core({ jitter_us: 2000 })).level, 'warn');
    assert.equal(jitter(core({ jitter_us: 3999 })).level, 'warn');
    const late = jitter(core({ jitter_us: 4000 }));
    assert.equal(late.level, 'bad');
    assert.equal(late.text, '4.00 ms');
    assert.equal(late.bar, DEADLINE_US / GAUGE_US * 100);
    assert.equal(jitter(core({ jitter_max_us: 1523000 })).max, '1523 ms');
    assert.equal(jitter(core({ jitter_us: 900000 })).bar, 100, 'stays inside the gauge');
});

test('missed: green only at 0, always with the number of ticks', () => {
    assert.deepEqual(missed(core()), { text: '0', of: 'in 30,864 ticks', level: 'ok' });
    assert.equal(missed(core({ missed: 1 })).level, 'bad');
    assert.equal(missed(core({ missed: 1381 })).text, '1,381');
});

test('link: live only when data really arrives', () => {
    const up = { ws: true, target: true, core: true, age: 50, mode: 'tcp' };
    assert.deepEqual(link(up), { text: 'Connected · QNX OS 8.0', level: 'ok', live: true });
    assert.deepEqual(link({ ...up, mode: 'mock' }), { text: 'Connected · simulated data', level: 'ok', live: true });
    for (const broken of [{ ws: false }, { target: false }, { core: false }, { core: null }, { age: Infinity }, { age: 1001 }])
        assert.equal(link({ ...up, ...broken }).live, false, JSON.stringify(broken));
    assert.equal(link({ ...up, age: 3400 }).text, 'No data for 3 s');
    assert.match(link({ ...up, ws: false, age: 9000 }).text, /^Disconnected/);
});
