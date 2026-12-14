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
