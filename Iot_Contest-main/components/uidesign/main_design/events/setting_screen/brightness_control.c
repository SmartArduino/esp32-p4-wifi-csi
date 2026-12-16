#include "brightness_control.h"
#include <string.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "bsp/display.h"

static const char *TAG = "brightness";

static int s_current_brightness = 80;

static int clamp_brightness(int pct)
{
    if (pct < SCREEN_BRIGHTNESS_MIN) pct = SCREEN_BRIGHTNESS_MIN;
    if (pct > SCREEN_BRIGHTNESS_MAX) pct = SCREEN_BRIGHTNESS_MAX;
    return pct;
}

esp_err_t brightness_control_init(void)
{
    /* BSP 背光初始化(lvgl_adapter_init 已初始化,这里幂等调用) */
    esp_err_t ret = bsp_display_brightness_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "bsp_display_brightness_init returned %d (may already be init)", ret);
    }

    /* 从 NVS 读取上次亮度 */
    nvs_handle_t h;
    int32_t stored = 80;
    if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, NVS_KEY_DISPLAY_BRIGHTNESS, &stored) != ESP_OK) {
            stored = 80;
        }
        nvs_close(h);
    }

    s_current_brightness = clamp_brightness((int)stored);
    bsp_display_brightness_set(s_current_brightness);
    ESP_LOGI(TAG, "Brightness initialized to %d%%", s_current_brightness);
    return ESP_OK;
}

esp_err_t brightness_control_set(int brightness_percent)
{
    int pct = clamp_brightness(brightness_percent);
    esp_err_t ret = bsp_display_brightness_set(pct);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "bsp_display_brightness_set(%d) failed: %d", pct, ret);
        return ret;
    }

    s_current_brightness = pct;

    /* 持久化到 NVS */
    nvs_handle_t h;
    if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, NVS_KEY_DISPLAY_BRIGHTNESS, (int32_t)pct);
        nvs_commit(h);
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "Failed to open NVS for brightness persistence");
    }
    return ESP_OK;
}

int brightness_control_get(void)
{
    return s_current_brightness;
}
