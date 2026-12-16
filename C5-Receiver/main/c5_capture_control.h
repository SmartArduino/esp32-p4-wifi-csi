#pragma once

#include <stdbool.h>

/**
 * @brief 初始化采集发布开关。
 *
 * 该开关用于把“Wi-Fi 已经开始收到 CSI”与“允许把 CSI 放入 SPI 帧缓冲”
 * 这两个阶段解耦。默认建议在 C5 启动时保持关闭，等待 S3 完成
 * bootstrap 后再显式开启。
 *
 * @param[in] enabled 初始是否允许发布采样
 */
void c5_capture_control_init(bool enabled);

/**
 * @brief 设置当前是否允许向 SPI 帧缓冲发布采样。
 *
 * @param[in] enabled `true` 允许发布，`false` 禁止发布
 *
 * @return 修改前的旧状态
 */
bool c5_capture_control_set_enabled(bool enabled);

/**
 * @brief 查询当前是否允许向 SPI 帧缓冲发布采样。
 *
 * @return `true` 表示当前允许发布采样
 */
bool c5_capture_control_is_enabled(void);
