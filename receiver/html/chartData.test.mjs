// Run with: node --test html/chartData.test.mjs html/index.test.mjs
// No dependencies beyond Node's built-in test runner (Node 18+).
import test from 'node:test';
import assert from 'node:assert/strict';
import {
    upsertDataPoint, isNewestReading, mergeDumpData,
    reconnectDelayMs, RECONNECT_BASE_MS, RECONNECT_MAX_MS,
} from './chartData.js';

function point(epochSec, freq) {
    return { x: new Date(1000 * epochSec), y: freq };
}

function xs(dataset) {
    return dataset.map(p => p.x.getTime() / 1000);
}

test('upsertDataPoint: empty dataset', () => {
    const data = [];
    upsertDataPoint(data, 100, 50.1);
    assert.deepEqual(data, [point(100, 50.1)]);
});

test('upsertDataPoint: strictly increasing timestamps append in order', () => {
    const data = [];
    upsertDataPoint(data, 100, 50.1);
    upsertDataPoint(data, 101, 50.2);
    upsertDataPoint(data, 102, 50.3);
    assert.deepEqual(xs(data), [100, 101, 102]);
    assert.deepEqual(data[2], point(102, 50.3));
});

test('upsertDataPoint: exact duplicate timestamp/value does not grow the array', () => {
    const data = [];
    upsertDataPoint(data, 100, 50.1);
    upsertDataPoint(data, 100, 50.1);
    assert.equal(data.length, 1);
    assert.deepEqual(data[0], point(100, 50.1));
});

test('upsertDataPoint: duplicate timestamp with a different value overwrites (latest wins)', () => {
    const data = [];
    upsertDataPoint(data, 100, 50.1);
    upsertDataPoint(data, 100, 50.9);
    assert.equal(data.length, 1);
    assert.deepEqual(data[0], point(100, 50.9));
});

test('upsertDataPoint: out-of-order older timestamp is inserted in sorted position', () => {
    const data = [];
    upsertDataPoint(data, 100, 50.1);
    upsertDataPoint(data, 102, 50.3);
    upsertDataPoint(data, 101, 50.2); // arrives late, between the two above
    assert.deepEqual(xs(data), [100, 101, 102]);
    assert.deepEqual(data[1], point(101, 50.2));
});

test('upsertDataPoint: timestamp older than everything is inserted at the front', () => {
    const data = [];
    upsertDataPoint(data, 101, 50.2);
    upsertDataPoint(data, 102, 50.3);
    upsertDataPoint(data, 100, 50.1); // older than both
    assert.deepEqual(xs(data), [100, 101, 102]);
});

test('upsertDataPoint: fully unsorted input ends up sorted and de-duplicated', () => {
    const data = [];
    const input = [
        [103, 50.4],
        [100, 50.1],
        [102, 50.3],
        [101, 50.2],
        [102, 99.9], // duplicate of an earlier one, different value
    ];
    for (const [t, f] of input) {
        upsertDataPoint(data, t, f);
    }
    assert.deepEqual(xs(data), [100, 101, 102, 103]);
    assert.deepEqual(data[2], point(102, 99.9)); // latest write for t=102 wins
});

test('isNewestReading: first reading for a place is newest', () => {
    const latest = {};
    assert.equal(isNewestReading(latest, 'kyoto', 100), true);
    assert.equal(latest.kyoto, 100);
});

test('isNewestReading: strictly newer reading is newest', () => {
    const latest = { kyoto: 100 };
    assert.equal(isNewestReading(latest, 'kyoto', 101), true);
    assert.equal(latest.kyoto, 101);
});

test('isNewestReading: equal or older reading is rejected and does not overwrite', () => {
    const latest = { kyoto: 100 };
    assert.equal(isNewestReading(latest, 'kyoto', 100), false);
    assert.equal(isNewestReading(latest, 'kyoto', 99), false);
    assert.equal(latest.kyoto, 100);
});

test('isNewestReading: tracks each place independently', () => {
    const latest = {};
    assert.equal(isNewestReading(latest, 'kyoto', 100), true);
    assert.equal(isNewestReading(latest, 'tokyo', 50), true);
    assert.equal(isNewestReading(latest, 'tokyo', 60), true);
    assert.equal(isNewestReading(latest, 'kyoto', 90), false);
    assert.deepEqual(latest, { kyoto: 100, tokyo: 60 });
});

test('reconnectDelayMs: first retry waits between half and full base', () => {
    assert.equal(reconnectDelayMs(0, () => 0), RECONNECT_BASE_MS / 2);
    assert.equal(reconnectDelayMs(0, () => 1), RECONNECT_BASE_MS);
});

test('reconnectDelayMs: doubles per attempt', () => {
    const upper = [0, 1, 2, 3, 4].map(a => reconnectDelayMs(a, () => 1));
    assert.deepEqual(upper, [1000, 2000, 4000, 8000, 16000]);
});

test('reconnectDelayMs: capped at RECONNECT_MAX_MS, even for huge attempt counts', () => {
    for (const a of [5, 6, 10, 100, 1e6]) {
        assert.equal(reconnectDelayMs(a, () => 1), RECONNECT_MAX_MS);
        assert.equal(reconnectDelayMs(a, () => 0), RECONNECT_MAX_MS / 2);
    }
});

test('reconnectDelayMs: default random stays within [half, full]', () => {
    for (let i = 0; i < 1000; i++) {
        const d = reconnectDelayMs(3);
        assert.ok(d >= 4000 && d <= 8000, `delay ${d} out of range`);
    }
});

// /dump returns arrival order, newest first.
function dumpOf(...pairs) {
    return pairs.map(([t, f]) => ({ t, f }));
}

test('mergeDumpData: into empty dataset sorts and de-duplicates', () => {
    const data = [];
    const added = mergeDumpData(data, dumpOf([103, 50.3], [101, 50.1], [102, 50.2], [101, 50.1], [100, 50.0]));
    assert.equal(added, 4);
    assert.deepEqual(xs(data), [100, 101, 102, 103]);
    assert.deepEqual(data[1], point(101, 50.1));
});

test('mergeDumpData: reconnect gap is filled without duplicating WS points', () => {
    // WS delivered 100-102, disconnect, reconnected and delivered 110-111;
    // /dump re-read holds 95-111.
    const data = [];
    for (const t of [100, 101, 102, 110, 111]) upsertDataPoint(data, t, t / 2);
    const before = data.slice();
    const dump = [];
    for (let t = 111; t >= 95; t--) dump.push({ t, f: t / 2 });
    const added = mergeDumpData(data, dump);
    assert.equal(added, 12); // 95-99 and 103-109
    const want = [];
    for (let t = 95; t <= 111; t++) want.push(t);
    assert.deepEqual(xs(data), want);
    // points already shown are kept as the same objects
    for (const p of before) assert.ok(data.includes(p));
});

test('mergeDumpData: existing value wins on equal timestamp', () => {
    const data = [point(100, 50.0)];
    assert.equal(mergeDumpData(data, dumpOf([100, 59.9])), 0);
    assert.deepEqual(data, [point(100, 50.0)]);
});

test('mergeDumpData: merging the same dump twice adds nothing the second time', () => {
    const data = [];
    const dump = dumpOf([102, 1], [100, 1], [101, 1]);
    assert.equal(mergeDumpData(data, dump), 3);
    assert.equal(mergeDumpData(data, dump), 0);
    assert.deepEqual(xs(data), [100, 101, 102]);
});

test('mergeDumpData: keeps the array identity and later upserts still work', () => {
    const data = [point(105, 1)];
    const ref = data;
    mergeDumpData(data, dumpOf([104, 1], [106, 1]));
    assert.equal(data, ref);
    upsertDataPoint(data, 107, 1);
    upsertDataPoint(data, 106, 2);
    assert.deepEqual(xs(data), [104, 105, 106, 107]);
});

test('mergeDumpData: empty dump is a no-op', () => {
    const data = [point(100, 1)];
    assert.equal(mergeDumpData(data, []), 0);
    assert.deepEqual(xs(data), [100]);
});
