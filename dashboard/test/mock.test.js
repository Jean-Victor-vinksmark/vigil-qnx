/* mock.js without its script: what the buttons of the web demo do. */
'use strict';

const test = require('node:test');
const assert = require('node:assert');
const { createMock } = require('../mock.js');

function start(t) {
    const lines = [];
    const mock = createMock((l) => lines.push(JSON.parse(l)), { scripted: false });
    t.after(() => mock.stop());
    return { mock, of: (type) => lines.filter((m) => m.type === type) };
}

test('a kill is one restart, counted per process', (t) => {
    const { mock, of } = start(t);
    mock.kill('sensor-rm');
    mock.kill('sensor-rm');
    mock.hang('anomaly');
    assert.deepStrictEqual(of('restart').map((r) => [r.proc, r.cause, r.count]),
                           [['sensor-rm', 'killed', 1], ['sensor-rm', 'killed', 2], ['anomaly', 'hang', 1]]);
});

test('a restarted AI learns again before it answers', (t) => {
    t.mock.timers.enable({ apis: ['setTimeout', 'setInterval', 'Date'] });
    const { mock, of } = start(t);
    mock.kill('anomaly');
    assert.strictEqual(of('anomaly').at(-1).rhythm, 'unknown');
    t.mock.timers.tick(4000);
    assert.strictEqual(of('anomaly').at(-1).rhythm, 'normal');
});

test('AFib and low oxygen start and stop on demand only', (t) => {
    t.mock.timers.enable({ apis: ['setTimeout', 'setInterval', 'Date'] });
    const { mock, of } = start(t);
    t.mock.timers.tick(60000);
    assert.strictEqual(of('restart').length, 0);
    assert.ok(of('core').every((m) => m.alarm === 0), 'no alarm by itself');
    mock.setAfib(true);
    mock.setDesat(true);
    t.mock.timers.tick(15000);
    assert.strictEqual(of('anomaly').at(-1).rhythm, 'afib');
    assert.ok(of('core').at(-1).alarms.includes('SPO2_CRIT'));
    mock.setAfib(false);
    mock.setDesat(false);
    t.mock.timers.tick(20000);
    assert.strictEqual(of('anomaly').at(-1).rhythm, 'normal');
    assert.strictEqual(of('core').at(-1).alarm, 0);
});

test('after a long pause, one line of at most 500 samples, then no hole', (t) => {
    t.mock.timers.enable({ apis: ['setTimeout', 'setInterval', 'Date'] });
    const { of } = start(t);
    t.mock.timers.tick(1000);
    const before = of('core').at(-1);
    t.mock.timers.setTime(Date.now() + 3600 * 1000);     /* the tab was hidden for 1 h */
    t.mock.timers.tick(50);
    const all = of('core');
    const after = all[all.indexOf(before) + 1];
    assert.strictEqual(after.ecg.length, 500);
    assert.strictEqual(after.ecg_first + after.ecg.length - 1, after.seq);
    assert.strictEqual(after.ecg_first, before.seq + after.ecg_dropped + 1);
    t.mock.timers.tick(50);
    assert.strictEqual(of('core').at(-1).ecg_dropped, 0);
});

test('kills between two lines add up their gaps', (t) => {
    t.mock.timers.enable({ apis: ['setTimeout', 'setInterval', 'Date'] });
    const { mock, of } = start(t);
    for (let i = 0; i < 5; i++)
        mock.kill('sensor-rm');
    t.mock.timers.tick(1000);
    const last = of('core').at(-1);
    assert.strictEqual(last.reconnects, 5);
    assert.ok(last.lost >= 10, `${last.lost} samples lost`);
});
