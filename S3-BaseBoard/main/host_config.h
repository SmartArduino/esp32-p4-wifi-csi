#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_spi_protocol.h"

#define HOST_CONFIG_SOURCE_MODE_MAX_LEN 16
#define HOST_CONFIG_USER_NOTE_MAX_LEN   64

/**
 * @brief S3 上位机控制面配置。
 *
 * 该结构只保存小体量控制参数，运行期保存在 RAM 中，用户确认后再通过
 * `SAVE_CONFIG` 写入 NVS。采集数据 CSV 仍然保存在 SD 卡中。
 */
typedef struct {
    bool capture_default_enabled;
    uint32_t slot_enable_mask;
    uint32_t status_report_interval_ms;
    char source_mode[HOST_CONFIG_SOURCE_MODE_MAX_LEN];
    bool event_log_enabled;
    char user_note[HOST_CONFIG_USER_NOTE_MAX_LEN];
    csi_spi_receiver_config_payload_t receiver_config;
    /**
     * @brief 是否启用"采集 + 写 SD 卡"链路。
     *
     * 默认 `true`，保持现有行为。关闭后，C5 仍按 START_CAPTURE 进入
     * 采集态，但 S3 端不会创建/写入任何 CSV 文件。
     */
    bool sd_write_enabled;
    /**
     * @brief 是否启用"USB 实时推流"。
     *
     * 默认 `false`，关闭状态。当前实现仅保留开关状态和 NVS 持久化，
     * 真正的 CSI_PUSH 事件在阶段 2 推流任务中按需启用。
     */
    bool usb_push_enabled;
} host_config_t;

/**
 * @brief 将当前配置恢复为默认值。
 */
void host_config_set_defaults(void);

/**
 * @brief 从 NVS 加载配置；不存在有效配置时保留默认值。
 *
 * @return
 *      - ESP_OK: 加载完成或回退到默认配置
 *      - 其他: NVS 访问失败
 */
esp_err_t host_config_load(void);

/**
 * @brief 将当前 RAM 配置保存到 NVS。
 *
 * @return
 *      - ESP_OK: 保存成功
 *      - 其他: NVS 写入失败
 */
esp_err_t host_config_save(void);

/**
 * @brief 获取当前 RAM 配置快照。
 *
 * @param[out] out_config 输出配置
 */
void host_config_get(host_config_t *out_config);

/**
 * @brief 替换当前 RAM 配置。
 *
 * @param[in] config 新配置
 */
void host_config_set(const host_config_t *config);

/**
 * @brief 判断指定槽位是否被配置使能。
 *
 * @param[in] config 配置对象
 * @param[in] slot_id 槽位编号
 *
 * @return `true` 表示该槽位允许参与探测和轮询
 */
bool host_config_slot_enabled(const host_config_t *config, uint8_t slot_id);

/**
 * @brief 基于当前配置解析一份 `SET_CONFIG` scoped JSON 更新。
 *
 * 串口协议 v2 起，`SET_CONFIG` 不再接受裸配置对象。请求顶层必须是：
 * `{"scope":"capture|system|full","config":{...}}`。`capture` 和
 * `system` 只允许更新各自白名单内字段，未携带字段沿用 `base_config`；
 * `full` 要求携带完整配置对象。
 *
 * @param[in] base_config 当前配置
 * @param[in] payload JSON 负载
 * @param[in] payload_len JSON 负载长度
 * @param[out] out_config 更新后的配置
 * @param[out] error_buffer 错误信息缓冲区
 * @param[in] error_buffer_size 错误信息缓冲区容量
 *
 * @return
 *      - ESP_OK: 解析成功
 *      - ESP_ERR_INVALID_ARG: JSON 或字段非法
 *      - ESP_ERR_NO_MEM: 解析过程内存不足
 */
esp_err_t host_config_parse_json_update(const host_config_t *base_config,
                                        const uint8_t *payload,
                                        size_t payload_len,
                                        host_config_t *out_config,
                                        char *error_buffer,
                                        size_t error_buffer_size);

/**
 * @brief 构造配置 JSON 响应。
 *
 * @param[in] config 配置对象
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 *
 * @return
 *      - ESP_OK: 构造成功
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
esp_err_t host_config_build_json(const host_config_t *config, char *buffer, size_t buffer_size);

/**
 * @brief 读取"写 SD 卡"开关的当前 RAM 值。
 *
 * 该函数不读 NVS，仅返回当前 RAM 中保存的运行期值，便于其他模块
 * （例如存储子系统）在不依赖完整 `host_config_t` 的情况下做条件分支。
 */
bool host_config_is_sd_write_enabled(void);

/**
 * @brief 读取"USB 推流"开关的当前 RAM 值。
 */
bool host_config_is_usb_push_enabled(void);
