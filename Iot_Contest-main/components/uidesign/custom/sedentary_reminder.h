#ifndef SEDENTARY_REMINDER_H
#define SEDENTARY_REMINDER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_err.h"
#include <stdbool.h>

/* NVS 键:
 *  - sedentary_en: int32, 0/1
 *  - sedentary_th_sec: int32, 单位"秒",范围 [15, 3600]
 *    (旧键 sedentary_th 单位为分钟,首次读不到 sedentary_th_sec 时回退 ×60 迁移)
 */
#define NVS_KEY_SEDENTARY_EN       "sedentary_en"
#define NVS_KEY_SEDENTARY_TH_SEC   "sedentary_th_sec"
#define NVS_KEY_SEDENTARY_TH_LEGACY "sedentary_th"  /* 旧键(分钟),仅用于迁移 */

#define SEDENTARY_THRESHOLD_MIN_SEC   15     /* 最低 15 秒 */
#define SEDENTARY_THRESHOLD_MAX_SEC   3600   /* 最高 60 分钟 */
#define SEDENTARY_THRESHOLD_DEFAULT_SEC 1800 /* 默认 30 分钟 */

/**
 * @brief 初始化久坐提醒模块,从 NVS 读取配置并启动后台监测定时器
 */
esp_err_t sedentary_reminder_init(void);

/**
 * @brief 启用/禁用久坐提醒功能并持久化
 */
esp_err_t sedentary_reminder_set_enabled(bool enabled);

/**
 * @brief 获取当前久坐提醒是否启用
 */
bool sedentary_reminder_is_enabled(void);

/**
 * @brief 设置久坐提醒时长阈值并持久化
 * @param threshold_seconds 阈值(秒),内部 clamp 到 [15, 3600]
 */
esp_err_t sedentary_reminder_set_threshold(int threshold_seconds);

/**
 * @brief 获取当前久坐提醒时长阈值(秒)
 */
int sedentary_reminder_get_threshold(void);

#ifdef __cplusplus
}
#endif

#endif /* SEDENTARY_REMINDER_H */
