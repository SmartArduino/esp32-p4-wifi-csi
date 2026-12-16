/*
 * SPSC 字节环形缓冲(单生产者/单消费者)。
 *
 * USB Host data_cb 在中断上下文把字节搬进来; parser_task 在自己的上下文读出去。
 * 读侧只看 write_idx, 写侧只看 read_idx, 索引访问之间用 short critical section
 * 避免读出半更新。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 静态分配 SPSC ring buffer(调用者提供 storage)。
 */
typedef struct {
    uint8_t *storage;
    size_t   capacity;          /* 必须是 2 的幂, 简化取模 */
    size_t   read_idx;          /* 消费者 */
    size_t   write_idx;         /* 生产者 */
    portMUX_TYPE mux;
} ring_buffer_t;

/**
 * @brief 用调用者提供的 storage 初始化 ring buffer。
 *        capacity 必须是 2 的幂, 否则按 0 返回 ESP_ERR_INVALID_ARG。
 */
esp_err_t ring_buffer_init(ring_buffer_t *rb, uint8_t *storage, size_t capacity);

/* 生产者(USB Host data_cb) — 0 表示无空间; data_len 为 0 返回 0。 */
size_t ring_buffer_write(ring_buffer_t *rb, const uint8_t *data, size_t data_len);

/* 消费者(parser_task) — 0 表示无数据; 读到一帧就返回; 不阻塞。 */
size_t ring_buffer_read(ring_buffer_t *rb, uint8_t *out, size_t out_capacity);

/* 当前已写入但未消费的字节数。 */
size_t ring_buffer_available(const ring_buffer_t *rb);

#ifdef __cplusplus
}
#endif
