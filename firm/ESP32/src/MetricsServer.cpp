#include <MetricsServer.h>

#include <atomic>
#include <stdio.h>

#include <constexpr.h>

#include "esp_http_server.h"
#include "esp_log.h"

namespace {

constexpr const char *TAG = "metrics";
std::atomic<uint32_t> metricFreqX10000{0};

esp_err_t handleMetrics(httpd_req_t *req)
{
    const uint32_t f = metricFreqX10000;
    char freqStr[16];
    snprintf(freqStr, sizeof(freqStr), "%lu.%04lu", (unsigned long)(f / 10000), (unsigned long)(f % 10000));

    char msg[160];
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (f < (uint32_t)(pivot_freq - 10) * 10000)
    {
        snprintf(msg, sizeof(msg), "%sHz is too low\n", freqStr);
        httpd_resp_set_status(req, "500 Internal Server Error");
    }
    else if (f > (uint32_t)(pivot_freq + 10) * 10000)
    {
        snprintf(msg, sizeof(msg), "%sHz is too high\n", freqStr);
        httpd_resp_set_status(req, "500 Internal Server Error");
    }
    else
    {
        snprintf(msg, sizeof(msg),
                 "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge\npower_freq %s\n", freqStr);
    }
    return httpd_resp_sendstr(req, msg);
}

esp_err_t handleNotFound(httpd_req_t *req, httpd_err_code_t)
{
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "Not Found.");
}

} // namespace

void metricsServerStart()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = nullptr;
    if (httpd_start(&server, &config) != ESP_OK)
    {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }
    httpd_uri_t metricsUri = {};
    metricsUri.uri = "/metrics";
    metricsUri.method = HTTP_GET;
    metricsUri.handler = handleMetrics;
    httpd_register_uri_handler(server, &metricsUri);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handleNotFound);
}

void metricsSetFreqX10000(uint32_t freqX10000)
{
    metricFreqX10000 = freqX10000;
}
