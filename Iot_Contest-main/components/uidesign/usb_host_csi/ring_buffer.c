/*
 * SPSC ring buffer 实现。
 *
 * 取模用位与(capacity 是 2 的幂)。生产者和消费者之间通过
 * portMUX_TYPE critical section 同步, 临界区只保护索引读写。
 */

#include "ring_buffer.h"

#include <string.h>

#include "esp_check.h"

esp_err_t ring_buffer_init(ring_buffer_t *rb, uint8_t *storage, size_t capacity)
{
    ESP_RETURN_ON_FALSE(rb != NULL, ESP_ERR_INVALID_ARG, "ringbuf", "null rb");
    ESP_RETURN_ON_FALSE(storage != NULL, ESP_ERR_INVALID_ARG, "ringbuf", "null storage");
    ESP_RETURN_ON_FALSE(capacity > 1 && (capacity & (capacity - 1)) == 0,
                        ESP_ERR_INVALID_ARG,
                        "ringbuf",
                        "capacity must be power of two, got %u",
                        (unsigned)capacity);

    rb->storage   = storage;
    rb->capacity  = capacity;
    rb->read_idx  = 0;
    rb->write_idx = 0;
    rb->mux       = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    return ESP_OK;
}

size_t ring_buffer_write(ring_buffer_t *rb, const uint8_t *data, size_t data_len)
{
    if (rb == NULL || data == NULL || data_len == 0) {
        return 0;
    }

    size_t written = 0;
    taskENTER_CRITICAL(&rb->mux);
    size_t w = rb->write_idx;
    size_t r = rb->read_idx;
    while (written < data_len) {
        size_t next = (w + 1) & (rb->capacity - 1);
        if (next == r) {
            break; /* 满 */
        }
        rb->storage[w] = data[written];
        w = next;
        written++;
    }
    rb->write_idx = w;
    taskEXIT_CRITICAL(&rb->mux);
    return written;
}

size_t ring_buffer_read(ring_buffer_t *rb, uint8_t *out, size_t out_capacity)
{
    if (rb == NULL || out == NULL || out_capacity == 0) {
        return 0;
    }

    size_t read_n = 0;
    taskENTER_CRITICAL(&rb->mux);
    size_t r = rb->read_idx;
    size_t w = rb->write_idx;
    while (read_n < out_capacity && r != w) {
        out[read_n] = rb->storage[r];
        r = (r + 1) & (rb->capacity - 1);
        read_n++;
    }
    rb->read_idx = r;
    taskEXIT_CRITICAL(&rb->mux);
    return read_n;
}

size_t ring_buffer_available(const ring_buffer_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    /* 索引读取是 word size, 在 ESP32-P4 (RISC-V) 上是原子的, 不进临界区 */
    return (rb->write_idx - rb->read_idx) & (rb->capacity - 1);
}
