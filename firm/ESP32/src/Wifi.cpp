#include <Wifi.h>

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include <const.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_sntp.h"
#include "lwip/timeouts.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"
#include "nvs_flash.h"

namespace {

constexpr const char *TAG = "wifi";
constexpr const char *HOSTNAME = "freqdev";
// 切れてからつなぎ直すまでの間隔。APが無い間に接続の試行を休みなく繰り返さないため
constexpr uint64_t RECONNECT_DELAY_US = 2 * 1000 * 1000;

esp_netif_t *staNetif = nullptr;
esp_timer_handle_t reconnectTimer = nullptr;
std::atomic<bool> connected{false};
std::atomic<uint32_t> gotIpCount{0};
std::atomic<uint32_t> ipAddr{0};

// SNTPの記録。コールバックはlwIPのタスクから呼ばれ、読むのは測定のタスクなのでsntpMuxを取る
portMUX_TYPE sntpMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t sntpSyncs = 0;
int64_t sntpLastSyncMonoUs = 0;
int64_t sntpLastDeltaUs = 0;
int sntpLastServer = -1;
uint32_t sntpLastServerIp = 0; // ネットワークバイト順

// 切れた記録。書くのはイベントのタスク、読むのは測定のタスク
portMUX_TYPE disconnectMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t disconnectCount = 0;
int disconnectReason = 0;
int64_t disconnectEpoch = 0;

// 返事をしたサーバを記録する。lwIPのタスクで動く。lwIPはsync_cbを呼んだ後で、返事をしたサーバの
// reachabilityの最下位ビットを立てるので、onSntpSyncからは1ms後に呼んでその印を読む
void recordSntpServer(void *)
{
    int server = -1;
    uint32_t ip = 0;
    for (int i = 0; i < CONFIG_LWIP_SNTP_MAX_SERVERS; i++)
    {
        if (esp_sntp_getreachability(i) & 1)
        {
            const ip_addr_t *addr = esp_sntp_getserver(i);
            server = i;
            ip = (addr && IP_IS_V4(addr)) ? ip_2_ip4(addr)->addr : 0;
            break;
        }
    }
    portENTER_CRITICAL(&sntpMux);
    sntpLastServer = server;
    sntpLastServerIp = ip;
    portEXIT_CRITICAL(&sntpMux);
    ESP_LOGI(TAG, "SNTP synced with server %d (%d.%d.%d.%d)", server, (int)(ip & 0xff), (int)((ip >> 8) & 0xff),
             (int)((ip >> 16) & 0xff), (int)(ip >> 24));
}

// 時刻を合わせた直後に呼ばれる。2回目以降(smooth_sync)はadjtime()を始めただけで時計はまだ動いていないので、
// tvとの差がこの回に合わせる量になる
void onSntpSync(struct timeval *tv)
{
    struct timeval now;
    gettimeofday(&now, nullptr);
    const int64_t delta = ((int64_t)tv->tv_sec - now.tv_sec) * 1000000 + ((int64_t)tv->tv_usec - now.tv_usec);
    portENTER_CRITICAL(&sntpMux);
    sntpSyncs++;
    sntpLastSyncMonoUs = esp_timer_get_time();
    sntpLastDeltaUs = delta;
    portEXIT_CRITICAL(&sntpMux);
    sys_timeout(1, recordSntpServer, nullptr);
}

void onReconnectTimer(void *)
{
    esp_wifi_connect();
}

void onEvent(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
    {
        const auto *ev = static_cast<wifi_event_sta_disconnected_t *>(data);
        if (connected) // IPを持っていた状態から切れたときだけ記録する(つなぎ直しの失敗は理由が変わるので数えない)
        {
            const time_t now = time(nullptr);
            portENTER_CRITICAL(&disconnectMux);
            disconnectCount++;
            disconnectReason = ev->reason;
            disconnectEpoch = now > 1700000000 ? (int64_t)now : 0;
            portEXIT_CRITICAL(&disconnectMux);
        }
        connected = false;
        ipAddr = 0;
        ESP_LOGW(TAG, "disconnected (reason=%d), reconnecting", ev->reason);
        esp_timer_stop(reconnectTimer); // 動いていなければエラーを返すだけ
        esp_timer_start_once(reconnectTimer, RECONNECT_DELAY_US);
    }
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
    {
        const auto *ev = static_cast<ip_event_got_ip_t *>(data);
        ipAddr = ev->ip_info.ip.addr;
        connected = true;
        gotIpCount++;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&ev->ip_info.ip));
    }
}

} // namespace

void wifiStart()
{
    esp_err_t err = nvs_flash_init(); // WiFiのドライバが使う
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    staNetif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(staNetif, HOSTNAME);

    esp_timer_create_args_t timerArgs = {};
    timerArgs.callback = onReconnectTimer;
    timerArgs.name = "wifi_reconnect";
    ESP_ERROR_CHECK(esp_timer_create(&timerArgs, &reconnectTimer));

    wifi_init_config_t initConfig = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&initConfig));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM)); // 設定をフラッシュに書かない
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onEvent, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onEvent, nullptr));

    wifi_config_t wifiConfig = {};
    strlcpy(reinterpret_cast<char *>(wifiConfig.sta.ssid), wifi_ssid, sizeof(wifiConfig.sta.ssid));
    strlcpy(reinterpret_cast<char *>(wifiConfig.sta.password), wifi_passwd, sizeof(wifiConfig.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiConfig));
    ESP_ERROR_CHECK(esp_wifi_start());
    // 省電力(既定のWIFI_PS_MIN_MODEM)を切る。受信がDTIMの周期まで待たされ、NTPの応答の遅れが行きと帰りで偏る(往復の補正で消えない)ため
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    // payloadのtはepoch秒なのでタイムゾーンは関係ない(ESP8266ファームに合わせてJSTにしておく)
    setenv("TZ", "JST-9", 1);
    tzset();
    esp_sntp_config_t sntpConfig = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        3, ESP_SNTP_SERVER_LIST("ntp.jst.mfeed.ad.jp", "ntp.nict.jp", "time.google.com"));
    // 2回目以降の同期で時刻を飛ばさず、adjtime()で少しずつ合わせる(ずれが大きいときはESP-IDFが飛ばす)
    sntpConfig.smooth_sync = true;
    sntpConfig.sync_cb = onSntpSync;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntpConfig));

    if (mdns_init() == ESP_OK)
    {
        mdns_hostname_set(HOSTNAME);
    }
}

bool wifiConnected()
{
    return connected;
}

uint32_t wifiGotIpCount()
{
    return gotIpCount;
}

void wifiLocalIP(char *buf, size_t len)
{
    const uint32_t addr = ipAddr;
    if (!connected || addr == 0)
    {
        buf[0] = '\0';
        return;
    }
    esp_ip4_addr_t ip = {addr};
    snprintf(buf, len, IPSTR, IP2STR(&ip));
}

int wifiRssi()
{
    wifi_ap_record_t ap;
    if (!connected || esp_wifi_sta_get_ap_info(&ap) != ESP_OK)
    {
        return 0;
    }
    return ap.rssi;
}

WifiDisconnectStats wifiDisconnectStats()
{
    WifiDisconnectStats d;
    portENTER_CRITICAL(&disconnectMux);
    d.count = disconnectCount;
    d.reason = disconnectReason;
    d.epoch = disconnectEpoch;
    portEXIT_CRITICAL(&disconnectMux);
    return d;
}

SntpStats wifiSntpStats()
{
    SntpStats st;
    portENTER_CRITICAL(&sntpMux);
    st.syncs = sntpSyncs;
    st.lastSyncMonoUs = sntpLastSyncMonoUs;
    st.lastDeltaUs = sntpLastDeltaUs;
    st.lastServer = sntpLastServer;
    const uint32_t ip = sntpLastServerIp;
    portEXIT_CRITICAL(&sntpMux);
    if (ip)
    {
        snprintf(st.lastServerIp, sizeof(st.lastServerIp), "%d.%d.%d.%d", (int)(ip & 0xff), (int)((ip >> 8) & 0xff),
                 (int)((ip >> 16) & 0xff), (int)(ip >> 24));
    }
    else
    {
        st.lastServerIp[0] = '\0';
    }
    struct timeval pending = {};
    adjtime(nullptr, &pending);
    st.pendingUs = (int64_t)pending.tv_sec * 1000000 + pending.tv_usec;
    return st;
}
