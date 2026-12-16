#include "uart_host_link.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "uart_host_link";
static SemaphoreHandle_t s_uart_write_mutex = NULL;

esp_err_t uart_host_link_init(const uart_host_link_config_t *config)
{
    uart_config_t uart_config = {0};

    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_uart_write_mutex == NULL) {
        s_uart_write_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_uart_write_mutex != NULL, ESP_ERR_NO_MEM, TAG, "create uart write mutex failed");
    }

    uart_config.baud_rate = config->baud_rate;
    uart_config.data_bits = UART_DATA_8_BITS;
    uart_config.parity = UART_PARITY_DISABLE;
    uart_config.stop_bits = UART_STOP_BITS_1;
    uart_config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_config.source_clk = UART_SCLK_DEFAULT;

    ESP_RETURN_ON_ERROR(uart_driver_install(config->port,
                                            (int)config->rx_buffer_size,
                                            (int)config->tx_buffer_size,
                                            0,
                                            NULL,
                                            0),
                        TAG,
                        "uart_driver_install failed");
    ESP_RETURN_ON_ERROR(uart_param_config(config->port, &uart_config), TAG, "uart_param_config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(config->port,
                                     config->tx_io_num,
                                     config->rx_io_num,
                                     UART_PIN_NO_CHANGE,
                                     UART_PIN_NO_CHANGE),
                        TAG,
                        "uart_set_pin failed");
    ESP_RETURN_ON_ERROR(uart_flush_input(config->port), TAG, "uart_flush_input failed");
    ESP_LOGI(TAG,
             "UART host link ready: port=%d baud=%d tx=%d rx=%d",
             config->port,
             config->baud_rate,
             config->tx_io_num,
             config->rx_io_num);
    return ESP_OK;
}

esp_err_t uart_host_link_read(uart_port_t port,
                              uint8_t *buffer,
                              size_t buffer_size,
                              TickType_t timeout_ticks,
                              size_t *bytes_read)
{
    int read_len = 0;

    if (buffer == NULL || buffer_size == 0 || bytes_read == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    read_len = uart_read_bytes(port, buffer, (uint32_t)buffer_size, timeout_ticks);
    if (read_len < 0) {
        return ESP_FAIL;
    }

    *bytes_read = (size_t)read_len;
    return ESP_OK;
}

esp_err_t uart_host_link_write(uart_port_t port, const uint8_t *data, size_t length)
{
    int written = 0;

    if (data == NULL || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_FALSE(s_uart_write_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "uart link not initialized");

    xSemaphoreTake(s_uart_write_mutex, portMAX_DELAY);
    written = uart_write_bytes(port, data, (uint32_t)length);
    xSemaphoreGive(s_uart_write_mutex);

    if (written != (int)length) {
        ESP_LOGW(TAG, "uart_write_bytes short write: expect=%u actual=%d", (unsigned)length, written);
        return ESP_FAIL;
    }

    return ESP_OK;
}
