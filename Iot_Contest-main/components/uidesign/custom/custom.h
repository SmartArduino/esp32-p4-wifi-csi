/*
* Copyright 2023 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#ifndef __CUSTOM_H_
#define __CUSTOM_H_
#ifdef __cplusplus
extern "C" {
#endif

#include "gui_guider.h"

/**
 * @brief 初始化自定义组件:WiFi / SNTP / 亮度 / 实时时钟,并串联 WiFi→SNTP 自动同步
 */
void custom_init(lv_ui *ui);

/**
 * @brief 重新配置并连接 WiFi(写入 NVS,非阻塞)
 */
void wifi_connect(const char *ssid, const char *password);

/**
 * @brief 启动 SNTP 时间同步任务(非阻塞,完成后 toast 反馈)
 */
void start_sntp_sync(void);

/**
 * @brief 启动 SNTP 同步并在完成时弹出结果 toast
 */
void start_sntp_sync_with_dialog_feedback(void);

/**
 * @brief 停止 SNTP 同步任务
 */
void stop_sntp_sync(void);

/**
 * @brief 刷新主屏左上角时间显示
 */
void update_time_display(void);

/**
 * @brief 启动实时时间更新定时器(每分钟对齐刷新)
 */
void start_realtime_clock(void);

/**
 * @brief 停止实时时间更新定时器
 */
void stop_realtime_clock(void);

#ifdef __cplusplus
}
#endif
#endif /* __CUSTOM_H_ */
