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

if (typeof window !== 'undefined') {
    window.upsertDataPoint = upsertDataPoint;
    window.isNewestReading = isNewestReading;
}
