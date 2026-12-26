// Run with: node --test html/chartData.test.mjs html/index.test.mjs
// Runs the page logic (freqWatch.js) in a vm context with stub DOM / Chart /
// WebSocket / fetch / setTimeout, to cover the wiring between the WebSocket,
// /dump loading and the chartData.js helpers, which chartData.test.mjs (pure
// functions only) can't see. The tests call its functions step by step
// instead of initialize().
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';
import * as chartData from './chartData.js';

const pageScript = fs.readFileSync(new URL('./freqWatch.js', import.meta.url), 'utf8');
const html = fs.readFileSync(new URL('./index.html', import.meta.url), 'utf8');

function loadPage({ now = () => Date.now() } = {}) {
    const elements = {};
    const sockets = [];
    const fetches = [];
    const timers = [];
    class FakeWebSocket {
        constructor(url) { this.url = url; sockets.push(this); }
    }
    const ctx = {
        console: { log() {} },
        URL, JSON, Error,
        document: {
            getElementById: id => (elements[id] ??= { textContent: '---' }),
        },
        WebSocket: FakeWebSocket,
        setTimeout: (fn, delay) => { timers.push({ fn, delay }); },
        fetch: uri => new Promise((resolve, reject) => fetches.push({ uri, resolve, reject })),
        ...chartData,
        Date: { now },
        window: {},
    };
    ctx.window.freqChartData = {
        chart: { update() {} },
        config: { data: { datasets: [
            { place_id: 'kyoto', data: [] },
            { place_id: 'tokyo', data: [] },
        ] } },
    };
    vm.createContext(ctx);
    vm.runInContext(pageScript + '\n;globalThis.__page = { beginChartDrawing, beginWebsocket, updateFreqGraphImage };', ctx);

    const target = 'http://x/';
    const page = {
        elements, sockets, fetches, timers,
        dataset: place => ctx.window.freqChartData.config.data.datasets.find(d => d.place_id === place),
        times: place => Array.from(page.dataset(place).data, p => p.x.getTime() / 1000),
        errorText: () => elements['errors-placeholder']?.textContent ?? '---',
        loadDump: () => ctx.__page.beginChartDrawing(target),
        connect: () => ctx.__page.beginWebsocket(target),
        get ws() { return sockets.at(-1); },
        updateFreqGraphImage: () => ctx.__page.updateFreqGraphImage(),
        send(place, t, f = 60) {
            page.ws.onmessage({ data: JSON.stringify({ p: place, t, f, c: 1 }) });
        },
        // Answer every pending fetch: dump(place) returns {status, body}.
        async answerFetches(dump) {
            while (fetches.length) {
                const { uri, resolve, reject } = fetches.shift();
                const place = new URL(uri).searchParams.get('place');
                const r = dump(place);
                if (r === 'network-error') {
                    reject(new TypeError('Failed to fetch'));
                } else {
                    resolve({ ok: r.status === 200, status: r.status, json: async () => r.body });
                }
            }
            for (let i = 0; i < 5; i++) await new Promise(r => setImmediate(r));
        },
        reconnect() {
            page.ws.onclose({ code: 1006 });
            timers.shift().fn();
            page.ws.onopen({});
        },
    };
    return page;
}

const dumpOf = ts => ({ status: 200, body: ts.slice().reverse().map(t => ({ t, f: 60 })) });
const notFound = { status: 404, body: null };

test('page: reconnect re-reads /dump and fills the gap without duplicates', async () => {
    const page = loadPage();
    page.loadDump();
    page.connect();
    page.ws.onopen({});
    page.send('kyoto', 103); // arrives before the initial dump answer
    await page.answerFetches(p => p === 'kyoto' ? dumpOf([100, 101, 102]) : notFound);
    assert.deepEqual(page.times('kyoto'), [100, 101, 102, 103]);

    page.reconnect();
    page.send('kyoto', 110);
    await page.answerFetches(p => p === 'kyoto' ? dumpOf([100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110]) : notFound);
    assert.deepEqual(page.times('kyoto'), [100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110]);
});

test('page: reconnect backs off', () => {
    const page = loadPage();
    page.connect();
    for (let i = 0; i < 3; i++) page.ws.onclose({ code: 1006 }), page.timers.at(-1).fn();
    const delays = page.timers.map(t => t.delay);
    assert.ok(delays[0] >= 500 && delays[0] <= 1000, `first delay ${delays[0]}`);
    assert.ok(delays[2] >= 2000 && delays[2] <= 4000, `third delay ${delays[2]}`);
});

test('page: a place with no data yet (404) is not reported as an error', async () => {
    const page = loadPage();
    page.loadDump();
    await page.answerFetches(p => p === 'kyoto' ? dumpOf([100]) : notFound);
    assert.equal(page.errorText(), '---');
});

test('page: a place empty at load is shown once live data arrives', async () => {
    const page = loadPage();
    page.loadDump();
    page.connect();
    page.ws.onopen({});
    await page.answerFetches(p => p === 'kyoto' ? dumpOf([100]) : notFound);
    assert.equal(page.dataset('tokyo').hidden, true);

    page.send('tokyo', 200, 50);
    assert.equal(page.dataset('tokyo').hidden, false);
    assert.deepEqual(page.times('tokyo'), [200]);
});

test('page: a dump error is cleared once that place loads', async () => {
    const page = loadPage();
    page.loadDump();
    page.connect();
    page.ws.onopen({});
    await page.answerFetches(p => p === 'kyoto' ? 'network-error' : dumpOf([100]));
    assert.match(page.errorText(), /kyoto/);

    page.reconnect();
    await page.answerFetches(() => dumpOf([100, 101]));
    assert.equal(page.errorText(), '---');
});

test('page: clearing one place keeps the other place error', async () => {
    const page = loadPage();
    page.loadDump();
    page.connect();
    page.ws.onopen({});
    await page.answerFetches(() => 'network-error');
    assert.match(page.errorText(), /kyoto/);
    assert.match(page.errorText(), /tokyo/);

    page.reconnect();
    await page.answerFetches(p => p === 'kyoto' ? dumpOf([100]) : 'network-error');
    assert.doesNotMatch(page.errorText(), /kyoto/);
    assert.match(page.errorText(), /tokyo/);
});

test('page: the graph image URL changes once a minute, not on every reload', () => {
    let now = Date.UTC(2026, 11, 27, 1, 2, 3, 456);
    const page = loadPage({ now: () => now });
    const img = page.elements['freqgraph-image'];
    img.complete = true;
    img.src = 'https://example/freqgraph.png';

    page.updateFreqGraphImage();
    const first = img.src;
    assert.equal(first, 'https://example/freqgraph.png?time=' + Date.UTC(2026, 11, 27, 1, 2) / 1000);
    assert.equal(page.timers.at(-1).delay, 5 * 60 * 1000);

    now += 30 * 1000; // same minute: same URL, so the CDN can answer it
    page.updateFreqGraphImage();
    assert.equal(img.src, first);

    now += 60 * 1000;
    page.updateFreqGraphImage();
    assert.equal(img.src, 'https://example/freqgraph.png?time=' + Date.UTC(2026, 11, 27, 1, 3) / 1000);
});

test('index.html: loads chartData.js, then freqWatch.js, and starts after DOMContentLoaded', () => {
    const scripts = Array.from(html.matchAll(/<script([^>]*)>([\s\S]*?)<\/script>/g), m => ({ attrs: m[1], body: m[2] }));
    const chartData = scripts.findIndex(s => /type="module"/.test(s.attrs) && /src="chartData\.js"/.test(s.attrs));
    const page = scripts.findIndex(s => /src="freqWatch\.js"/.test(s.attrs));
    const start = scripts.findIndex(s => s.attrs === '' && /initialize\(/.test(s.body));
    assert.ok(chartData >= 0 && chartData < page && page < start, `script order: ${chartData}, ${page}, ${start}`);
    // chartData.js is a module and runs after every classic script, so
    // starting straight away would call its helpers before they exist.
    assert.match(scripts[start].body, /addEventListener\('DOMContentLoaded'/);
});
