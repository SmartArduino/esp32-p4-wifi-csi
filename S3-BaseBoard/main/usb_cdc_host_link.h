#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "esp_err.h"

/**
 * @brief 初始化 USB CDC-ACM 上位机链路。
 *
 * 该链路使用 ESP32-S3 的 USB-OTG 外设枚举为虚拟串口，承载与原 UART
 * 控制面完全相同的 `SC` 协议帧。USB Serial/JTAG 仍可能占用同一内部
 * PHY，实机联调时若发现冲突，应优先保证本 CDC 控制面可用。
 *
 * @param[in] context 当前未使用，保留给后续多 CDC 端口或描述符配置
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: TinyUSB 驱动或 CDC 端口初始化失败
 */
esp_err_t usb_cdc_host_link_init(void *context);

/**
 * @brief 从 USB CDC-ACM 接收队列读取一批原始字节。
 *
 * @param[in] context 当前未使用
 * @param[out] buffer 接收缓冲区
 * @param[in] buffer_size 缓冲区容量
 * @param[in] timeout_ticks 阻塞等待时间
 * @param[out] bytes_read 实际读取到的字节数
 *
 * @return
 *      - ESP_OK: 调用成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 */
esp_err_t usb_cdc_host_link_read(void *context,
                                 uint8_t *buffer,
                                 size_t buffer_size,
                                 TickType_t timeout_ticks,
                                 size_t *bytes_read);

/**
 * @brief 向 USB CDC-ACM 写入一帧原始字节流。
 *
 * @param[in] context 当前未使用
 * @param[in] data 待发送数据
 * @param[in] length 数据长度
 *
 * @return
 *      - ESP_OK: 发送成功
 *      - 其他: TinyUSB 队列写入或 flush 失败
 */
esp_err_t usb_cdc_host_link_write(void *context, const uint8_t *data, size_t length);
