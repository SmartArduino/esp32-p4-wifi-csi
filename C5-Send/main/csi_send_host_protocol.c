#include "csi_send_host_protocol.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"
#include "soc/uart_pins.h"

#define SEND_HOST_MAGIC_0          'S'
#define SEND_HOST_MAGIC_1          'C'
#define SEND_HOST_VERSION          2
#define SEND_HOST_HEADER_SIZE      10
#define SEND_HOST_CRC_SIZE         2
#define SEND_HOST_MIN_FRAME_SIZE   (SEND_HOST_HEADER_SIZE + SEND_HOST_CRC_SIZE)
#define SEND_HOST_MAX_PAYLOAD_SIZE 2048
#define SEND_HOST_IO_CHUNK_SIZE    128
#define SEND_HOST_BUFFER_SIZE      (SEND_HOST_HEADER_SIZE + SEND_HOST_MAX_PAYLOAD_SIZE + SEND_HOST_CRC_SIZE)
#define SEND_HOST_JSON_BUFFER_SIZE (SEND_HOST_MAX_PAYLOAD_SIZE + 1)
#define SEND_HOST_RX_BUFFER_SIZE   4096
#define SEND_HOST_RX_DEBUG_DUMP_SIZE 64

typedef enum {
    SEND_HOST_MSG_REQUEST = 1,
    SEND_HOST_MSG_RESPONSE = 2,
    SEND_HOST_MSG_EVENT = 3,
} send_host_message_type_t;

typedef enum {
    SEND_HOST_CMD_HELLO = 0x01,
    SEND_HOST_CMD_GET_DEVICE_INFO = 0x02,
    SEND_HOST_CMD_GET_RUNTIME_STATUS = 0x03,
    SEND_HOST_CMD_GET_CONFIG = 0x04,
    SEND_HOST_CMD_SET_CONFIG = 0x05,
    SEND_HOST_CMD_START_CAPTURE = 0x06,
    SEND_HOST_CMD_STOP_CAPTURE = 0x07,
    SEND_HOST_CMD_SAVE_CONFIG = 0x08,
    SEND_HOST_CMD_REBOOT = 0x09,
    SEND_HOST_CMD_HEARTBEAT = 0x0A,
} send_host_command_t;

typedef enum {
    SEND_HOST_STATUS_OK = 0,
    SEND_HOST_STATUS_BAD_REQUEST = 1,
    SEND_HOST_STATUS_NOT_SUPPORTED = 2,
    SEND_HOST_STATUS_BUSY = 3,
    SEND_HOST_STATUS_INTERNAL_ERROR = 4,
} send_host_status_t;

typedef struct __attribute__((packed)) {
    uint8_t magic[2];
    uint8_t version;
    uint8_t message_type;
    uint8_t code;
    uint8_t status;
    uint16_t sequence_le;
    uint16_t payload_len_le;
} send_host_header_t;

typedef struct {
    csi_send_host_protocol_callbacks_t callbacks;
    uart_port_t uart_port;
    TaskHandle_t task_handle;
    bool started;
    uint8_t rx_stream[SEND_HOST_BUFFER_SIZE];
    size_t rx_stream_len;
    uint8_t tx_frame[SEND_HOST_BUFFER_SIZE];
    char json_payload[SEND_HOST_JSON_BUFFER_SIZE];
} send_host_context_t;

static const char *TAG = "send_host_proto";
static send_host_context_t s_context = {0};

/**
 * @brief 打印 UART 原始接收字节，用于确认 PC TX 是否真正进入 C5 RX。
 *
 * 串口助手调试时，如果发送任意字节后没有看到该日志，问题通常不在
 * 协议帧或 CRC，而在 COM 口选择、TX/RX 接线或 UART 引脚路由。
 */
static void log_rx_bytes(const uint8_t *data, size_t length)
{
    size_t dump_len = length;

    if (data == NULL || length == 0) {
        return;
    }

    if (dump_len > SEND_HOST_RX_DEBUG_DUMP_SIZE) {
        dump_len = SEND_HOST_RX_DEBUG_DUMP_SIZE;
    }

    ESP_LOGI(TAG, "uart rx raw bytes: len=%u dump_len=%u", (unsigned)length, (unsigned)dump_len);
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, data, dump_len, ESP_LOG_INFO);
}

static uint16_t crc16_ccitt(const uint8_t *data, size_t length)
{
    uint16_t crc = 0xFFFF;

    for (size_t i = 0; i < length; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            if ((crc & 0x8000U) != 0U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc <<= 1;
            }
        }
    }

    return crc;
}

static uint16_t read_u16_le(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static void write_u16_le(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value & 0xFFU);
    data[1] = (uint8_t)((value >> 8) & 0xFFU);
}

static send_host_status_t map_status(esp_err_t err)
{
    if (err == ESP_OK) {
        return SEND_HOST_STATUS_OK;
    }

    if (err == ESP_ERR_INVALID_ARG) {
        return SEND_HOST_STATUS_BAD_REQUEST;
    }

    if (err == ESP_ERR_NOT_SUPPORTED) {
        return SEND_HOST_STATUS_NOT_SUPPORTED;
    }

    if (err == ESP_ERR_INVALID_STATE || err == ESP_ERR_TIMEOUT) {
        return SEND_HOST_STATUS_BUSY;
    }

    return SEND_HOST_STATUS_INTERNAL_ERROR;
}

static const char *command_name(uint8_t code)
{
    switch ((send_host_command_t)code) {
    case SEND_HOST_CMD_HELLO:
        return "HELLO";
    case SEND_HOST_CMD_GET_DEVICE_INFO:
        return "GET_DEVICE_INFO";
    case SEND_HOST_CMD_GET_RUNTIME_STATUS:
        return "GET_RUNTIME_STATUS";
    case SEND_HOST_CMD_GET_CONFIG:
        return "GET_CONFIG";
    case SEND_HOST_CMD_SET_CONFIG:
        return "SET_CONFIG";
    case SEND_HOST_CMD_START_CAPTURE:
        return "START_CAPTURE";
    case SEND_HOST_CMD_STOP_CAPTURE:
        return "STOP_CAPTURE";
    case SEND_HOST_CMD_SAVE_CONFIG:
        return "SAVE_CONFIG";
    case SEND_HOST_CMD_REBOOT:
        return "REBOOT";
    case SEND_HOST_CMD_HEARTBEAT:
        return "HEARTBEAT";
    default:
        return "UNKNOWN";
    }
}

static esp_err_t send_frame(send_host_message_type_t message_type,
                            uint8_t code,
                            send_host_status_t status,
                            uint16_t sequence,
                            const uint8_t *payload,
                            size_t payload_len)
{
    send_host_header_t header = {
        .magic = {SEND_HOST_MAGIC_0, SEND_HOST_MAGIC_1},
        .version = SEND_HOST_VERSION,
        .message_type = (uint8_t)message_type,
        .code = code,
        .status = (uint8_t)status,
        .sequence_le = sequence,
        .payload_len_le = (uint16_t)payload_len,
    };
    size_t frame_len = 0;
    uint16_t crc = 0;

    ESP_RETURN_ON_FALSE(payload_len <= SEND_HOST_MAX_PAYLOAD_SIZE,
                        ESP_ERR_INVALID_ARG, TAG, "payload too large");

    memcpy(s_context.tx_frame, &header, sizeof(header));
    if (payload_len > 0 && payload != NULL) {
        memcpy(s_context.tx_frame + sizeof(header), payload, payload_len);
    }

    frame_len = sizeof(header) + payload_len + SEND_HOST_CRC_SIZE;
    crc = crc16_ccitt(s_context.tx_frame, sizeof(header) + payload_len);
    write_u16_le(s_context.tx_frame + sizeof(header) + payload_len, crc);

    ESP_LOGI(TAG,
             "tx frame: type=%u code=%s(0x%02X) status=%u seq=%u payload_len=%u",
             (unsigned)message_type,
             command_name(code),
             code,
             (unsigned)status,
             (unsigned)sequence,
             (unsigned)payload_len);

    int written = uart_write_bytes(s_context.uart_port, s_context.tx_frame, frame_len);
    return written == (int)frame_len ? ESP_OK : ESP_FAIL;
}

static esp_err_t send_json_response(uint8_t code,
                                    send_host_status_t status,
                                    uint16_t sequence,
                                    const char *json_payload)
{
    const uint8_t *payload = NULL;
    size_t payload_len = 0;

    if (json_payload != NULL && json_payload[0] != '\0') {
        payload = (const uint8_t *)json_payload;
        payload_len = strlen(json_payload);
    }

    return send_frame(SEND_HOST_MSG_RESPONSE, code, status, sequence, payload, payload_len);
}

static esp_err_t send_error_response(uint8_t code, uint16_t sequence, send_host_status_t status, const char *reason)
{
    char payload[160] = {0};

    if (reason == NULL || reason[0] == '\0') {
        return send_json_response(code, status, sequence, NULL);
    }

    if (snprintf(payload, sizeof(payload), "{\"error\":\"%s\"}", reason) >= (int)sizeof(payload)) {
        return ESP_ERR_NO_MEM;
    }

    return send_json_response(code, status, sequence, payload);
}

static esp_err_t handle_request(uint8_t code, uint16_t sequence, const uint8_t *payload, size_t payload_len)
{
    esp_err_t ret = ESP_OK;

    s_context.json_payload[0] = '\0';

    switch ((send_host_command_t)code) {
    case SEND_HOST_CMD_HELLO:
    case SEND_HOST_CMD_GET_DEVICE_INFO:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_device_info_json != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "device info callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_device_info_json(s_context.json_payload,
                                                                       sizeof(s_context.json_payload)),
                            TAG, "build device info failed");
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_GET_RUNTIME_STATUS:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_runtime_status_json != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "runtime status callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_runtime_status_json(s_context.json_payload,
                                                                          sizeof(s_context.json_payload)),
                            TAG, "build runtime status failed");
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_GET_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "config callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_config_json(s_context.json_payload,
                                                                  sizeof(s_context.json_payload)),
                            TAG, "build config failed");
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_SET_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.set_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "set config callback missing");
        ret = s_context.callbacks.set_config_json(payload, payload_len,
                                                  s_context.json_payload, sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return send_json_response(code, map_status(ret), sequence, s_context.json_payload);
        }
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_SAVE_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.save_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "save config callback missing");
        ret = s_context.callbacks.save_config_json(s_context.json_payload, sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return send_json_response(code, map_status(ret), sequence, s_context.json_payload);
        }
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_START_CAPTURE:
    case SEND_HOST_CMD_STOP_CAPTURE:
        ESP_RETURN_ON_FALSE(s_context.callbacks.set_send_enabled != NULL,
                            ESP_ERR_NOT_SUPPORTED, TAG, "send callback missing");
        ret = s_context.callbacks.set_send_enabled(code == SEND_HOST_CMD_START_CAPTURE,
                                                   s_context.json_payload,
                                                   sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return send_json_response(code, map_status(ret), sequence, s_context.json_payload);
        }
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, s_context.json_payload);

    case SEND_HOST_CMD_HEARTBEAT:
        return send_json_response(code, SEND_HOST_STATUS_OK, sequence, "{\"alive\":true}");

    case SEND_HOST_CMD_REBOOT:
        return ESP_ERR_NOT_SUPPORTED;

    default:
        return ESP_ERR_INVALID_ARG;
    }
}

static void process_one_frame(const uint8_t *frame_data, size_t frame_len)
{
    const send_host_header_t *header = (const send_host_header_t *)frame_data;
    uint16_t sequence = read_u16_le((const uint8_t *)&header->sequence_le);
    uint16_t payload_len = read_u16_le((const uint8_t *)&header->payload_len_le);
    const uint8_t *payload = frame_data + sizeof(*header);
    esp_err_t ret = ESP_OK;

    (void)frame_len;

    if (header->message_type != SEND_HOST_MSG_REQUEST) {
        ESP_LOGW(TAG, "ignore non-request frame: type=%u code=0x%02X", header->message_type, header->code);
        return;
    }

    ESP_LOGI(TAG, "rx request: code=%s(0x%02X) seq=%u payload_len=%u",
             command_name(header->code), header->code, (unsigned)sequence, (unsigned)payload_len);

    ret = handle_request(header->code, sequence, payload, payload_len);
    if (ret == ESP_OK) {
        return;
    }

    send_host_status_t status = map_status(ret);
    const char *reason = (status == SEND_HOST_STATUS_NOT_SUPPORTED) ? "not supported" : esp_err_to_name(ret);
    esp_err_t send_ret = send_error_response(header->code, sequence, status, reason);
    if (send_ret != ESP_OK) {
        ESP_LOGW(TAG, "send error response failed: code=0x%02X err=%s", header->code, esp_err_to_name(send_ret));
    }
}

static void consume_rx_stream(void)
{
    while (true) {
        size_t start_index = 0;

        if (s_context.rx_stream_len < SEND_HOST_MIN_FRAME_SIZE) {
            return;
        }

        while (start_index + 1 < s_context.rx_stream_len) {
            if (s_context.rx_stream[start_index] == SEND_HOST_MAGIC_0
                    && s_context.rx_stream[start_index + 1] == SEND_HOST_MAGIC_1) {
                break;
            }
            ++start_index;
        }

        if (start_index + 1 >= s_context.rx_stream_len) {
            s_context.rx_stream[0] = s_context.rx_stream[s_context.rx_stream_len - 1];
            s_context.rx_stream_len = 1;
            return;
        }

        if (start_index > 0) {
            memmove(s_context.rx_stream,
                    s_context.rx_stream + start_index,
                    s_context.rx_stream_len - start_index);
            s_context.rx_stream_len -= start_index;
        }

        if (s_context.rx_stream_len < SEND_HOST_MIN_FRAME_SIZE) {
            return;
        }

        const send_host_header_t *header = (const send_host_header_t *)s_context.rx_stream;
        uint16_t payload_len = read_u16_le((const uint8_t *)&header->payload_len_le);
        size_t total_len = sizeof(*header) + payload_len + SEND_HOST_CRC_SIZE;

        if (header->version != SEND_HOST_VERSION
                || header->message_type < SEND_HOST_MSG_REQUEST
                || header->message_type > SEND_HOST_MSG_EVENT
                || payload_len > SEND_HOST_MAX_PAYLOAD_SIZE) {
            memmove(s_context.rx_stream, s_context.rx_stream + 1, s_context.rx_stream_len - 1);
            s_context.rx_stream_len -= 1;
            continue;
        }

        if (s_context.rx_stream_len < total_len) {
            return;
        }

        uint16_t expected_crc = crc16_ccitt(s_context.rx_stream, sizeof(*header) + payload_len);
        uint16_t actual_crc = read_u16_le(s_context.rx_stream + sizeof(*header) + payload_len);
        if (actual_crc != expected_crc) {
            ESP_LOGW(TAG, "drop frame due to crc mismatch: expect=0x%04X actual=0x%04X",
                     expected_crc, actual_crc);
            memmove(s_context.rx_stream, s_context.rx_stream + 1, s_context.rx_stream_len - 1);
            s_context.rx_stream_len -= 1;
            continue;
        }

        process_one_frame(s_context.rx_stream, total_len);
        memmove(s_context.rx_stream, s_context.rx_stream + total_len, s_context.rx_stream_len - total_len);
        s_context.rx_stream_len -= total_len;
    }
}

static void protocol_task(void *arg)
{
    uint8_t read_buffer[SEND_HOST_IO_CHUNK_SIZE] = {0};

    (void)arg;

    while (true) {
        int read_len = uart_read_bytes(s_context.uart_port,
                                       read_buffer,
                                       sizeof(read_buffer),
                                       pdMS_TO_TICKS(100));
        if (read_len <= 0) {
            continue;
        }

        log_rx_bytes(read_buffer, (size_t)read_len);

        if (s_context.rx_stream_len + (size_t)read_len > sizeof(s_context.rx_stream)) {
            ESP_LOGW(TAG, "rx stream overflow, drop buffered data");
            s_context.rx_stream_len = 0;
        }

        memcpy(s_context.rx_stream + s_context.rx_stream_len, read_buffer, (size_t)read_len);
        s_context.rx_stream_len += (size_t)read_len;
        consume_rx_stream();
    }
}

esp_err_t csi_send_host_protocol_start(uart_port_t uart_port,
                                       int baud_rate,
                                       const csi_send_host_protocol_callbacks_t *callbacks)
{
    if (callbacks == NULL
            || callbacks->build_device_info_json == NULL
            || callbacks->build_runtime_status_json == NULL
            || callbacks->build_config_json == NULL
            || callbacks->set_config_json == NULL
            || callbacks->save_config_json == NULL
            || callbacks->set_send_enabled == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_context.started) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_context, 0, sizeof(s_context));
    s_context.callbacks = *callbacks;
    s_context.uart_port = uart_port;

    const uart_config_t uart_config = {
        .baud_rate = baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_RETURN_ON_ERROR(uart_param_config(uart_port, &uart_config), TAG, "uart_param_config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(uart_port,
                                     U0TXD_GPIO_NUM,
                                     U0RXD_GPIO_NUM,
                                     UART_PIN_NO_CHANGE,
                                     UART_PIN_NO_CHANGE),
                        TAG,
                        "uart_set_pin failed");
    ESP_RETURN_ON_ERROR(uart_driver_install(uart_port,
                                            SEND_HOST_RX_BUFFER_SIZE,
                                            SEND_HOST_BUFFER_SIZE,
                                            0,
                                            NULL,
                                            0),
                        TAG,
                        "uart_driver_install failed");
    ESP_RETURN_ON_FALSE(xTaskCreate(protocol_task,
                                    "send_host_proto",
                                    4096,
                                    NULL,
                                    8,
                                    &s_context.task_handle) == pdPASS,
                        ESP_ERR_NO_MEM,
                        TAG,
                        "create protocol task failed");

    s_context.started = true;
    ESP_LOGI(TAG,
             "temporary host protocol started on UART%d at %d baud, tx_gpio=%d rx_gpio=%d",
             uart_port,
             baud_rate,
             U0TXD_GPIO_NUM,
             U0RXD_GPIO_NUM);
    return ESP_OK;
}
