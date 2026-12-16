#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h"

#include "csi_send_host_config.h"

/**
 * @brief 发送端运行期 Wi-Fi 配置。
 *
 * 该结构体由静态配置头推导生成，集中保存 Wi-Fi/ESP-NOW 初始化所需的
 * 协议、带宽、副信道和固定速率参数，避免业务代码中散落平台分支。
 */
typedef struct {
    uint8_t channel;
    wifi_band_mode_t band_mode;
    wifi_bandwidth_t bandwidth_2g;
    wifi_bandwidth_t bandwidth_5g;
    uint8_t protocol_2g;
    uint8_t protocol_5g;
    wifi_second_chan_t second_channel;
    wifi_phy_mode_t esp_now_phymode;
    wifi_phy_rate_t esp_now_rate;
    uint32_t send_frequency_hz;
    uint8_t device_mac[6];
} csi_send_wifi_runtime_config_t;

/**
 * @brief 根据控制面配置生成发送端运行期无线配置。
 *
 * 该函数负责把 NVS/RAM 中保存的可读配置转换为 ESP-IDF Wi-Fi 驱动可
 * 直接使用的枚举值，并在初始化前完成必要校验。
 *
 * @param[in] source_config 发送端控制面配置
 * @param[out] config 生成后的运行期配置结构体
 *
 * @return
 *      - ESP_OK: 配置合法，已成功生成
 *      - ESP_ERR_INVALID_ARG: 参数为空或配置存在非法组合
 */
esp_err_t csi_send_wifi_get_runtime_config(const csi_send_host_config_t *source_config,
                                           csi_send_wifi_runtime_config_t *config);
