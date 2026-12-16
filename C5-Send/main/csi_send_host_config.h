#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define CSI_SEND_HOST_USER_NOTE_MAX_LEN 64

typedef enum {
    CSI_SEND_HOST_WIFI_BAND_2G = 0,
    CSI_SEND_HOST_WIFI_BAND_5G = 1,
} csi_send_host_wifi_band_t;

typedef enum {
    CSI_SEND_HOST_WIFI_BANDWIDTH_HT20 = 20,
    CSI_SEND_HOST_WIFI_BANDWIDTH_HT40 = 40,
} csi_send_host_wifi_bandwidth_t;

typedef enum {
    CSI_SEND_HOST_SECOND_CHAN_NONE = 0,
    CSI_SEND_HOST_SECOND_CHAN_BELOW = 1,
    CSI_SEND_HOST_SECOND_CHAN_ABOVE = 2,
} csi_send_host_second_channel_t;

/**
 * @brief C5-Send 串口控制面配置。
 *
 * 该结构只保存发送端运行期可调参数。配置先保存在 RAM 中，确认后再通过
 * `SAVE_CONFIG` 写入 NVS；无线链路只允许在停止发送状态下重建。
 */
typedef struct {
    bool send_default_enabled;
    uint8_t wifi_band;
    uint8_t channel;
    uint8_t bandwidth;
    uint8_t second_channel;
    bool enable_11ax;
    uint32_t send_frequency_hz;
    uint8_t device_mac[6];
    char user_note[CSI_SEND_HOST_USER_NOTE_MAX_LEN];
} csi_send_host_config_t;

/**
 * @brief 恢复默认发送端配置。
 */
void csi_send_host_config_set_defaults(void);

/**
 * @brief 从 NVS 加载发送端配置；不存在有效配置时保留默认值。
 */
esp_err_t csi_send_host_config_load(void);

/**
 * @brief 将当前 RAM 配置保存到 NVS。
 */
esp_err_t csi_send_host_config_save(void);

/**
 * @brief 获取当前 RAM 配置快照。
 */
void csi_send_host_config_get(csi_send_host_config_t *out_config);

/**
 * @brief 替换当前 RAM 配置。
 */
void csi_send_host_config_set(const csi_send_host_config_t *config);

/**
 * @brief 校验发送端配置字段范围与组合。
 */
esp_err_t csi_send_host_config_validate(const csi_send_host_config_t *config,
                                        char *error_buffer,
                                        size_t error_buffer_size);

/**
 * @brief 基于当前配置解析一份 scoped `SET_CONFIG` JSON 更新。
 */
esp_err_t csi_send_host_config_parse_json_update(const csi_send_host_config_t *base_config,
                                                 const uint8_t *payload,
                                                 size_t payload_len,
                                                 csi_send_host_config_t *out_config,
                                                 char *error_buffer,
                                                 size_t error_buffer_size);

/**
 * @brief 构造当前发送端配置 JSON 响应。
 */
esp_err_t csi_send_host_config_build_json(const csi_send_host_config_t *config,
                                          char *buffer,
                                          size_t buffer_size);
