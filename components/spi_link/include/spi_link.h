#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "esp_err.h"

#define SPI_LINK_MAX_TRANSFER_CAPACITY    2048U
#define SPI_LINK_DEFAULT_RESPONSE_GAP_US  100U

typedef esp_err_t (*spi_link_master_select_fn)(void *context, uint8_t device_id);
typedef esp_err_t (*spi_link_master_deselect_fn)(void *context);
typedef esp_err_t (*spi_link_master_transfer_fn)(void *context, const void *tx_data, void *rx_data, size_t len);

typedef struct {
    void *context;
    spi_link_master_select_fn select_device;
    spi_link_master_deselect_fn deselect_all;
    spi_link_master_transfer_fn transfer_bytes;
    uint32_t response_gap_us;
    size_t transfer_capacity;
} spi_link_master_config_t;

typedef struct {
    spi_link_master_config_t config;
    uint8_t tx_buffer[SPI_LINK_MAX_TRANSFER_CAPACITY];
    uint8_t rx_buffer[SPI_LINK_MAX_TRANSFER_CAPACITY];
    bool initialized;
} spi_link_master_t;

typedef esp_err_t (*spi_link_slave_on_request_fn)(void *context,
                                                  const uint8_t *request,
                                                  size_t request_len,
                                                  uint8_t *response,
                                                  size_t response_capacity,
                                                  size_t *response_len);

typedef struct {
    spi_host_device_t host_id;
    gpio_num_t mosi_io_num;
    gpio_num_t miso_io_num;
    gpio_num_t sclk_io_num;
    gpio_num_t cs_io_num;
    gpio_num_t quadwp_io_num;
    gpio_num_t quadhd_io_num;
    size_t transfer_capacity;
    size_t command_length;
    uint32_t task_priority;
    const char *task_name;
} spi_link_slave_config_t;

esp_err_t spi_link_master_init(spi_link_master_t *master, const spi_link_master_config_t *config);

esp_err_t spi_link_master_exchange(spi_link_master_t *master, uint8_t device_id,
                                   const void *request, size_t request_len,
                                   void *response, size_t response_len);

/**
 * @brief 只执行两阶段协议中的“读取响应”事务。
 *
 * 当主机第一次读取响应过早而读到全 0 占位数据时，应优先用本接口
 * 追加一次 dummy 读取，而不是重新发送请求。这样可以避免从机仍处于
 * `SEND_RESPONSE` 相位时又收到一条请求，导致相位重同步和旧响应丢失。
 */
esp_err_t spi_link_master_fetch_response(spi_link_master_t *master, uint8_t device_id,
                                         void *response, size_t response_len);

esp_err_t spi_link_slave_start(const spi_link_slave_config_t *config,
                               spi_link_slave_on_request_fn on_request,
                               void *context);
