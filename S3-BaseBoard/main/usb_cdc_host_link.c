#include "usb_cdc_host_link.h"

#include <stdbool.h>
#include <inttypes.h>
#include <string.h>

#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

#define USB_CDC_HOST_LINK_PORT          TINYUSB_CDC_ACM_0
#define USB_CDC_HOST_LINK_RX_CHUNK_SIZE 128
#define USB_CDC_HOST_LINK_RX_QUEUE_DEPTH 40
#define USB_CDC_HOST_LINK_WRITE_TIMEOUT_MS 1000

typedef struct {
    uint8_t data[USB_CDC_HOST_LINK_RX_CHUNK_SIZE];
    size_t length;
} usb_cdc_rx_chunk_t;

static const char *TAG = "usb_cdc_host";
static QueueHandle_t s_rx_queue = NULL;
static StaticQueue_t s_rx_queue_buffer;
static uint8_t s_rx_queue_storage[USB_CDC_HOST_LINK_RX_QUEUE_DEPTH * sizeof(usb_cdc_rx_chunk_t)];
static SemaphoreHandle_t s_write_mutex = NULL;
static bool s_initialized = false;
static uint32_t s_dropped_rx_chunks = 0;

/**
 * @brief 将 TinyUSB 回调中可读的数据搬运到固定容量队列。
 *
 * 回调上下文不直接解析协议帧，只做短小的字节搬运，避免把 TinyUSB
 * 事件处理和上位机协议状态机耦合在一起。队列满时丢弃整块数据并
 * 限频告警，协议层会依靠 magic 和 CRC 重新同步。
 *
 * @param[in] itf CDC ACM 接口编号
 * @param[in] event TinyUSB CDC 事件
 */
static void usb_cdc_host_link_rx_callback(int itf, cdcacm_event_t *event)
{
    (void)event;

    while (true) {
        usb_cdc_rx_chunk_t chunk = {0};
        esp_err_t ret = tinyusb_cdcacm_read(itf, chunk.data, sizeof(chunk.data), &chunk.length);

        if (ret != ESP_OK || chunk.length == 0) {
            return;
        }

        if (s_rx_queue == NULL || xQueueSend(s_rx_queue, &chunk, 0) != pdTRUE) {
            uint32_t dropped = ++s_dropped_rx_chunks;

            if ((dropped & 0x0FU) == 1U) {
                ESP_LOGW(TAG, "usb cdc rx queue full, dropped_chunks=%" PRIu32, dropped);
            }
        }

        if (chunk.length < sizeof(chunk.data)) {
            return;
        }
    }
}

/**
 * @brief 记录 CDC 线状态变化，辅助确认上位机是否已经打开虚拟串口。
 *
 * Windows 上 `pyserial` 打开端口时通常会改变 DTR/RTS。该日志不参与
 * 传输控制，只用于实机联调时判断设备枚举和端口打开状态。
 *
 * @param[in] itf CDC ACM 接口编号
 * @param[in] event TinyUSB CDC 事件
 */
static void usb_cdc_host_link_line_state_callback(int itf, cdcacm_event_t *event)
{
    ESP_LOGI(TAG,
             "cdc line state changed: itf=%d dtr=%d rts=%d",
             itf,
             event->line_state_changed_data.dtr,
             event->line_state_changed_data.rts);
}

esp_err_t usb_cdc_host_link_init(void *context)
{
    (void)context;

    if (s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    s_rx_queue = xQueueCreateStatic(USB_CDC_HOST_LINK_RX_QUEUE_DEPTH,
                                    sizeof(usb_cdc_rx_chunk_t),
                                    s_rx_queue_storage,
                                    &s_rx_queue_buffer);
    ESP_RETURN_ON_FALSE(s_rx_queue != NULL, ESP_ERR_NO_MEM, TAG, "create usb cdc rx queue failed");

    s_write_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_write_mutex != NULL, ESP_ERR_NO_MEM, TAG, "create usb cdc write mutex failed");

    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tusb_cfg), TAG, "tinyusb_driver_install failed");

    const tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = USB_CDC_HOST_LINK_PORT,
        .callback_rx = usb_cdc_host_link_rx_callback,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = usb_cdc_host_link_line_state_callback,
        .callback_line_coding_changed = NULL,
    };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&acm_cfg), TAG, "tinyusb_cdcacm_init failed");

    s_initialized = true;
    ESP_LOGI(TAG, "USB CDC host link ready: port=%d", USB_CDC_HOST_LINK_PORT);
    return ESP_OK;
}

esp_err_t usb_cdc_host_link_read(void *context,
                                 uint8_t *buffer,
                                 size_t buffer_size,
                                 TickType_t timeout_ticks,
                                 size_t *bytes_read)
{
    usb_cdc_rx_chunk_t chunk = {0};

    (void)context;

    if (buffer == NULL || buffer_size == 0 || bytes_read == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *bytes_read = 0;
    ESP_RETURN_ON_FALSE(s_rx_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "usb cdc link not initialized");

    if (xQueueReceive(s_rx_queue, &chunk, timeout_ticks) != pdTRUE) {
        return ESP_OK;
    }

    if (chunk.length > buffer_size) {
        chunk.length = buffer_size;
    }

    memcpy(buffer, chunk.data, chunk.length);
    *bytes_read = chunk.length;
    return ESP_OK;
}

esp_err_t usb_cdc_host_link_write(void *context, const uint8_t *data, size_t length)
{
    esp_err_t ret = ESP_OK;
    size_t offset = 0;

    (void)context;

    if (data == NULL || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_FALSE(s_write_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "usb cdc link not initialized");

    xSemaphoreTake(s_write_mutex, portMAX_DELAY);
    while (offset < length) {
        size_t queued = tinyusb_cdcacm_write_queue(USB_CDC_HOST_LINK_PORT,
                                                   data + offset,
                                                   length - offset);
        if (queued > 0) {
            offset += queued;
        }

        /*
         * TinyUSB CDC 的 TX FIFO 可能小于一帧上位机协议响应。每次队列满或
         * 有新数据入队后都主动 flush，循环推进直到整帧全部交给 USB 栈。
         */
        ret = tinyusb_cdcacm_write_flush(USB_CDC_HOST_LINK_PORT,
                                         pdMS_TO_TICKS(USB_CDC_HOST_LINK_WRITE_TIMEOUT_MS));
        if (ret != ESP_OK) {
            break;
        }

        if (queued == 0) {
            vTaskDelay(1);
        }
    }
    xSemaphoreGive(s_write_mutex);

    if (ret != ESP_OK) {
        ESP_LOGW(TAG,
                 "usb cdc write failed: len=%u sent=%u err=%s",
                 (unsigned)length,
                 (unsigned)offset,
                 esp_err_to_name(ret));
    }

    return ret;
}
