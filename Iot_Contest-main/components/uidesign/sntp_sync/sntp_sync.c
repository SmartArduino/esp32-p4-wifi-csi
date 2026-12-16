#include "sntp_sync.h"
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "wifi_manager.h"

#define TIMEZONE        "CST-8"
#define SERVER_NAME_0   "ntp.aliyun.com"
#define SERVER_NAME_1   "time.asia.apple.com"
#define SERVER_NAME_2   "pool.ntp.org"

static const char *TAG = "sntp_sync";

static bool sntp_initialized = false;
static bool time_synced = false;
static bool sntp_sync_in_progress = false;

static bool sntp_sync_is_time_valid(void)
{
    time_t now;
    struct tm timeinfo;

    time(&now);
    localtime_r(&now, &timeinfo);
    return timeinfo.tm_year >= (2016 - 1900);
}

static void sntp_sync_time_cb(struct timeval *tv)
{
    (void)tv;
    time_synced = true;
    ESP_LOGI(TAG, "SNTP callback received, system time updated");
}

void sntp_sync_init(void)
{
    if (sntp_initialized) {
        return;
    }

    setenv("TZ", TIMEZONE, 1);
    tzset();

    if (!sntp_sync_is_time_valid()) {
        ESP_LOGI(TAG, "Time is not set yet. Will sync over NTP.");
    } else {
        time_synced = true;
    }

    ESP_LOGI(TAG, "Initializing SNTP");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, SERVER_NAME_0);
    esp_sntp_setservername(1, SERVER_NAME_1);
    esp_sntp_setservername(2, SERVER_NAME_2);
    esp_sntp_set_time_sync_notification_cb(sntp_sync_time_cb);
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_init();

    sntp_initialized = true;
}

bool sntp_sync_is_time_synced(void)
{
    return time_synced;
}

void sntp_sync_start_sync(void)
{
    if (!sntp_initialized) {
        sntp_sync_init();
    }

    if (!wifi_is_connected()) {
        time_synced = sntp_sync_is_time_valid();
        ESP_LOGW(TAG, "Skip SNTP sync because WiFi is not connected");
        return;
    }

    if (sntp_sync_in_progress) {
        ESP_LOGW(TAG, "SNTP sync is already in progress");
        return;
    }

    sntp_sync_in_progress = true;
    time_synced = false;

    int retry = 0;
    const int retry_count = 10;

    ESP_LOGI(TAG, "Restarting SNTP client for a fresh sync attempt");
    esp_sntp_restart();

    ESP_LOGI(TAG, "Waiting for system time to be set...");
    while (++retry <= retry_count) {
        sntp_sync_status_t status = esp_sntp_get_sync_status();
        bool time_valid = sntp_sync_is_time_valid();

        if (status == SNTP_SYNC_STATUS_COMPLETED || time_valid) {
            time_synced = true;
            break;
        }

        ESP_LOGI(TAG, "Waiting for time sync... status=%d (%d/%d)", status, retry, retry_count);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!wifi_is_connected()) {
            ESP_LOGW(TAG, "WiFi disconnected while waiting for SNTP sync");
            break;
        }
    }

    time_t now = 0;
    struct tm timeinfo = {0};
    time(&now);
    localtime_r(&now, &timeinfo);

    if (timeinfo.tm_year >= (2016 - 1900)) {
        time_synced = true;
        ESP_LOGI(TAG, "Time synchronized successfully");
    } else {
        ESP_LOGE(TAG, "Failed to sync time");
    }

    char strftime_buf[64];
    strftime(strftime_buf, sizeof(strftime_buf), "%c", &timeinfo);
    ESP_LOGI(TAG, "Current date/time: %s", strftime_buf);
    sntp_sync_in_progress = false;
}

void sntp_sync_get_time_string(char *buf, size_t buf_size)
{
    if (!buf || buf_size < 20) {
        return;
    }

    time_t now;
    struct tm timeinfo;

    time(&now);
    localtime_r(&now, &timeinfo);

    strftime(buf, buf_size, "%Y/%m/%d %H:%M", &timeinfo);
}
