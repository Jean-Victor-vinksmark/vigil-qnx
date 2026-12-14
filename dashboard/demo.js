/*
 * demo.js — the dashboard as a web page anyone can open: index.html?demo
 *
 * There is no QNX target behind it. The stream comes from mock.js, in the
 * browser, and the buttons cause the faults that chaos.sh causes on the
 * real system. The bar at the bottom says so at all times: nothing on this
 * page is a measurement.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
'use strict';

(function () {
    const VIDEO = 'https://youtu.be/ON2o95Gel6g';
    const STORM = 50, STORM_MS = 100;      /* 50 kills, 10 per second */
    let mock = null;

    /* Takes the place of the link to bridge.js, with the same messages. */
    window.WebSocket = class {
        constructor() {
            setTimeout(() => {
                const emit = (line) => this.onmessage({ data: line });
                this.onopen();
                emit(JSON.stringify({ type: 'bridge', mode: 'mock', target: true,
                                      boot: Math.round(Date.now() / 1000 - 100), endpoint: null }));
                mock = Mock.createMock(emit, { scripted: false });
            }, 0);
        }
    };

    const style = document.createElement('style');
    style.textContent = `
      /* The dashboard fits the window: make it fit above the bar. */
      :root { --u:min((100vh - var(--bar, 64px)) / 1080, 100vw / 1920); }
      @media (max-width:1100px) { :root { --u:min((100vh - var(--bar, 64px)) / 1080, 100vw / 960); } }
      @media (max-width:640px) { :root { --u:.7px; } }
      #demo { display:flex; flex-wrap:wrap; align-items:center; gap:8px 12px; padding:10px 20px;
              background:#1b2531; border-top:2px solid var(--warn); font-size:15px; line-height:1.35; }
      #demo p { margin:0; flex:1 1 320px; }
      #demo a { color:var(--spo2); }
      #demo .buttons { display:flex; flex-wrap:wrap; gap:8px; }
      #demo button { font:600 15px system-ui, sans-serif; color:var(--text); background:#2a3746; cursor:pointer;
                     border:1px solid #42546a; border-radius:8px; padding:9px 14px; }
      #demo button:hover { background:#35465a; }
      #demo button:focus-visible { outline:3px solid var(--spo2); outline-offset:1px; }
      #demo button[aria-pressed=true] { background:var(--ai); color:#150a26; border-color:var(--ai); }
      #demo button:disabled { opacity:.55; cursor:default; }
      body.idle #demo, body.idle #demo * { cursor:auto; }
      @media (max-width:640px) { #demo { position:sticky; bottom:0; padding:8px 12px; } #demo button { font-size:13px; padding:7px 9px; }
        .vitals { gap:calc(12*var(--u)); } .vital + .vital { padding-left:calc(12*var(--u)); }
        #bp { font-size:calc(48*var(--u)); } #hr, #spo2 { font-size:calc(84*var(--u)); } }`;
    document.head.append(style);

    const bar = document.createElement('section');
    bar.id = 'demo';
    bar.setAttribute('aria-label', 'Simulated demo');
    bar.innerHTML = `
      <p><strong>Break it yourself.</strong> This page is a simulation in your browser: nothing here is measured.
         For the real run on QNX OS 8.0, <a href="${VIDEO}" target="_blank" rel="noopener">watch the video</a>.</p>
      <div class="buttons">
        <button type="button" data-do="kill">Kill the sensor driver</button>
        <button type="button" data-do="storm">Kill it ${STORM} times</button>
        <button type="button" data-do="crash">Crash the AI</button>
        <button type="button" data-do="hang">Freeze the AI</button>
        <button type="button" data-do="afib" aria-pressed="false">Atrial fibrillation</button>
        <button type="button" data-do="desat" aria-pressed="false">Low oxygen</button>
      </div>`;
    document.body.append(bar);
    new ResizeObserver(() => document.documentElement.style.setProperty('--bar', `${bar.offsetHeight}px`))
        .observe(bar);

    function toggle(button) {
        const on = button.getAttribute('aria-pressed') !== 'true';
        button.setAttribute('aria-pressed', String(on));
        return on;
    }

    const actions = {
        kill: () => mock.kill('sensor-rm'),
        storm(button) {
            let left = STORM;
            button.disabled = true;
            const timer = setInterval(() => {
                mock.kill('sensor-rm');
                if (--left === 0) { clearInterval(timer); button.disabled = false; }
            }, STORM_MS);
        },
        crash: () => mock.kill('anomaly'),
        /* guardian notices after 300 ms without a heartbeat. */
        hang: () => setTimeout(() => mock.hang('anomaly'), 300),
        afib: (button) => mock.setAfib(toggle(button)),
        desat: (button) => mock.setDesat(toggle(button)),
    };
    bar.addEventListener('click', (e) => {
        const button = e.target.closest('button');
        if (button && mock) actions[button.dataset.do](button);
    });
    /* A double click on the page means full screen: not on the buttons. */
    bar.addEventListener('dblclick', (e) => e.stopPropagation());
})();
