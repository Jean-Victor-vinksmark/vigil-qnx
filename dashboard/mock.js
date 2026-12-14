/*
 * mock.js — a fake telemetry stream, for working without QNX (W4 #23).
 *
 * Used by bridge.js --mock, and by the web demo (demo.js), which runs it
 * in the browser. Nothing here is measured: the jitter, the restart times
 * and the zero missed deadlines are generated.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

(function (root) {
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
     *
     * With { scripted: false } nothing happens by itself: the web demo
     * (demo.js) calls kill(), hang(), setAfib() and setDesat() instead.
     */
    function createMock(emit, { scripted = true } = {}) {
        const HZ = 250;
        const T0 = Date.now();
        const PERIOD = 60;
        const MAX_BATCH = 500;         /* ticks in one line, ARCHITECTURE §3.3 */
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
        const manual = { afib: false, desat: false };
        const inAfib = (s) => scripted ? s >= 20 && s < 34 : manual.afib;
        const inDesat = (s) => scripted ? s >= 38 && s < 48 : manual.desat;

        /* One beat of lead II as a sum of Gaussians (P, Q, R, S, T), in µV.
         * phase is the time in seconds from its R peak (negative before). */
        function beat(phase, afib) {
            const g = (mu, sigma, a) => a * Math.exp(-((phase - mu) ** 2) / (2 * sigma * sigma));
            return g(0, 0.012, 1150) + g(-0.025, 0.010, -110) + g(0.028, 0.012, -230)
                 + g(0.24, 0.045, 300)
                 + g(-0.18, 0.025, afib ? 0 : 140);                    /* P wave (none in AFib) */
        }

        /* The end of the last beat (its R peak was beatPhase ago) plus the
         * start of the next one (its R peak is rr - beatPhase ahead): they
         * overlap when the heart is fast. */
        function ecgNow(afib) {
            let v = beat(beatPhase, afib) + beat(beatPhase - rr, afib);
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
                gapLeft += 2 + Math.floor(rand() * 3);      /* kills can pile up */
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
        const events = !scripted ? [] : [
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
            if (scripted && s < lastCycleT)
                setRhythm('normal');
            for (const [at, fire] of events)
                if (lastCycleT < at && s >= at) fire();
            lastCycleT = s;

            /* A browser slows the timers of a hidden tab: what is too old to
             * be sent is skipped, and the trace shows a gap. */
            const skipped = Math.max(0, target - tick - MAX_BATCH);
            tick += skipped;
            lastSent += skipped;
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
                    ecgBuf.push(ecgNow(inAfib(scenarioT())));
                }
                const late = Math.min(400, Math.floor((8 + 25 * rand() ** 3 + (rand() < 0.002 ? 30 : 0)) / 10));
                hist[late] += 1;
                jitterWin = Math.max(jitterWin, late * 10 + Math.floor(rand() * 10));
                execWin = Math.max(execWin, 9 + Math.floor(rand() * 6));
            }
            return skipped;
        }

        function coreLine() {
            const dropped = generate();
            const s = scenarioT();
            const spo2Target = inDesat(s) ? 83 : 98.4;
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
                ecg_first: first, ecg_dropped: dropped, ecg,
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

        /* The AI needs a few seconds of heartbeats before it answers. */
        let aiTimer = null;
        function aiAnswersIn(ms) {
            clearTimeout(aiTimer);
            aiTimer = setTimeout(() => setRhythm(manual.afib ? 'afib' : 'normal'), ms);
        }
        function fault(proc, cause, detail) {
            restart(proc, cause, detail);
            if (proc === 'anomaly') {
                setRhythm('unknown');
                aiAnswersIn(4000);
            }
        }

        emit(hello());
        setRhythm('normal');
        return {
            stop: () => { clearInterval(timer); clearTimeout(aiTimer); },
            hello,
            kill: (proc) => fault(proc, 'killed', 9),
            hang: (proc) => fault(proc, 'hang', 0),
            setAfib: (on) => { manual.afib = on; aiAnswersIn(6000); },
            setDesat: (on) => { manual.desat = on; },
        };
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

    const api = { createMock };
    if (typeof module !== 'undefined')
        module.exports = api;
    else
        root.Mock = api;
})(this);
