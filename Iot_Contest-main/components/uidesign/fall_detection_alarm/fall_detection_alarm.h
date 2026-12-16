#ifndef FALL_DETECTION_ALARM_H
#define FALL_DETECTION_ALARM_H

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_err.h"
#include <stdbool.h>

/**
 * @brief 初始化跌倒检测报警模块
 *
 *  - 创建 500ms 周期的 lv_timer 监测姿态结果
 *  - 检测到 falling(label==1) 时:
 *      * 弹出报警窗(标题"跌倒警报",lv_layer_top 顶层)
 *      * 启动 alarm_buzzer_start(ALARM_MODE_FALL)
 *  - 弹窗显示后达到 3 秒,若姿态已恢复(label != 1),自动关闭弹窗并停止蜂鸣
 *  - 用户可手动点"关闭"按钮关闭弹窗(不冷却,持续跌倒会在下个 tick 重新触发)
 *  - 姿态集成未就绪时不触发,避免误报
 */
esp_err_t fall_detection_alarm_init(void);

/**
 * @brief 当前跌倒报警是否激活(弹窗显示中)
 */
bool fall_detection_alarm_is_active(void);

#ifdef __cplusplus
}
#endif

#endif /* FALL_DETECTION_ALARM_H */
