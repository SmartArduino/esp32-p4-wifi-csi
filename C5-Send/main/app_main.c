/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/* Get Start Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_event.h"
#include "nvs_flash.h"

#include "esp_mac.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_now.h"

#include "csi_send_host_config.h"
#include "csi_send_host_protocol.h"
#include "csi_send_wifi_config.h"

#ifndef PROJECT_VER
#define PROJECT_VER "unknown"
#endif

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define ESP_IF_WIFI_STA ESP_MAC_WIFI_STA
#endif

#define CSI_SEND_HOST_UART_PORT UART_NUM_0
#define CSI_SEND_HOST_UART_BAUDRATE 115200

static const char *TAG = "csi_send";
static SemaphoreHandle_t s_state_mutex = NULL;
static TaskHandle_t s_send_task_handle = NULL;
static bool s_send_enabled = false;
static bool s_wifi_driver_initialized = false;
static bool s_esp_now_initialized = false;
static bool s_wifi_ready = false;
static uint32_t s_sent_count = 0;
static uint32_t s_send_error_count = 0;
static csi_send_wifi_runtime_config_t s_runtime_config = {0};
static uint8_t s_broadcast_peer_addr[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static char s_last_error[96] = "";
static char s_last_event[96] = "booting";

static esp_err_t wifi_deinit(void);
static esp_err_t apply_sender_config_locked(const csi_send_host_config_t *host_config);
static esp_err_t app_build_device_info_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_runtime_status_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_config_json(char *buffer, size_t buffer_size);
static esp_err_t app_set_config_json(const uint8_t *payload, size_t payload_len,
                                     char *buffer, size_t buffer_size);
static esp_err_t app_save_config_json(char *buffer, size_t buffer_size);
static esp_err_t app_set_send_enabled_from_host(bool enabled, char *buffer, size_t buffer_size);

static void state_lock(void)
{
    if (s_state_mutex != NULL) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    }
}

static void state_unlock(void)
{
    if (s_state_mutex != NULL) {
        xSemaphoreGive(s_state_mutex);
    }
}

/**
 * @brief 初始化 NVS 存储。
 *
 * ESP-NOW 与 Wi-Fi 驱动都依赖 NVS 保存底层校准与协议栈状态。
 * 当分区版本变化或空间耗尽时，这里会按 ESP-IDF 推荐流程先擦除再重建。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t storage_init(void)
{
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs_flash_erase failed");
        ret = nvs_flash_init();
    }

    return ret;
}

/**
 * @brief 初始化用于 ESP-NOW 广播的 Wi-Fi STA 接口。
 *
 * 该函数负责创建事件循环、初始化网络接口、设置 STA 模式以及
 * 固定工作信道和本地 MAC。发送端禁用省电功能以减少发送间隔抖动。
 * 频段、协议、带宽和副信道等参数由独立配置模块统一生成。
 *
 * @param[in] wifi_config 发送端运行期 Wi-Fi 配置
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t wifi_init(const csi_send_wifi_runtime_config_t *wifi_config)
{
    if (wifi_config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed");
    s_wifi_driver_initialized = true;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "esp_wifi_set_storage failed");

#if CONFIG_IDF_TARGET_ESP32C5
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_band_mode(wifi_config->band_mode), TAG, "esp_wifi_set_band_mode failed");
    wifi_protocols_t protocols = {
        .ghz_2g = wifi_config->protocol_2g,
        .ghz_5g = wifi_config->protocol_5g
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_protocols(ESP_IF_WIFI_STA, &protocols), TAG, "esp_wifi_set_protocols failed");
    wifi_bandwidths_t bandwidth = {
        .ghz_2g = wifi_config->bandwidth_2g,
        .ghz_5g = wifi_config->bandwidth_5g
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidths(ESP_IF_WIFI_STA, &bandwidth), TAG, "esp_wifi_set_bandwidths failed");
#elif (CONFIG_IDF_TARGET_ESP32C6 && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)) || CONFIG_IDF_TARGET_ESP32C61
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_band_mode(wifi_config->band_mode), TAG, "esp_wifi_set_band_mode failed");
    wifi_protocols_t protocols = {
        .ghz_2g = wifi_config->protocol_2g,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_protocols(ESP_IF_WIFI_STA, &protocols), TAG, "esp_wifi_set_protocols failed");
    wifi_bandwidths_t bandwidth = {
        .ghz_2g = wifi_config->bandwidth_2g,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidths(ESP_IF_WIFI_STA, &bandwidth), TAG, "esp_wifi_set_bandwidths failed");
#else
    ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidth(ESP_IF_WIFI_STA, wifi_config->bandwidth_2g), TAG, "esp_wifi_set_bandwidth failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

#endif

    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "esp_wifi_set_ps failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(wifi_config->channel, wifi_config->second_channel),
                        TAG, "esp_wifi_set_channel failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mac(WIFI_IF_STA, wifi_config->device_mac), TAG, "esp_wifi_set_mac failed");

    return ESP_OK;
}

/**
 * @brief 释放当前 Wi-Fi/ESP-NOW 发送链路。
 *
 * C5-Send 的无线参数只能在停止发送后重建。这里按 ESP-NOW -> Wi-Fi
 * 的顺序释放资源，避免新配置应用时沿用旧 peer 或旧信道状态。
 */
static esp_err_t wifi_deinit(void)
{
    esp_err_t first_error = ESP_OK;

    /*
     * ESP32-C5 当前 IDF 6.0 beta 环境中，`esp_now_deinit()` 在从未初始化
     * ESP-NOW 时可能访问空内部上下文并触发 Load access fault。因此这里
     * 由应用层记录初始化状态，避免把未初始化的子系统交给底层释放。
     */
    if (s_esp_now_initialized) {
        esp_err_t ret = esp_now_deinit();
        if (ret != ESP_OK && first_error == ESP_OK) {
            first_error = ret;
        }
        s_esp_now_initialized = false;
    }

    if (s_wifi_driver_initialized) {
        esp_err_t ret = esp_wifi_stop();
        if (ret != ESP_OK && ret != ESP_ERR_WIFI_NOT_INIT && first_error == ESP_OK) {
            first_error = ret;
        }

        ret = esp_wifi_deinit();
        if (ret != ESP_OK && ret != ESP_ERR_WIFI_NOT_INIT && first_error == ESP_OK) {
            first_error = ret;
        }
        if (ret == ESP_OK || ret == ESP_ERR_WIFI_NOT_INIT) {
            s_wifi_driver_initialized = false;
        }
    }

    s_wifi_ready = false;
    return first_error;
}

/**
 * @brief 初始化 ESP-NOW 广播对端与固定物理速率。
 *
 * 这里使用广播地址发送单调递增计数值，便于接收端在混杂模式下
 * 触发 CSI 上报。固定物理速率可以减少不同重传策略带来的测量偏差。
 *
 * @param[in] peer 广播对端配置，调用方需提前填好信道和目标地址
 * @param[in] wifi_config 发送端运行期 Wi-Fi 配置
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t wifi_esp_now_init(const esp_now_peer_info_t *peer,
                                   const csi_send_wifi_runtime_config_t *wifi_config)
{
    if (peer == NULL || wifi_config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now_init failed");
    s_esp_now_initialized = true;
    // Unencrypted ESP-NOW broadcasts do not require a custom PMK.
    ESP_RETURN_ON_ERROR(esp_now_add_peer(peer), TAG, "esp_now_add_peer failed");
    esp_now_rate_config_t rate_config = {
        .phymode = wifi_config->esp_now_phymode,
        .rate = wifi_config->esp_now_rate,
        .ersu = false,
        .dcm = false
    };
    ESP_RETURN_ON_ERROR(esp_now_set_peer_rate_config(peer->peer_addr, &rate_config),
                        TAG, "esp_now_set_peer_rate_config failed");

    return ESP_OK;
}

/**
 * @brief 输出发送端关键配置，便于与接收端核对 CSI 采集参数。
 */
static void log_sender_configuration(const csi_send_wifi_runtime_config_t *wifi_config)
{
    if (wifi_config == NULL) {
        return;
    }

    ESP_LOGI(TAG, "================ CSI SEND ================");
    ESP_LOGI(TAG, "wifi_channel=%u band_mode=%d protocol_2g=0x%x protocol_5g=0x%x bandwidth=%d second_chan=%d send_frequency=%" PRIu32 " mac=" MACSTR,
             wifi_config->channel, wifi_config->band_mode, wifi_config->protocol_2g,
             wifi_config->protocol_5g, wifi_config->bandwidth_2g,
             wifi_config->second_channel, wifi_config->send_frequency_hz,
             MAC2STR(wifi_config->device_mac));
}

/**
 * @brief 周期性广播递增序号，供 CSI 接收端触发采样。
 *
 * 发送负载固定为 32 位计数值。发送失败不会使主循环退出，
 * 但会打印剩余堆内存和错误码，方便定位链路异常或资源不足问题。
 *
 * @param[in] peer_addr ESP-NOW 对端 MAC 地址
 * @param[in] send_frequency_hz 发送频率，单位 Hz
 */
static void send_task(void *arg)
{
    (void)arg;

    while (true) {
        bool enabled = false;
        bool wifi_ready = false;
        uint32_t send_frequency_hz = 1;
        uint32_t count = 0;

        state_lock();
        enabled = s_send_enabled;
        wifi_ready = s_wifi_ready;
        send_frequency_hz = s_runtime_config.send_frequency_hz;
        count = s_sent_count;
        state_unlock();

        if (!enabled || !wifi_ready) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        esp_err_t ret = esp_now_send(s_broadcast_peer_addr, (const uint8_t *)&count, sizeof(count));
        state_lock();
        if (ret != ESP_OK) {
            s_send_error_count++;
            (void)snprintf(s_last_error, sizeof(s_last_error), "esp_now_send: %s", esp_err_to_name(ret));
            ESP_LOGW(TAG, "esp_now_send failed, count=%" PRIu32 " free_heap=%" PRIu32 " err=%s",
                     count, esp_get_free_heap_size(), esp_err_to_name(ret));
        } else {
            s_sent_count = count + 1;
        }
        state_unlock();

        TickType_t delay_ticks = pdMS_TO_TICKS(1000 / send_frequency_hz);
        vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);
    }
}

/**
 * @brief 按当前控制面配置重建 Wi-Fi/ESP-NOW 发送链路。
 *
 * 调用方必须持有状态锁，并确保 `s_send_enabled == false`。第一版临时
 * 控制面主动禁止发送中重配，以降低 ESP-NOW 热切换失败风险。
 */
static esp_err_t apply_sender_config_locked(const csi_send_host_config_t *host_config)
{
    esp_err_t ret = ESP_OK;
    csi_send_wifi_runtime_config_t runtime_config = {0};

    if (host_config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_FALSE(!s_send_enabled, ESP_ERR_INVALID_STATE, TAG, "stop sending before applying config");

    ret = csi_send_wifi_get_runtime_config(host_config, &runtime_config);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = wifi_deinit();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_deinit before reconfigure returned: %s", esp_err_to_name(ret));
    }

    ret = wifi_init(&runtime_config);
    if (ret != ESP_OK) {
        (void)snprintf(s_last_error, sizeof(s_last_error), "wifi_init: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_now_peer_info_t peer = {
        .channel = runtime_config.channel,
        .ifidx = WIFI_IF_STA,
        .encrypt = false,
        .peer_addr = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
    };
    ret = wifi_esp_now_init(&peer, &runtime_config);
    if (ret != ESP_OK) {
        (void)snprintf(s_last_error, sizeof(s_last_error), "esp_now_init: %s", esp_err_to_name(ret));
        return ret;
    }

    s_runtime_config = runtime_config;
    memcpy(s_broadcast_peer_addr, peer.peer_addr, sizeof(s_broadcast_peer_addr));
    s_wifi_ready = true;
    s_last_error[0] = '\0';
    (void)snprintf(s_last_event, sizeof(s_last_event), "sender config applied");
    log_sender_configuration(&s_runtime_config);
    return ESP_OK;
}

static uint64_t app_get_board_uid(void)
{
    uint8_t mac[6] = {0};
    uint64_t uid = 0;

    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return 0;
    }

    for (size_t i = 0; i < sizeof(mac); ++i) {
        uid = (uid << 8) | mac[i];
    }

    return uid;
}

static void format_mac_string(const uint8_t mac[6], char *buffer, size_t buffer_size)
{
    if (mac == NULL || buffer == NULL || buffer_size == 0) {
        return;
    }

    (void)snprintf(buffer, buffer_size, "%02X:%02X:%02X:%02X:%02X:%02X",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static esp_err_t app_build_device_info_json(char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int written = snprintf(buffer,
                           buffer_size,
                           "{\"product_name\":\"C5-Send\","
                           "\"board_uid\":\"0x%012" PRIX64 "\","
                           "\"firmware_version\":\"%s\","
                           "\"serial_protocol_version\":2,"
                           "\"capture_control_supported\":true,"
                           "\"slot_count\":1,"
                           "\"description\":\"temporary C5-Send GUI control service\"}",
                           app_get_board_uid(),
                           PROJECT_VER);

    return (written > 0 && written < (int)buffer_size) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t app_build_runtime_status_json(char *buffer, size_t buffer_size)
{
    csi_send_wifi_runtime_config_t runtime_config = {0};
    bool send_enabled = false;
    bool wifi_ready = false;
    uint32_t sent_count = 0;
    uint32_t send_error_count = 0;
    char last_error[sizeof(s_last_error)] = {0};
    char last_event[sizeof(s_last_event)] = {0};
    char device_mac[18] = {0};
    uint32_t uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state_lock();
    runtime_config = s_runtime_config;
    send_enabled = s_send_enabled;
    wifi_ready = s_wifi_ready;
    sent_count = s_sent_count;
    send_error_count = s_send_error_count;
    (void)snprintf(last_error, sizeof(last_error), "%s", s_last_error);
    (void)snprintf(last_event, sizeof(last_event), "%s", s_last_event);
    state_unlock();

    format_mac_string(runtime_config.device_mac, device_mac, sizeof(device_mac));
    const char *band = (runtime_config.band_mode == WIFI_BAND_MODE_5G_ONLY) ? "5g" : "2g";
    const char *bandwidth = (runtime_config.bandwidth_2g == WIFI_BW40) ? "HT40" : "HT20";

    int written = snprintf(buffer,
                           buffer_size,
                           "{\"capture_running\":%s,"
                           "\"wifi_ready\":%s,"
                           "\"uptime_ms\":%" PRIu32 ","
                           "\"sent_count\":%" PRIu32 ","
                           "\"send_error_count\":%" PRIu32 ","
                           "\"last_error\":\"%s\","
                           "\"last_event\":\"%s\","
                           "\"sender\":{\"band\":\"%s\",\"channel\":%u,\"bandwidth\":\"%s\","
                           "\"send_frequency_hz\":%" PRIu32 ",\"device_mac\":\"%s\"}}",
                           send_enabled ? "true" : "false",
                           wifi_ready ? "true" : "false",
                           uptime_ms,
                           sent_count,
                           send_error_count,
                           last_error,
                           last_event,
                           band,
                           runtime_config.channel,
                           bandwidth,
                           runtime_config.send_frequency_hz,
                           device_mac);

    return (written > 0 && written < (int)buffer_size) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t app_build_config_json(char *buffer, size_t buffer_size)
{
    csi_send_host_config_t config = {0};

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state_lock();
    csi_send_host_config_get(&config);
    state_unlock();

    return csi_send_host_config_build_json(&config, buffer, buffer_size);
}

static esp_err_t app_set_config_json(const uint8_t *payload, size_t payload_len,
                                     char *buffer, size_t buffer_size)
{
    csi_send_host_config_t current_config = {0};
    csi_send_host_config_t new_config = {0};
    char error_buffer[128] = {0};
    esp_err_t ret = ESP_OK;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state_lock();
    if (s_send_enabled) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"stop sending before SET_CONFIG\"}");
        state_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    csi_send_host_config_get(&current_config);
    state_unlock();

    ret = csi_send_host_config_parse_json_update(&current_config,
                                                 payload,
                                                 payload_len,
                                                 &new_config,
                                                 error_buffer,
                                                 sizeof(error_buffer));
    if (ret != ESP_OK) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"%s\"}", error_buffer);
        return ret;
    }

    state_lock();
    csi_send_host_config_set(&new_config);
    ret = apply_sender_config_locked(&new_config);
    if (ret == ESP_OK) {
        ret = csi_send_host_config_build_json(&new_config, buffer, buffer_size);
    } else {
        csi_send_host_config_set(&current_config);
        esp_err_t restore_ret = apply_sender_config_locked(&current_config);
        if (restore_ret != ESP_OK) {
            ESP_LOGW(TAG, "restore previous sender config failed: %s", esp_err_to_name(restore_ret));
        }
        (void)snprintf(buffer, buffer_size, "{\"error\":\"%s\"}", esp_err_to_name(ret));
    }
    state_unlock();

    return ret;
}

static esp_err_t app_save_config_json(char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state_lock();
    esp_err_t ret = csi_send_host_config_save();
    state_unlock();

    if (ret == ESP_OK) {
        (void)snprintf(buffer, buffer_size, "{\"saved\":true}");
    } else {
        (void)snprintf(buffer, buffer_size, "{\"saved\":false,\"error\":\"%s\"}", esp_err_to_name(ret));
    }

    return ret;
}

static esp_err_t app_set_send_enabled_from_host(bool enabled, char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state_lock();
    if (enabled && !s_wifi_ready) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"wifi is not ready\"}");
        state_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    s_send_enabled = enabled;
    if (enabled) {
        (void)snprintf(s_last_event, sizeof(s_last_event), "sending started by host");
    } else {
        (void)snprintf(s_last_event, sizeof(s_last_event), "sending stopped by host");
    }
    state_unlock();

    return app_build_runtime_status_json(buffer, buffer_size);
}

/**
 * @brief 应用入口。
 *
 * 依次完成 NVS、Wi-Fi STA、ESP-NOW 广播对端初始化，随后持续发送
 * 递增帧序号，供配套接收端采集 CSI。
 */
void app_main(void)
{
    csi_send_host_config_t host_config = {0};
    csi_send_host_protocol_callbacks_t host_callbacks = {
        .build_device_info_json = app_build_device_info_json,
        .build_runtime_status_json = app_build_runtime_status_json,
        .build_config_json = app_build_config_json,
        .set_config_json = app_set_config_json,
        .save_config_json = app_save_config_json,
        .set_send_enabled = app_set_send_enabled_from_host,
    };

    ESP_ERROR_CHECK(storage_init());
    ESP_ERROR_CHECK(csi_send_host_config_load());

    s_state_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_state_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    state_lock();
    csi_send_host_config_get(&host_config);
    ESP_ERROR_CHECK(apply_sender_config_locked(&host_config));
    s_send_enabled = host_config.send_default_enabled;
    (void)snprintf(s_last_event,
                   sizeof(s_last_event),
                   "%s by default config",
                   s_send_enabled ? "sending started" : "sending stopped");
    state_unlock();

    ESP_ERROR_CHECK(csi_send_host_protocol_start(CSI_SEND_HOST_UART_PORT,
                                                 CSI_SEND_HOST_UART_BAUDRATE,
                                                 &host_callbacks));
    ESP_ERROR_CHECK(xTaskCreate(send_task,
                                "csi_send_task",
                                4096,
                                NULL,
                                6,
                                &s_send_task_handle) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
