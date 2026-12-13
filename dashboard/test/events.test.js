/*
 * Tests of dashboard/events.js (W4 #26):
 *   node --test dashboard/test/events.test.js
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { alarms, rhythm, cause, Timeline, WINDOW_S } = require('../events.js');

const restart = (t, proc, count, extra = {}) =>
    ({ type: 'restart', t, proc, cause: 'killed', detail: 9, ms: 0.42, count, pid: 1, ...extra });
const row = (tl, now, proc) => tl.rows(now).find((r) => r.proc === proc);

test('alarms: the three levels, and the numbers they are about', () => {
    assert.deepEqual(alarms({ alarm: 0, alarms: [] }), { level: 'none', text: 'No alarm', hr: 'none', spo2: 'none' });
    assert.equal(alarms({ alarm: 1, alarms: ['SENSOR_LOST'] }).level, 'low');
    const hr = alarms({ alarm: 2, alarms: ['HR_HIGH'] });
    assert.deepEqual([hr.level, hr.hr, hr.spo2], ['medium', 'medium', 'none']);
    const both = alarms({ alarm: 3, alarms: ['HR_HIGH', 'SPO2_LOW', 'SPO2_CRIT'] });
    assert.deepEqual([both.level, both.hr, both.spo2], ['high', 'medium', 'high']);
    assert.equal(both.text, 'SpO₂ below 85 % · Heart rate above 140 bpm', 'worst first, said once');
});

test('alarms: nothing is hidden', () => {
    assert.match(alarms(null).text, /unavailable/, 'no data is not "no alarm"');
    assert.equal(alarms({ alarm: 3, alarms: ['NEW_ONE'] }).text, 'NEW_ONE');
    assert.equal(alarms({ alarm: 2, alarms: [] }).text, 'Alarm');
});

test('AI banner', () => {
    assert.deepEqual(rhythm({ rhythm: 'afib', label: 'AFib suspected', confidence: 0.81 }),
                     { level: 'found', text: 'AFib suspected – 81 %' });
    assert.equal(rhythm({ rhythm: 'normal', label: 'Normal rhythm', confidence: 0.993 }).level, 'quiet');
    assert.equal(rhythm({ rhythm: 'unknown', label: 'Learning', confidence: 0 }).text, 'Learning');
    assert.equal(rhythm(null).level, 'quiet');
    const before = { t: 100, rhythm: 'afib', label: 'AFib suspected', confidence: 0.81 };
    assert.equal(rhythm(before, { t: 101, cause: 'failed' }).text, 'AI stopped');
    assert.equal(rhythm(before, { t: 101, cause: 'killed' }).text, 'No result yet', 'said before it died');
    assert.equal(rhythm(before, { t: 99, cause: 'killed' }).level, 'found');
});

test('causes', () => {
    assert.equal(cause({ cause: 'killed', detail: 9 }), 'killed (SIGKILL)');
    assert.equal(cause({ cause: 'killed', detail: 40 }), 'killed (signal 40)');
    assert.equal(cause({ cause: 'exited', detail: 1 }), 'exited (1)');
    assert.equal(cause({ cause: 'hang', detail: 0 }), 'hung (no heartbeat)');
});

test('timeline: one row per process, with its last restart', () => {
    const tl = new Timeline();
    tl.add(restart(100, 'sensor-rm', 1));
    tl.add(restart(110, 'sensor-rm', 2, { ms: 0.55 }));
    tl.add(restart(105, 'anomaly', 1, { cause: 'exited', detail: 3 }));
    const r = row(tl, 110, 'sensor-rm');
    assert.deepEqual([r.count, r.ms, r.t, r.failed], [2, '0.55 ms', 110, false]);
    assert.deepEqual(r.marks.map((m) => m.at), [1 - 10 / WINDOW_S, 1]);
    assert.equal(row(tl, 110, 'vitals-core').cause, 'no restart');
    assert.equal(row(tl, 110 + WINDOW_S, 'sensor-rm').marks.length, 0, 'left the window');
    assert.equal(row(tl, 110 + WINDOW_S, 'sensor-rm').count, 2, 'still counted');
    tl.add(restart(111, 'new-proc', 1));
    assert.equal(tl.rows(111).length, 5, 'a process we do not know gets a row');
});

test('timeline: 50 kills in a row', () => {
    const tl = new Timeline();
    for (let i = 1; i <= 50; i++) tl.add(restart(100 + i * 0.5, 'sensor-rm', i));
    assert.equal(row(tl, 126, 'sensor-rm').count, 50);
    assert.equal(row(tl, 126, 'sensor-rm').marks.length, 50);
});

test('timeline: 1000 kills, and a process quiet for an hour, keep their counts', () => {
    const tl = new Timeline();
    tl.add(restart(100, 'anomaly', 4));
    for (let i = 1; i <= 1000; i++) tl.add(restart(3600 + i * 0.5, 'sensor-rm', i));
    const now = 3600 + 500;
    assert.equal(row(tl, now, 'sensor-rm').count, 1000);
    assert.equal(row(tl, now, 'sensor-rm').marks.length, WINDOW_S * 2, 'every kill of the last 2 minutes');
    assert.equal(row(tl, now, 'anomaly').count, 4);
    assert.equal(row(tl, now, 'anomaly').t, 100);
    assert.ok(tl.events.length <= WINDOW_S * 2, 'memory stays bounded');
});

test('timeline: guardian gave up, then was told to start again', () => {
    const tl = new Timeline();
    tl.add(restart(100, 'anomaly', 10, { cause: 'failed', detail: 0, ms: null, pid: null }));
    let r = row(tl, 101, 'anomaly');
    assert.deepEqual([r.failed, r.ms, r.count, r.marks[0].kind], [true, '', 10, 'failed']);
    tl.add(restart(120, 'anomaly', 11));
    assert.equal(row(tl, 121, 'anomaly').failed, false);
});

test('timeline: the same event twice counts once; a reboot clears all', () => {
    const tl = new Timeline();
    assert.equal(tl.setBoot(1000), false);
    assert.equal(tl.add(restart(100, 'sensor-rm', 1)), true);
    assert.equal(tl.add(restart(100, 'sensor-rm', 1)), false);
    assert.equal(tl.setBoot(1001), false, 'bridge restarted: about the same estimate');
    assert.equal(tl.setBoot(null), false, 'not known yet');
    assert.equal(tl.events.length, 1);
    assert.equal(tl.setBoot(1300), true);
    assert.equal(tl.events.length, 0);
});

test('timeline: a lost stream is shown, not counted as a restart', () => {
    const tl = new Timeline();
    tl.streamLost(100, 0.51);
    const r = row(tl, 100, 'telemetry');
    assert.deepEqual([r.count, r.cause, r.ms, r.marks[0].kind], [0, 'stream lost', '510 ms', 'stream']);
});

test('timeline: a restart of telemetry replaces the lost stream it explains, in any order', () => {
    for (const restartFirst of [true, false]) {
        const tl = new Timeline();
        const steps = [() => tl.add(restart(99.9, 'telemetry', 1)), () => tl.streamLost(100, 0.51)];
        (restartFirst ? steps : steps.reverse()).forEach((s) => s());
        const r = row(tl, 101, 'telemetry');
        assert.equal(r.count, 1);
        assert.match(r.cause, /killed/);
        assert.deepEqual(r.marks.map((m) => m.kind), ['restart']);
    }
});

test('timeline: a lost stream that no restart explains stays', () => {
    const tl = new Timeline();
    tl.add(restart(50, 'telemetry', 1));
    tl.streamLost(100, 0.51);
    tl.add(restart(100.2, 'anomaly', 1));
    tl.add(restart(110, 'telemetry', 2));
    assert.deepEqual(row(tl, 111, 'telemetry').marks.map((m) => m.kind), ['restart', 'stream', 'restart']);
});
