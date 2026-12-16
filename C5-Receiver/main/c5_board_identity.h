#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * @brief 初始化当前 C5 板的身份信息与本机 MAC 配置。
 *
 * `board_uid` 从当前实际使用的 Wi-Fi STA MAC 派生，用于表示“这块
 * 物理板子是谁”；运行时用于 Wi-Fi STA 的本机 MAC 可按板级配置选择：
 * - 使用芯片默认唯一 MAC
 * - 使用板级配置里指定的固定 MAC
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 读取 MAC 或派生身份失败
 */
esp_err_t c5_board_identity_init(void);

/**
 * @brief 获取当前板子的稳定唯一标识。
 *
 * 该值固定由当前 Wi-Fi STA MAC 的 48 位内容编码到 `uint64_t` 低 48 位。
 * 若启用 `C5_RECEIVER_SELF_MAC_MODE_CONFIGURED`，应确保每块板配置不同
 * 的 `C5_RECEIVER_CONFIGURED_SELF_MAC`，否则 `board_uid` 也会重复。
 *
 * @return 当前板子的 `board_uid`
 */
uint64_t c5_board_identity_get_board_uid(void);

/**
 * @brief 获取写入旧版 `device_id` 兼容字段的提示值。
 *
 * 当前 SPI 链路仍保留了响应头/帧头中的 `device_id` 字段，但其语义已经
 * 弱化为兼容提示值，不再承担“物理板唯一身份”职责。这里返回
 * `board_uid` 的最低 8 位，便于在旧日志里保留一个稳定但轻量的识别提示。
 *
 * @return 兼容字段使用的 8 位提示值
 */
uint8_t c5_board_identity_get_compat_device_id(void);

/**
 * @brief 获取当前应使用的 Wi-Fi STA 本机 MAC。
 *
 * @param[out] mac 输出 6 字节 MAC 地址
 */
void c5_board_identity_get_wifi_self_mac(uint8_t mac[6]);

/**
 * @brief 判断当前是否使用板级配置里的固定 Wi-Fi MAC。
 *
 * @return `true` 表示当前选择了配置 MAC；`false` 表示使用芯片默认唯一 MAC
 */
bool c5_board_identity_uses_configured_self_mac(void);

/**
 * @brief 获取假 CSI 数据模式使用的源 MAC。
 *
 * 假数据模式下不存在真实无线发包源，因此这里提供一组从 `board_uid`
 * 派生出的稳定本地管理 MAC，便于多板联调时区分不同假源。
 *
 * @param[out] mac 输出 6 字节 MAC 地址
 */
void c5_board_identity_get_fake_source_mac(uint8_t mac[6]);
