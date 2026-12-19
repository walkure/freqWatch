#include <captures.h>

#include <EdgeFilter.h>

#include "driver/mcpwm_cap.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

namespace {

constexpr const char *TAG = "capture";
constexpr int CAPTURE_GPIO = 34;
constexpr uint32_t MIN_INTERVAL_MS = 13; // これ未満の間隔はノイズとして捨てる(../CH32V003/PROTOCOL.mdと同じ)
constexpr uint32_t GAP_MS = 30;          // これより空いたら区間を変える(同上)

mcpwm_cap_timer_handle_t capTimer = nullptr;
mcpwm_cap_channel_handle_t capChannel = nullptr;
uint32_t timerHz = 0;
uint32_t ticksPerUs = 0;

// 以下、割り込みと測定のタスクの両方が触るので、captureMuxを取ってから触る
portMUX_TYPE captureMux = portMUX_INITIALIZER_UNLOCKED;
EdgeFilter filter;
bool haveLastCap = false;
uint32_t lastCap = 0;
uint64_t lastTs = 0;
int64_t lastArrUs = 0;
int64_t lastEdgeUs = 0;
uint32_t overflowCount = 0;

// 60Hzで約4秒分。測定のタスクは50msおきに取り出す
constexpr size_t RING_SIZE = 256;
CaptureEdge ring[RING_SIZE];
size_t ringHead = 0, ringLen = 0;

bool IRAM_ATTR onCapture(mcpwm_cap_channel_handle_t, const mcpwm_capture_event_data_t *edata, void *)
{
    const int64_t arrUs = esp_timer_get_time();
    const uint32_t cap = edata->cap_value;
    portENTER_CRITICAL_ISR(&captureMux);
    const uint64_t ts = haveLastCap ? extendCapture(lastTs, lastCap, lastArrUs, cap, arrUs, ticksPerUs) : cap;
    haveLastCap = true;
    lastCap = cap;
    lastTs = ts;
    lastArrUs = arrUs;
    uint32_t seg, n;
    if (filter.accept(ts, &seg, &n))
    {
        lastEdgeUs = arrUs;
        if (ringLen < RING_SIZE)
        {
            ring[(ringHead + ringLen) % RING_SIZE] = {seg, n, ts, arrUs};
            ringLen++;
        }
        else
        {
            overflowCount++;
        }
    }
    portEXIT_CRITICAL_ISR(&captureMux);
    return false;
}

} // namespace

esp_err_t setupCapture()
{
    mcpwm_capture_timer_config_t timerConfig = {};
    timerConfig.group_id = 0;
    timerConfig.clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT;
    ESP_RETURN_ON_ERROR(mcpwm_new_capture_timer(&timerConfig, &capTimer), TAG, "new capture timer");
    ESP_RETURN_ON_ERROR(mcpwm_capture_timer_get_resolution(capTimer, &timerHz), TAG, "get resolution");
    ticksPerUs = timerHz / 1000000;
    filter.minTicks = (uint64_t)timerHz * MIN_INTERVAL_MS / 1000;
    filter.gapTicks = (uint64_t)timerHz * GAP_MS / 1000;
    ESP_LOGI(TAG, "capture timer %lu Hz", (unsigned long)timerHz);

    mcpwm_capture_channel_config_t channelConfig = {};
    channelConfig.gpio_num = CAPTURE_GPIO;
    channelConfig.prescale = 1;
    channelConfig.flags.neg_edge = true;
    channelConfig.flags.pos_edge = false;
    ESP_RETURN_ON_ERROR(mcpwm_new_capture_channel(capTimer, &channelConfig, &capChannel), TAG, "new capture channel");

    mcpwm_capture_event_callbacks_t callbacks = {};
    callbacks.on_cap = onCapture;
    ESP_RETURN_ON_ERROR(mcpwm_capture_channel_register_event_callbacks(capChannel, &callbacks, nullptr), TAG, "register callback");
    ESP_RETURN_ON_ERROR(mcpwm_capture_channel_enable(capChannel), TAG, "enable channel");
    ESP_RETURN_ON_ERROR(mcpwm_capture_timer_enable(capTimer), TAG, "enable timer");
    ESP_RETURN_ON_ERROR(mcpwm_capture_timer_start(capTimer), TAG, "start timer");
    return ESP_OK;
}

uint32_t captureTickHz()
{
    return timerHz;
}

size_t captureTakeEdges(CaptureEdge *out, size_t max)
{
    portENTER_CRITICAL(&captureMux);
    size_t n = ringLen < max ? ringLen : max;
    for (size_t i = 0; i < n; i++)
    {
        out[i] = ring[(ringHead + i) % RING_SIZE];
    }
    ringHead = (ringHead + n) % RING_SIZE;
    ringLen -= n;
    portEXIT_CRITICAL(&captureMux);
    return n;
}

CaptureStats captureStats()
{
    portENTER_CRITICAL(&captureMux);
    CaptureStats st = {filter.accepted, filter.rejected, filter.segments, overflowCount, filter.haveAcc, lastEdgeUs};
    portEXIT_CRITICAL(&captureMux);
    return st;
}
