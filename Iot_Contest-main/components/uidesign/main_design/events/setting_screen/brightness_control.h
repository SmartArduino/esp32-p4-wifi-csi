#ifndef BRIGHTNESS_CONTROL_H
#define BRIGHTNESS_CONTROL_H

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_err.h"

#define SCREEN_BRIGHTNESS_MIN           (10)
#define SCREEN_BRIGHTNESS_MAX           (100)
#define NVS_STORAGE_NAMESPACE           "storage"
#define NVS_KEY_DISPLAY_BRIGHTNESS      "brightness"

/**
 * @brief 初始化亮度管理:初始化 BSP 背光,从 NVS 读取上次亮度并应用
 * @return ESP_OK 成功
 */
esp_err_t brightness_control_init(void);

/**
 * @brief 设置亮度并持久化到 NVS
 * @param brightness_percent 亮度百分比,会被 clamp 到 [SCREEN_BRIGHTNESS_MIN, SCREEN_BRIGHTNESS_MAX]
 * @return ESP_OK 成功
 */
esp_err_t brightness_control_set(int brightness_percent);

/**
 * @brief 获取当前亮度百分比
 */
int brightness_control_get(void);

#ifdef __cplusplus
}
#endif

#endif /* BRIGHTNESS_CONTROL_H */
