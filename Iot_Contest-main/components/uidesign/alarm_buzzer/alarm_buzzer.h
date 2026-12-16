#ifndef ALARM_BUZZER_H
#define ALARM_BUZZER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_err.h"
#include <stdbool.h>

/**
 * @brief 报警模式
 *  - ALARM_MODE_SEDENTARY: 久坐提醒,1kHz 蜂鸣,500ms on / 1500ms off,音量 60%
 *  - ALARM_MODE_FALL:      跌倒警报,1kHz 蜂鸣,200ms on / 200ms off,音量 100%
 */
typedef enum {
    ALARM_MODE_SEDENTARY = 0,
    ALARM_MODE_FALL = 1,
} alarm_mode_t;

/**
 * @brief 模块初始化(仅初始化互斥锁,不占用音频资源)
 *        codec 在首次 alarm_buzzer_start 时懒加载,避免与 WiFi/SNTP 启动期竞争 I2C
 * @return ESP_OK 成功
 */
esp_err_t alarm_buzzer_init(void);

/**
 * @brief 启动报警蜂鸣
 *  - 若已运行,先停止当前模式再以新模式重启
 *  - 首次调用时懒加载 codec(bsp_audio_codec_speaker_init)
 *  - 创建独立 FreeRTOS 任务生成正弦波并 write 到 codec
 * @param mode 报警模式
 * @return ESP_OK 成功;ESP_ERR_NO_MEM 内存不足;ESP_FAIL codec 初始化失败
 */
esp_err_t alarm_buzzer_start(alarm_mode_t mode);

/**
 * @brief 停止报警蜂鸣
 *  - 通知任务退出并等待其清理
 *  - 关闭 codec(esp_codec_dev_close)释放 DMA,但保留 handle 供下次复用
 */
void alarm_buzzer_stop(void);

/**
 * @brief 当前是否在鸣响
 */
bool alarm_buzzer_is_running(void);

#ifdef __cplusplus
}
#endif

#endif /* ALARM_BUZZER_H */
