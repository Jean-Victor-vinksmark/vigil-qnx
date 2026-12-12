/*
 * ecg.js — the sweeping ECG trace of the dashboard (W4 #24).
 *
 * Like a bedside monitor: a bar sweeps from left to right, draws the new
 * samples and erases the ones of the previous pass.
 *
 * Two rules make the trace honest:
 *   - the sweep follows the clock, not the packets. If the stream stops,
 *     the bar keeps moving and leaves a blank: a frozen picture of a
 *     healthy heart would be a lie. Samples that arrive late (telemetry
 *     restarted, then sent the last 2 s) are drawn where they belong;
 *   - a lost sample is never smoothed over. The line is cut, and an amber
 *     mark under it says so. One sample is 4 ms, less than a pixel, so the
 *     cut is widened to MIN_CUT_PX to be seen.
 *
 * EcgBuffer and Playhead are plain logic, tested by
 * dashboard/test/ecg.test.js. EcgTrace draws them on a canvas.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

(function (root) {
    const HZ = 250;
    const WINDOW_S = 8;                    /* seconds across the screen    */
    const WINDOW = WINDOW_S * HZ;          /* the same, in samples         */
    const ERASE = Math.round(0.3 * HZ);    /* blank ahead of the bar       */
    const LAG = 40;                        /* bar 160 ms behind the newest
                                              sample: hides network jitter */
    const MV_MIN = -0.6, MV_MAX = 1.6;     /* fixed scale: every scenario of
                                              sensor-rm is in -0.35..1.42  */
    const MIN_CUT_PX = 8;
    const LEFT = 84;                       /* margin for the mV labels     */

    /*
     * The last WINDOW samples, addressed by their slot: the sample's time
     * on the target clock, in units of 4 ms. Slots keep counting when
     * vitals-core restarts (its ticks start again at 1) or skips ticks (it
     * was blocked), so the time without samples shows at its real length.
     * Writing a sample twice is harmless.
     */
    class EcgBuffer {
        constructor() {
            this.uv = new Float32Array(WINDOW);
            this.slot = new Float64Array(WINDOW);
            this.reset();
        }

        reset() {
            this.slot.fill(-1);
            this.first = Infinity;         /* oldest slot received */
            this.newest = -1;
            this.pid = null;
            this.seq = 0;
            this.t = -Infinity;
            this.offset = 0;               /* slot = tick + offset */
        }

        /* One "core" line. Returns false if the target's clock went back
         * (target rebooted, mock restarted): the buffer starts over. */
        push(m) {
            let continuous = true;
            if (m.t < this.t - 1) {
                this.reset();
                continuous = false;
            }
            this.t = m.t;
            /* seq < this.seq: a new vitals-core that got the old pid. The
             * last test: ticks were skipped, t went on without them. One or
             * two slots of difference are only jitter and rounding. */
            const offset = Math.round(m.t * HZ) - m.seq;
            if (m.pid !== this.pid || m.seq < this.seq || Math.abs(offset - this.offset) > 2)
                this.offset = offset;
            this.pid = m.pid;
            this.seq = m.seq;
            const n = Array.isArray(m.ecg) ? m.ecg.length : 0;
            for (let i = 0; i < n; i++) {
                const s = m.ecg_first + i + this.offset;
                if (s < 0 || s <= this.newest - WINDOW)
                    continue;              /* older than the screen */
                this.slot[s % WINDOW] = s;
                this.uv[s % WINDOW] = m.ecg[i] === null ? NaN : m.ecg[i];
                this.first = Math.min(this.first, s);
                this.newest = Math.max(this.newest, s);
            }
            return continuous;
        }

        /* The sample of a slot in µV, NaN if lost or not received. */
        at(s) {
            return s >= 0 && this.slot[s % WINDOW] === s ? this.uv[s % WINDOW] : NaN;
        }

        /* Runs of lost samples in from..to, as [slot before, slot after].
         * A missing sample is lost if we have older and newer ones (a null
         * counts: we know it is lost). Before the first one nothing was
         * sent to us, after the newest one it may still be on its way. */
        cuts(from, to) {
            const out = [];
            let before = -1;
            const end = Math.min(to, this.newest);
            for (let s = Math.max(from, this.first); s <= end; s++) {
                const lost = Number.isNaN(this.at(s));
                if (lost && before === -1)
                    before = s - 1;
                if (!lost && before !== -1) {
                    out.push([before, s]);
                    before = -1;
                }
            }
            if (before !== -1)
                out.push([before, end + 1]);
            return out;
        }
    }

    /*
     * Where the bar is, in slots. It moves at 250 slots/s and is gently
     * pulled towards LAG behind the newest sample; it jumps only if it is
     * more than a second away (first data, browser tab asleep).
     */
    class Playhead {
        constructor() {
            this.reset();
        }

        reset() {
            this.pos = -1;
            this.newest = -1;
            this.newestAt = 0;
            this.last = 0;
        }

        /* A line arrived; newest = newest slot known. now in ms. */
        data(newest, now) {
            if (newest > this.newest) {
                this.newest = newest;
                this.newestAt = now;
            }
        }

        /* Position at time now (ms), or -1 before any data. */
        advance(now) {
            if (this.newest === -1)
                return -1;
            /* Without new data the target clock still runs: so does the bar. */
            const want = this.newest - LAG + (now - this.newestAt) * HZ / 1000;
            const dt = now - this.last;
            this.last = now;
            const err = want - (this.pos + dt * HZ / 1000);
            if (this.pos === -1 || Math.abs(err) > HZ)
                this.pos = want;
            else
                this.pos += dt * HZ / 1000 * (1 + Math.max(-0.2, Math.min(0.2, err * 0.002)));
            return this.pos;
        }
    }

    class EcgTrace {
        constructor(canvas) {
            this.canvas = canvas;
            this.ctx = canvas.getContext('2d');
            this.grid = document.createElement('canvas');
            this.buf = new EcgBuffer();
            this.head = new Playhead();
            this.hide = new Uint8Array(WINDOW);
            new ResizeObserver(() => this.resize()).observe(canvas);
            this.resize();
            const frame = (now) => { this.draw(now); requestAnimationFrame(frame); };
            requestAnimationFrame(frame);
        }

        push(m) {
            if (!this.buf.push(m))
                this.head.reset();
            this.head.data(this.buf.newest, performance.now());
        }

        resize() {
            const dpr = window.devicePixelRatio || 1;
            this.w = this.canvas.clientWidth;
            this.h = this.canvas.clientHeight;
            this.plotW = Math.max(1, this.w - LEFT);
            for (const c of [this.canvas, this.grid]) {
                c.width = Math.round(this.w * dpr);
                c.height = Math.round(this.h * dpr);
                c.getContext('2d').setTransform(dpr, 0, 0, dpr, 0, 0);
            }
            this.drawGrid();
        }

        x(s) { return LEFT + (s % WINDOW) / WINDOW * this.plotW; }
        y(mv) { return (MV_MAX - mv) / (MV_MAX - MV_MIN) * this.h; }

        /* Drawn once per size: 0.2 s x 0.1 mV faint, 1 s x 0.5 mV visible. */
        drawGrid() {
            const g = this.grid.getContext('2d');
            g.clearRect(0, 0, this.w, this.h);
            const line = (x0, y0, x1, y1, strong) => {
                g.strokeStyle = strong ? 'rgba(125,160,190,.20)' : 'rgba(125,160,190,.07)';
                g.beginPath(); g.moveTo(x0, y0); g.lineTo(x1, y1); g.stroke();
            };
            g.lineWidth = 1;
            for (let i = 0; i <= WINDOW_S * 5; i++) {
                const x = Math.round(LEFT + i / 5 / WINDOW_S * this.plotW) - 0.5;
                line(x, 0, x, this.h, i % 5 === 0);
            }
            g.font = '18px system-ui, sans-serif';
            g.fillStyle = '#93a1af';
            g.textAlign = 'right';
            g.textBaseline = 'middle';
            for (let i = Math.ceil(MV_MIN * 10); i <= MV_MAX * 10; i++) {
                const y = Math.round(this.y(i / 10)) + 0.5;
                line(LEFT, y, this.w, y, i % 5 === 0);
                if (i % 5 === 0)
                    g.fillText(`${(i / 10).toFixed(1)} mV`, LEFT - 8, y);
            }
        }

        draw(now) {
            const c = this.ctx;
            c.clearRect(0, 0, this.w, this.h);
            c.drawImage(this.grid, 0, 0, this.w, this.h);
            const pos = this.head.advance(now);
            if (pos < 0)
                return;
            const to = Math.floor(pos), from = Math.max(0, to - WINDOW + 1 + ERASE);

            /* Widen each cut around its middle. */
            const cuts = this.buf.cuts(from, to);
            const min = MIN_CUT_PX / this.plotW * WINDOW / 2;
            this.hide.fill(0);
            for (const [a, b] of cuts)
                for (let s = Math.max(from, Math.ceil((a + b) / 2 - min)); s <= Math.min(to, (a + b) / 2 + min); s++)
                    this.hide[s % WINDOW] = 1;

            c.beginPath();
            let pen = false;
            for (let s = from; s <= to; s++) {
                const uv = this.buf.at(s);
                if (s % WINDOW === 0)
                    pen = false;                   /* back to the left edge */
                if (Number.isNaN(uv) || this.hide[s % WINDOW]) {
                    pen = false;
                    continue;
                }
                const y = this.y(uv / 1000);
                if (pen) c.lineTo(this.x(s), y);
                else c.moveTo(this.x(s), y);
                pen = true;
            }
            c.strokeStyle = '#2ee59d';
            c.lineWidth = 2.5;
            c.lineJoin = 'round';
            c.stroke();

            c.fillStyle = '#ffb020';
            for (const [a, b] of cuts) {
                const w = Math.max(MIN_CUT_PX, (b - a) / WINDOW * this.plotW);
                const x0 = this.x((a + b) / 2) - w / 2, right = LEFT + this.plotW;
                const mark = (l, r) => {
                    l = Math.max(l, LEFT); r = Math.min(r, right);
                    if (r > l) c.fillRect(l, this.h - 8, r - l, 6);
                };
                mark(x0, x0 + w);
                mark(x0 - this.plotW, x0 + w - this.plotW);   /* the rest of a mark that */
                mark(x0 + this.plotW, x0 + w + this.plotW);   /* crosses the screen edge */
            }

            /* The bar, and a dot on the newest sample under it. */
            const x = this.x(pos), uv = this.buf.at(to);
            c.fillStyle = 'rgba(46,229,157,.35)';
            c.fillRect(x, 0, 2, this.h);
            if (!Number.isNaN(uv)) {
                c.fillStyle = '#d6ffee';
                c.beginPath();
                c.arc(x, this.y(uv / 1000), 4, 0, 2 * Math.PI);
                c.fill();
            }
        }
    }

    const api = { EcgBuffer, Playhead, EcgTrace, HZ, WINDOW, LAG };
    if (typeof module !== 'undefined')
        module.exports = api;
    else
        root.Ecg = api;
})(this);
