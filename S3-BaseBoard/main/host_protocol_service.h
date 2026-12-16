#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "host_link.h"

/**
 * @brief 上位机协议服务与业务层之间的回调接口。
 *
 * 协议层只关心如何收发和分发上位机协议帧；真正的设备状态读取、启停控制
 * 由应用层通过这些回调提供。
 */
typedef struct {
    esp_err_t (*build_device_info_json)(char *buffer, size_t buffer_size);
    esp_err_t (*build_runtime_status_json)(char *buffer, size_t buffer_size);
    esp_err_t (*build_capture_status_json)(char *buffer, size_t buffer_size);
    esp_err_t (*build_config_json)(char *buffer, size_t buffer_size);
    esp_err_t (*set_config_json)(const uint8_t *payload,
                                 size_t payload_len,
                                 char *buffer,
                                 size_t buffer_size);
    esp_err_t (*save_config_json)(char *buffer, size_t buffer_size);
    esp_err_t (*set_capture_enabled)(bool enabled);
    esp_err_t (*apply_receiver_config)(char *buffer, size_t buffer_size);
    esp_err_t (*build_capture_file_list_json)(char *buffer, size_t buffer_size);
    esp_err_t (*read_capture_file_chunk)(const uint8_t *payload,
                                         size_t payload_len,
                                         uint8_t *buffer,
                                         size_t buffer_size,
                                         size_t *out_payload_len);
    esp_err_t (*delete_capture_files_json)(const uint8_t *payload,
                                           size_t payload_len,
                                           char *buffer,
                                           size_t buffer_size);
    esp_err_t (*sd_file_request)(uint8_t command, const uint8_t *payload, size_t payload_len,
                                 uint8_t *buffer, size_t buffer_size, size_t *out_payload_len);
} host_protocol_service_callbacks_t;

/**
 * @brief 启动上位机控制面协议服务任务。
 *
 * 当前服务与 `tools/csi_tool/docs/串口交互协议.md` 保持一致。服务只处理
 * `SC` 帧编解码和命令分发，底层字节流由 `host_link_t` 提供，可承载在
 * USB CDC、UART 或后续其他链路上。
 *
 * @param[in] link 上位机字节流链路
 * @param[in] callbacks 应用层回调集合
 *
 * @return
 *      - ESP_OK: 服务启动成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - 其他: 链路或任务初始化失败
 */
esp_err_t host_protocol_service_start(const host_link_t *link,
                                      const host_protocol_service_callbacks_t *callbacks);

/**
 * @brief 通过当前控制面链路发送一个 `EVENT` 帧。
 *
 * 业务层(例如 csi_push 推流任务)通过该 API 把异步事件推送给上位机。
 * 调用方负责确保 payload 不超过 4096 字节;在协议服务尚未启动
 * (`s_context.started == false`)或底层链路不可写时返回错误。
 *
 * @param[in] code 事件码,推荐使用 `0x80..0xFF` 范围
 * @param[in] payload 事件负载,允许为 `NULL` 当 `payload_len == 0`
 * @param[in] payload_len 事件负载字节数
 *
 * @return
 *      - ESP_OK: 帧已写入链路
 *      - ESP_ERR_INVALID_STATE: 协议服务未启动
 *      - ESP_ERR_INVALID_ARG: payload_len 超过协议上限
 *      - 其他: 底层链路写入失败
 */
esp_err_t host_protocol_service_send_event(uint8_t code,
                                           const uint8_t *payload,
                                           size_t payload_len);
