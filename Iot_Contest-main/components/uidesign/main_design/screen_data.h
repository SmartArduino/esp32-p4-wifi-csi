#ifndef SCREEN_DATA_H
#define SCREEN_DATA_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

/**
 * @brief 主界面实时数据刷新接口(线程安全,可在传感器任务中调用)
 *      内部通过 bsp_display_lock 加锁后更新 guider_ui 中的标签。
 */

/* 设置左上角时间显示文本,如 "2026/07/06 12:34" */
void screen_set_time(const char *time_str);

/* 设置姿态状态文本:"正常"/"倾斜"/"平稳" 等 */
void screen_set_posture(const char *status);

/* 设置姿态状态文本 + 文本颜色(0xRRGGBB 形式)
 * 供 uploader 把推理类别(英文 label + 类别色)直接写到主屏 */
void screen_set_posture_color(const char *status, uint32_t color_rgb);

/* 设置姿态 4 类置信度实时显示
 *  - probs[4] 顺序与 csi_posture_result_t.probs 严格一致:
 *      [0]=empty, [1]=falling, [2]=sitting, [3]=walking
 *  - 内部加锁,可从推理/上报任务线程调用
 *  - 直接 set_text,不走 fade 动画(频繁刷新) */
void screen_set_posture_probs(const float probs[4]);

/* 设置水位数值 */
void screen_set_water_level(float level);

/* 设置温度(℃)与湿度(%) */
void screen_set_temp_humidity(float temp, float humidity);

/* 设置烟雾数值(保留 2 位小数精度,与云端 18.2 / 6.77 一致) */
void screen_set_mq2_ppm(float value);

/* 设置主屏 WiFi 状态显示
 *  - connected=true:显示当前 SSID(若有),否则 "WiFi: 已连接"
 *  - connected=false:显示 "WiFi: 未连接"
 *  内部加锁,可从任务线程调用
 */
void screen_set_wifi_status(bool connected);

#ifdef __cplusplus
}
#endif

#endif /* SCREEN_DATA_H */
