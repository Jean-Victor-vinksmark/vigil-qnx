/*
 * Tests of the logic of dashboard/ecg.js (W4 #24):
 *   node --test dashboard/test/ecg.test.js
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { EcgBuffer, Playhead, HZ, WINDOW, LAG } = require('../ecg.js');

/* A core line whose samples are first..first+n-1; the value is the tick. */
const line = (first, n, extra = {}) => ({
    t: 100 + (first + n - 1) / HZ, pid: 1, seq: first + n - 1,
    ecg_first: first, ecg: Array.from({ length: n }, (_, i) => first + i), ...extra,
});
const missing = (b, from, to) => {
    let n = 0;
    for (let s = from; s <= to; s++) if (Number.isNaN(b.at(s))) n++;
    return n;
};

test('samples land at their time, the previous pass is forgotten', () => {
    const b = new EcgBuffer();
    for (let f = 1; f < 2 * WINDOW; f += 12) b.push(line(f, 12));
    assert.equal(b.newest - b.offset, b.uv[b.newest % WINDOW]);
    assert.equal(missing(b, b.newest - WINDOW + 1, b.newest), 0);
    assert.ok(Number.isNaN(b.at(b.newest - WINDOW)), 'older than the screen');
    assert.ok(Number.isNaN(b.at(b.newest + 1)), 'not received yet');
});

test('a lost sample is a cut, at its exact place', () => {
    const b = new EcgBuffer();
    const m = line(1, 20);
    m.ecg[9] = null;
    b.push(m);
    const o = b.offset;
    assert.deepEqual(b.cuts(o + 1, o + 20), [[o + 9, o + 11]]);
    assert.deepEqual(b.cuts(o + 1, o + 60), [[o + 9, o + 11]], 'data still on its way is not a cut');
});

test('samples lost at the edges of the screen are cuts too', () => {
    const b = new EcgBuffer();
    b.push(line(1, 20));
    const o = b.offset;
    b.push(line(21, 10, { ecg: new Array(10).fill(null) }));
    assert.deepEqual(b.cuts(o + 1, o + 30), [[o + 20, o + 31]], 'sensor still lost: marked while it lasts');
    assert.deepEqual(b.cuts(o + 1, o + 99), [[o + 20, o + 31]], 'and no further than what we know');
    b.push(line(31, 20));
    assert.deepEqual(b.cuts(o + 25, o + 50), [[o + 24, o + 31]], 'the start has left the screen');
    assert.deepEqual(b.cuts(o - 50, o + 20), [], 'before the first sample: nothing was lost');
});

test('vitals-core was blocked 1.5 s: same pid, ticks skipped, the hole has its real length', () => {
    const b = new EcgBuffer();
    b.push(line(1, 500));
    const end = b.newest;
    b.push(line(501, 12, { t: 100 + 512 / HZ + 1.5 }));
    assert.equal(b.newest, end + 12 + 1.5 * HZ);
    assert.deepEqual(b.cuts(end - 10, b.newest), [[end, b.newest - 11]]);
    const o = b.offset;
    b.push(line(513, 12, { t: 100 + 524 / HZ + 1.5 + 0.006 }));
    assert.equal(b.offset, o, 'jitter is not a skipped tick');
});

test('vitals-core restarts with the same pid', () => {
    const b = new EcgBuffer();
    b.push(line(1, 1000));
    b.push({ t: 105, pid: 1, seq: 10, ecg_first: 1, ecg: new Array(10).fill(7) });
    assert.equal(b.newest, 105 * HZ);
});

test('a line without ECG is harmless', () => {
    const b = new EcgBuffer();
    b.push(line(1, 20));
    const n = b.newest;
    for (const ecg of [undefined, null, { length: 1e12 }])
        b.push(line(21, 1, { ecg }));
    assert.equal(b.newest, n);
});

test('telemetry restarts: the late samples fill the blank, no cut left', () => {
    const b = new EcgBuffer();
    b.push(line(1, 500));
    const o = b.offset;
    b.push(line(701, 12));                                /* live again...   */
    assert.deepEqual(b.cuts(o + 1, o + 712), [[o + 500, o + 701]]);
    b.push(line(213, 500, { t: 100 + 712 / HZ, seq: 712 })); /* ...and the last 2 s, partly seen */
    assert.deepEqual(b.cuts(o + 1, o + 712), []);
    assert.equal(b.at(o + 600), 600);
});

test('vitals-core restarts: ticks start again, the time away stays visible', () => {
    const b = new EcgBuffer();
    b.push(line(1, 1000));                                /* until t = 104 s */
    const end = b.newest;
    b.push({ t: 105, pid: 2, seq: 10, ecg_first: 1, ecg: new Array(10).fill(7) });
    assert.equal(b.newest, 105 * HZ);
    assert.deepEqual(b.cuts(end - 10, b.newest), [[end, 105 * HZ - 9]]);
});

test('target rebooted: starts over', () => {
    const b = new EcgBuffer();
    assert.equal(b.push(line(1, 500)), true);
    assert.equal(b.push(line(1, 12, { t: 3 })), false);
    assert.equal(b.newest, 3 * HZ);
    assert.equal(missing(b, 0, b.newest), b.newest + 1 - 12);
});

/* Runs the bar at 60 fps over a stream; returns each frame's position. */
function sweep(ms, arrive) {
    const p = new Playhead(), pos = [];
    let sent = 0;
    for (let now = 0; now <= ms; now += 1000 / 60) {
        for (const [at, newest] of arrive)
            if (at <= now && at > sent) p.data(newest, at);
        sent = now;
        pos.push(p.advance(now));
    }
    return { p, pos };
}
const stream = (from, to, jitter = () => 0) => {
    const a = [];
    for (let t = from; t < to; t += 50) a.push([t + jitter(), 10000 + t * HZ / 1000]);
    return a;
};

test('the bar moves smoothly behind the data, even with network jitter', () => {
    let k = 0;
    const { pos } = sweep(10000, stream(50, 10000, () => [0, 25, 5, 18, 0, 30][k++ % 6]));
    const run = pos.filter((x) => x !== -1).slice(60);
    for (let i = 1; i < run.length; i++) {
        const step = run[i] - run[i - 1];
        assert.ok(step > 3.3 && step < 5, `even steps of ~4.17 slots (got ${step})`);
    }
    const behind = 10000 + 9950 * HZ / 1000 - pos.at(-1);
    assert.ok(behind > 0 && behind < 2 * LAG, `never ahead of the data (${behind} slots behind)`);
});

test('the stream stops: the bar does not', () => {
    const { pos } = sweep(6000, stream(50, 2000).concat(stream(5000, 6000)));
    const run = pos.filter((x) => x !== -1);
    for (let i = 1; i < run.length; i++)
        assert.ok(run[i] > run[i - 1], 'always moving forward');
    assert.ok(Math.abs(run.at(-1) - (10000 + 1500 - LAG)) < 30, 'on time after 3 s of silence');
});

test('the bar follows the data, not only the clock', () => {
    const p = new Playhead();
    p.data(5000, 0);
    p.advance(0);
    p.data(5100, 10);                                     /* 90 slots more than the time passed */
    let x;
    for (let now = 20; now <= 12010; now += 10) x = p.advance(now);
    assert.ok(Math.abs(x - (5100 - LAG + 12 * HZ)) < 2, `caught up (${x})`);
});

test('no data, no bar; tab asleep for a minute: catches up at once', () => {
    const p = new Playhead();
    assert.equal(p.advance(1000), -1);
    p.data(5000, 1000);
    assert.equal(p.advance(1000), 5000 - LAG);
    p.data(5000 + 60 * HZ, 61000);
    assert.equal(p.advance(61000), 5000 + 60 * HZ - LAG);
});
