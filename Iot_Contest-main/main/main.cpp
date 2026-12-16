/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Project 主入口(已整合原 usb_host_csi_start.c 全部功能)。
 *
 * 启动流程:
 *   1) NVS 初始化
 *   2) LVGL 适配器 + 显示初始化,backlight 打开
 *   3) setup_ui(&guider_ui)         — 建主屏 / 设置屏 / 全局键盘
 *   4) custom_init(&guider_ui)      — WiFi / SNTP / brightness / 数据任务
 *   5) posture uploader init         — 互斥锁 / URL / 默认 empty
 *   6) posture uploader start screen refresher — 主屏"姿态状态"栏 500ms 实时刷
 *   7) usb_host_sc_bridge_init()     — USB Host + CDC-ACM + 4 板 CSI/姿态推理
 *   8) 周期内存监控
 *
 * 注: 3s 周期 POST 任务由 wifi_status_cb 在 GOT_IP 时通过
 * csi_posture_uploader_on_wifi_state_change(true) 自动启动;
 * 断网时通过 on_wifi_state_change(false) 自动停,无需 main 介入。
 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_memory_utils.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "esp_lv_adapter.h"
#include "lvgl_adapter_init.h"
#include "esp_ldo_regulator.h"

#include "gui_guider.h"
#include "custom.h"
#include "usb_host_sc_bridge.h"
#include "posture_uploader.h"
#include "wifi_manager.h"

static const char *TAG = "main";

lv_ui guider_ui;

extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    bsp_display_cfg_t cfg = {
        .hw_cfg = {
            .hdmi_resolution = BSP_HDMI_RES_NONE,
            .dsi_bus = {
                .lane_bit_rate_mbps = BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS,
            },
        },
    };
    lv_display_t *disp = lvgl_adapter_init(&cfg);
    assert(disp != nullptr && "Failed to init LVGL adapter");
    bsp_display_backlight_on();

    ESP_ERROR_CHECK(esp_lv_adapter_lock(-1));

    setup_ui(&guider_ui);
    custom_init(&guider_ui);
    esp_lv_adapter_unlock();

    /* === 姿态上报 / 主屏刷屏 / USB bridge 集成(原 usb_host_csi_start.c) === */
    ESP_LOGI(TAG, "=== USB CSI + posture uploader integration ===");

    /* 1) uploader 资源初始化已由 custom_init() 完成(互斥锁 / URL / 屏默认 empty)。
     *    此处跳过二次 init,避免覆盖 custom_init 中已设置的状态。 */

    /* 2) 启动"姿态 → 主屏"实时刷屏任务(500ms 周期),
     * 即便不联网也能在主屏上看到最新姿态。 */
    esp_err_t rerr = csi_posture_uploader_start_screen_refresher();
    if (rerr != ESP_OK) {
        ESP_LOGE(TAG, "csi_posture_uploader_start_screen_refresher failed: %s",
                 esp_err_to_name(rerr));
    }

    /* 3) 启动 USB SC bridge(其内部任务完成 CSI 接收 / 解析 / 4 板推理) */
    esp_err_t berr = usb_host_sc_bridge_init();
    if (berr != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_sc_bridge_init failed: %s", esp_err_to_name(berr));
    } else {
        ESP_LOGI(TAG, "USB bridge up; CSI frames flowing, posture inference enabled");
    }

    /* 4) 开机时若 WiFi 已经处于"已连接"状态(NVS 存有凭据 + 上次已连过),
     *    保险手动触发一次,确保 uploader 一定起来。 */
    if (wifi_is_connected()) {
        csi_posture_uploader_on_wifi_state_change(true);
    }

    /* === 内存监控循环 === */
    size_t internal_free = 0, external_free = 0;
    uint32_t mem_log_count = 0;

    while (1) {
        internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        external_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

        if ((mem_log_count++ % 3) == 0) {
            mem_log_count = 1;
            ESP_LOGI("MEM", "SRAM free=%uKB largest=%uKB | PSRAM free=%uKB largest=%uKB",
                     (unsigned)(internal_free / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(external_free / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        }

        if (internal_free < 10 * 1024) {
            ESP_LOGW("MEM", "WARNING: Internal memory critically low!");
        }

        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
