/**
 * @file warning_button.h
 * @brief 紧急按钮双态上报模块。
 *
 * 行为概述:
 *  - 提供 warning_button_toggle_post_async(): 在 LVGL 事件回调里直接调,
 *    内部用 mutex 保护状态翻转(默认 false → true → false → ...),翻转后
 *    立即把 {"warning": <bool>} POST 到云端 attributes 接口。
 *  - 仅在 WiFi 已连接时才发起请求;离线按下时,本地状态照常翻转并给出
 *    提示,等下次联网(由 wifi_status_cb 触发 retry)再补传最近一次状态。
 *  - 错误处理:HTTP 失败会再重试 1 次(退避 500ms);仍失败则保留本次状态,
 *    下次 toggle 才会重传。带 5s 错误 toast 节流。
 *
 * 依赖:
 *  - esp_http_client (HTTPS POST) + cJSON
 *  - wifi_manager (判断是否在线)
 *  - toast (用户反馈)
 *  - screen_data / guider_ui(改按钮颜色;可选,函数内部不强制)
 *  - freertos mutex
 *
 * 线程模型:
 *  - warning_button_toggle_post_async() 设计为可在 LVGL 事件回调里直接调,
 *    内部用 xTaskCreate 在系统任务上下文中执行 HTTP,避免阻塞 UI。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化模块(创建互斥锁、初始化默认状态为 false)。
 *  幂等,可在 app_main 早期调用一次。
 */
esp_err_t warning_button_init(void);

/**
 * @brief 反初始化(销毁互斥锁; 内部状态机置零)。
 */
void warning_button_deinit(void);

/**
 * @brief 读取当前紧急按钮状态(异步安全)。
 * @return true=已触发(warning:true 已上报或待上报);
 *         false=未触发(warning:false 默认)。
 */
bool warning_button_get_state(void);

/**
 * @brief 由 LVGL 事件回调触发:翻转状态 + 异步 POST + 视觉反馈。
 *
 * 设计:
 *  - 本函数只翻转本地状态 + 给视觉反馈 + 启动一个内部"post task"。
 *    不在 LVGL 线程里同步阻塞,保证 UI 不卡。
 *  - WiFi 未连时,会打一次 toast("网络未连接, 状态已记录")但仍翻转。
 *    待 wifi_status_cb 触发 on_wifi_state_change 时,会通过内部
 *    warning_button_flush_pending() 补传最近一次 pending 状态。
 *
 * @param btn_label  可选: 紧急按钮上的 label,翻转后会被更新为
 *                   "已触发"/"紧急\n按钮"(NULL 跳过)。
 * @param btn_obj    可选: 紧急按钮对象,翻转后会切换背景色
 *                   (红色 ↔ 深红; NULL 跳过)。
 * @return ESP_OK。
 */
esp_err_t warning_button_toggle_post_async(void *btn_obj, void *btn_label);

/**
 * @brief WiFi 状态变化钩子(由 wifi_status_cb 调用)。
 *  - 联网成功时若有 pending 状态, 立即补传一次。
 *  - 断网时仅清 s_connected 标记, 状态不丢。
 */
void warning_button_on_wifi_state_change(bool connected);

#ifdef __cplusplus
}
#endif
