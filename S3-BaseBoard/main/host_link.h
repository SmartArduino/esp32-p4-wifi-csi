#pragma once

#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "esp_err.h"

/**
 * @brief 上位机协议服务使用的字节流链路接口。
 *
 * 协议层只依赖“读取一批字节”和“写入一批字节”两个动作，具体底层
 * 可以是 UART、USB CDC 或后续其他 USB 传输方式。这样可以保持现有
 * `SC` 帧格式和命令分发逻辑不随物理链路迁移而变化。
 */
typedef struct {
    const char *name;
    esp_err_t (*init)(void *context);
    esp_err_t (*read)(void *context,
                      uint8_t *buffer,
                      size_t buffer_size,
                      TickType_t timeout_ticks,
                      size_t *bytes_read);
    esp_err_t (*write)(void *context, const uint8_t *data, size_t length);
    void *context;
} host_link_t;
