/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "c5_board_identity.h"
#include "c5_capture_control.h"
#include "c5_frame_store.h"
#include "c5_receiver_control.h"
#include "board_config.h"
#include "c5_spi_slave_link.h"

#if !CONFIG_IDF_TARGET_ESP32C5
#error "C5-Receiver only supports ESP32-C5 target."
#endif

#define CONFIG_FORCE_GAIN                  1
#define CONFIG_GAIN_CONTROL                1

static const char *TAG = "c5_receiver";
static uint8_t s_source_filter_mac[6] = C5_RECEIVER_SOURCE_FILTER_MAC;

typedef struct {
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 16; /**< reserved */
    unsigned fft_gain : 8;
    unsigned agc_gain : 8;
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
    unsigned : 32; /**< reserved */
} wifi_pkt_rx_ctrl_phy_t;

#if CONFIG_FORCE_GAIN
extern void phy_fft_scale_force(bool force_en, uint8_t force_value);
extern void phy_force_rx_gain(int force_en, int force_value);
#endif

static StackType_t s_fake_task_stack[2048];
static StaticTask_t s_fake_task_buffer;
static StackType_t s_led_task_stack[2048];
static StaticTask_t s_led_task_buffer;
static StackType_t s_apply_task_stack[4096];
static StaticTask_t s_apply_task_buffer;
static TaskHandle_t s_apply_task_handle = NULL;
static portMUX_TYPE s_receiver_control_lock = portMUX_INITIALIZER_UNLOCKED;
static csi_spi_receiver_config_payload_t s_pending_config = {0};
static csi_spi_receiver_config_payload_t s_active_config = {0};
static uint8_t s_receiver_state = CSI_SPI_RECEIVER_STATE_WAIT_CONFIG;
static bool s_pending_config_valid = false;
static bool s_active_config_valid = false;
static bool s_wifi_started = false;
static bool s_storage_initialized = false;
static uint32_t s_pending_apply_flags = 0;
static uint32_t s_csi_sample_count = 0;
static uint32_t s_gain_lock_after_frames = 100;
#if CONFIG_GAIN_CONTROL
static uint32_t s_agc_gain_sum = 0;
static uint32_t s_fft_gain_sum = 0;
static uint8_t s_agc_gain_force_value = 0;
static uint8_t s_fft_gain_force_value = 0;
#endif

/**
 * @brief 原子更新 Receiver 主状态。
 *
 * 该状态会被 SPI 任务、状态灯任务和 CSI 回调读取，因此集中在临界区
 * 中维护，避免重配置期间观察到半更新状态。
 *
 * @param[in] state `CSI_SPI_RECEIVER_STATE_*`
 */
static void c5_receiver_control_set_state(uint8_t state)
{
    taskENTER_CRITICAL(&s_receiver_control_lock);
    s_receiver_state = state;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
}

uint8_t c5_receiver_control_get_state(void)
{
    uint8_t state;

    taskENTER_CRITICAL(&s_receiver_control_lock);
    state = s_receiver_state;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
    return state;
}

bool c5_receiver_control_is_configured(void)
{
    bool configured;

    taskENTER_CRITICAL(&s_receiver_control_lock);
    configured = s_active_config_valid;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
    return configured;
}

uint32_t c5_receiver_control_get_active_config_version(void)
{
    uint32_t version;

    taskENTER_CRITICAL(&s_receiver_control_lock);
    version = s_active_config_valid ? s_active_config.config_version : 0;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
    return version;
}

/**
 * @brief 重置 CSI 增益锁定统计。
 *
 * 每次重建 Wi-Fi/CSI 链路后，前一组 AGC/FFT 统计都不再适用于新的信道
 * 配置，因此必须重新累计并重新锁定。
 *
 * @param[in] lock_after_frames 触发增益锁定的样本数
 */
static void csi_gain_stats_reset(uint16_t lock_after_frames)
{
    s_csi_sample_count = 0;
    s_gain_lock_after_frames = lock_after_frames > 0 ? lock_after_frames : 100U;
#if CONFIG_FORCE_GAIN
    phy_fft_scale_force(0, 0);
    phy_force_rx_gain(0, 0);
#endif
#if CONFIG_GAIN_CONTROL
    s_agc_gain_sum = 0;
    s_fft_gain_sum = 0;
    s_agc_gain_force_value = 0;
    s_fft_gain_force_value = 0;
#endif
}

/**
 * @brief 根据“LED 是否点亮”计算 GPIO 输出电平。
 *
 * 当前板载状态灯为低电平点亮，因此这里统一做一次抽象，避免
 * 业务逻辑里到处分支判断高低电平语义。
 *
 * @param[in] led_on `true` 表示点亮，`false` 表示熄灭
 *
 * @return GPIO 输出电平
 */
static int status_led_level(bool led_on)
{
    return led_on ? C5_STATUS_LED_ON_LEVEL : (C5_STATUS_LED_ON_LEVEL ? 0 : 1);
}

/**
 * @brief 状态灯任务。
 *
 * - 常态: LED 常亮
 * - 通信活跃: 以 5Hz 闪烁
 *
 * 这里通过“最近一次 SPI 请求时间”判断是否处于通信活跃窗口。
 *
 * @param[in] arg 未使用
 */
static void status_led_task(void *arg)
{
    TickType_t delay_ticks = pdMS_TO_TICKS(C5_STATUS_LED_TASK_PERIOD_MS);
    bool blink_phase = false;
    uint8_t slow_divider = 0;

    (void)arg;

    while (true) {
        bool communication_active = c5_spi_slave_link_get_comm_status();
        bool led_on = true;
        uint8_t state = c5_receiver_control_get_state();

        if (state == CSI_SPI_RECEIVER_STATE_WAIT_CONFIG) {
            slow_divider = (uint8_t)((slow_divider + 1U) % 10U);
            led_on = slow_divider < 5U;
        } else if (state == CSI_SPI_RECEIVER_STATE_RECONFIGURING) {
            blink_phase = !blink_phase;
            led_on = blink_phase;
        } else if (state == CSI_SPI_RECEIVER_STATE_ERROR) {
            led_on = false;
        } else if (communication_active) {
            blink_phase = !blink_phase;
            led_on = blink_phase;
            c5_spi_slave_link_clear_comm_status();
        } else {
            blink_phase = false;
            slow_divider = 0;
            led_on = true;
        }

        gpio_set_level(C5_STATUS_LED_IO, status_led_level(led_on));
        vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);
    }
}

/**
 * @brief 初始化并启动状态灯任务。
 *
 * @return
 *      - ESP_OK: 初始化与任务启动成功
 *      - ESP_FAIL: 静态任务创建失败
 *      - 其他: GPIO 初始化失败
 */
static esp_err_t status_led_start(void)
{
    gpio_config_t led_config = {
        .pin_bit_mask = 1ULL << C5_STATUS_LED_IO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_RETURN_ON_ERROR(gpio_config(&led_config), TAG, "status led gpio_config failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(C5_STATUS_LED_IO, status_led_level(true)),
                        TAG, "status led default on failed");

    TaskHandle_t task_handle = xTaskCreateStatic(status_led_task,
                                                 "status_led",
                                                 sizeof(s_led_task_stack) / sizeof(StackType_t),
                                                 NULL,
                                                 3,
                                                 s_led_task_stack,
                                                 &s_led_task_buffer);

    return task_handle != NULL ? ESP_OK : ESP_FAIL;
}

/**
 * @brief 初始化 NVS 存储。
 *
 * 真实 CSI 模式下，Wi-Fi/CSI 底层依赖 NVS 中的校准数据；
 * 假数据模式不会调用该函数。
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
 * @brief 根据当前带宽配置返回副信道模式。
 *
 * 接收端必须与发送端工作在同一主信道和相同 HT20/HT40 配置，
 * 否则 CSI 数据不可对齐。
 *
 * @return `WIFI_SECOND_CHAN_NONE` 或 `WIFI_SECOND_CHAN_BELOW`
 */
static wifi_second_chan_t wifi_get_second_channel_from_config(const csi_spi_receiver_config_payload_t *config)
{
    if (config == NULL || config->bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT20) {
        return WIFI_SECOND_CHAN_NONE;
    }

    switch (config->second_channel) {
    case CSI_SPI_WIFI_SECOND_CHAN_BELOW:
        return WIFI_SECOND_CHAN_BELOW;
    case CSI_SPI_WIFI_SECOND_CHAN_ABOVE:
        return WIFI_SECOND_CHAN_ABOVE;
    case CSI_SPI_WIFI_SECOND_CHAN_NONE:
    default:
        return WIFI_SECOND_CHAN_NONE;
    }
}

/**
 * @brief 将协议层频段枚举映射为 ESP-IDF Wi-Fi 频段模式。
 *
 * @param[in] config Receiver 配置
 *
 * @return ESP-IDF 频段模式
 */
static wifi_band_mode_t wifi_get_band_mode_from_config(const csi_spi_receiver_config_payload_t *config)
{
    return (config != NULL && config->wifi_band == CSI_SPI_WIFI_BAND_5G)
           ? WIFI_BAND_MODE_5G_ONLY
           : WIFI_BAND_MODE_2G_ONLY;
}

/**
 * @brief 将协议层带宽枚举映射为 ESP-IDF Wi-Fi 带宽。
 *
 * @param[in] config Receiver 配置
 *
 * @return ESP-IDF 带宽
 */
static wifi_bandwidth_t wifi_get_bandwidth_from_config(const csi_spi_receiver_config_payload_t *config)
{
    return (config != NULL && config->bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT40)
           ? WIFI_BW40
           : WIFI_BW20;
}

/**
 * @brief 将协议层 ESP-NOW PHY 模式映射为 ESP-IDF 速率配置。
 *
 * @param[in] config Receiver 配置
 *
 * @return ESP-IDF PHY 模式
 */
static wifi_phy_mode_t wifi_get_esp_now_phymode_from_config(const csi_spi_receiver_config_payload_t *config)
{
    if (config == NULL) {
        return WIFI_PHY_MODE_HT20;
    }

    switch (config->esp_now_phymode) {
    case CSI_SPI_ESPNOW_PHY_HT40:
        return WIFI_PHY_MODE_HT40;
    case CSI_SPI_ESPNOW_PHY_HE20:
        return WIFI_PHY_MODE_HE20;
    case CSI_SPI_ESPNOW_PHY_HT20:
    default:
        return WIFI_PHY_MODE_HT20;
    }
}

/**
 * @brief 将协议层 ESP-NOW 速率映射为 ESP-IDF 速率。
 *
 * 当前第一版仅开放 MCS0 long GI，后续若要支持更多速率，应在公共协议
 * 中先扩展枚举，再在此处补充映射。
 *
 * @param[in] config Receiver 配置
 *
 * @return ESP-IDF PHY rate
 */
static wifi_phy_rate_t wifi_get_esp_now_rate_from_config(const csi_spi_receiver_config_payload_t *config)
{
    (void)config;
    return WIFI_PHY_RATE_MCS0_LGI;
}

/**
 * @brief 初始化用于 CSI 采集的 Wi-Fi STA 接口。
 *
 * 该函数仅在真实 CSI 模式下使用。它会固定接收端工作在目标信道，
 * 并关闭省电模式，尽量减少接收路径中的时序抖动。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t wifi_init(const csi_spi_receiver_config_payload_t *config)
{
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(ret));
        return ret;
    }

    if (!s_storage_initialized) {
        ESP_RETURN_ON_ERROR(storage_init(), TAG, "storage_init failed");
        s_storage_initialized = true;
    }

    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_band_mode(wifi_get_band_mode_from_config(config)),
                        TAG, "esp_wifi_set_band_mode failed");

    uint8_t protocol = WIFI_PROTOCOL_11N;
    if ((config->protocol_flags & CSI_SPI_WIFI_PROTOCOL_11AX) != 0U) {
        protocol |= WIFI_PROTOCOL_11AX;
    }

    wifi_protocols_t protocols = {
        .ghz_2g = protocol,
        .ghz_5g = protocol,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_protocols(WIFI_IF_STA, &protocols), TAG, "esp_wifi_set_protocols failed");

    wifi_bandwidth_t config_bandwidth = wifi_get_bandwidth_from_config(config);
    wifi_bandwidths_t bandwidth = {
        .ghz_2g = config_bandwidth,
        .ghz_5g = config_bandwidth,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidths(WIFI_IF_STA, &bandwidth), TAG, "esp_wifi_set_bandwidths failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "esp_wifi_set_ps failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(config->channel, wifi_get_second_channel_from_config(config)),
                        TAG, "esp_wifi_set_channel failed");
    if (c5_board_identity_uses_configured_self_mac()) {
        uint8_t receiver_self_mac[6] = {0};

        c5_board_identity_get_wifi_self_mac(receiver_self_mac);
        ESP_RETURN_ON_ERROR(esp_wifi_set_mac(WIFI_IF_STA, receiver_self_mac), TAG, "esp_wifi_set_mac failed");
    }

    return ESP_OK;
}

/**
 * @brief 为 ESP32-C5 初始化 ESP-NOW 对端参数。
 *
 * 真实 CSI 模式需要先注册广播对端，才能固定物理速率并稳定地
 * 接收发送端广播，进而触发 CSI 回调。
 *
 * @param[in] peer 广播对端配置
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t wifi_esp_now_init(const esp_now_peer_info_t *peer,
                                   const csi_spi_receiver_config_payload_t *config)
{
    if (peer == NULL || config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now_init failed");
    // Unencrypted ESP-NOW broadcasts do not require a custom PMK.

    esp_now_rate_config_t rate_config = {
        .phymode = wifi_get_esp_now_phymode_from_config(config),
        .rate = wifi_get_esp_now_rate_from_config(config),
        .ersu = false,
        .dcm = false,
    };

    ESP_RETURN_ON_ERROR(esp_now_add_peer(peer), TAG, "esp_now_add_peer failed");
    ESP_RETURN_ON_ERROR(esp_now_set_peer_rate_config(peer->peer_addr, &rate_config),
                        TAG, "esp_now_set_peer_rate_config failed");
    return ESP_OK;
}

/**
 * @brief 把真实 CSI 样本打包进本地 SPI 队列。
 *
 * 当前 C5 端不再把 CSI 原始数据持续打印到串口，而是直接写入本地
 * 固定容量队列，供 S3 通过 SPI 轮询读取。
 *
 * @param[in] info CSI 数据与接收控制信息
 * @param[in] phy_info 补充的 PHY 增益字段
 * @param[in] gain_locked 当前是否已经固定接收增益
 */
static void csi_enqueue_frame(const wifi_csi_info_t *info, const wifi_pkt_rx_ctrl_phy_t *phy_info, bool gain_locked)
{
    c5_frame_input_t frame_input = {0};
    uint32_t tx_seq = 0;
    uint16_t csi_len = info->len;

    if (!c5_capture_control_is_enabled()) {
        return;
    }

    if (info->payload != NULL && info->payload_len >= 19) {
        memcpy(&tx_seq, info->payload + 15, sizeof(tx_seq));
        frame_input.seq_valid = true;
    }

    if (csi_len > CSI_SPI_MAX_CSI_DATA_LEN) {
        ESP_LOGW(TAG, "csi len %u exceeds max %u, truncate to fit SPI frame",
                 info->len, CSI_SPI_MAX_CSI_DATA_LEN);
        csi_len = CSI_SPI_MAX_CSI_DATA_LEN;
    }

    memcpy(frame_input.source_mac, info->mac, sizeof(frame_input.source_mac));
    frame_input.rssi = info->rx_ctrl.rssi;
    frame_input.noise_floor = info->rx_ctrl.noise_floor;
    frame_input.rate = info->rx_ctrl.rate;
    frame_input.channel = info->rx_ctrl.channel;
    frame_input.sig_len = info->rx_ctrl.sig_len;
    frame_input.rx_state = info->rx_ctrl.rx_state;
    frame_input.fft_gain = phy_info->fft_gain;
    frame_input.agc_gain = phy_info->agc_gain;
    frame_input.first_word_invalid = info->first_word_invalid;
    frame_input.gain_locked = gain_locked;
    frame_input.fake_data = false;
    frame_input.tx_seq = tx_seq;
    frame_input.local_timestamp_us = (uint32_t)info->rx_ctrl.timestamp;
    frame_input.csi_data = (const uint8_t *)info->buf;
    frame_input.csi_data_len = csi_len;

    esp_err_t ret = c5_frame_store_push_sample(&frame_input);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "enqueue CSI frame failed: %s", esp_err_to_name(ret));
    }
}

/**
 * @brief 输出真实 CSI 样本的关键调试信息。
 *
 * 仅在启用真实 CSI 日志开关时输出，便于联调时确认过滤后的发送端
 * ESPNOW 数据是否确实触发了 CSI 回调。
 *
 * @param[in] info CSI 数据与接收控制信息
 * @param[in] phy_info 补充的 PHY 增益字段
 * @param[in] gain_locked 当前是否已经固定接收增益
 * @param[in] tx_seq 发送端业务序号，若负载中未携带则为 0
 * @param[in] seq_valid 当前 `tx_seq` 是否有效
 */
static void log_real_csi_frame(const wifi_csi_info_t *info,
                               const wifi_pkt_rx_ctrl_phy_t *phy_info,
                               bool gain_locked,
                               uint32_t tx_seq,
                               bool seq_valid)
{
#if C5_REAL_CSI_LOG_ENABLE
    ESP_LOGI(TAG,
             "real csi src=" MACSTR " len=%u rssi=%d noise=%d rate=%u channel=%u sig_len=%u rx_state=0x%08" PRIx32
             " first_word_invalid=%u fft=%u agc=%u gain_locked=%u tx_seq=%" PRIu32 "%s",
             MAC2STR(info->mac),
             info->len,
             info->rx_ctrl.rssi,
             info->rx_ctrl.noise_floor,
             info->rx_ctrl.rate,
             info->rx_ctrl.channel,
             info->rx_ctrl.sig_len,
             info->rx_ctrl.rx_state,
             info->first_word_invalid,
             phy_info->fft_gain,
             phy_info->agc_gain,
             gain_locked,
             tx_seq,
             seq_valid ? "" : " (invalid)");
#else
    (void)info;
    (void)phy_info;
    (void)gain_locked;
    (void)tx_seq;
    (void)seq_valid;
#endif
}

/**
 * @brief CSI 接收回调。
 *
 * 该回调只处理来自指定发送端 MAC 的数据，避免同信道其他 Wi-Fi/ESP-NOW
 * 帧污染结果。前 100 帧会统计 AGC/FFT 增益平均值，并在 C5 上
 * 选择性锁定增益，以降低后续采样抖动。
 *
 * @param[in] ctx 用户上下文，当前未使用
 * @param[in] info CSI 数据与接收控制信息
 */
static void wifi_csi_rx_cb(void *ctx, wifi_csi_info_t *info)
{
    bool gain_locked = false;
    wifi_pkt_rx_ctrl_phy_t *phy_info;
    uint32_t tx_seq = 0;
    bool seq_valid = false;

    (void)ctx;

    if (info == NULL || info->buf == NULL) {
        ESP_LOGW(TAG, "wifi_csi_rx_cb received invalid argument");
        return;
    }

    if (memcmp(info->mac, s_source_filter_mac, sizeof(s_source_filter_mac)) != 0) {
        return;
    }

    phy_info = (wifi_pkt_rx_ctrl_phy_t *)info;

    if (info->payload != NULL && info->payload_len >= 19) {
        memcpy(&tx_seq, info->payload + 15, sizeof(tx_seq));
        seq_valid = true;
    }

#if CONFIG_GAIN_CONTROL
    if (s_csi_sample_count < s_gain_lock_after_frames) {
        s_agc_gain_sum += phy_info->agc_gain;
        s_fft_gain_sum += phy_info->fft_gain;
    } else if (s_csi_sample_count == s_gain_lock_after_frames) {
        s_agc_gain_force_value = (uint8_t)(s_agc_gain_sum / s_gain_lock_after_frames);
        s_fft_gain_force_value = (uint8_t)(s_fft_gain_sum / s_gain_lock_after_frames);
#if CONFIG_FORCE_GAIN
        phy_fft_scale_force(1, s_fft_gain_force_value);
        phy_force_rx_gain(1, s_agc_gain_force_value);
#endif
        ESP_LOGI(TAG, "gain locked fft=%u agc=%u", s_fft_gain_force_value, s_agc_gain_force_value);
    }
    gain_locked = (s_csi_sample_count >= s_gain_lock_after_frames);
#endif

    log_real_csi_frame(info, phy_info, gain_locked, tx_seq, seq_valid);
    csi_enqueue_frame(info, phy_info, gain_locked);
    s_csi_sample_count++;
}

/**
 * @brief 初始化 CSI 接收配置并注册回调。
 *
 * 该函数会先开启混杂模式，再按 ESP32-C5 的 CSI 能力配置需要采集的
 * LTF/HT 字段，最终启用 CSI 上报。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t wifi_csi_init(const csi_spi_receiver_config_payload_t *config)
{
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_promiscuous(true), TAG, "esp_wifi_set_promiscuous failed");

    wifi_csi_config_t csi_config = {
        .enable = true,
        .acquire_csi_legacy = false,
        .acquire_csi_force_lltf = config->force_lltf != 0,
        .acquire_csi_ht20 = config->acquire_ht20 != 0,
        .acquire_csi_ht40 = config->acquire_ht40 != 0,
        .acquire_csi_vht = config->acquire_vht != 0,
        .acquire_csi_su = config->acquire_he_su != 0,
        .acquire_csi_mu = config->acquire_he_mu != 0,
        .acquire_csi_dcm = false,
        .acquire_csi_beamformed = false,
        .acquire_csi_he_stbc_mode = 2,
        .val_scale_cfg = 0,
        .dump_ack_en = config->dump_ack != 0,
        .reserved = false,
    };

    ESP_RETURN_ON_ERROR(esp_wifi_set_csi_config(&csi_config), TAG, "esp_wifi_set_csi_config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_csi_rx_cb(wifi_csi_rx_cb, NULL), TAG, "esp_wifi_set_csi_rx_cb failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_csi(true), TAG, "esp_wifi_set_csi failed");
    return ESP_OK;
}

/**
 * @brief 停止并释放当前 Wi-Fi/ESP-NOW/CSI 接收链路。
 *
 * 该函数用于运行期重配置前的“软重启”流程。即使部分停止调用失败，
 * 后续仍继续尝试释放其他层级，最终返回首个错误，便于尽量回到干净状态。
 *
 * @return
 *      - ESP_OK: 停止完成或原本未启动
 *      - 其他: 首个失败步骤的错误码
 */
static esp_err_t wifi_receiver_stop(void)
{
    esp_err_t first_error = ESP_OK;

    if (!s_wifi_started) {
        return ESP_OK;
    }

    esp_err_t ret = esp_wifi_set_csi(false);
    if (ret != ESP_OK && first_error == ESP_OK) {
        first_error = ret;
    }

    ret = esp_wifi_set_promiscuous(false);
    if (ret != ESP_OK && first_error == ESP_OK) {
        first_error = ret;
    }

    ret = esp_now_deinit();
    if (ret != ESP_OK && first_error == ESP_OK) {
        first_error = ret;
    }

    ret = esp_wifi_stop();
    if (ret != ESP_OK && first_error == ESP_OK) {
        first_error = ret;
    }

    ret = esp_wifi_deinit();
    if (ret != ESP_OK && first_error == ESP_OK) {
        first_error = ret;
    }

    s_wifi_started = false;
    return first_error;
}

/**
 * @brief 校验 S3 下发的 Receiver 配置是否可由当前 C5 固件执行。
 *
 * @param[in] config 待校验配置
 *
 * @return
 *      - ESP_OK: 配置合法
 *      - ESP_ERR_INVALID_ARG: 字段非法或暂不支持
 */
static esp_err_t c5_receiver_validate_config(const csi_spi_receiver_config_payload_t *config)
{
    if (!csi_spi_validate_receiver_config_payload(config)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->source_mode != CSI_SPI_SOURCE_MODE_WIFI) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (config->wifi_band != CSI_SPI_WIFI_BAND_2G && config->wifi_band != CSI_SPI_WIFI_BAND_5G) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->bandwidth != CSI_SPI_WIFI_BANDWIDTH_HT20
            && config->bandwidth != CSI_SPI_WIFI_BANDWIDTH_HT40) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT20
            && config->second_channel != CSI_SPI_WIFI_SECOND_CHAN_NONE) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->second_channel != CSI_SPI_WIFI_SECOND_CHAN_NONE
            && config->second_channel != CSI_SPI_WIFI_SECOND_CHAN_BELOW
            && config->second_channel != CSI_SPI_WIFI_SECOND_CHAN_ABOVE) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->wifi_band == CSI_SPI_WIFI_BAND_2G && (config->channel < 1 || config->channel > 14)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->wifi_band == CSI_SPI_WIFI_BAND_5G && config->channel < 36) {
        return ESP_ERR_INVALID_ARG;
    }

    if ((config->protocol_flags & (CSI_SPI_WIFI_PROTOCOL_11N | CSI_SPI_WIFI_PROTOCOL_11AX)) == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->esp_now_phymode != CSI_SPI_ESPNOW_PHY_HT20
            && config->esp_now_phymode != CSI_SPI_ESPNOW_PHY_HT40
            && config->esp_now_phymode != CSI_SPI_ESPNOW_PHY_HE20) {
        return ESP_ERR_INVALID_ARG;
    }

    if (config->esp_now_rate != CSI_SPI_ESPNOW_RATE_MCS0_LGI) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (!config->acquire_ht20 && !config->acquire_ht40 && !config->acquire_vht
            && !config->acquire_he_su && !config->acquire_he_mu) {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

esp_err_t c5_receiver_control_set_pending_config(const csi_spi_receiver_config_payload_t *config)
{
    uint8_t state = c5_receiver_control_get_state();
    esp_err_t ret = c5_receiver_validate_config(config);

    if (ret != ESP_OK) {
        return ret;
    }

    if (state == CSI_SPI_RECEIVER_STATE_CAPTURING || state == CSI_SPI_RECEIVER_STATE_RECONFIGURING) {
        return ESP_ERR_INVALID_STATE;
    }

    taskENTER_CRITICAL(&s_receiver_control_lock);
    s_pending_config = *config;
    s_pending_config_valid = true;
    taskEXIT_CRITICAL(&s_receiver_control_lock);

    ESP_LOGI(TAG, "receiver pending config set version=%" PRIu32 " band=%u channel=%u bandwidth=%u second=%u",
             config->config_version,
             config->wifi_band,
             config->channel,
             config->bandwidth,
             config->second_channel);
    return ESP_OK;
}

/**
 * @brief 应用一份已经校验过的 Receiver 配置。
 *
 * @param[in] config 待应用配置
 *
 * @return
 *      - ESP_OK: 应用成功
 *      - 其他: Wi-Fi/ESP-NOW/CSI 初始化失败
 */
static esp_err_t c5_receiver_apply_config(const csi_spi_receiver_config_payload_t *config)
{
    esp_err_t ret;

    c5_capture_control_set_enabled(false);
    c5_frame_store_reset_session(config->source_mode);
    csi_gain_stats_reset(config->gain_lock_after_frames);
    memcpy(s_source_filter_mac, config->source_mac, sizeof(s_source_filter_mac));

    ret = wifi_receiver_stop();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi receiver stop before apply returned: %s", esp_err_to_name(ret));
    }

    ret = wifi_init(config);
    if (ret != ESP_OK) {
        return ret;
    }
    s_wifi_started = true;

    esp_now_peer_info_t peer = {
        .channel = config->channel,
        .ifidx = WIFI_IF_STA,
        .encrypt = false,
        .peer_addr = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
    };

    ret = wifi_esp_now_init(&peer, config);
    if (ret != ESP_OK) {
        (void)wifi_receiver_stop();
        return ret;
    }

    ret = wifi_csi_init(config);
    if (ret != ESP_OK) {
        (void)wifi_receiver_stop();
        return ret;
    }
    return ESP_OK;
}

/**
 * @brief 后台执行 Receiver 配置应用。
 *
 * SPI 从机回调必须尽快组包返回，不能在回调里执行 `esp_wifi_init()`、
 * `esp_now_init()` 这类耗时流程。否则 S3 在第二阶段读取响应时会先读到
 * 全 0 占位数据，随后旧响应迟到并污染后续命令序号。这里把重配置放到
 * 独立任务中，`APPLY_RECEIVER_CONFIG` 只负责把任务唤醒。
 *
 * @param[in] arg 未使用
 */
static void c5_receiver_apply_task(void *arg)
{
    (void)arg;

    while (true) {
        csi_spi_receiver_config_payload_t config = {0};
        uint32_t flags = 0;
        bool start_after_apply = false;
        esp_err_t ret;

        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (C5_RECEIVER_APPLY_START_DELAY_MS > 0U) {
            TickType_t apply_delay_ticks = pdMS_TO_TICKS(C5_RECEIVER_APPLY_START_DELAY_MS);

            vTaskDelay(apply_delay_ticks > 0 ? apply_delay_ticks : 1);
        }

        taskENTER_CRITICAL(&s_receiver_control_lock);
        config = s_pending_config;
        flags = s_pending_apply_flags;
        taskEXIT_CRITICAL(&s_receiver_control_lock);

        start_after_apply = (flags & CSI_SPI_APPLY_RECEIVER_CONFIG_FLAG_START_AFTER_APPLY) != 0U;
        ret = c5_receiver_apply_config(&config);
        if (ret != ESP_OK) {
            c5_capture_control_set_enabled(false);
            c5_receiver_control_set_state(CSI_SPI_RECEIVER_STATE_ERROR);
            ESP_LOGE(TAG, "apply receiver config version=%" PRIu32 " failed: %s",
                     config.config_version, esp_err_to_name(ret));
            continue;
        }

        taskENTER_CRITICAL(&s_receiver_control_lock);
        s_active_config = config;
        s_active_config_valid = true;
        s_pending_config_valid = false;
        s_pending_apply_flags = 0;
        taskEXIT_CRITICAL(&s_receiver_control_lock);

        c5_receiver_control_set_state(CSI_SPI_RECEIVER_STATE_CONFIGURED_IDLE);
        if (start_after_apply) {
            c5_capture_control_set_enabled(true);
            c5_receiver_control_set_state(CSI_SPI_RECEIVER_STATE_CAPTURING);
        }

        ESP_LOGI(TAG, "receiver config active version=%" PRIu32 " start_after_apply=%u",
                 config.config_version, start_after_apply);
    }
}

/**
 * @brief 启动 Receiver 配置应用后台任务。
 *
 * @return
 *      - ESP_OK: 任务创建成功
 *      - ESP_FAIL: 静态任务创建失败
 */
static esp_err_t c5_receiver_apply_task_start(void)
{
    s_apply_task_handle = xTaskCreateStatic(c5_receiver_apply_task,
                                            "receiver_apply",
                                            sizeof(s_apply_task_stack) / sizeof(StackType_t),
                                            NULL,
                                            5,
                                            s_apply_task_stack,
                                            &s_apply_task_buffer);

    return s_apply_task_handle != NULL ? ESP_OK : ESP_FAIL;
}

esp_err_t c5_receiver_control_apply_pending_config(uint32_t flags)
{
    csi_spi_receiver_config_payload_t config = {0};
    bool pending_config_valid = false;
    uint8_t state = c5_receiver_control_get_state();

    if (state == CSI_SPI_RECEIVER_STATE_CAPTURING || state == CSI_SPI_RECEIVER_STATE_RECONFIGURING) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_apply_task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    taskENTER_CRITICAL(&s_receiver_control_lock);
    if (s_pending_config_valid) {
        config = s_pending_config;
        pending_config_valid = true;
    }
    taskEXIT_CRITICAL(&s_receiver_control_lock);

    if (!pending_config_valid) {
        return ESP_ERR_NOT_FOUND;
    }

    /**
     * 这里重新校验一遍 pending 配置，避免未来维护中出现“写入后被错误改写”
     * 时后台任务拿到不可执行配置。真正耗时的 Wi-Fi 重建仍放在任务中完成。
     */
    if (c5_receiver_validate_config(&config) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    taskENTER_CRITICAL(&s_receiver_control_lock);
    s_pending_apply_flags = flags;
    s_receiver_state = CSI_SPI_RECEIVER_STATE_RECONFIGURING;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
    xTaskNotifyGive(s_apply_task_handle);

    ESP_LOGI(TAG, "receiver config apply queued version=%" PRIu32 " flags=0x%08" PRIx32,
             config.config_version, flags);
    return ESP_OK;
}

void c5_receiver_control_get_config_status(csi_spi_receiver_config_status_payload_t *status)
{
    if (status == NULL) {
        return;
    }

    memset(status, 0, sizeof(*status));
    taskENTER_CRITICAL(&s_receiver_control_lock);
    status->receiver_state = s_receiver_state;
    status->configured = s_active_config_valid;
    status->active_config_version = s_active_config_valid ? s_active_config.config_version : 0;
    status->pending_config_version = s_pending_config_valid ? s_pending_config.config_version : 0;
    taskEXIT_CRITICAL(&s_receiver_control_lock);
}

void c5_receiver_control_note_capture_enabled(bool enabled)
{
    if (!c5_receiver_control_is_configured()) {
        return;
    }

    c5_receiver_control_set_state(enabled
                                  ? CSI_SPI_RECEIVER_STATE_CAPTURING
                                  : CSI_SPI_RECEIVER_STATE_CONFIGURED_IDLE);
}

esp_err_t c5_receiver_control_get_config(csi_spi_receiver_config_payload_t *config)
{
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    taskENTER_CRITICAL(&s_receiver_control_lock);
    if (s_active_config_valid) {
        *config = s_active_config;
        taskEXIT_CRITICAL(&s_receiver_control_lock);
        return ESP_OK;
    }

    if (s_pending_config_valid) {
        *config = s_pending_config;
        taskEXIT_CRITICAL(&s_receiver_control_lock);
        return ESP_OK;
    }
    taskEXIT_CRITICAL(&s_receiver_control_lock);
    return ESP_ERR_NOT_FOUND;
}

/**
 * @brief 周期性生成假 CSI 数据帧。
 *
 * 假数据模式只用于先跑通 C5 与 S3 的 SPI 链路，不初始化 Wi-Fi。
 * 帧结构与真实链路保持一致，便于后续无缝切回真实 CSI。
 *
 * @param[in] arg 当前未使用
 */
static void fake_csi_generator_task(void *arg)
{
    TickType_t delay_ticks = pdMS_TO_TICKS(C5_FAKE_CSI_PERIOD_MS);

    (void)arg;

    while (true) {
        if (c5_capture_control_is_enabled()) {
            esp_err_t ret = c5_frame_store_push_fake_frame();
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "push fake CSI frame failed: %s", esp_err_to_name(ret));
            }
        }

        vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);
    }
}

/**
 * @brief 启动假 CSI 数据生成任务。
 *
 * @return
 *      - ESP_OK: 任务启动成功
 *      - ESP_FAIL: 静态任务创建失败
 */
static esp_err_t fake_csi_generator_start(void)
{
    TaskHandle_t task_handle = xTaskCreateStatic(fake_csi_generator_task,
                                                 "fake_csi_gen",
                                                 sizeof(s_fake_task_stack) / sizeof(StackType_t),
                                                 NULL,
                                                 4,
                                                 s_fake_task_stack,
                                                 &s_fake_task_buffer);

    return task_handle != NULL ? ESP_OK : ESP_FAIL;
}

/**
 * @brief 输出当前接收端的核心配置，便于联调时核对。
 */
static void log_receiver_configuration(void)
{
    uint8_t receiver_self_mac[6] = {0};
    uint64_t board_uid = c5_board_identity_get_board_uid();
    csi_spi_receiver_config_status_payload_t status = {0};

    c5_board_identity_get_wifi_self_mac(receiver_self_mac);
    c5_receiver_control_get_config_status(&status);

    ESP_LOGI(TAG,
             "receiver ready state=%u configured=%u active_cfg=%" PRIu32
             " board_uid=0x%012" PRIx64 " session=0x%08" PRIx32,
             status.receiver_state,
             status.configured,
             status.active_config_version,
             board_uid,
             c5_frame_store_get_session_id());
    ESP_LOGI(TAG, "capture publish default=disabled, waiting S3 receiver config and START_CAPTURE");
    ESP_LOGI(TAG, "spi host=%d sclk=%d mosi=%d miso=%d cs=%d hd=%d wp=%d",
             C5_SPI_HOST, C5_SPI_SCLK_IO, C5_SPI_MOSI_IO, C5_SPI_MISO_IO,
             C5_SPI_CS_IO, C5_SPI_HD_IO, C5_SPI_WP_IO);

    ESP_LOGI(TAG,
             "wifi self_mac=" MACSTR " self_mac_mode=%s source_filter_mac=" MACSTR,
             MAC2STR(receiver_self_mac),
             c5_board_identity_uses_configured_self_mac() ? "configured" : "unique",
             MAC2STR(s_source_filter_mac));
}

/**
 * @brief 应用入口。
 *
 * 启动时先初始化本地 SPI 帧队列和 SPI Slave 链路；若启用假 CSI 模式，
 * 则直接启动假数据任务，不初始化 Wi-Fi。若关闭假数据模式，则按
 * 原始接收端流程启用 Wi-Fi、ESP-NOW 与 CSI 回调。
 */
void app_main(void)
{
    ESP_ERROR_CHECK(status_led_start());
    ESP_ERROR_CHECK(c5_board_identity_init());
    c5_capture_control_init(false);
    ESP_ERROR_CHECK(c5_frame_store_init(CSI_SPI_SOURCE_MODE_WIFI));
    ESP_ERROR_CHECK(c5_receiver_apply_task_start());
    ESP_ERROR_CHECK(c5_spi_slave_link_init());
    c5_receiver_control_set_state(CSI_SPI_RECEIVER_STATE_WAIT_CONFIG);
    log_receiver_configuration();
}
