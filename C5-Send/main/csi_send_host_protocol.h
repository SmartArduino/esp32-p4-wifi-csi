#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/uart.h"
#include "esp_err.h"

/**
 * @brief C5-Send 临时串口控制面回调接口。
 *
 * 该模块只处理 UART 帧收发和命令分发，设备信息、运行状态、配置读写
 * 与发送启停由应用层回调提供，便于后续与正式上位机协议合并。
 */
typedef struct {
    esp_err_t (*build_device_info_json)(char *buffer, size_t buffer_size);
    esp_err_t (*build_runtime_status_json)(char *buffer, size_t buffer_size);
    esp_err_t (*build_config_json)(char *buffer, size_t buffer_size);
    esp_err_t (*set_config_json)(const uint8_t *payload,
                                 size_t payload_len,
                                 char *buffer,
                                 size_t buffer_size);
    esp_err_t (*save_config_json)(char *buffer, size_t buffer_size);
    esp_err_t (*set_send_enabled)(bool enabled, char *buffer, size_t buffer_size);
} csi_send_host_protocol_callbacks_t;

/**
 * @brief 启动 C5-Send 临时串口控制服务。
 *
 * 默认用于 `UART0`，第一版临时工具允许日志与协议共用串口，PC 侧按
 * `SC` magic 重同步。
 */
esp_err_t csi_send_host_protocol_start(uart_port_t uart_port,
                                       int baud_rate,
                                       const csi_send_host_protocol_callbacks_t *callbacks);
