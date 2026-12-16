#ifndef SETTING_SCREEN_EVENTS_H
#define SETTING_SCREEN_EVENTS_H

#ifdef __cplusplus
extern "C" {
#endif

#include "gui_guider.h"

/**
 * @brief 初始化设置界面事件处理
 */
void events_init_setting_screen(lv_ui *ui);

/**
 * @brief 根据当前 WiFi/时间同步状态刷新设置屏显示
 */
void setting_screen_refresh_state(lv_ui *ui);

#ifdef __cplusplus
}
#endif

#endif /* SETTING_SCREEN_EVENTS_H */
