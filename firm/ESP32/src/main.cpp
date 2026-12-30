#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "AQM1602LCD.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <BootLog.h>
#include <EdgeWindower.h>
#include <MetricsServer.h>
#include <MqttUplink.h>
#include <Wifi.h>
#include <captures.h>

namespace {

constexpr const char *TAG = "main";

// MQTTの送信が順調だと確かめられない状態(PUBACKが来ない・つながらない)がこれだけ続いたら再起動する
constexpr uint32_t UNHEALTHY_RESTART_MS = 10 * 60 * 1000;

// エッジを取り出して区切る間隔。秒Nの区切りは、その後ろ0.22秒分のエッジが揃ったところで決まる
constexpr uint32_t POLL_MS = 50;

// EdgeWindowerに渡すtsの分解能。キャプチャの80MHzのままだと周波数の計算がuint64を溢れるので、
// 0.1µsに落とす(エッジの揺れは数µsあるので、分解能は足りる)
constexpr uint32_t WINDOW_TICK_HZ = 10000000;

// 実時刻 − 単調な時計 がこれ以上変わったら、時計を書き換えた(NTPの初回など)とみなして区切り直す。
// smooth_syncのadjtime()は1秒に最大15.6msしか動かさないので、それとは区別できる
constexpr int64_t CLOCK_JUMP_US = 200000;

// 最後のエッジからこれだけ空いたら、信号が無いとみなす
constexpr int64_t NO_SIGNAL_US = 1500000;

// 最後に値を出した秒からこれだけたったら、LCDと/metricsの値を消す
constexpr int64_t VALUE_STALE_SEC = 3;

// statusは実時刻の毎分23秒に送る(ESP8266ファームと同じ。pingの7秒・37秒と重ならない)
constexpr int64_t STATUS_INTERVAL_SEC = 60;
constexpr int64_t STATUS_PHASE_SEC = 23;

EdgeWindower *windower = nullptr;
uint32_t tsDivisor = 1;
int64_t lastValueSec = 0;
uint32_t noSignalSeconds = 0;

// 16文字にそろえて(足りなければ空白で埋めて)LCDの1行に書く
void printLine(int row, const char *text)
{
    char line[17];
    snprintf(line, sizeof(line), "%-16s", text);
    AQMI2CLCD.setLocate(0, row);
    AQMI2CLCD.print(line);
}

// LCDの2行目。通常はIPアドレス、MQTTが切れている間は送信待ちの件数
void showLinkState()
{
    char text[17];
    if (!wifiConnected())
    {
        snprintf(text, sizeof(text), "NO WIFI q=%u", (unsigned)mqttUplinkQueueLength());
    }
    else if (!mqttUplinkConnected())
    {
        snprintf(text, sizeof(text), "MQTT DOWN q=%u", (unsigned)mqttUplinkQueueLength());
    }
    else
    {
        wifiLocalIP(text, sizeof(text));
    }
    printLine(1, text);
}

// 各タスクのスタックの残りの最小値(バイト)。lwIPのタスク(tiT)はWireGuardの暗号処理も行うので見ておく
const char *const STACK_TASKS[] = {"tiT", "mqtt_task", "uplink", "main"};
const char *const STACK_KEYS[] = {"stit", "smqtt", "supl", "smain"};
constexpr size_t STACK_TASK_COUNT = sizeof(STACK_TASKS) / sizeof(STACK_TASKS[0]);

unsigned stackFree(const char *name)
{
    TaskHandle_t task = xTaskGetHandle(name);
    return task ? (unsigned)uxTaskGetStackHighWaterMark(task) : 0;
}

const char *resetReasonName(esp_reset_reason_t r)
{
    switch (r)
    {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "ext";
    case ESP_RST_SW: return "sw";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "unknown";
    }
}

// EdgeWindowerが1秒を決めた。tは区間[t-1, t]の終わりの実時刻
void onSecond(int64_t t, uint32_t freqX10000, void *)
{
    lastValueSec = t;
    metricsSetFreqX10000(freqX10000);
    // NTPに合う前の秒は実時刻が分からないので送らない(起動直後の数秒だけ)
    if (epochValid((time_t)t))
    {
        mqttUplinkPush(freqX10000, (time_t)t);
    }
    char text[17];
    snprintf(text, sizeof(text), "%lu.%04luHz", (unsigned long)(freqX10000 / 10000), (unsigned long)(freqX10000 % 10000));
    printLine(0, text);
    printf("%" PRId64 " %s q=%u%s\n", t, text, (unsigned)mqttUplinkQueueLength(), mqttUplinkConnected() ? "" : " (MQTT down)");
}

// statusトピックの中身。項目の意味はREADME.mdの「status・error」。ESP8266と同じ名前で意味が違う項目は作らない
void sendStatus(time_t now)
{
    const EdgeWindowStats &w = windower->stats();
    const CaptureStats c = captureStats();
    const SntpStats s = wifiSntpStats();
    const WifiDisconnectStats d = wifiDisconnectStats();
    const int64_t mono = esp_timer_get_time();
    const long long ntpAge = s.syncs ? (long long)((mono - s.lastSyncMonoUs) / 1000000) : -1;
    char json[768];
    int len = snprintf(json, sizeof(json),
                       "{\"t\":%lld,\"up\":%lld,\"esprst\":\"%s\",\"rssi\":%d,\"heap\":%lu,\"heapmin\":%lu,"
                       "\"edges\":%lu,\"rej\":%lu,\"segs\":%lu,\"eovf\":%lu,\"nosigs\":%lu,"
                       "\"wout\":%lu,\"wnob\":%lu,\"wseg\":%lu,\"wtail\":%lu,\"whead\":%lu,\"wedge\":%lu,"
                       "\"wfitd\":%lu,\"wfitx\":%lu,\"witpx\":%lu,\"woffr\":%lu,\"wtrim\":%lu,\"wrst\":%lu,"
                       "\"ntpsyn\":%lu,\"ntpa\":%lld,\"ntpofs\":%lld,\"ntppend\":%lld,\"ntpsv\":%d,\"ntpip\":\"%s\",\"mq\":%u,\"wcon\":%lu,\"wdisn\":%lu,\"wdisr\":%d,\"wdist\":%lld",
                       (long long)now, (long long)(mono / 1000000), resetReasonName(esp_reset_reason()), wifiRssi(),
                       (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size(),
                       (unsigned long)c.accepted, (unsigned long)c.rejected, (unsigned long)c.segments,
                       (unsigned long)c.overflow, (unsigned long)noSignalSeconds,
                       (unsigned long)w.emitted, (unsigned long)w.noBoundary, (unsigned long)w.segBreak,
                       (unsigned long)w.tailDrop, (unsigned long)w.segHead, (unsigned long)w.badEdge,
                       (unsigned long)w.fitDropped, (unsigned long)w.fitFallback, (unsigned long)w.interpFallback,
                       (unsigned long)w.offsetReset, (unsigned long)w.trimmed, (unsigned long)w.restarts,
                       (unsigned long)s.syncs, ntpAge, (long long)s.lastDeltaUs, (long long)s.pendingUs,
                       s.lastServer, s.lastServerIp,
                       (unsigned)mqttUplinkQueueLength(), (unsigned long)wifiGotIpCount(),
                       (unsigned long)d.count, d.reason, (long long)d.epoch);
    for (size_t i = 0; i < STACK_TASK_COUNT && len > 0 && (size_t)len < sizeof(json); i++)
    {
        len += snprintf(json + len, sizeof(json) - len, ",\"%s\":%u", STACK_KEYS[i], stackFree(STACK_TASKS[i]));
    }
    if (len <= 0 || (size_t)len >= sizeof(json) - 1)
    {
        ESP_LOGW(TAG, "status payload too long");
        return;
    }
    json[len++] = '}';
    json[len] = '\0';
    mqttUplinkPushStatus(json);
    printf("status %s\n", json);
    // 再起動の前の様子が分かるように、前の回のログ(BootLog)に毎分の短い記録を残す
    bootLogMark("M %lld up=%lld q=%u wcon=%lu wdisn=%lu rssi=%d heap=%lu", (long long)now, (long long)(mono / 1000000),
                (unsigned)mqttUplinkQueueLength(), (unsigned long)wifiGotIpCount(), (unsigned long)d.count, wifiRssi(),
                (unsigned long)esp_get_free_heap_size());
}

// 実時刻の秒が変わるたびに1回
void onTick(time_t now)
{
    static int64_t lastStatusSlot = -1;
    const CaptureStats c = captureStats();
    const int64_t mono = esp_timer_get_time();
    const bool noSignal = !c.haveEdge || mono - c.lastEdgeUs > NO_SIGNAL_US;
    if (noSignal)
    {
        noSignalSeconds++;
        metricsSetFreqX10000(0);
        printLine(0, "NO SIGNAL");
        if (epochValid(now))
        {
            char json[96];
            snprintf(json, sizeof(json), "{\"t\":%lld,\"type\":\"no_zerocross_signal\",\"detail\":0}", (long long)now);
            mqttUplinkPushError(json);
        }
    }
    else if ((int64_t)now - lastValueSec > VALUE_STALE_SEC)
    {
        // エッジは来ているが、値を出せない秒が続いている(起動直後・区切りのずれが続く)
        metricsSetFreqX10000(0);
        printLine(0, "NO VALUE");
    }
    showLinkState();

    // 前の回のログがあれば、時刻が合ってから1回だけ送る(各部分の1行目に、この回の起動の時刻とリセットの理由を付ける)
    static bool bootlogPushed = false;
    if (!bootlogPushed && epochValid(now))
    {
        bootlogPushed = true;
        size_t len;
        const char *log = bootLogPrevious(&len);
        if (len > 0)
        {
            char header[96];
            snprintf(header, sizeof(header), "boot=%lld esprst=%s sent=%lld",
                     (long long)now - (long long)(esp_timer_get_time() / 1000000), resetReasonName(esp_reset_reason()),
                     (long long)now);
            mqttUplinkPushBootlog(header, log, len);
        }
    }

    // Wi-Fiが切れていたら、つなぎ直した後でerrorトピックに1回送る(UARTを見ていなくても理由が分かるように)
    static uint32_t reportedDisconnects = 0;
    if (epochValid(now) && wifiConnected())
    {
        const WifiDisconnectStats d = wifiDisconnectStats();
        if (d.count != reportedDisconnects)
        {
            reportedDisconnects = d.count;
            char json[128];
            snprintf(json, sizeof(json), "{\"t\":%lld,\"type\":\"wifi_disconnect\",\"detail\":%d,\"at\":%lld,\"n\":%lu}",
                     (long long)now, d.reason, (long long)d.epoch, (unsigned long)d.count);
            mqttUplinkPushError(json);
            printf("error %s\n", json);
        }
    }

    if (epochValid(now))
    {
        const int64_t slot = ((int64_t)now - STATUS_PHASE_SEC) / STATUS_INTERVAL_SEC;
        if (slot != lastStatusSlot) // NTPに合った最初の秒にも1回送る
        {
            lastStatusSlot = slot;
            sendStatus(now);
        }
    }

    if (now % 60 == 0)
    {
        printf("stack free min:");
        for (const char *name : STACK_TASKS)
        {
            printf(" %s=%u", name, stackFree(name));
        }
        const EdgeWindowStats &w = windower->stats();
        printf(" | edges=%lu rej=%lu segs=%lu wout=%lu wfitd=%lu wfitx=%lu wedge=%lu\n", (unsigned long)c.accepted,
               (unsigned long)c.rejected, (unsigned long)c.segments, (unsigned long)w.emitted,
               (unsigned long)w.fitDropped, (unsigned long)w.fitFallback, (unsigned long)w.badEdge);
    }

    if (mqttUplinkUnhealthyMs() >= UNHEALTHY_RESTART_MS)
    {
        // 再接続の処理で戻らないまま送れない状態が続いたら、再起動して復旧を試みる
        ESP_LOGE(TAG, "MQTT unhealthy for too long. restarting");
        esp_restart();
    }
}

} // namespace

extern "C" void app_main(void)
{
    bootLogStart(); // ESP_LOGより先に
    AQMI2CLCD.setup();
    printLine(0, "starting");

    // 再起動(パニック・esp_restart())をまたいで引き継いだ時刻は捨てて、電源を入れたときと同じにする。
    // 再起動の間はRTCの内部のRC発振器(誤差約1%)で数えるので、12/29は75分動いた後に38秒遅れて起動し、
    // 時刻を正しいとみなして値を送り始め、最初の時刻合わせもadjtime()で40分かけて戻していた。
    // 1970年にしておけば、時刻が合うまで値を送らず、最初の時刻合わせで時刻を書き換える
    const struct timeval epochZero = {};
    settimeofday(&epochZero, nullptr);

    wifiStart();
    mqttUplinkStart();
    metricsServerStart();
    ESP_ERROR_CHECK(setupCapture());
    tsDivisor = captureTickHz() / WINDOW_TICK_HZ;
    if (tsDivisor == 0 || captureTickHz() % WINDOW_TICK_HZ != 0)
    {
        ESP_LOGE(TAG, "capture clock %lu Hz is not a multiple of %lu Hz", (unsigned long)captureTickHz(),
                 (unsigned long)WINDOW_TICK_HZ);
        abort();
    }
    static EdgeWindower w(WINDOW_TICK_HZ); // 約9KBあるのでスタックに置かない
    windower = &w;

    bool haveOff = false;
    int64_t lastOff = 0;
    time_t lastTickSec = 0;
    static CaptureEdge edges[32];
    while (true)
    {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));

        size_t n;
        while ((n = captureTakeEdges(edges, sizeof(edges) / sizeof(edges[0]))) > 0)
        {
            for (size_t i = 0; i < n; i++)
            {
                windower->add(edges[i].seg, edges[i].n, edges[i].ts / tsDivisor, edges[i].arrivalUs);
            }
        }

        struct timeval tv;
        gettimeofday(&tv, nullptr);
        const int64_t mono = esp_timer_get_time();
        const int64_t realNow = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        const int64_t off = realNow - mono;
        if (haveOff && (off - lastOff > CLOCK_JUMP_US || lastOff - off > CLOCK_JUMP_US))
        {
            ESP_LOGI(TAG, "clock jumped by %lld us, restarting the 1-second windows", (long long)(off - lastOff));
            windower->restart();
        }
        haveOff = true;
        lastOff = off;
        windower->emit(off, realNow, onSecond, nullptr);

        if (tv.tv_sec != lastTickSec)
        {
            lastTickSec = tv.tv_sec;
            onTick(tv.tv_sec);
        }
    }
}
