#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "esp_err.h"
#include "driver/uart.h"

/**
 * @brief UART 主机链路初始化参数。
 */
typedef struct {
    uart_port_t port;
    int baud_rate;
    int tx_io_num;
    int rx_io_num;
    size_t rx_buffer_size;
    size_t tx_buffer_size;
} uart_host_link_config_t;

/**
 * @brief 初始化用于上位机通信的 UART 链路。
 *
 * 该接口仅负责 `UART` 驱动层配置，不包含协议解析逻辑。
 *
 * @param[in] config UART 配置
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - 其他: UART 驱动初始化失败
 */
esp_err_t uart_host_link_init(const uart_host_link_config_t *config);

/**
 * @brief 从 UART 读取一批原始字节。
 *
 * @param[in] port UART 端口号
 * @param[out] buffer 接收缓冲区
 * @param[in] buffer_size 缓冲区容量
 * @param[in] timeout_ticks 阻塞等待时间
 * @param[out] bytes_read 实际读取到的字节数
 *
 * @return
 *      - ESP_OK: 调用成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 */
esp_err_t uart_host_link_read(uart_port_t port,
                              uint8_t *buffer,
                              size_t buffer_size,
                              TickType_t timeout_ticks,
                              size_t *bytes_read);

/**
 * @brief 向 UART 发送一帧原始字节流。
 *
 * 写接口内部使用互斥锁串行化，避免多个上下文同时写入时把协议帧交织。
 *
 * @param[in] port UART 端口号
 * @param[in] data 待发送数据
 * @param[in] length 数据长度
 *
 * @return
 *      - ESP_OK: 发送成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_FAIL: 驱动写入长度异常
 */
esp_err_t uart_host_link_write(uart_port_t port, const uint8_t *data, size_t length);
