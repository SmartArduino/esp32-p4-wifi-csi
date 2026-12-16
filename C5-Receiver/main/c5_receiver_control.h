#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_spi_protocol.h"

/**
 * @brief 获取 Receiver 当前状态。
 *
 * @return `CSI_SPI_RECEIVER_STATE_*`
 */
uint8_t c5_receiver_control_get_state(void);

/**
 * @brief 判断 Receiver 是否已经应用过有效配置。
 *
 * @return `true` 表示已经有 active config。
 */
bool c5_receiver_control_is_configured(void);

/**
 * @brief 获取当前生效配置版本。
 *
 * @return 配置版本；尚未配置时为 0。
 */
uint32_t c5_receiver_control_get_active_config_version(void);

/**
 * @brief 写入待应用 Receiver 配置。
 *
 * 该接口只校验并保存 pending config，不会重建 Wi-Fi/CSI 链路。
 *
 * @param[in] config Receiver 配置 payload
 *
 * @return
 *      - ESP_OK: 保存成功
 *      - ESP_ERR_INVALID_ARG: 配置非法
 *      - ESP_ERR_INVALID_STATE: 当前状态不允许修改 pending 配置
 */
esp_err_t c5_receiver_control_set_pending_config(const csi_spi_receiver_config_payload_t *config);

/**
 * @brief 受理待配置应用请求并启动后台重配置。
 *
 * 该接口会快速返回，真正的 Wi-Fi/CSI 重建由 Receiver 后台任务完成。
 * 调用方应通过 `c5_receiver_control_get_config_status()` 观察状态和
 * `active_config_version`，确认配置是否已经生效。
 *
 * @param[in] flags `CSI_SPI_APPLY_RECEIVER_CONFIG_FLAG_*`
 *
 * @return
 *      - ESP_OK: 请求已受理，后台任务开始应用
 *      - ESP_ERR_INVALID_STATE: 当前状态不允许应用配置
 *      - ESP_ERR_NOT_FOUND: 尚未写入 pending config
 *      - 其他: 请求受理前的参数或状态错误
 */
esp_err_t c5_receiver_control_apply_pending_config(uint32_t flags);

/**
 * @brief 填充 Receiver 配置状态响应。
 *
 * @param[out] status 输出状态
 */
void c5_receiver_control_get_config_status(csi_spi_receiver_config_status_payload_t *status);

/**
 * @brief 同步采集发布开关对应的 Receiver 运行状态。
 *
 * 该接口不直接操作 `c5_capture_control`，只用于命令层在启停采集成功后
 * 把状态机推进到 `CAPTURING` 或 `CONFIGURED_IDLE`。
 *
 * @param[in] enabled `true` 表示进入采集态
 */
void c5_receiver_control_note_capture_enabled(bool enabled);

/**
 * @brief 读取当前配置。
 *
 * 优先返回 active config；若尚未应用但已有 pending config，则返回 pending。
 *
 * @param[out] config 输出配置
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_NOT_FOUND: 当前没有任何配置
 */
esp_err_t c5_receiver_control_get_config(csi_spi_receiver_config_payload_t *config);
