#include "c5_capture_control.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static portMUX_TYPE s_capture_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_capture_enabled = false;

/**
 * @brief 初始化采集发布开关的运行时状态。
 *
 * 该状态会同时被普通任务和 CSI 回调读取，因此这里统一放在一个
 * 极小的临界区里更新，避免“命令线程切换状态”和“采样路径读取状态”
 * 之间看到不一致结果。
 *
 * @param[in] enabled 初始是否允许发布采样
 */
void c5_capture_control_init(bool enabled)
{
    taskENTER_CRITICAL(&s_capture_lock);
    s_capture_enabled = enabled;
    taskEXIT_CRITICAL(&s_capture_lock);
}

/**
 * @brief 原子地切换“是否允许发布采样”状态。
 *
 * @param[in] enabled `true` 允许发布，`false` 禁止发布
 *
 * @return 切换前的旧状态
 */
bool c5_capture_control_set_enabled(bool enabled)
{
    bool previous_enabled;

    taskENTER_CRITICAL(&s_capture_lock);
    previous_enabled = s_capture_enabled;
    s_capture_enabled = enabled;
    taskEXIT_CRITICAL(&s_capture_lock);

    return previous_enabled;
}

/**
 * @brief 查询当前采样是否允许写入 SPI 帧缓冲。
 *
 * @return `true` 表示当前允许发布采样
 */
bool c5_capture_control_is_enabled(void)
{
    bool enabled;

    taskENTER_CRITICAL(&s_capture_lock);
    enabled = s_capture_enabled;
    taskEXIT_CRITICAL(&s_capture_lock);

    return enabled;
}
