#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_spi_protocol.h"

typedef struct {
    uint8_t source_mac[6];
    int8_t rssi;
    int8_t noise_floor;
    uint8_t rate;
    uint8_t channel;
    uint16_t sig_len;
    uint8_t rx_state;
    uint8_t fft_gain;
    uint8_t agc_gain;
    bool first_word_invalid;
    bool seq_valid;
    bool gain_locked;
    bool fake_data;
    uint32_t tx_seq;
    uint32_t local_timestamp_us;
    const uint8_t *csi_data;
    uint16_t csi_data_len;
} c5_frame_input_t;

typedef struct {
    uint8_t source_mode;
    uint32_t session_id;
    uint32_t dropped_frames;
    uint32_t retained_frames;
    uint32_t retained_bytes;
    uint32_t oldest_retained_frame_id;
    uint16_t oldest_retained_frame_len;
    uint32_t newest_retained_frame_id;
    uint16_t newest_retained_frame_len;
    uint32_t oldest_local_timestamp_us;
    uint32_t oldest_tx_seq;
} c5_frame_store_status_t;

typedef struct {
    uint16_t frame_count;
    uint16_t remaining_frames;
    uint32_t first_frame_id;
    uint32_t last_frame_id;
    uint32_t next_frame_id;
    size_t payload_len;
} c5_frame_store_burst_result_t;

esp_err_t c5_frame_store_init(uint8_t source_mode);
esp_err_t c5_frame_store_push_sample(const c5_frame_input_t *input);
esp_err_t c5_frame_store_push_fake_frame(void);

/**
 * @brief 清空当前保留窗口中的所有帧。
 *
 * 该接口只丢弃当前缓存的帧数据，不重置 `next_frame_id`、`session_id`
 * 或统计计数。适合在“重新开始采集”这类控制命令生效时，主动丢弃历史
 * backlog，确保后续只发布新采样。
 */
void c5_frame_store_clear_frames(void);

/**
 * @brief 重置采样会话并清空当前保留窗口。
 *
 * Receiver 重配信道/CSI 参数时，旧配置下采到的数据不能继续混在新配置
 * 会话中。该接口会清空保留窗口、生成新的 `session_id`，并把 `frame_id`
 * 从 1 重新开始。
 *
 * @param[in] source_mode 新会话的数据来源模式
 */
void c5_frame_store_reset_session(uint8_t source_mode);

/**
 * @brief 读取指定 `frame_id` 对应的 SPI 帧内容。
 *
 * 当前实现直接在 retention window 中按 `frame_id` 查找目标帧。
 * 另外，为了稳定 `GET_STATUS -> READ_FRAME` 这一跳，最近一次通过
 * `GET_STATUS` 对外公布的最老帧还会额外保留一份短期快照。这样即便
 * 窗口已满且该帧在主机读之前被新数据覆盖，主机仍有机会按公布结果读回
 * 同一帧。
 *
 * 若目标帧既不在当前窗口中，也不在最近公布快照中，则返回参数错误。
 *
 * @param[in] frame_id 目标帧号
 * @param[out] buffer 输出缓冲区
 * @param[in] capacity 输出缓冲区容量
 * @param[out] frame_len 输出帧长度
 * @param[out] actual_frame_id 实际返回的帧号
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_NOT_FOUND: 当前没有可读帧
 *      - ESP_ERR_INVALID_ARG: 指定帧不存在或参数非法
 *      - 其他: 内部状态异常
 */
esp_err_t c5_frame_store_read_frame(uint32_t frame_id, uint8_t *buffer, size_t capacity,
                                    size_t *frame_len, uint32_t *actual_frame_id);

/**
 * @brief 从指定帧号开始批量读取连续未 ACK 帧。
 *
 * 输出缓冲区直接使用 `READ_FRAMES_BURST` 的响应负载布局，便于 SPI
 * 命令处理层只补响应头即可返回。批量读取只围绕当前 retention window
 * 中仍然连续、未确认且能装入本次响应容量的帧，不使用最近公布快照。
 *
 * @param[in] start_frame_id 起始帧号；为 0 时从当前最老保留帧开始
 * @param[in] max_frames 本次最多返回帧数
 * @param[out] buffer 输出响应负载缓冲区
 * @param[in] capacity 输出缓冲区容量
 * @param[out] result 本次组包结果
 *
 * @return
 *      - ESP_OK: 至少返回 1 帧
 *      - ESP_ERR_NOT_FOUND: 当前没有可读帧
 *      - ESP_ERR_INVALID_ARG: 起始帧不存在、参数非法或目标帧已 ACK
 *      - ESP_ERR_INVALID_SIZE: 缓冲区无法容纳起始帧
 */
esp_err_t c5_frame_store_read_burst(uint32_t start_frame_id, uint32_t max_frames,
                                    uint8_t *buffer, size_t capacity,
                                    c5_frame_store_burst_result_t *result);

/**
 * @brief 确认指定 `frame_id` 已经被主机消费。
 *
 * ACK 只会给目标槽位打上“已消费”标记，真正释放存储空间时要求该帧
 * 处于当前保留窗口的连续前缀。这样未来即使引入乱序读取/ACK，也能
 * 在不改变底层存储模型的前提下继续扩展。
 *
 * 为了兼容“主机已经读到帧，但 ACK 到达前该帧已被覆盖丢弃/回收”的
 * 场景，对于“曾经存在但现在已不在窗口内”的旧帧号，本接口按幂等 ACK
 * 处理并直接返回成功。
 *
 * @param[in] frame_id 要确认的帧号
 *
 * @return
 *      - ESP_OK: 确认成功，或该帧已在更早时刻被移出队列
 *      - ESP_ERR_INVALID_ARG: 帧号不合法或明显超前
 *      - 其他: 内部状态异常
 */
esp_err_t c5_frame_store_ack_frame(uint32_t frame_id);

/**
 * @brief 确认一段连续 `frame_id` 已经被主机消费。
 *
 * 该接口用于配合 `READ_FRAMES_BURST` 减少逐帧 ACK 的协议开销。确认区间
 * 必须是连续帧号范围；窗口内命中的帧会被标记 ACK，已经被更早回收的旧帧
 * 按幂等成功处理，明显超前的帧号仍返回参数错误。
 *
 * @param[in] first_frame_id 起始帧号
 * @param[in] last_frame_id 结束帧号，包含该帧
 *
 * @return
 *      - ESP_OK: 确认成功
 *      - ESP_ERR_INVALID_ARG: 帧号非法或区间包含尚未出现的未来帧
 *      - 其他: 内部状态异常
 */
esp_err_t c5_frame_store_ack_frame_range(uint32_t first_frame_id, uint32_t last_frame_id);

/**
 * @brief 清空帧存储统计信息。
 *
 * 当前仅重置 `dropped_frames` 计数，不影响已保留帧内容。
 */
void c5_frame_store_reset_stats(void);

/**
 * @brief 读取当前 retention window 的状态快照。
 *
 * 状态中的 `oldest_*` 字段描述顺序消费者下一步最应该读取的帧；
 * `newest_*` 字段则用于辅助观察窗口尾部推进和覆盖情况。
 *
 * @param[out] status 输出状态结构
 */
void c5_frame_store_get_status(c5_frame_store_status_t *status);
uint32_t c5_frame_store_get_session_id(void);
