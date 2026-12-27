// freqWatch page logic, shared by every page that shows the live chart: this
// directory's index.html, and pages on other sites that load this file (and
// chartData.js) straight from the deployed copy, so changing the element ids
// or how initialize/updateFreqGraphImage are called breaks those pages (see
// README.md "ほかのページに埋め込む"). Such a page needs the elements looked up here (freqChart, current-users,
// freq-kyoto-placeholder, freq-tokyo-placeholder, errors-placeholder,
// freqgraph-image), the Chart.js libraries, and chartData.js loaded as a
// module. The chart fills the canvas's parent, so put the canvas alone in a
// box with a height and position: relative (index.html's #freqChart-box; any
// buttons go outside it). Then load this script and, once the DOM is ready,
// start it:
//
//   <script type="module" src="chartData.js"></script>
//   <script src="freqWatch.js"></script>
//   <script>
//   window.addEventListener('DOMContentLoaded', () => {
//       initialize('https://www2.zxvf.jp/freqWatch/d/');
//       updateFreqGraphImage();
//   });
//   </script>
//
// Start it from DOMContentLoaded, not straight away: chartData.js is a module,
// and modules run only after the page is parsed, after every classic script.
// This is a classic script so the page's onclick attributes can call it.

function setupChart(){
    const ctx = document.getElementById('freqChart').getContext('2d');
    const config = {
        type: 'line',
        data: {
            labels: [], // not in use
            datasets: [{
                label: 'Kyoto(60Hz)',
                data: [],
                borderColor: "rgb(0, 191, 255)",
                place_id: 'kyoto',
                yAxisID: 'y60'
            },{
                label: 'Tokyo(50Hz)',
                data: [],
                borderColor:'rgb(0, 204, 102)',
                place_id: 'tokyo',
                yAxisID: 'y50'
            }]
        },
        options :{
            // Fill the height the page gives the canvas's parent, instead of
            // a fixed 2:1 shape that leaves a gap below in a short, wide box.
            maintainAspectRatio: false,
            pointRadius: 1,
            scales: {
                x: {
                    type: 'realtime',
                    realtime:{
                        duration: 10*60*1000,
                        ttl: 30 * 60 * 1000
                    }
                },
                y60:{
                    backgroundColor: "rgb(230, 249, 255)",
                },
                y50:{
                    backgroundColor:'rgb(230, 255, 243)',
                }
            },
            interaction: {
                intersect: false
            },
            plugins: {
                tooltip: {
                    callbacks: {
                        label: (ctx) => ctx.dataset.label+ ": " + ctx.raw.y + "Hz",
                    },
                },
                legend: {
                    labels: {
                        usePointStyle: true,
                    }
                },
                zoom: {
                    pan: {
                        enabled: true,
                        mode: "x"
                    },
                    zoom: {
                            wheel: {
                            enabled: true,
                        },
                    pinch: {
                        enabled: true
                        },
                    mode: "x",
                    }
                },
            },
        }
    };

    const freqChart = new Chart(ctx, config);

    window.freqChartData = {
        "chart": freqChart,
        "config": config,
        "wsc":null,
    }
}

// loadDump fetches /dump for every place and merges it into the chart.
// With reset (page load, "re-init chart") each place starts from an empty
// dataset; without it (WebSocket reconnect) the fetched points are merged
// into what is already shown, which fills the gap left while disconnected
// without duplicating what the WebSocket already delivered (mergeDumpData
// keeps timestamps unique). WebSocket readings arriving while the fetch is
// in flight are fine either way: they go into the same array and the merge
// skips their timestamps.
//
// A 404 means the receiver has no data for that place yet (e.g. its sensor
// is not running); that is not an error, the place just stays hidden until
// its first reading arrives over the WebSocket.
function loadDump(target, reset){
    const freqChart = window.freqChartData.chart;
    const chartConfig = window.freqChartData.config;

    const dataLoader = (place) => {
        const dataset = chartConfig.data.datasets.find(it => it.place_id === place);
        if (dataset === undefined){
            console.log("cannot find starting place:"+place);
            return;
        }
        if (reset){
            dataset.data = [];
        }
        const data = dataset.data;
        const dumpUri = target + 'dump?place=' + place;

        fetch(dumpUri).then(response => {
            if (response.status === 404) {
                return []; // no data for this place yet
            }
            if (!response.ok) {
                throw new Error('Network response was not OK');
            }
            return response.json();
        }).then(dumpData => {
            console.log(dumpUri);
            if(!Array.isArray(dumpData)){
                return;
            }
            // The dataset may have been replaced by a "re-init chart"
            // while this fetch was in flight; drop the stale result.
            if (dataset.data !== data){
                return;
            }
            const added = mergeDumpData(data, dumpData);
            if (!reset){
                console.log("filled " + added + " points from dump place:" + place);
            }

            setDumpError(place, undefined);
            dataset.hidden = data.length === 0;
            freqChart.update('quiet');
        }).catch(reason => {
            console.log("Fetch error place:"+place+" "+reason);
            if (dataset.data !== data){
                return; // superseded by a later "re-init chart"
            }
            // Keep what is shown (live readings that arrived meanwhile, or
            // on a reconnect everything before the gap); the gap just stays.
            dataset.hidden = data.length === 0;
            freqChart.update('quiet');
            setDumpError(place, reason + " place:" + place);
        })
    };

    chartConfig.data.datasets.forEach(it => dataLoader(it.place_id));
}

// Per-place /dump load errors, shown together in errors-placeholder. A place's
// error stays until a later load of that place succeeds.
const dumpErrors = {};
function setDumpError(place, message){
    if (message === undefined){
        delete dumpErrors[place];
    } else {
        dumpErrors[place] = message;
    }
    const messages = Object.values(dumpErrors);
    document.getElementById('errors-placeholder').textContent =
        messages.length ? messages.join(' / ') : '---';
}

function beginChartDrawing(target){
    loadDump(target, true);
}

function getDataset(place){
    const chartConfig = window.freqChartData.config;
    return chartConfig.data.datasets.find(it => it.place_id === place);
}
const freqHistoryData = {};
// Tracks the newest epoch actually shown per place, so a redelivered or
// out-of-order (older) WS message doesn't clobber the "current value"
// display with stale data.
const freqLatestEpoch = {};

function formatFreqMsg(place,freq){
    let freqMsg =  freq.toFixed(4);
    if(place in freqHistoryData){
        const diff = freq - freqHistoryData[place];
        if (diff > 0){
            freqMsg += "(▲"+diff.toFixed(4)+")";
        }else if(diff < 0){
            freqMsg += "(▼"+(diff*-1).toFixed(4)+")";
        }else{
            freqMsg += "(no change)";
        }
    }
    freqHistoryData[place] = freq;
    freqMsg += "Hz";

    return freqMsg;
}

// Consecutive reconnect attempts without receiving data; see reconnectDelayMs.
let wsReconnectAttempt = 0;
// Set when a WebSocket connection closes (or fails to open); the next
// successful open re-reads /dump to fill the gap. See onopen.
let wsNeedsRefill = false;

function beginWebsocket(target){
    const wsUriBase = new URL(target);
    wsUriBase.protocol = wsUriBase.protocol === 'http:' ? 'ws:' : 'wss:';
    const wsUri = wsUriBase + 'ws';
    const wsc = new WebSocket(wsUri);
    const freqChart = window.freqChartData.chart;
    const textModMsg = document.getElementById('current-users');
    const textKyotoFreq = document.getElementById('freq-kyoto-placeholder');
    const textTokyoFreq = document.getElementById('freq-tokyo-placeholder');

    
    // After a disconnect, re-read /dump to fill the gap. (The initial
    // connection needs none: beginChartDrawing loads /dump at page load.)
    wsc.onopen = event => {
        if (wsNeedsRefill){
            wsNeedsRefill = false;
            loadDump(target, false);
        }
    };

    wsc.onmessage = event => {
        // Reset the backoff only once data actually flows, not on open:
        // a server that accepts and then closes right away must not put
        // us back into fast retries.
        wsReconnectAttempt = 0;
        const element = JSON.parse(event.data);
        const dataset = getDataset(element.p);
        if(dataset === undefined){
            console.log("unknown place:"+element.p);
            return;
        }
        upsertDataPoint(dataset.data, element.t, element.f);
        // A place with no data at load (404) starts hidden; show it as
        // soon as its readings arrive instead of waiting for a re-init.
        dataset.hidden = false;
        textModMsg.textContent = element.c + "users.";
        freqChart.update('quiet');

        // MQTT can redeliver (QoS1 at-least-once) or replay an older
        // buffered sample after a newer one already shown; only refresh
        // the "current value" display when this is genuinely the newest
        // reading seen for this place.
        if (!isNewestReading(freqLatestEpoch, element.p, element.t)){
            return;
        }

        switch(element.p){
            case "kyoto":
                textKyotoFreq.textContent = formatFreqMsg("kyoto",element.f);
                break;
            case "tokyo":
                textTokyoFreq.textContent = formatFreqMsg("tokyo",element.f);
                break;
            default:
                console.log("unknown place:"+element.p);
                break;
        }
    };

    wsc.onclose = event => {
        window.freqChartData.wsc = undefined;
        wsNeedsRefill = true;
        // Back off instead of reconnecting at once: while the receiver is
        // down every open page would otherwise retry in a tight loop.
        const delay = reconnectDelayMs(wsReconnectAttempt);
        wsReconnectAttempt++;
        console.log("websocket closed (code:" + event.code + "), reconnecting in " + delay + "ms");
        setTimeout(() => beginWebsocket(target), delay);
    };

    window.freqChartData.wsc = wsc;
}

// The receiver base URL /dump and /ws are read from; set by initialize().
let targetHost;

// initialize starts the page. target is the receiver base URL, ending in "/".
function initialize(target){
    targetHost = target;
    setupChart();
    beginChartDrawing(targetHost);
    beginWebsocket(targetHost);
}

function reInitChart(){
    beginChartDrawing(targetHost);
    resetZoon();
}

function resetZoon(){
    window.freqChartData?.chart?.resetZoom();
}

const freqGraphImage = document.getElementById("freqgraph-image")
function updateFreqGraphImage()
{
    if(freqGraphImage.complete) {
        const currentUrl = freqGraphImage.src;
        console.log("currentURL"+currentUrl);
        const baseUrl = currentUrl.split("?")[0];
        // Rounded down to the minute (as epoch seconds): everyone reloading
        // within the same minute asks for the same URL, so the CDN serves it
        // from its cache (the image is sent with s-maxage=60) instead of
        // every reload reaching the server. The image is redrawn only every
        // 10 minutes, so this delays a new one by under a minute.
        const minute = Math.floor(Date.now() / 60000) * 60;
        freqGraphImage.src = baseUrl + '?time=' + minute;
    }

    // reload interval: 5 mins
    setTimeout(updateFreqGraphImage, 1000 * 60 * 5);
}
