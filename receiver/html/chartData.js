// Pure, DOM-free helpers shared between index.html (loaded as an ES module,
// see the window.* assignments below for use from the classic <script>
// elsewhere on the page) and the Node-based unit tests in chartData.test.mjs.
//
// MQTT delivery to the receiver isn't guaranteed to be monotonic or
// duplicate-free per place: QoS1 is "at-least-once" (the same reading can be
// redelivered), and a sensor replaying buffered samples after a reconnect
// can send older timestamps after newer ones already displayed. These
// helpers keep chart data sorted/de-duplicated by timestamp and keep the
// "current value" display from being clobbered by a stale redelivery.

// upsertDataPoint inserts {x,y} into dataset (an array of {x:Date,y:number}
// kept in ascending x order), de-duplicating repeated timestamps in place.
export function upsertDataPoint(dataset, epochSec, freq) {
    const xTime = 1000 * epochSec;
    const point = { x: new Date(xTime), y: freq };

    const last = dataset[dataset.length - 1];
    if (!last || xTime > last.x.getTime()) {
        dataset.push(point);
        return;
    }

    // Slow path: out-of-order or duplicate timestamp. Scan from the end,
    // since these are almost always recent relative to the whole dataset.
    for (let i = dataset.length - 1; i >= 0; i--) {
        const t = dataset[i].x.getTime();
        if (t === xTime) {
            dataset[i] = point; // duplicate timestamp: latest value wins
            return;
        }
        if (t < xTime) {
            dataset.splice(i + 1, 0, point);
            return;
        }
    }
    dataset.unshift(point);
}

// isNewestReading reports whether epochSec is newer than the latest epoch
// already recorded for place in latestEpochByPlace, and if so, records it.
// Pass the same object across calls (e.g. shared per-page state) to track
// the latest-seen epoch independently per place.
export function isNewestReading(latestEpochByPlace, place, epochSec) {
    const latest = latestEpochByPlace[place];
    if (latest !== undefined && epochSec <= latest) {
        return false;
    }
    latestEpochByPlace[place] = epochSec;
    return true;
}

// mergeDumpData merges /dump output (an array of {t: epochSec, f: freq} in
// any order, possibly with repeated t) into dataset (ascending, unique x,
// as maintained by upsertDataPoint), in place, and returns how many points
// were added. A timestamp already in dataset is left as is, so re-reading
// /dump after a reconnect only fills the gap and never duplicates what the
// WebSocket already delivered. One sort plus a linear merge, rather than an
// upsertDataPoint per point, since a dump can be thousands of points that
// mostly overlap the dataset.
export function mergeDumpData(dataset, dump) {
    const incoming = dump
        .map(d => ({ x: new Date(1000 * d.t), y: d.f }))
        .sort((a, b) => a.x.getTime() - b.x.getTime());

    const merged = [];
    let i = 0;
    let added = 0;
    const lastX = () => (merged.length ? merged[merged.length - 1].x.getTime() : -Infinity);
    for (const p of incoming) {
        const xp = p.x.getTime();
        while (i < dataset.length && dataset[i].x.getTime() <= xp) {
            merged.push(dataset[i++]);
        }
        if (xp === lastX()) {
            continue; // already in dataset, or repeated within the dump
        }
        merged.push(p);
        added++;
    }
    while (i < dataset.length) {
        merged.push(dataset[i++]);
    }
    if (added > 0) {
        dataset.splice(0, dataset.length, ...merged);
    }
    return added;
}

// reconnectDelayMs returns how long to wait before WebSocket reconnect
// attempt number `attempt` (0 for the first retry after a disconnect).
// The wait doubles per attempt from RECONNECT_BASE_MS up to RECONNECT_MAX_MS,
// and is drawn at random from [half, full] of that, so browsers that all
// lost the connection at the same moment (e.g. a receiver restart) don't
// come back in lockstep. `random` is injectable for tests (Math.random-like).
export const RECONNECT_BASE_MS = 1000;
export const RECONNECT_MAX_MS = 30000;
export function reconnectDelayMs(attempt, random = Math.random) {
    const n = Math.max(0, Math.floor(attempt));
    // Cap the exponent too, so a huge attempt count can't overflow to Infinity.
    const ceiling = Math.min(RECONNECT_MAX_MS, RECONNECT_BASE_MS * 2 ** Math.min(n, 30));
    return Math.round(ceiling / 2 + (ceiling / 2) * random());
}

if (typeof window !== 'undefined') {
    window.upsertDataPoint = upsertDataPoint;
    window.isNewestReading = isNewestReading;
    window.reconnectDelayMs = reconnectDelayMs;
    window.mergeDumpData = mergeDumpData;
}
