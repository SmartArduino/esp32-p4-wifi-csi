#include "c5_spi_slave_link.h"

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "c5_board_identity.h"
#include "c5_capture_control.h"
#include "c5_frame_store.h"
#include "c5_receiver_control.h"
#include "board_config.h"
#include "csi_spi_protocol.h"
#include "spi_link.h"

static const char *TAG = "c5_spi_link";
static volatile bool s_spi_comm_status = false;

/**
 * @brief 组装并写入标准响应头与可选 payload。
 *
 * @param[out] response 输出缓冲区
 * @param[in] response_capacity 输出缓冲区容量
 * @param[in] status 响应状态码
 * @param[in] echoed_seq 回显命令序号
 * @param[in] payload 可选 payload
 * @param[in] payload_len payload 长度
 * @param[in] flags 响应标志位
 * @param[out] response_len 输出总长度（未对齐）
 *
 * @return
 *      - ESP_OK: 组包成功
 *      - ESP_ERR_INVALID_ARG: 参数无效
 *      - ESP_ERR_INVALID_SIZE: 缓冲区不足
 */
static esp_err_t c5_spi_write_response(uint8_t *response, size_t response_capacity,
                                       uint8_t status, uint16_t echoed_seq,
                                       const void *payload, size_t payload_len, uint8_t flags,
                                       size_t *response_len)
{
    csi_spi_resp_hdr_t header = {
        .status = status,
        .payload_len = (uint16_t)payload_len,
        .device_id = c5_board_identity_get_compat_device_id(),
        .flags = flags,
        .echoed_seq = echoed_seq,
        .session_id = c5_frame_store_get_session_id(),
        .reserved = 0,
    };

    if (response == NULL || response_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (sizeof(header) + payload_len > response_capacity) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(response, 0, response_capacity);
    csi_spi_finalize_response(&header);
    memcpy(response, &header, sizeof(header));

    if (payload != NULL && payload_len > 0) {
        memcpy(response + sizeof(header), payload, payload_len);
    }

    *response_len = sizeof(header) + payload_len;
    return ESP_OK;
}




/**
 * @brief 输出非法请求头的关键字段与原始首部字节。
 *
 * `CRC_ERR` 本质上是链路层诊断信息。这里把 magic/cmd/seq/arg/crc 都打出
 * 来，便于区分“命令头真坏了”和“主从事务边界跑偏”这两类问题。
 *
 * @param[in] request 原始请求缓冲区
 * @param[in] request_len 当前事务实际收到的字节数
 */
static void c5_spi_log_invalid_request_debug(const uint8_t *request, size_t request_len)
{
    size_t dump_len = request_len;

    if (request == NULL || request_len == 0) {
        ESP_LOGW(TAG, "invalid command frame: empty request");
        return;
    }

    if (dump_len > sizeof(csi_spi_req_hdr_t)) {
        dump_len = sizeof(csi_spi_req_hdr_t);
    }

    if (request_len >= sizeof(csi_spi_req_hdr_t)) {
        const csi_spi_req_hdr_t *header = (const csi_spi_req_hdr_t *)request;
        uint16_t expected_crc = csi_spi_crc16_ccitt(request, offsetof(csi_spi_req_hdr_t, crc16));

        ESP_LOGW(TAG,
                 "invalid command frame: len=%u magic=0x%04x version=%u cmd=%u payload_len=%u "
                 "seq=%u arg0=%" PRIu32 " arg1=%" PRIu32 " crc=0x%04x expected_crc=0x%04x",
                 (unsigned)request_len,
                 header->magic,
                 header->version,
                 header->cmd,
                 header->payload_len,
                 header->seq,
                 header->arg0,
                 header->arg1,
                 header->crc16,
                 expected_crc);
    } else {
        ESP_LOGW(TAG, "invalid command frame: len=%u is shorter than request header", (unsigned)request_len);
    }

    ESP_LOG_BUFFER_HEX_LEVEL(TAG, request, dump_len, ESP_LOG_WARN);
}

/**
 * @brief 处理 `GET_INFO` 命令。
 */
static esp_err_t c5_spi_handle_get_info(const csi_spi_req_hdr_t *request,
                                        uint8_t *response, size_t response_capacity, size_t *response_len)
{
    c5_frame_store_status_t status = {0};
    csi_spi_info_payload_t payload = {0};
    uint32_t features = CSI_SPI_FEATURE_ACK_REQUIRED;
    uint8_t response_flags = 0;

    c5_frame_store_get_status(&status);
    features |= CSI_SPI_FEATURE_CAPTURE_CONTROL;
    features |= CSI_SPI_FEATURE_RECEIVER_CONFIG;
    features |= CSI_SPI_FEATURE_BURST_READ;

    if (status.source_mode == CSI_SPI_SOURCE_MODE_FAKE) {
        features |= CSI_SPI_FEATURE_FAKE_SOURCE;
        response_flags |= CSI_SPI_FEATURE_FAKE_SOURCE;
    }

    payload.board_uid = c5_board_identity_get_board_uid();
    payload.source_mode = status.source_mode;
    payload.reserved0 = 0;
    payload.queue_depth = C5_FRAME_STORE_QUEUE_DEPTH;
    payload.max_frame_size = CSI_SPI_MAX_FRAME_SIZE;
    payload.transfer_capacity = CSI_SPI_TRANSFER_CAPACITY;
    payload.features = features;

    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 &payload, sizeof(payload), response_flags, response_len);
}

/**
 * @brief 处理 `GET_STATUS` 命令。
 */
static esp_err_t c5_spi_handle_get_status(const csi_spi_req_hdr_t *request,
                                          uint8_t *response, size_t response_capacity, size_t *response_len)
{
    c5_frame_store_status_t status = {0};
    csi_spi_status_payload_t payload = {0};
    uint8_t response_flags = 0;

    c5_frame_store_get_status(&status);

    payload.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    payload.retained_frames = status.retained_frames;
    payload.retained_bytes = status.retained_bytes;
    payload.dropped_frames = status.dropped_frames;
    payload.oldest_retained_frame_id = status.oldest_retained_frame_id;
    payload.newest_retained_frame_id = status.newest_retained_frame_id;
    payload.oldest_retained_frame_len = status.oldest_retained_frame_len;
    payload.newest_retained_frame_len = status.newest_retained_frame_len;
    payload.oldest_local_timestamp_us = status.oldest_local_timestamp_us;
    payload.oldest_tx_seq = status.oldest_tx_seq;
    payload.receiver_state = c5_receiver_control_get_state();
    payload.receiver_configured = c5_receiver_control_is_configured();
    payload.active_config_version = c5_receiver_control_get_active_config_version();

    if (status.source_mode == CSI_SPI_SOURCE_MODE_FAKE) {
        response_flags |= CSI_SPI_FEATURE_FAKE_SOURCE;
    }

    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 &payload, sizeof(payload), response_flags, response_len);
}

/**
 * @brief 处理 `READ_FRAME` 命令。
 */
static esp_err_t c5_spi_handle_read_frame(const csi_spi_req_hdr_t *request,
                                          uint8_t *response, size_t response_capacity, size_t *response_len)
{
    c5_frame_store_status_t status = {0};
    size_t frame_len = 0;
    uint32_t frame_id = 0;

    if (response_capacity <= sizeof(csi_spi_resp_hdr_t)) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t ret = c5_frame_store_read_frame(request->arg0,
                                              response + sizeof(csi_spi_resp_hdr_t),
                                              response_capacity - sizeof(csi_spi_resp_hdr_t),
                                              &frame_len,
                                              &frame_id);

    if (ret == ESP_ERR_NOT_FOUND) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_EMPTY, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (ret == ESP_ERR_INVALID_ARG || ret == ESP_ERR_INVALID_SIZE) {
        c5_frame_store_get_status(&status);
        ESP_LOGW(TAG,
                 "read frame rejected, req_id=%" PRIu32 " req_len=%" PRIu32
                 " oldest=%" PRIu32 " oldest_len=%u newest=%" PRIu32 " newest_len=%u retained=%" PRIu32,
                 request->arg0,
                 request->arg1,
                 status.oldest_retained_frame_id,
                 status.oldest_retained_frame_len,
                 status.newest_retained_frame_id,
                 status.newest_retained_frame_len,
                 status.retained_frames);
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "read frame failed: req_id=%" PRIu32 " err=%s",
                 request->arg0, esp_err_to_name(ret));
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_INTERNAL_ERR, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (frame_id != request->arg0 || frame_len != request->arg1) {
        c5_frame_store_get_status(&status);
        ESP_LOGW(TAG,
                 "read frame response mismatch, req_id=%" PRIu32 " req_len=%" PRIu32
                 " actual_id=%" PRIu32 " actual_len=%u oldest=%" PRIu32 " oldest_len=%u",
                 request->arg0,
                 request->arg1,
                 frame_id,
                 (unsigned)frame_len,
                 status.oldest_retained_frame_id,
                 status.oldest_retained_frame_len);
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                     NULL, 0, 0, response_len);
    }

    csi_spi_resp_hdr_t header = {
        .status = CSI_SPI_STATUS_OK,
        .payload_len = (uint16_t)frame_len,
        .device_id = c5_board_identity_get_compat_device_id(),
        .flags = 0,
        .echoed_seq = request->seq,
        .session_id = c5_frame_store_get_session_id(),
        .reserved = 0,
    };

    csi_spi_finalize_response(&header);
    memcpy(response, &header, sizeof(header));
    *response_len = sizeof(header) + frame_len;
    return ESP_OK;
}

/**
 * @brief 处理 `READ_FRAMES_BURST` 命令。
 *
 * 请求参数：
 * - arg0: 起始 frame_id，0 表示从当前最老保留帧开始
 * - arg1: 本次最多返回帧数
 *
 * 响应负载由 `c5_frame_store_read_burst()` 直接按线协议布局写入。
 */
static esp_err_t c5_spi_handle_read_frames_burst(const csi_spi_req_hdr_t *request,
                                                 uint8_t *response,
                                                 size_t response_capacity,
                                                 size_t *response_len)
{
    c5_frame_store_burst_result_t result = {0};

    if (response_capacity <= sizeof(csi_spi_resp_hdr_t)) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t ret = c5_frame_store_read_burst(request->arg0,
                                              request->arg1,
                                              response + sizeof(csi_spi_resp_hdr_t),
                                              response_capacity - sizeof(csi_spi_resp_hdr_t),
                                              &result);
    if (ret == ESP_ERR_NOT_FOUND) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_EMPTY, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (ret == ESP_ERR_INVALID_ARG || ret == ESP_ERR_INVALID_SIZE) {
        c5_frame_store_status_t status = {0};

        c5_frame_store_get_status(&status);
        ESP_LOGW(TAG,
                 "read burst rejected, start=%" PRIu32 " max=%" PRIu32
                 " oldest=%" PRIu32 " oldest_len=%u newest=%" PRIu32 " retained=%" PRIu32,
                 request->arg0,
                 request->arg1,
                 status.oldest_retained_frame_id,
                 status.oldest_retained_frame_len,
                 status.newest_retained_frame_id,
                 status.retained_frames);
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "read burst failed: start=%" PRIu32 " max=%" PRIu32 " err=%s",
                 request->arg0, request->arg1, esp_err_to_name(ret));
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_INTERNAL_ERR, request->seq,
                                     NULL, 0, 0, response_len);
    }

    csi_spi_resp_hdr_t header = {
        .status = CSI_SPI_STATUS_OK,
        .payload_len = (uint16_t)result.payload_len,
        .device_id = c5_board_identity_get_compat_device_id(),
        .flags = 0,
        .echoed_seq = request->seq,
        .session_id = c5_frame_store_get_session_id(),
        .reserved = 0,
    };

    csi_spi_finalize_response(&header);
    memcpy(response, &header, sizeof(header));
    *response_len = sizeof(header) + result.payload_len;
    return ESP_OK;
}

/**
 * @brief 处理 `ACK_FRAME` 命令。
 */
static esp_err_t c5_spi_handle_ack_frame(const csi_spi_req_hdr_t *request,
                                         uint8_t *response, size_t response_capacity, size_t *response_len)
{
    c5_frame_store_status_t status = {0};
    esp_err_t ret = c5_frame_store_ack_frame(request->arg0);

    if (ret == ESP_OK) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (ret == ESP_ERR_NOT_FOUND) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_EMPTY, request->seq,
                                     NULL, 0, 0, response_len);
    }

    c5_frame_store_get_status(&status);
    ESP_LOGW(TAG, "ack frame failed: frame=%" PRIu32 " oldest=%" PRIu32 " oldest_len=%u retained=%" PRIu32
             " err=%s",
             request->arg0,
             status.oldest_retained_frame_id,
             status.oldest_retained_frame_len,
             status.retained_frames,
             esp_err_to_name(ret));
    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                 NULL, 0, 0, response_len);
}

/**
 * @brief 处理 `ACK_FRAME_RANGE` 命令。
 *
 * 请求参数：
 * - arg0: 起始 frame_id
 * - arg1: 结束 frame_id，包含该帧
 */
static esp_err_t c5_spi_handle_ack_frame_range(const csi_spi_req_hdr_t *request,
                                               uint8_t *response,
                                               size_t response_capacity,
                                               size_t *response_len)
{
    esp_err_t ret = c5_frame_store_ack_frame_range(request->arg0, request->arg1);

    if (ret == ESP_OK) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                     NULL, 0, 0, response_len);
    }

    ESP_LOGW(TAG, "ack frame range failed: first=%" PRIu32 " last=%" PRIu32 " err=%s",
             request->arg0, request->arg1, esp_err_to_name(ret));
    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                 NULL, 0, 0, response_len);
}

/**
 * @brief 处理 `RESET_STATS` 命令。
 */
static esp_err_t c5_spi_handle_reset_stats(const csi_spi_req_hdr_t *request,
                                           uint8_t *response, size_t response_capacity, size_t *response_len)
{
    c5_frame_store_reset_stats();
    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 NULL, 0, 0, response_len);
}

/**
 * @brief 将 ESP-IDF 错误码映射为 CSI SPI 响应状态码。
 *
 * @param[in] ret ESP-IDF 错误码
 *
 * @return 协议响应状态码
 */
static uint8_t c5_spi_status_from_error(esp_err_t ret)
{
    switch (ret) {
    case ESP_OK:
        return CSI_SPI_STATUS_OK;
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_INVALID_SIZE:
        return CSI_SPI_STATUS_BAD_ARG;
    case ESP_ERR_INVALID_STATE:
        return CSI_SPI_STATUS_BAD_STATE;
    case ESP_ERR_NOT_SUPPORTED:
        return CSI_SPI_STATUS_BAD_CMD;
    case ESP_ERR_NOT_FOUND:
        return CSI_SPI_STATUS_EMPTY;
    default:
        return CSI_SPI_STATUS_INTERNAL_ERR;
    }
}

/**
 * @brief 处理 `SET_RECEIVER_CONFIG` 命令。
 *
 * 请求 payload 必须是一份完整的 `csi_spi_receiver_config_payload_t`，C5
 * 只保存为 pending config，不会立即重建 Wi-Fi/CSI 链路。
 */
static esp_err_t c5_spi_handle_set_receiver_config(const csi_spi_req_hdr_t *request,
                                                   const uint8_t *payload,
                                                   size_t payload_len,
                                                   uint8_t *response,
                                                   size_t response_capacity,
                                                   size_t *response_len)
{
    csi_spi_receiver_config_status_payload_t status = {0};
    esp_err_t ret;

    if (payload == NULL || payload_len != sizeof(csi_spi_receiver_config_payload_t)) {
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_ARG, request->seq,
                                     NULL, 0, 0, response_len);
    }

    ret = c5_receiver_control_set_pending_config((const csi_spi_receiver_config_payload_t *)payload);
    c5_receiver_control_get_config_status(&status);
    return c5_spi_write_response(response, response_capacity, c5_spi_status_from_error(ret), request->seq,
                                 &status, sizeof(status), 0, response_len);
}

/**
 * @brief 处理 `APPLY_RECEIVER_CONFIG` 命令。
 */
static esp_err_t c5_spi_handle_apply_receiver_config(const csi_spi_req_hdr_t *request,
                                                     uint8_t *response,
                                                     size_t response_capacity,
                                                     size_t *response_len)
{
    csi_spi_receiver_config_status_payload_t status = {0};
    esp_err_t ret = c5_receiver_control_apply_pending_config(request->arg0);

    c5_receiver_control_get_config_status(&status);
    return c5_spi_write_response(response, response_capacity, c5_spi_status_from_error(ret), request->seq,
                                 &status, sizeof(status), 0, response_len);
}

/**
 * @brief 处理 `GET_RECEIVER_CONFIG` 命令。
 */
static esp_err_t c5_spi_handle_get_receiver_config(const csi_spi_req_hdr_t *request,
                                                   uint8_t *response,
                                                   size_t response_capacity,
                                                   size_t *response_len)
{
    csi_spi_receiver_config_payload_t config = {0};
    esp_err_t ret = c5_receiver_control_get_config(&config);

    if (ret != ESP_OK) {
        csi_spi_receiver_config_status_payload_t status = {0};

        c5_receiver_control_get_config_status(&status);
        return c5_spi_write_response(response, response_capacity, c5_spi_status_from_error(ret), request->seq,
                                     &status, sizeof(status), 0, response_len);
    }

    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 &config, sizeof(config), 0, response_len);
}

/**
 * @brief 处理 `START_CAPTURE` 命令。
 *
 * 仅在“从关闭切到开启”的边沿清空历史 backlog，避免同一条命令因链路
 * 重试被重复执行时误清理已经采集到的新数据。
 */
static esp_err_t c5_spi_handle_start_capture(const csi_spi_req_hdr_t *request,
                                             uint8_t *response, size_t response_capacity, size_t *response_len)
{
    bool previously_enabled = c5_capture_control_is_enabled();
    uint8_t receiver_state = c5_receiver_control_get_state();

    if (!c5_receiver_control_is_configured()
            || receiver_state == CSI_SPI_RECEIVER_STATE_WAIT_CONFIG
            || receiver_state == CSI_SPI_RECEIVER_STATE_RECONFIGURING
            || receiver_state == CSI_SPI_RECEIVER_STATE_ERROR) {
        ESP_LOGW(TAG, "start capture rejected, receiver_state=%u configured=%u",
                 receiver_state, c5_receiver_control_is_configured());
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_STATE, request->seq,
                                     NULL, 0, 0, response_len);
    }

    if (!previously_enabled) {
        c5_frame_store_clear_frames();
        c5_capture_control_set_enabled(true);
        c5_receiver_control_note_capture_enabled(true);
        ESP_LOGI(TAG, "capture started by master, stale backlog cleared");
    } else {
        ESP_LOGI(TAG, "capture start requested while already enabled");
    }

    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 NULL, 0, 0, response_len);
}

/**
 * @brief 处理 `STOP_CAPTURE` 命令。
 *
 * 停止后不再向帧缓冲发布新采样，但已在缓冲中的历史帧仍保留，便于主机
 * 选择继续排空或后续重新开始采集。
 */
static esp_err_t c5_spi_handle_stop_capture(const csi_spi_req_hdr_t *request,
                                            uint8_t *response, size_t response_capacity, size_t *response_len)
{
    bool previously_enabled = c5_capture_control_set_enabled(false);

    if (previously_enabled) {
        c5_receiver_control_note_capture_enabled(false);
        ESP_LOGI(TAG, "capture stopped by master");
    } else {
        ESP_LOGI(TAG, "capture stop requested while already disabled");
    }

    return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_OK, request->seq,
                                 NULL, 0, 0, response_len);
}

/**
 * @brief `spi_link` 从机请求回调。
 *
 * 该回调只负责 CSI SPI 协议命令分发与响应组包，不直接处理底层 SPI
 * 总线时序。底层收发由 `spi_link` 组件统一负责。
 */
static esp_err_t c5_spi_on_request(void *context, const uint8_t *request, size_t request_len,
                                   uint8_t *response, size_t response_capacity, size_t *response_len)
{
    const csi_spi_req_hdr_t *req = (const csi_spi_req_hdr_t *)request;

    (void)context;
    s_spi_comm_status = true;

    if (request == NULL || response == NULL || response_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!csi_spi_validate_request(req, request_len)) {
        c5_spi_log_invalid_request_debug(request, request_len);
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_CRC_ERR, 0,
                                     NULL, 0, 0, response_len);
    }

    switch ((csi_spi_cmd_t)req->cmd) {
    case CSI_SPI_CMD_GET_INFO:
        return c5_spi_handle_get_info(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_GET_STATUS:
        return c5_spi_handle_get_status(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_READ_FRAME:
        return c5_spi_handle_read_frame(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_ACK_FRAME:
        return c5_spi_handle_ack_frame(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_READ_FRAMES_BURST:
        return c5_spi_handle_read_frames_burst(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_ACK_FRAME_RANGE:
        return c5_spi_handle_ack_frame_range(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_START_CAPTURE:
        return c5_spi_handle_start_capture(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_STOP_CAPTURE:
        return c5_spi_handle_stop_capture(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_RESET_STATS:
        return c5_spi_handle_reset_stats(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_SET_RECEIVER_CONFIG:
        return c5_spi_handle_set_receiver_config(req,
                                                 request + sizeof(csi_spi_req_hdr_t),
                                                 req->payload_len,
                                                 response,
                                                 response_capacity,
                                                 response_len);

    case CSI_SPI_CMD_APPLY_RECEIVER_CONFIG:
        return c5_spi_handle_apply_receiver_config(req, response, response_capacity, response_len);

    case CSI_SPI_CMD_GET_RECEIVER_CONFIG:
        return c5_spi_handle_get_receiver_config(req, response, response_capacity, response_len);

    default:
        ESP_LOGW(TAG, "unsupported cmd=%u", req->cmd);
        return c5_spi_write_response(response, response_capacity, CSI_SPI_STATUS_BAD_CMD, req->seq,
                                     NULL, 0, 0, response_len);
    }
}

esp_err_t c5_spi_slave_link_init(void)
{
    spi_link_slave_config_t config = {
        .host_id = C5_SPI_HOST,
        .mosi_io_num = C5_SPI_MOSI_IO,
        .miso_io_num = C5_SPI_MISO_IO,
        .sclk_io_num = C5_SPI_SCLK_IO,
        .cs_io_num = C5_SPI_CS_IO,
        .quadwp_io_num = C5_SPI_WP_IO,
        .quadhd_io_num = C5_SPI_HD_IO,
        .transfer_capacity = CSI_SPI_TRANSFER_CAPACITY,
        .command_length = CSI_SPI_TRANSFER_CAPACITY,
        .task_priority = C5_SPI_SLAVE_TASK_PRIORITY,
        .task_name = "c5_spi_link",
    };

    return spi_link_slave_start(&config, c5_spi_on_request, NULL);
}

bool c5_spi_slave_link_get_comm_status(void)
{
    return s_spi_comm_status;
}

void c5_spi_slave_link_clear_comm_status(void)
{
    s_spi_comm_status = false;
}
