#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "AQM1602LCD.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <MetricsServer.h>
#include <MqttUplink.h>
#include <Wifi.h>
#include <captures.h>

namespace {

constexpr const char *TAG = "main";

// MQTTの送信が順調だと確かめられない状態(PUBACKが来ない・つながらない)がこれだけ続いたら再起動する
constexpr uint32_t UNHEALTHY_RESTART_MS = 10 * 60 * 1000;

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

// 各タスクのスタックの残りの最小値(バイト)を出す。lwIPのタスクはWireGuardの暗号処理も行うので見ておく
void logStackHighWaterMarks()
{
    const char *names[] = {"tiT", "mqtt_task", "uplink", "main"}; // tiTはlwIPのタスク
    char buf[128];
    size_t pos = snprintf(buf, sizeof(buf), "stack free min:");
    for (const char *name : names)
    {
        TaskHandle_t task = xTaskGetHandle(name);
        if (task && pos < sizeof(buf))
        {
            pos += snprintf(buf + pos, sizeof(buf) - pos, " %s=%u", name, (unsigned)uxTaskGetStackHighWaterMark(task));
        }
    }
    ESP_LOGI(TAG, "%s", buf);
}

// 1秒ぶんの測定を締める。nowは今始まった実時刻の秒で、締めた区間は[now-1, now]
void closeSecond(time_t now, bool valid, uint32_t freqX10000)
{
    char text[17];
    metricsSetFreqX10000(valid ? freqX10000 : 0);
    if (valid)
    {
        // NTPに合う前の秒は実時刻が分からないので送らない(起動直後の数秒だけ)
        if (epochValid(now))
        {
            mqttUplinkPush(freqX10000, now);
        }
        snprintf(text, sizeof(text), "%lu.%04luHz",
                 (unsigned long)(freqX10000 / 10000), (unsigned long)(freqX10000 % 10000));
    }
    else
    {
        // 範囲内のパルスが1つも無かった。値を作らず、この秒は送らない
        strcpy(text, "NO SIGNAL");
    }
    printLine(0, text);
    showLinkState();

    printf("%ld %s q=%u%s\n", (long)now, text, (unsigned)mqttUplinkQueueLength(),
           mqttUplinkConnected() ? "" : " (MQTT down)");
}

} // namespace

extern "C" void app_main(void)
{
    AQMI2CLCD.setup();
    printLine(0, "starting");

    wifiStart();
    mqttUplinkStart();
    metricsServerStart();
    ESP_ERROR_CHECK(setupCapture());

    // 実時刻の秒が変わるたびに、その直前の1秒を締める(payloadのt=Nが区間[N-1, N]を指すように、
    // 区切りを実時刻の秒に揃える)
    time_t lastSec = 0;
    while (true)
    {
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        vTaskDelay(pdMS_TO_TICKS((1000000 - tv.tv_usec) / 1000 + 1)); // 次の秒の変わり目の直後まで待つ

        const time_t now = time(nullptr);
        if (now == lastSec)
        {
            continue;
        }
        uint32_t freqX10000 = 0;
        const bool valid = takeCapturedFreqX10000(&freqX10000);
        // 起動直後・NTPで時計が跳んだとき・1秒以上遅れたときは、締める区間が1秒ちょうどにならないので捨てる
        const bool contiguous = (lastSec != 0 && now == lastSec + 1);
        lastSec = now;
        if (contiguous)
        {
            closeSecond(now, valid, freqX10000);
        }

        if (now % 60 == 0)
        {
            logStackHighWaterMarks();
        }

        if (mqttUplinkUnhealthyMs() >= UNHEALTHY_RESTART_MS)
        {
            // 再接続の処理で戻らないまま送れない状態が続いたら、再起動して復旧を試みる
            ESP_LOGE(TAG, "MQTT unhealthy for too long. restarting");
            esp_restart();
        }
    }
}
