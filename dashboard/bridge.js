#!/usr/bin/env node
/*
 * bridge — host side of the Vigil dashboard (W4 #23).
 *
 * A browser cannot read raw TCP, so this bridge:
 *   - connects to telemetry on the QNX target (TCP, JSON lines, port 7070)
 *     and reconnects on its own when telemetry restarts;
 *   - forwards every line to the browsers over a WebSocket (/ws);
 *   - serves dashboard/index.html on the same HTTP port.
 *
 * With --mock it needs no target: it generates a realistic stream (ECG,
 * restarts, an AFib episode, a desaturation) in the format of
 * docs/ARCHITECTURE.md §3.3, so the dashboard can be built without QNX.
 *
 * Plain Node.js (>= 18), no npm package: the WebSocket server is the
 * small subset of RFC 6455 a dashboard needs (server -> browser text
 * frames, close and ping from the browser).
 *
 *   node dashboard/bridge.js                     # target 127.0.0.1:7070
 *   node dashboard/bridge.js --target 10.0.2.15:7070
 *   node dashboard/bridge.js --mock              # no target needed
 *   node dashboard/bridge.js --port 8080         # HTTP + WebSocket port
 *
 * Besides telemetry's lines, the bridge sends its own status line to the
 * browsers: {"type":"bridge","mode":"tcp"|"mock","target":true|false,
 * "boot":<estimated Unix time the target booted>,"endpoint":"127.0.0.1:7070"}.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

const crypto = require('crypto');
const fs = require('fs');
const http = require('http');
const net = require('net');
const path = require('path');

const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const RECONNECT_MS = 500;          /* retry delay to telemetry: < 2 s goal */
const MAX_LINE = 1 << 20;          /* drop a line longer than 1 MiB        */
const RESTARTS_S = 120;            /* restarts replayed to a late page:    */
const RESTARTS_MAX = 2000;         /* 2 min, and the last of each process  */
const STATIC_DIR = __dirname;
const MIME = {
    '.html': 'text/html; charset=utf-8',
    '.js': 'text/javascript; charset=utf-8',
    '.css': 'text/css; charset=utf-8',
    '.png': 'image/png',
    '.svg': 'image/svg+xml',
};

/* ---------------------------------------------------------------- WebSocket */

/* Builds one unmasked server -> client frame (RFC 6455 §5.2). */
function wsFrame(opcode, payload) {
    const len = payload.length;
    let head;
    if (len < 126) {
        head = Buffer.from([0x80 | opcode, len]);
    } else if (len < 65536) {
        head = Buffer.alloc(4);
        head[0] = 0x80 | opcode;
        head[1] = 126;
        head.writeUInt16BE(len, 2);
    } else {
        head = Buffer.alloc(10);
        head[0] = 0x80 | opcode;
        head[1] = 127;
        head.writeBigUInt64BE(BigInt(len), 2);
    }
    return Buffer.concat([head, payload]);
}

class WsClient {
    constructor(socket) {
        this.socket = socket;
        this.buf = Buffer.alloc(0);
        this.open = true;
        socket.setNoDelay(true);
        socket.on('data', (d) => this.onData(d));
        socket.on('error', () => this.close());
        socket.on('close', () => { this.open = false; });
    }

    send(text) {
        if (!this.open)
            return;
        /* A browser that stops reading must not make the bridge buffer
         * forever: past 4 MiB pending, drop it (it will reconnect). */
        if (this.socket.writableLength > 4 * 1024 * 1024) {
            this.socket.destroy();
            this.open = false;
            return;
        }
        this.socket.write(wsFrame(0x1, Buffer.from(text, 'utf8')));
    }

    close() {
        if (!this.open)
            return;
        this.open = false;
        try { this.socket.end(wsFrame(0x8, Buffer.alloc(0))); } catch (e) { /* gone */ }
    }

    /* Browser -> server frames are masked. We only act on close and ping;
     * text the browser might send is ignored. */
    onData(data) {
        this.buf = Buffer.concat([this.buf, data]);
        for (;;) {
            if (this.buf.length < 2)
                return;
            const opcode = this.buf[0] & 0x0f;
            const masked = (this.buf[1] & 0x80) !== 0;
            let len = this.buf[1] & 0x7f;
            let off = 2;
            if (len === 126) {
                if (this.buf.length < 4) return;
                len = this.buf.readUInt16BE(2);
                off = 4;
            } else if (len === 127) {
                if (this.buf.length < 10) return;
                len = Number(this.buf.readBigUInt64BE(2));
                off = 10;
            }
            if (len > MAX_LINE) { this.socket.destroy(); this.open = false; return; }
            const maskOff = off;
            if (masked) off += 4;
            if (this.buf.length < off + len)
                return;
            const payload = Buffer.from(this.buf.subarray(off, off + len));
            if (masked)
                for (let i = 0; i < len; i++)
                    payload[i] ^= this.buf[maskOff + (i & 3)];
            this.buf = this.buf.subarray(off + len);

            if (opcode === 0x8) {               /* close */
                this.close();
                return;
            }
            if (opcode === 0x9 && this.open)    /* ping -> pong */
                this.socket.write(wsFrame(0xA, payload));
        }
    }
}

/* ------------------------------------------------------------------ bridge */

function startBridge(opts) {
    const clients = new Set();
    /* Replayed to browsers that join late: hello (sent once per TCP
     * connection), the last anomaly (sent only when the rhythm changes,
     * so a reloaded page would otherwise lose an AFib banner) and the
     * restarts, so reloading the page keeps the timeline. */
    let lastHello = null;
    let lastAnomaly = null;
    let restarts = [];
    let lastT = -Infinity;         /* newest t of the target             */
    let boot = null;               /* estimated Unix time of its boot    */
    let targetUp = false;
    let stopped = false;
    let tcp = null;
    let retryTimer = null;
    let mock = null;

    function broadcast(line) {
        for (const c of clients) {
            if (c.open) c.send(line);
            else clients.delete(c);
        }
    }

    function statusLine() {
        return JSON.stringify({ type: 'bridge', mode: opts.mock ? 'mock' : 'tcp',
                                target: targetUp, boot,
                                endpoint: opts.mock ? null : `${opts.host}:${opts.tport}` });
    }

    function setTarget(up) {
        if (up === targetUp)
            return;
        targetUp = up;
        if (!up)
            lastHello = null;
        log(up ? `connected to ${opts.mock ? 'mock' : `${opts.host}:${opts.tport}`}`
               : 'target lost, reconnecting');
        broadcast(statusLine());
    }

    function keepRestart(msg, line) {
        /* telemetry sends its last restarts again when we reconnect. */
        if (restarts.some((r) => r.line === line))
            return;
        const all = [...restarts, { t: msg.t, proc: msg.proc, line }].sort((a, b) => a.t - b.t);
        const newest = all[all.length - 1].t;
        const last = new Map(all.map((r) => [r.proc, r]));
        restarts = all.filter((r) => r.t > newest - RESTARTS_S || last.get(r.proc) === r)
                      .slice(-RESTARTS_MAX);
    }

    /* t counts from the boot of the target. If it goes back, the target
     * rebooted: what we kept is about its previous life. Only hello and
     * core are sent as they happen; telemetry repeats old anomaly lines. */
    function clock(t) {
        if (typeof t !== 'number')
            return;
        if (t < lastT - 1) {
            restarts = [];
            lastAnomaly = null;
            lastT = -Infinity;
        }
        if (lastT === -Infinity) {
            boot = Math.round(Date.now() / 1000 - t);
            broadcast(statusLine());
        }
        lastT = Math.max(lastT, t);
    }

    /* A line from telemetry (or the mock): keep it only if it is a JSON
     * object with a type, so one bad line cannot break the dashboard. */
    function onLine(line) {
        line = line.trim();
        if (!line || line.length > MAX_LINE)
            return;
        let msg;
        try { msg = JSON.parse(line); } catch (e) { return; }
        if (!msg || typeof msg !== 'object' || typeof msg.type !== 'string')
            return;
        if (msg.type === 'hello' || msg.type === 'core')
            clock(msg.t);
        if (msg.type === 'hello')
            lastHello = line;
        else if (msg.type === 'restart')
            keepRestart(msg, line);
        else if (msg.type === 'anomaly')
            lastAnomaly = line;
        broadcast(line);
    }

    /* -------- TCP link to telemetry, with automatic reconnection -------- */
    function connectTcp() {
        if (stopped)
            return;
        let pending = '';
        tcp = net.connect({ host: opts.host, port: opts.tport });
        tcp.setNoDelay(true);
        tcp.setEncoding('utf8');
        tcp.on('connect', () => setTarget(true));
        tcp.on('data', (chunk) => {
            pending += chunk;
            let nl;
            while ((nl = pending.indexOf('\n')) !== -1) {
                onLine(pending.slice(0, nl));
                pending = pending.slice(nl + 1);
            }
            if (pending.length > MAX_LINE)
                pending = '';
        });
        tcp.on('error', () => { /* 'close' follows and handles it */ });
        tcp.on('close', () => {
            tcp = null;
            setTarget(false);
            if (!stopped)
                retryTimer = setTimeout(connectTcp, RECONNECT_MS);
        });
    }

    /* -------------------- HTTP: static files + /ws -------------------- */
    const server = http.createServer((req, res) => {
        const url = new URL(req.url, 'http://x');
        let rel = decodeURIComponent(url.pathname);
        if (rel === '/')
            rel = '/index.html';
        const file = path.normalize(path.join(STATIC_DIR, rel));
        if (!file.startsWith(STATIC_DIR + path.sep) || path.basename(file) === 'bridge.js') {
            res.writeHead(404).end();
            return;
        }
        fs.readFile(file, (err, body) => {
            if (err) {
                res.writeHead(404, { 'Content-Type': 'text/plain' }).end('not found\n');
                return;
            }
            res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream',
                                 'Cache-Control': 'no-store' });
            res.end(body);
        });
    });

    server.on('upgrade', (req, socket) => {
        const key = req.headers['sec-websocket-key'];
        if (new URL(req.url, 'http://x').pathname !== '/ws' || !key
            || (req.headers.upgrade || '').toLowerCase() !== 'websocket') {
            socket.end('HTTP/1.1 400 Bad Request\r\n\r\n');
            return;
        }
        /* A browser lets any web site open a WebSocket to localhost, and
         * tells us which site it is: accept only our own page. */
        if (req.headers.origin && req.headers.origin !== `http://${req.headers.host}`) {
            socket.end('HTTP/1.1 403 Forbidden\r\n\r\n');
            return;
        }
        const accept = crypto.createHash('sha1').update(key + WS_GUID).digest('base64');
        socket.write('HTTP/1.1 101 Switching Protocols\r\n'
                   + 'Upgrade: websocket\r\nConnection: Upgrade\r\n'
                   + `Sec-WebSocket-Accept: ${accept}\r\n\r\n`);
        const c = new WsClient(socket);
        clients.add(c);
        socket.on('close', () => clients.delete(c));
        c.send(statusLine());
        if (lastHello)
            c.send(lastHello);
        else if (mock)
            c.send(mock.hello());
        if (lastAnomaly)
            c.send(lastAnomaly);
        for (const r of restarts)
            c.send(r.line);
    });

    function log(text) {
        if (!opts.quiet)
            console.log(`bridge: ${text}`);
    }

    const ready = new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(opts.port, opts.bind, () => {
            const port = server.address().port;
            log(`dashboard on http://${opts.bind === '0.0.0.0' ? 'localhost' : opts.bind}:${port}/`
                + (opts.mock ? '  (mock stream)' : `  (telemetry ${opts.host}:${opts.tport})`));
            if (opts.mock) {
                mock = createMock(onLine);
                setTarget(true);
            } else {
                connectTcp();
            }
            resolve(port);
        });
    });

    function stop() {
        stopped = true;
        clearTimeout(retryTimer);
        if (mock) mock.stop();
        if (tcp) tcp.destroy();
        for (const c of clients) c.socket.destroy();
        return new Promise((r) => server.close(() => r()));
    }

    return { ready, stop };
}

/* -------------------------------------------------------------------- mock */

/*
 * Fake telemetry, following docs/ARCHITECTURE.md §3.3. A 60 s scenario
 * loops forever:
 *   0 s  normal sinus rhythm, 72 bpm
 *   8 s  chaos: sensor-rm killed  -> restart event, a short ECG gap
 *  14 s  chaos: anomaly killed    -> restart event (trace unaffected), it
 *        learns again until 18 s
 *  20 s  AFib: irregular RR, ~110 bpm, no P wave -> anomaly banner
 *  34 s  back to sinus rhythm
 *  38 s  desaturation: SpO2 falls to 83 % -> MEDIUM (< 90 %) then HIGH (< 85 %)
 *  48 s  SpO2 recovers
 *  52 s  crash storm: sensor-rm killed 3 times in a row
 * The vitals-core pid never changes and missed stays 0, as in the demo.
 */
function createMock(emit) {
    const HZ = 250;
    const T0 = Date.now();
    const PERIOD = 60;
    const corePid = 4100;
    const pids = { 'sensor-rm': 4097, anomaly: 4120, telemetry: 4131 };
    const counts = { 'sensor-rm': 0, anomaly: 0, telemetry: 0 };

    let rand = mulberry32(0x5167);
    let tick = 0;                  /* ticks generated so far              */
    let lastSent = 0;              /* last tick put in a core line        */
    let beatPhase = 0;             /* seconds since the last R peak       */
    let rr = 60 / 72;              /* current RR interval, seconds        */
    let lastRr = 0;
    let gapLeft = 0;               /* ticks of sensor gap still to emit   */
    let lost = 0, reconnects = 0;
    let spo2 = 98.4;
    let rhythm = null;
    let jitterWin = 0, jitterMax = 0, execWin = 0;
    let lastCycleT = -1;
    const ecgBuf = [];
    const hist = new Array(401).fill(0);

    const now = () => 100 + (Date.now() - T0) / 1000;   /* target clock (s) */
    const scenarioT = () => ((Date.now() - T0) / 1000) % PERIOD;
    const inAfib = (s) => s >= 20 && s < 34;

    /* Lead II as a sum of Gaussians (P, Q, R, S, T), in µV. phase is the
     * time in seconds from the nearest R peak (negative before it). */
    function ecgAt(phase, afib) {
        const g = (mu, sigma, a) => a * Math.exp(-((phase - mu) ** 2) / (2 * sigma * sigma));
        let v = g(0, 0.012, 1150) + g(-0.025, 0.010, -110) + g(0.028, 0.012, -230)
              + g(0.24, 0.045, 300);
        v += g(-0.18, 0.025, afib ? 0 : 140);                     /* P wave (none in AFib) */
        if (afib)                                                  /* f waves ~6 Hz */
            v += 45 * Math.sin(2 * Math.PI * 6 * (tick / HZ)) + 25 * Math.sin(2 * Math.PI * 8.3 * (tick / HZ));
        v += 18 * (rand() - 0.5) + 40 * Math.sin(2 * Math.PI * 0.25 * (tick / HZ));  /* noise + breathing */
        return Math.round(v);
    }

    function nextRr(s) {
        if (inAfib(s))
            return 0.40 + rand() * 0.38;                          /* 77..150 bpm, irregular */
        return (60 / 72) * (1 + 0.03 * (rand() - 0.5));
    }

    function restart(proc, cause, detail) {
        counts[proc] += 1;
        pids[proc] += 7 + Math.floor(rand() * 20);
        emit(JSON.stringify({ type: 'restart', t: round3(now()), proc, cause, detail,
                              ms: round3(0.30 + rand() * 0.35), count: counts[proc], pid: pids[proc] }));
        if (proc === 'sensor-rm') {
            gapLeft = 2 + Math.floor(rand() * 3);
            reconnects += 1;
        }
    }

    function setRhythm(r) {
        if (r === rhythm)
            return;
        rhythm = r;
        const label = { normal: 'Normal rhythm', afib: 'AFib suspected', unknown: 'Learning' }[r];
        const confidence = { normal: 0.93, afib: 0.81, unknown: 0 }[r];
        emit(JSON.stringify({ type: 'anomaly', t: round3(now()), rhythm: r, label, confidence,
                              hr: r === 'afib' ? 112 : r === 'normal' ? 72 : null }));
    }

    /* Scheduled faults, fired once per loop of the scenario. */
    const events = [
        [8, () => restart('sensor-rm', 'killed', 9)],
        [14, () => restart('anomaly', 'killed', 9)],
        [14.1, () => setRhythm('unknown')],            /* it starts learning again */
        [18, () => setRhythm('normal')],
        [22, () => setRhythm('afib')],
        [36, () => setRhythm('normal')],
        [52, () => restart('sensor-rm', 'killed', 9)],
        [52.6, () => restart('sensor-rm', 'killed', 9)],
        [53.2, () => restart('sensor-rm', 'killed', 9)],
    ];

    function generate() {
        const target = Math.floor((Date.now() - T0) * HZ / 1000);
        const s = scenarioT();
        if (s < lastCycleT)
            setRhythm('normal');
        for (const [at, fire] of events)
            if (lastCycleT < at && s >= at) fire();
        lastCycleT = s;

        while (tick < target) {
            tick += 1;
            beatPhase += 1 / HZ;
            if (beatPhase >= rr) {
                beatPhase -= rr;
                lastRr = rr;
                rr = nextRr(scenarioT());
            }
            if (gapLeft > 0) {
                gapLeft -= 1;
                lost += 1;
                ecgBuf.push(null);
            } else {
                ecgBuf.push(ecgAt(beatPhase > rr / 2 ? beatPhase - rr : beatPhase, inAfib(scenarioT())));
            }
            const late = Math.min(400, Math.floor((8 + 25 * rand() ** 3 + (rand() < 0.002 ? 30 : 0)) / 10));
            hist[late] += 1;
            jitterWin = Math.max(jitterWin, late * 10 + Math.floor(rand() * 10));
            execWin = Math.max(execWin, 9 + Math.floor(rand() * 6));
        }
    }

    function coreLine() {
        generate();
        const s = scenarioT();
        const spo2Target = s >= 38 && s < 48 ? 83 : 98.4;
        spo2 += (spo2Target - spo2) * 0.02;            /* ~2.5 s time constant */
        const hr = rhythm === 'afib' ? Math.round(60 / ((lastRr + rr) / 2)) : Math.round(60 / (lastRr || rr));
        const alarms = [];
        if (spo2 < 85) alarms.push('SPO2_CRIT');
        else if (spo2 < 90) alarms.push('SPO2_LOW');
        if (hr > 140) alarms.push('HR_HIGH');
        if (hr < 40) alarms.push('HR_LOW');
        const level = alarms.includes('SPO2_CRIT') ? 3 : alarms.length ? 2 : 0;
        jitterMax = Math.max(jitterMax, jitterWin);

        const ecg = ecgBuf.splice(0, ecgBuf.length);
        const first = lastSent + 1;
        lastSent += ecg.length;
        return JSON.stringify({
            type: 'core', t: round3(now()), pid: corePid, seq: tick,
            hr, spo2: Math.round(spo2 * 10) / 10, resp: 14 + Math.round(Math.sin(tick / 4000)),
            sys: 118 + Math.round(3 * Math.sin(tick / 2500)), dia: 78,
            alarm: level, alarms,
            jitter_us: jitterWin, jitter_max_us: jitterMax, exec_us: execWin,
            missed: 0, lost, reconnects, sensor_ok: gapLeft === 0,
            ecg_first: first, ecg_dropped: 0, ecg,
        });
    }

    let lastHistSec = 0;
    const timer = setInterval(() => {
        emit(coreLine());
        const sec = Math.floor((Date.now() - T0) / 1000);
        if (sec !== lastHistSec) {
            lastHistSec = sec;
            let end = hist.length;
            while (end > 0 && hist[end - 1] === 0) end--;
            emit(JSON.stringify({ type: 'hist', t: round3(now()), bucket_us: 10, window_s: 1.0,
                                  counts: hist.slice(0, end) }));
            hist.fill(0);
            jitterWin = 0;
            execWin = 0;
        }
    }, 50);                                                       /* 20 Hz like telemetry */

    function hello() {
        return JSON.stringify({ type: 'hello', t: round3(now()), v: 1, sample_hz: HZ, period_us: 4000 });
    }

    emit(hello());
    setRhythm('normal');
    return { stop: () => clearInterval(timer), hello };
}

function mulberry32(a) {
    return function () {
        a |= 0; a = (a + 0x6D2B79F5) | 0;
        let t = Math.imul(a ^ (a >>> 15), 1 | a);
        t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
        return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
}

function round3(x) {
    return Math.round(x * 1000) / 1000;
}

/* --------------------------------------------------------------------- CLI */

function parseArgs(argv) {
    const opts = { host: '127.0.0.1', tport: 7070, port: 8080, bind: '127.0.0.1', mock: false, quiet: false };
    for (let i = 0; i < argv.length; i++) {
        const a = argv[i];
        if (a === '--mock') opts.mock = true;
        else if (a === '--quiet') opts.quiet = true;
        else if (a === '--port') opts.port = Number(argv[++i]);
        else if (a === '--bind') opts.bind = argv[++i];
        else if (a === '--target') {
            const [h, p] = String(argv[++i]).split(':');
            opts.host = h || opts.host;
            if (p) opts.tport = Number(p);
        } else if (a === '-h' || a === '--help') {
            console.log('usage: node dashboard/bridge.js [--mock] [--target host:port] '
                      + '[--port 8080] [--bind 127.0.0.1] [--quiet]');
            process.exit(0);
        } else {
            console.error(`bridge: unknown option ${a} (see --help)`);
            process.exit(2);
        }
    }
    if (!Number.isInteger(opts.port) || !Number.isInteger(opts.tport)) {
        console.error('bridge: ports must be integers');
        process.exit(2);
    }
    return opts;
}

if (require.main === module) {
    const b = startBridge(parseArgs(process.argv.slice(2)));
    b.ready.catch((e) => {
        console.error(`bridge: ${e.message}`);
        process.exit(1);
    });
    const quit = () => b.stop().then(() => process.exit(0));
    process.on('SIGINT', quit);
    process.on('SIGTERM', quit);
}

module.exports = { startBridge, createMock, wsFrame };
