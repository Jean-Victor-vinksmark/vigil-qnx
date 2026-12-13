/*
 * Tests of dashboard/bridge.js (W4 #23): node --test dashboard/test/
 *
 * - mock mode: the stream follows docs/ARCHITECTURE.md §3.3 and the ECG
 *   has no hole between two core lines;
 * - TCP mode: lines from a fake telemetry reach the browser, bad lines are
 *   dropped, and the bridge reconnects in < 2 s when telemetry restarts;
 * - the WebSocket framing works for small, medium and > 64 KiB messages.
 *
 * Uses the WebSocket client built into Node >= 22.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

const assert = require('node:assert/strict');
const http = require('node:http');
const net = require('node:net');
const test = require('node:test');
const { startBridge } = require('../bridge.js');

const base = { host: '127.0.0.1', port: 0, bind: '127.0.0.1', quiet: true };

/* Opens a WebSocket and collects parsed messages. */
function client(port) {
    const msgs = [];
    const waiters = [];
    const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
    ws.onmessage = (e) => {
        msgs.push(JSON.parse(e.data));
        for (const w of [...waiters]) w();
    };
    /* Resolves with the first message (index >= from) matching pred. */
    function waitFor(pred, ms = 3000, from = 0) {
        return new Promise((resolve, reject) => {
            const check = () => {
                const m = msgs.slice(from).find(pred);
                if (m) {
                    waiters.splice(waiters.indexOf(check), 1);
                    clearTimeout(t);
                    resolve(m);
                }
            };
            const t = setTimeout(() => {
                waiters.splice(waiters.indexOf(check), 1);
                reject(new Error('timeout waiting for a message'));
            }, ms);
            waiters.push(check);
            check();
        });
    }
    const opened = new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
    return { ws, msgs, waitFor, opened };
}

/* A fake telemetry: TCP server that we can stop and start again. */
function fakeTelemetry(port = 0) {
    const sockets = new Set();
    const server = net.createServer((s) => {
        sockets.add(s);
        s.on('close', () => sockets.delete(s));
        s.on('error', () => {});
    });
    return new Promise((resolve) => server.listen(port, '127.0.0.1', () => resolve({
        port: server.address().port,
        write: (text) => { for (const s of sockets) s.write(text); },
        connected: () => sockets.size,
        stop: () => new Promise((r) => { for (const s of sockets) s.destroy(); server.close(() => r()); }),
    })));
}

const until = async (cond, ms = 3000) => {
    const end = Date.now() + ms;
    while (!cond()) {
        if (Date.now() > end) throw new Error('condition not met in time');
        await new Promise((r) => setTimeout(r, 10));
    }
};

test('mock: serves index.html', async () => {
    const b = startBridge({ ...base, mock: true });
    const port = await b.ready;
    try {
        const body = await new Promise((resolve, reject) => {
            http.get(`http://127.0.0.1:${port}/`, (res) => {
                assert.equal(res.statusCode, 200);
                assert.match(res.headers['content-type'], /text\/html/);
                let d = '';
                res.on('data', (c) => { d += c; });
                res.on('end', () => resolve(d));
            }).on('error', reject);
        });
        assert.match(body, /<canvas/);
        const code = await new Promise((resolve) => {
            http.get(`http://127.0.0.1:${port}/../Makefile`, (res) => { res.resume(); resolve(res.statusCode); });
        });
        assert.equal(code, 404, 'no file outside dashboard/');
    } finally {
        await b.stop();
    }
});

test('mock: stream follows the §3.3 format, ECG without holes', async () => {
    const b = startBridge({ ...base, mock: true });
    const port = await b.ready;
    const c = client(port);
    try {
        await c.opened;
        const status = await c.waitFor((m) => m.type === 'bridge');
        assert.deepEqual([status.mode, status.target], ['mock', true]);
        const hello = await c.waitFor((m) => m.type === 'hello');
        assert.equal(hello.v, 1);
        assert.equal(hello.sample_hz, 250);

        await new Promise((r) => setTimeout(r, 1300));
        const cores = c.msgs.filter((m) => m.type === 'core');
        assert.ok(cores.length >= 20, `~20 core lines per second (got ${cores.length})`);
        for (const m of cores) {
            for (const k of ['t', 'pid', 'seq', 'hr', 'spo2', 'alarm', 'jitter_us', 'missed', 'lost',
                             'ecg_first', 'ecg'])
                assert.ok(k in m, `core has ${k}`);
            assert.equal(m.missed, 0);
            assert.ok(Array.isArray(m.alarms));
            for (const v of m.ecg)
                assert.ok(v === null || Number.isInteger(v), 'ECG is integers µV or null');
        }
        for (let i = 1; i < cores.length; i++)
            assert.equal(cores[i].ecg_first, cores[i - 1].ecg_first + cores[i - 1].ecg.length,
                         'consecutive batches');
        const samples = cores.reduce((n, m) => n + m.ecg.length, 0);
        const span = cores.at(-1).t - cores[0].t;
        assert.ok(Math.abs(samples / (span + 0.05) - 250) < 40, `~250 samples/s (got ${samples} in ${span}s)`);
        const peak = Math.max(...cores.flatMap((m) => m.ecg.filter((v) => v !== null)));
        assert.ok(peak > 800 && peak < 1600, `R peaks around 1 mV (got ${peak})`);
        assert.ok(c.msgs.some((m) => m.type === 'anomaly' && m.rhythm === 'normal'));
        assert.ok(c.msgs.some((m) => m.type === 'hist' && Array.isArray(m.counts)));
    } finally {
        c.ws.close();
        await b.stop();
    }
});

test('only our own page may open the WebSocket', async () => {
    const b = startBridge({ ...base, mock: true });
    const port = await b.ready;
    const status = (origin) => new Promise((resolve, reject) => {
        const req = http.get({ host: '127.0.0.1', port, path: '/ws', headers: {
            Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': 13,
            'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==', ...(origin && { Origin: origin }) } });
        req.on('upgrade', (res, s) => { s.destroy(); resolve(res.statusCode); });
        req.on('response', (res) => { res.resume(); resolve(res.statusCode); });
        req.on('error', reject);
    });
    try {
        assert.equal(await status(`http://127.0.0.1:${port}`), 101);
        assert.equal(await status(), 101, 'not a browser');
        assert.equal(await status('https://example.com'), 403);
    } finally {
        await b.stop();
    }
});

test('tcp: restarts kept for late pages: 2 minutes, and the last of each process', async () => {
    const tel = await fakeTelemetry();
    const b = startBridge({ ...base, mock: false, tport: tel.port });
    const port = await b.ready;
    const first = client(port);
    try {
        await first.opened;
        await until(() => tel.connected() === 1);
        tel.write('{"type":"restart","t":10,"proc":"anomaly","count":4}\n');
        for (let i = 1; i <= 600; i++)
            tel.write(`{"type":"restart","t":${1000 + i / 2},"proc":"sensor-rm","count":${i}}\n`);
        await first.waitFor((m) => m.count === 600);
        /* telemetry repeats its last restarts when the bridge reconnects */
        tel.write('{"type":"restart","t":10,"proc":"anomaly","count":4}\n'
                + '{"type":"restart","t":1299.5,"proc":"sensor-rm","count":599}\n'
                + '{"type":"restart","t":1300,"proc":"sensor-rm","count":600}\n{"type":"mark"}\n');
        await first.waitFor((m) => m.type === 'mark');
        const late = client(port);
        await late.opened;
        await late.waitFor((m) => m.count === 600);
        const got = late.msgs.filter((m) => m.type === 'restart');
        assert.equal(got[0].proc, 'anomaly');
        assert.equal(got.length, 1 + 240);
        late.ws.close();
    } finally {
        first.ws.close();
        await b.stop();
        await tel.stop();
    }
});

test('tcp: a page that joins late gets the restarts and the rhythm, not those of a previous boot', async () => {
    const tel = await fakeTelemetry();
    const b = startBridge({ ...base, mock: false, tport: tel.port });
    const port = await b.ready;
    const first = client(port);
    const join = async () => {
        const c = client(port);
        await c.opened;
        await c.waitFor((m) => m.type === 'hello');
        await new Promise((r) => setTimeout(r, 50));
        c.ws.close();
        return c.msgs;
    };
    try {
        await first.opened;
        await until(() => tel.connected() === 1);
        tel.write('{"type":"hello","t":500}\n{"type":"anomaly","t":20,"rhythm":"afib"}\n'
                + '{"type":"restart","t":501,"proc":"sensor-rm","count":1}\n'
                + '{"type":"restart","t":502,"proc":"sensor-rm","count":2}\n{"type":"core","t":503,"ecg":[]}\n');
        await first.waitFor((m) => m.type === 'core');
        let got = await join();
        assert.deepEqual(got.filter((m) => m.type === 'restart').map((m) => m.count), [1, 2]);
        assert.equal(got.filter((m) => m.type === 'anomaly').length, 1, 'an old rhythm is still the current one');
        const boot = got.find((m) => m.type === 'bridge').boot;
        assert.ok(Math.abs(Date.now() / 1000 - 500 - boot) < 3);

        tel.write('{"type":"hello","t":4}\n');              /* rebooted */
        await first.waitFor((m) => m.type === 'hello' && m.t === 4);
        got = await join();
        assert.equal(got.filter((m) => m.type === 'restart' || m.type === 'anomaly').length, 0);
        assert.ok(got.find((m) => m.type === 'bridge').boot > boot + 400);
    } finally {
        first.ws.close();
        await b.stop();
        await tel.stop();
    }
});

test('tcp: forwards telemetry lines, drops bad ones, reconnects in < 2 s', async () => {
    let tel = await fakeTelemetry();
    const tport = tel.port;
    const b = startBridge({ ...base, mock: false, tport });
    const port = await b.ready;
    const c = client(port);
    try {
        await c.opened;
        await until(() => tel.connected() === 1);
        await c.waitFor((m) => m.type === 'bridge' && m.target === true);

        /* a line split across two TCP writes, a bad line, a line without type */
        tel.write('{"type":"hello","t":1,"v":1,"sample_hz":250,"period_us":4000}\n{"type":"co');
        tel.write('re","t":1.05,"missed":0,"ecg":[1,null,3]}\nnot json\n{"t":2}\n');
        const core = await c.waitFor((m) => m.type === 'core');
        assert.deepEqual(core.ecg, [1, null, 3]);

        /* a browser that joins late still gets hello */
        const late = client(port);
        await late.opened;
        await late.waitFor((m) => m.type === 'hello');
        late.ws.close();

        /* a big line (> 64 KiB): 64-bit WebSocket length */
        const big = { type: 'core', t: 3, ecg: new Array(20000).fill(-123456) };
        tel.write(JSON.stringify(big) + '\n');
        const got = await c.waitFor((m) => m.type === 'core' && m.t === 3);
        assert.equal(got.ecg.length, 20000);
        assert.ok(!c.msgs.some((m) => m.t === 2), 'line without type dropped');

        /* chaos.sh kill telemetry: the bridge says so, then reconnects */
        const before = c.msgs.length;
        await tel.stop();
        await c.waitFor((m) => m.type === 'bridge' && m.target === false, 2000, before);
        await new Promise((r) => setTimeout(r, 300));     /* telemetry restarting */
        const t0 = Date.now();
        tel = await fakeTelemetry(tport);
        await c.waitFor((m) => m.type === 'bridge' && m.target === true, 2000, before);
        const reconnectMs = Date.now() - t0;
        assert.ok(reconnectMs < 2000, `reconnected in ${reconnectMs} ms`);

        tel.write('{"type":"core","t":9,"missed":0,"ecg":[]}\n');
        await c.waitFor((m) => m.type === 'core' && m.t === 9);
    } finally {
        c.ws.close();
        await b.stop();
        await tel.stop();
    }
});
