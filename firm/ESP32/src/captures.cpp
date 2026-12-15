#include <captures.h>
#include <constexpr.h>

#include "driver/mcpwm_cap.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

namespace {

constexpr const char *TAG = "capture";
constexpr int CAPTURE_GPIO = 34;

mcpwm_cap_timer_handle_t capTimer = nullptr;
mcpwm_cap_channel_handle_t capChannel = nullptr;
uint32_t timerHz = 0; // キャプチャタイマーの分解能(ESP32ではAPBの80MHz)

portMUX_TYPE captureMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t filterFloor = 0; // これより長い間隔だけ数える(pivot_freq + 6 Hz相当)
uint32_t filterCeil = 0;  // これより短い間隔だけ数える(pivot_freq - 6 Hz相当)
uint32_t lastCapValue = 0;
bool hasLastCap = false;
// 1秒で最大(80MHz×1秒)なので32ビットに収まるが、loop()が遅れた場合に備えて64ビットで持つ
uint64_t filteredSum = 0;
uint32_t filteredCount = 0;

bool IRAM_ATTR onCapture(mcpwm_cap_channel_handle_t, const mcpwm_capture_event_data_t *edata, void *)
{
    portENTER_CRITICAL_ISR(&captureMux);
    const uint32_t value = edata->cap_value;
    if (hasLastCap)
    {
        const uint32_t interval = value - lastCapValue;
        if (interval > filterFloor && interval < filterCeil)
        {
            filteredSum += interval;
            filteredCount++;
        }
    }
    lastCapValue = value;
    hasLastCap = true;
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
    filterFloor = timerHz / (pivot_freq + 6);
    filterCeil = timerHz / (pivot_freq - 6);
    ESP_LOGI(TAG, "capture timer %lu Hz, interval filter (%lu, %lu)",
             (unsigned long)timerHz, (unsigned long)filterFloor, (unsigned long)filterCeil);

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

bool takeCapturedFreqX10000(uint32_t *freqX10000)
{
    portENTER_CRITICAL(&captureMux);
    const uint64_t sum = filteredSum;
    const uint32_t count = filteredCount;
    filteredSum = 0;
    filteredCount = 0;
    portEXIT_CRITICAL(&captureMux);

    if (count == 0 || sum == 0)
    {
        return false;
    }
    // 周波数 = timerHz / (sum / count)。浮動小数点を通さず、10000倍して四捨五入する
    const uint64_t num = (uint64_t)timerHz * 10000ULL * count;
    *freqX10000 = (uint32_t)((num + sum / 2) / sum);
    return true;
}
