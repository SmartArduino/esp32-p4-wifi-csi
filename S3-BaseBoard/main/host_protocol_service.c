#include "host_protocol_service.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"

#define HOST_PROTOCOL_MAGIC_0             'S'
#define HOST_PROTOCOL_MAGIC_1             'C'
#define HOST_PROTOCOL_VERSION             3
#define HOST_PROTOCOL_HEADER_SIZE         10
#define HOST_PROTOCOL_CRC_SIZE            2
#define HOST_PROTOCOL_MIN_FRAME_SIZE      (HOST_PROTOCOL_HEADER_SIZE + HOST_PROTOCOL_CRC_SIZE)
#define HOST_PROTOCOL_MAX_PAYLOAD_SIZE    4096
#define HOST_PROTOCOL_IO_CHUNK_SIZE       512
#define HOST_PROTOCOL_BUFFER_SIZE         (HOST_PROTOCOL_HEADER_SIZE + HOST_PROTOCOL_MAX_PAYLOAD_SIZE + HOST_PROTOCOL_CRC_SIZE)
#define HOST_PROTOCOL_JSON_BUFFER_SIZE    (HOST_PROTOCOL_MAX_PAYLOAD_SIZE + 1)
#define HOST_PROTOCOL_RX_DEBUG_LOG_ENABLE 0
#define HOST_PROTOCOL_RX_DEBUG_DUMP_SIZE  64
#define HOST_PROTOCOL_TASK_STACK_BYTES    8192

typedef enum {
    HOST_MSG_TYPE_REQUEST = 1,
    HOST_MSG_TYPE_RESPONSE = 2,
    HOST_MSG_TYPE_EVENT = 3,
} host_message_type_t;

typedef enum {
    HOST_CMD_HELLO = 0x01,
    HOST_CMD_GET_DEVICE_INFO = 0x02,
    HOST_CMD_GET_RUNTIME_STATUS = 0x03,
    HOST_CMD_GET_CONFIG = 0x04,
    HOST_CMD_SET_CONFIG = 0x05,
    HOST_CMD_START_CAPTURE = 0x06,
    HOST_CMD_STOP_CAPTURE = 0x07,
    HOST_CMD_SAVE_CONFIG = 0x08,
    HOST_CMD_REBOOT = 0x09,
    HOST_CMD_HEARTBEAT = 0x0A,
    HOST_CMD_APPLY_RECEIVER_CONFIG = 0x0B,
    HOST_CMD_GET_CAPTURE_STATUS = 0x0C,
    HOST_CMD_LIST_CAPTURE_FILES = 0x0D,
    HOST_CMD_READ_CAPTURE_FILE_CHUNK = 0x0E,
    HOST_CMD_DELETE_CAPTURE_FILES = 0x0F,
    HOST_CMD_LIST_SD_DIRECTORY = 0x20,
    HOST_CMD_READ_SD_FILE = 0x21,
    HOST_CMD_DELETE_SD_ENTRY = 0x22,
} host_command_t;

typedef enum {
    HOST_EVENT_LOG = 0x80,
    HOST_EVENT_STATUS_PUSH = 0x81,
    HOST_EVENT_CSI_PUSH = 0x82,
} host_event_code_t;

typedef enum {
    HOST_STATUS_OK = 0,
    HOST_STATUS_BAD_REQUEST = 1,
    HOST_STATUS_NOT_SUPPORTED = 2,
    HOST_STATUS_BUSY = 3,
    HOST_STATUS_INTERNAL_ERROR = 4,
} host_status_code_t;

typedef struct __attribute__((packed)) {
    uint8_t magic[2];
    uint8_t version;
    uint8_t message_type;
    uint8_t code;
    uint8_t status;
    uint16_t sequence_le;
    uint16_t payload_len_le;
} host_protocol_header_t;

typedef struct {
    host_protocol_service_callbacks_t callbacks;
    host_link_t link;
    TaskHandle_t task_handle;
    bool started;
    uint8_t rx_stream[HOST_PROTOCOL_BUFFER_SIZE];
    size_t rx_stream_len;
    uint8_t tx_frame[HOST_PROTOCOL_BUFFER_SIZE];
    uint8_t binary_payload[HOST_PROTOCOL_MAX_PAYLOAD_SIZE];
    char json_payload[HOST_PROTOCOL_JSON_BUFFER_SIZE];
    SemaphoreHandle_t tx_mutex;
} host_protocol_service_context_t;

static const char *TAG = "host_protocol";
static host_protocol_service_context_t s_context = {0};

/**
 * @brief 输出上位机链路原始接收字节，辅助链路联调。
 *
 * 该日志只打印最多前 64 字节，避免误发大包时刷屏。默认关闭，只有在
 * 需要排查串口帧边界、CRC 或粘包问题时才临时打开。
 *
 * @param[in] data 原始字节缓冲区
 * @param[in] length 原始字节长度
 */
static void host_protocol_log_rx_bytes(const uint8_t *data, size_t length)
{
#if HOST_PROTOCOL_RX_DEBUG_LOG_ENABLE
    size_t dump_len = length;

    if (data == NULL || length == 0) {
        return;
    }

    if (dump_len > HOST_PROTOCOL_RX_DEBUG_DUMP_SIZE) {
        dump_len = HOST_PROTOCOL_RX_DEBUG_DUMP_SIZE;
    }

    ESP_LOGI(TAG, "host link rx raw bytes: len=%u dump_len=%u", (unsigned)length, (unsigned)dump_len);
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, data, dump_len, ESP_LOG_INFO);
#else
    (void)data;
    (void)length;
#endif
}

static uint16_t host_protocol_crc16_ccitt(const uint8_t *data, size_t length)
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

static uint16_t host_protocol_read_u16_le(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static void host_protocol_write_u16_le(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value & 0xFFU);
    data[1] = (uint8_t)((value >> 8) & 0xFFU);
}

static host_status_code_t host_protocol_map_status(esp_err_t err)
{
    if (err == ESP_OK) {
        return HOST_STATUS_OK;
    }

    if (err == ESP_ERR_INVALID_ARG) {
        return HOST_STATUS_BAD_REQUEST;
    }

    if (err == ESP_ERR_NOT_SUPPORTED) {
        return HOST_STATUS_NOT_SUPPORTED;
    }

    if (err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_STATE) {
        return HOST_STATUS_BUSY;
    }

    return HOST_STATUS_INTERNAL_ERROR;
}

/**
 * @brief 将上位机命令码转换为日志中可读的命令名。
 *
 * 串口助手联调时，看到命令名比只看十六进制 `code` 更容易判断
 * 固件是否真正解析到了期望的请求。
 *
 * @param[in] code 命令码
 *
 * @return 命令码对应的常量字符串
 */
static const char *host_protocol_command_name(uint8_t code)
{
    switch ((host_command_t)code) {
    case HOST_CMD_HELLO:
        return "HELLO";
    case HOST_CMD_GET_DEVICE_INFO:
        return "GET_DEVICE_INFO";
    case HOST_CMD_GET_RUNTIME_STATUS:
        return "GET_RUNTIME_STATUS";
    case HOST_CMD_GET_CONFIG:
        return "GET_CONFIG";
    case HOST_CMD_SET_CONFIG:
        return "SET_CONFIG";
    case HOST_CMD_START_CAPTURE:
        return "START_CAPTURE";
    case HOST_CMD_STOP_CAPTURE:
        return "STOP_CAPTURE";
    case HOST_CMD_SAVE_CONFIG:
        return "SAVE_CONFIG";
    case HOST_CMD_REBOOT:
        return "REBOOT";
    case HOST_CMD_HEARTBEAT:
        return "HEARTBEAT";
    case HOST_CMD_APPLY_RECEIVER_CONFIG:
        return "APPLY_RECEIVER_CONFIG";
    case HOST_CMD_GET_CAPTURE_STATUS:
        return "GET_CAPTURE_STATUS";
    case HOST_CMD_LIST_CAPTURE_FILES:
        return "LIST_CAPTURE_FILES";
    case HOST_CMD_READ_CAPTURE_FILE_CHUNK:
        return "READ_CAPTURE_FILE_CHUNK";
    case HOST_CMD_DELETE_CAPTURE_FILES:
        return "DELETE_CAPTURE_FILES";
    default:
        return "UNKNOWN";
    }
}

static esp_err_t host_protocol_send_frame(host_message_type_t message_type,
                                          uint8_t code,
                                          host_status_code_t status,
                                          uint16_t sequence,
                                          const uint8_t *payload,
                                          size_t payload_len)
{
    host_protocol_header_t header = {
        .magic = {HOST_PROTOCOL_MAGIC_0, HOST_PROTOCOL_MAGIC_1},
        .version = HOST_PROTOCOL_VERSION,
        .message_type = (uint8_t)message_type,
        .code = code,
        .status = (uint8_t)status,
        .sequence_le = sequence,
        .payload_len_le = (uint16_t)payload_len,
    };
    uint16_t crc = 0;
    size_t frame_len = 0;

    ESP_RETURN_ON_FALSE(payload_len <= HOST_PROTOCOL_MAX_PAYLOAD_SIZE, ESP_ERR_INVALID_ARG, TAG, "payload too large");
    /* Protect frame construction as well as write; a mutex owned by another
     * task must never be treated as permission to use the shared buffer. */
    ESP_RETURN_ON_FALSE(s_context.tx_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "TX mutex missing");
    if (xSemaphoreTake(s_context.tx_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    memcpy(s_context.tx_frame, &header, sizeof(header));
    if (payload_len > 0 && payload != NULL) {
        memcpy(s_context.tx_frame + sizeof(header), payload, payload_len);
    }

    frame_len = sizeof(header) + payload_len + HOST_PROTOCOL_CRC_SIZE;
    crc = host_protocol_crc16_ccitt(s_context.tx_frame, sizeof(header) + payload_len);
    host_protocol_write_u16_le(s_context.tx_frame + sizeof(header) + payload_len, crc);
    ESP_LOGD(TAG,
             "tx frame: type=%u code=%s(0x%02X) status=%u seq=%u payload_len=%u",
             (unsigned)message_type,
             host_protocol_command_name(code),
             code,
             (unsigned)status,
             (unsigned)sequence,
             (unsigned)payload_len);
    esp_err_t ret = s_context.link.write(s_context.link.context, s_context.tx_frame, frame_len);
    xSemaphoreGive(s_context.tx_mutex);
    return ret;
}

static esp_err_t host_protocol_send_json_response(uint8_t code,
                                                  host_status_code_t status,
                                                  uint16_t sequence,
                                                  const char *json_payload)
{
    const uint8_t *payload = NULL;
    size_t payload_len = 0;

    if (json_payload != NULL && json_payload[0] != '\0') {
        payload = (const uint8_t *)json_payload;
        payload_len = strlen(json_payload);
    }

    return host_protocol_send_frame(HOST_MSG_TYPE_RESPONSE, code, status, sequence, payload, payload_len);
}

static esp_err_t host_protocol_send_error_response(uint8_t code, uint16_t sequence, host_status_code_t status, const char *reason)
{
    char payload[160] = {0};

    if (reason == NULL || reason[0] == '\0') {
        return host_protocol_send_json_response(code, status, sequence, NULL);
    }

    if (snprintf(payload, sizeof(payload), "{\"error\":\"%s\"}", reason) >= (int)sizeof(payload)) {
        return ESP_ERR_NO_MEM;
    }

    return host_protocol_send_json_response(code, status, sequence, payload);
}

static esp_err_t host_protocol_send_status_push(void)
{
    esp_err_t ret = ESP_OK;

    if (s_context.callbacks.build_runtime_status_json == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    s_context.json_payload[0] = '\0';
    ret = s_context.callbacks.build_runtime_status_json(s_context.json_payload, sizeof(s_context.json_payload));
    if (ret != ESP_OK) {
        return ret;
    }

    return host_protocol_send_frame(HOST_MSG_TYPE_EVENT,
                                    HOST_EVENT_STATUS_PUSH,
                                    HOST_STATUS_OK,
                                    0,
                                    (const uint8_t *)s_context.json_payload,
                                    strlen(s_context.json_payload));
}

static esp_err_t host_protocol_handle_request(uint8_t code, uint16_t sequence, const uint8_t *payload, size_t payload_len)
{
    esp_err_t ret = ESP_OK;

    s_context.json_payload[0] = '\0';

    switch ((host_command_t)code) {
    case HOST_CMD_HELLO:
    case HOST_CMD_GET_DEVICE_INFO:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_device_info_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "device info callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_device_info_json(s_context.json_payload,
                                                                       sizeof(s_context.json_payload)),
                            TAG,
                            "build device info failed");
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_GET_RUNTIME_STATUS:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_runtime_status_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "runtime status callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_runtime_status_json(s_context.json_payload,
                                                                          sizeof(s_context.json_payload)),
                            TAG,
                            "build runtime status failed");
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_GET_CAPTURE_STATUS:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_capture_status_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "capture status callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_capture_status_json(s_context.json_payload,
                                                                          sizeof(s_context.json_payload)),
                            TAG,
                            "build capture status failed");
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_START_CAPTURE:
    case HOST_CMD_STOP_CAPTURE:
        ESP_RETURN_ON_FALSE(s_context.callbacks.set_capture_enabled != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "capture callback missing");
        ret = s_context.callbacks.set_capture_enabled(code == HOST_CMD_START_CAPTURE);
        if (ret != ESP_OK) {
            return ret;
        }

        ESP_RETURN_ON_FALSE(s_context.callbacks.build_runtime_status_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "runtime status callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_runtime_status_json(s_context.json_payload,
                                                                          sizeof(s_context.json_payload)),
                            TAG,
                            "build runtime status after capture failed");
        ret = host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);
        if (ret != ESP_OK) {
            return ret;
        }

        ret = host_protocol_send_status_push();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "send status push failed after capture command: %s", esp_err_to_name(ret));
        }
        return ESP_OK;

    case HOST_CMD_HEARTBEAT:
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, "{\"alive\":true}");

    case HOST_CMD_GET_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "config callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_config_json(s_context.json_payload,
                                                                  sizeof(s_context.json_payload)),
                            TAG,
                            "build config failed");
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_SET_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.set_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "set config callback missing");
        ret = s_context.callbacks.set_config_json(payload,
                                                  payload_len,
                                                  s_context.json_payload,
                                                  sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return host_protocol_send_json_response(code,
                                                   host_protocol_map_status(ret),
                                                   sequence,
                                                   s_context.json_payload);
        }
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_SAVE_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.save_config_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "save config callback missing");
        ret = s_context.callbacks.save_config_json(s_context.json_payload, sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return host_protocol_send_json_response(code,
                                                   host_protocol_map_status(ret),
                                                   sequence,
                                                   s_context.json_payload);
        }
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_APPLY_RECEIVER_CONFIG:
        ESP_RETURN_ON_FALSE(s_context.callbacks.apply_receiver_config != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "apply receiver config callback missing");
        ret = s_context.callbacks.apply_receiver_config(s_context.json_payload, sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return host_protocol_send_json_response(code,
                                                   host_protocol_map_status(ret),
                                                   sequence,
                                                   s_context.json_payload);
        }
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_LIST_SD_DIRECTORY:
    case HOST_CMD_READ_SD_FILE:
    case HOST_CMD_DELETE_SD_ENTRY: {
        size_t output_len=0;
        ESP_RETURN_ON_FALSE(s_context.callbacks.sd_file_request != NULL, ESP_ERR_NOT_SUPPORTED,
                            TAG, "SD file API unavailable");
        ret=s_context.callbacks.sd_file_request(code,payload,payload_len,s_context.binary_payload,
                                                sizeof(s_context.binary_payload),&output_len);
        if (ret!=ESP_OK) {
            return host_protocol_send_json_response(code,host_protocol_map_status(ret),sequence,
                                                     (char *)s_context.binary_payload);
        }
        return host_protocol_send_frame(HOST_MSG_TYPE_RESPONSE,code,HOST_STATUS_OK,sequence,
                                         s_context.binary_payload,output_len);
    }

    case HOST_CMD_LIST_CAPTURE_FILES:
        ESP_RETURN_ON_FALSE(s_context.callbacks.build_capture_file_list_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "capture file list callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.build_capture_file_list_json(s_context.json_payload,
                                                                             sizeof(s_context.json_payload)),
                            TAG,
                            "build capture file list failed");
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_READ_CAPTURE_FILE_CHUNK: {
        size_t response_payload_len = 0;

        ESP_RETURN_ON_FALSE(s_context.callbacks.read_capture_file_chunk != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "read capture file callback missing");
        ESP_RETURN_ON_ERROR(s_context.callbacks.read_capture_file_chunk(payload,
                                                                        payload_len,
                                                                        s_context.binary_payload,
                                                                        sizeof(s_context.binary_payload),
                                                                        &response_payload_len),
                            TAG,
                            "read capture file chunk failed");
        return host_protocol_send_frame(HOST_MSG_TYPE_RESPONSE,
                                        code,
                                        HOST_STATUS_OK,
                                        sequence,
                                        s_context.binary_payload,
                                        response_payload_len);
    }

    case HOST_CMD_DELETE_CAPTURE_FILES:
        ESP_RETURN_ON_FALSE(s_context.callbacks.delete_capture_files_json != NULL,
                            ESP_ERR_NOT_SUPPORTED,
                            TAG,
                            "delete capture files callback missing");
        ret = s_context.callbacks.delete_capture_files_json(payload,
                                                            payload_len,
                                                            s_context.json_payload,
                                                            sizeof(s_context.json_payload));
        if (ret != ESP_OK) {
            return host_protocol_send_json_response(code,
                                                   host_protocol_map_status(ret),
                                                   sequence,
                                                   s_context.json_payload);
        }
        return host_protocol_send_json_response(code, HOST_STATUS_OK, sequence, s_context.json_payload);

    case HOST_CMD_REBOOT:
        return ESP_ERR_NOT_SUPPORTED;

    default:
        return ESP_ERR_INVALID_ARG;
    }
}

static void host_protocol_process_one_frame(const uint8_t *frame_data, size_t frame_len)
{
    const host_protocol_header_t *header = (const host_protocol_header_t *)frame_data;
    uint16_t sequence = host_protocol_read_u16_le((const uint8_t *)&header->sequence_le);
    uint16_t payload_len = host_protocol_read_u16_le((const uint8_t *)&header->payload_len_le);
    const uint8_t *payload = frame_data + sizeof(*header);
    esp_err_t ret = ESP_OK;

    (void)frame_len;

    if (header->message_type != HOST_MSG_TYPE_REQUEST) {
        ESP_LOGW(TAG, "ignore non-request frame: type=%u code=0x%02X", header->message_type, header->code);
        return;
    }

    ESP_LOGD(TAG,
             "rx request: code=%s(0x%02X) seq=%u payload_len=%u",
             host_protocol_command_name(header->code),
             header->code,
             (unsigned)sequence,
             (unsigned)payload_len);

    bool log_operation = header->code == HOST_CMD_START_CAPTURE
                         || header->code == HOST_CMD_STOP_CAPTURE
                         || header->code == HOST_CMD_LIST_CAPTURE_FILES
                         || header->code == HOST_CMD_DELETE_CAPTURE_FILES;
    TickType_t started = xTaskGetTickCount();
    if (log_operation) {
        ESP_LOGI(TAG, "operation begin: cmd=%s seq=%u payload=%u stack_free_min=%u",
                 host_protocol_command_name(header->code), (unsigned)sequence,
                 (unsigned)payload_len, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
    ret = host_protocol_handle_request(header->code, sequence, payload, payload_len);
    if (log_operation || ret != ESP_OK) {
        ESP_LOGI(TAG, "operation end: cmd=%s seq=%u result=%s elapsed_ms=%u stack_free_min=%u",
                 host_protocol_command_name(header->code), (unsigned)sequence, esp_err_to_name(ret),
                 (unsigned)((xTaskGetTickCount() - started) * portTICK_PERIOD_MS),
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
    if (ret == ESP_OK) {
        return;
    }

    host_status_code_t status = host_protocol_map_status(ret);
    const char *reason = (status == HOST_STATUS_NOT_SUPPORTED) ? "not supported" : esp_err_to_name(ret);
    esp_err_t send_ret = host_protocol_send_error_response(header->code, sequence, status, reason);
    if (send_ret != ESP_OK) {
        ESP_LOGW(TAG, "send error response failed: code=0x%02X err=%s", header->code, esp_err_to_name(send_ret));
    }
}

static void host_protocol_consume_rx_stream(void)
{
    while (true) {
        size_t start_index = 0;

        if (s_context.rx_stream_len < HOST_PROTOCOL_MIN_FRAME_SIZE) {
            return;
        }

        while (start_index + 1 < s_context.rx_stream_len) {
            if (s_context.rx_stream[start_index] == HOST_PROTOCOL_MAGIC_0
                    && s_context.rx_stream[start_index + 1] == HOST_PROTOCOL_MAGIC_1) {
                break;
            }
            ++start_index;
        }

        if (start_index + 1 >= s_context.rx_stream_len) {
#if HOST_PROTOCOL_RX_DEBUG_LOG_ENABLE
            ESP_LOGW(TAG,
                     "drop rx bytes without magic: buffered_len=%u keep_last=0x%02X",
                     (unsigned)s_context.rx_stream_len,
                     s_context.rx_stream[s_context.rx_stream_len - 1]);
#endif
            s_context.rx_stream[0] = s_context.rx_stream[s_context.rx_stream_len - 1];
            s_context.rx_stream_len = 1;
            return;
        }

        if (start_index > 0) {
#if HOST_PROTOCOL_RX_DEBUG_LOG_ENABLE
            ESP_LOGW(TAG, "drop %u rx byte(s) before magic", (unsigned)start_index);
#endif
            memmove(s_context.rx_stream,
                    s_context.rx_stream + start_index,
                    s_context.rx_stream_len - start_index);
            s_context.rx_stream_len -= start_index;
        }

        if (s_context.rx_stream_len < HOST_PROTOCOL_MIN_FRAME_SIZE) {
            return;
        }

        const host_protocol_header_t *header = (const host_protocol_header_t *)s_context.rx_stream;
        uint16_t payload_len = host_protocol_read_u16_le((const uint8_t *)&header->payload_len_le);
        size_t total_len = sizeof(*header) + payload_len + HOST_PROTOCOL_CRC_SIZE;
        uint16_t expected_crc = 0;
        uint16_t actual_crc = 0;

        if (header->version != HOST_PROTOCOL_VERSION
                || header->message_type < HOST_MSG_TYPE_REQUEST
                || header->message_type > HOST_MSG_TYPE_EVENT
                || payload_len > HOST_PROTOCOL_MAX_PAYLOAD_SIZE) {
#if HOST_PROTOCOL_RX_DEBUG_LOG_ENABLE
            ESP_LOGW(TAG,
                     "drop invalid header: version=%u type=%u code=0x%02X payload_len=%u",
                     header->version,
                     header->message_type,
                     header->code,
                     (unsigned)payload_len);
#endif
            memmove(s_context.rx_stream, s_context.rx_stream + 1, s_context.rx_stream_len - 1);
            s_context.rx_stream_len -= 1;
            continue;
        }

        if (s_context.rx_stream_len < total_len) {
            return;
        }

        expected_crc = host_protocol_crc16_ccitt(s_context.rx_stream, sizeof(*header) + payload_len);
        actual_crc = host_protocol_read_u16_le(s_context.rx_stream + sizeof(*header) + payload_len);
        if (actual_crc != expected_crc) {
            ESP_LOGW(TAG, "drop frame due to crc mismatch: expect=0x%04X actual=0x%04X", expected_crc, actual_crc);
            memmove(s_context.rx_stream, s_context.rx_stream + 1, s_context.rx_stream_len - 1);
            s_context.rx_stream_len -= 1;
            continue;
        }

        host_protocol_process_one_frame(s_context.rx_stream, total_len);
        memmove(s_context.rx_stream, s_context.rx_stream + total_len, s_context.rx_stream_len - total_len);
        s_context.rx_stream_len -= total_len;
    }
}

static void host_protocol_service_task(void *arg)
{
    uint8_t read_buffer[HOST_PROTOCOL_IO_CHUNK_SIZE] = {0};
    size_t read_len = 0;

    (void)arg;

    while (true) {
        esp_err_t ret = s_context.link.read(s_context.link.context,
                                            read_buffer,
                                            sizeof(read_buffer),
                                            pdMS_TO_TICKS(100),
                                            &read_len);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "host link read failed: link=%s err=%s", s_context.link.name, esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (read_len == 0) {
            continue;
        }

        host_protocol_log_rx_bytes(read_buffer, read_len);

        if (s_context.rx_stream_len + read_len > sizeof(s_context.rx_stream)) {
            ESP_LOGW(TAG, "rx stream overflow, drop buffered data");
            s_context.rx_stream_len = 0;
        }

        memcpy(s_context.rx_stream + s_context.rx_stream_len, read_buffer, read_len);
        s_context.rx_stream_len += read_len;
        host_protocol_consume_rx_stream();
    }
}

esp_err_t host_protocol_service_start(const host_link_t *link,
                                      const host_protocol_service_callbacks_t *callbacks)
{
    if (link == NULL
            || link->name == NULL
            || link->init == NULL
            || link->read == NULL
            || link->write == NULL
            || callbacks == NULL
            || callbacks->build_device_info_json == NULL
            || callbacks->build_runtime_status_json == NULL
            || callbacks->build_capture_status_json == NULL
            || callbacks->build_config_json == NULL
            || callbacks->set_config_json == NULL
            || callbacks->save_config_json == NULL
            || callbacks->set_capture_enabled == NULL
            || callbacks->apply_receiver_config == NULL
            || callbacks->build_capture_file_list_json == NULL
            || callbacks->read_capture_file_chunk == NULL
            || callbacks->delete_capture_files_json == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_context.started) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_context, 0, sizeof(s_context));
    s_context.link = *link;
    s_context.callbacks = *callbacks;
    s_context.tx_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_context.tx_mutex != NULL, ESP_ERR_NO_MEM, TAG, "create tx mutex failed");

    ESP_RETURN_ON_ERROR(s_context.link.init(s_context.link.context), TAG, "host link init failed: link=%s", s_context.link.name);
    ESP_RETURN_ON_FALSE(xTaskCreate(host_protocol_service_task,
                                    "host_proto_task",
                                    HOST_PROTOCOL_TASK_STACK_BYTES,
                                    NULL,
                                    8,
                                    &s_context.task_handle) == pdPASS,
                        ESP_ERR_NO_MEM,
                        TAG,
                        "create host protocol task failed");
    s_context.started = true;
    ESP_LOGI(TAG, "host protocol service started: link=%s", s_context.link.name);
    return ESP_OK;
}

esp_err_t host_protocol_service_send_event(uint8_t code,
                                           const uint8_t *payload,
                                           size_t payload_len)
{
    if (!s_context.started) {
        return ESP_ERR_INVALID_STATE;
    }

    if (payload_len > HOST_PROTOCOL_MAX_PAYLOAD_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_context.tx_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    return host_protocol_send_frame(HOST_MSG_TYPE_EVENT,
                                    code,
                                    HOST_STATUS_OK,
                                    0,
                                    payload,
                                    payload_len);
}
