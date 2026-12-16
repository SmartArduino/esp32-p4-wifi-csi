/**
 * @file posture_uploader.h
 * @brief 姿态状态数据周期性上报模块。
 *
 * 行为概述:
 *  - 默认 3 秒周期,把当前姿态状态(empty / sitting / walking / falling)
 *    通过 HTTPS POST 推送到云端。
 *  - 仅在 WiFi 已连接时执行(由 csi_posture_uploader_on_wifi_state_change 控制)。
 *  - 状态值来源: csi_posture_integration_get_last 拉到的最近一次推理结果;
 *    拉取不到时(尚未触发推理 / 模型未就绪)默认上报 "empty"。
 *  - 同步把英文 label + score 推回主屏的"姿态状态"栏(经 screen_data
 *    提供的 screen_set_posture 接口), 状态值含义:
 *      empty   → "empty"     (灰)
 *      sitting → "sitting"   (绿)
 *      walking → "walking"   (橙)
 *      falling → "falling"   (红)
 *  - 网络异常时 1 次立即重试, 仍失败则按 3s 周期等下一轮再尝试
 *    (避免阻塞下一轮 / 浪费流量)。
 *
 * 依赖:
 *  - csi_posture_integration: 拉取最近一次结果。
 *  - wifi_manager: 判断是否联网。
 *  - esp_http_client: HTTPS POST 请求。
 *  - screen_data: 把英文 label 写到主屏姿态栏。
 *  - cJSON: 序列化 {"state": "..."}。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化模块(创建互斥锁 + 等待 WiFi 钩子)。
 *  幂等, 可在 app_main 早期调用。
 */
esp_err_t csi_posture_uploader_init(void);

/**
 * @brief 反初始化(停掉内部任务、释放 HTTP 客户端、互斥锁)。
 */
void csi_posture_uploader_deinit(void);

/**
 * @brief WiFi 状态变化钩子(由 wifi_status_cb 调用)。
 *  - true:  联网成功, 启动 3s 周期上报任务(若已在跑则 no-op)。
 *  - false: 断网, 立刻停掉任务, 等待下次重连再启动。
 */
void csi_posture_uploader_on_wifi_state_change(bool connected);

// /**
//  * @brief 立刻强制上报一次(不等下一个 3s 周期)。
//  *  供外部 trigger 使用; 若当前不在线或未 init, 返回 ESP_ERR_INVALID_STATE。
//  */
// esp_err_t csi_posture_uploader_post_now(void);

/**
 * @brief 启动"姿态推理结果 → 主屏"实时刷新任务。
 *
 * 该任务独立于 3s 上报任务,周期(默认 500ms)从 csi_posture_integration 拉
 * 最新推理结果,把英文 label + 类别色写到主屏"姿态状态"栏。目的是:
 *  - 即便 WiFi 没连、3s 上报任务没跑,屏幕上仍然能看到最新姿态;
 *  - 避免主屏姿态栏长期停留在"empty",与真实推理脱钩。
 *
 * 幂等: 多次调用不会创建多个任务,首个调用方负责 del init。
 *
 * @return ESP_OK 成功; ESP_ERR_NO_MEM 等。
 */
esp_err_t csi_posture_uploader_start_screen_refresher(void);

/**
 * @brief 停止"姿态推理结果 → 主屏"刷新任务。
 */
void csi_posture_uploader_stop_screen_refresher(void);

#ifdef __cplusplus
}
#endif
