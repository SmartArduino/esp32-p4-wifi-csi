/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and be bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "handle_screen_events.h"
#include "gui_guider.h"
#include "lvgl.h"
#include "toast.h"
#include "warning_button.h"
#include "real_time_data.h"

/* 设置按钮:跳转至设置界面
 *  - pressed/released 视觉由 ui_apply_btn_style 处理(LV_STATE_PRESSED 自动切换),
 *    此处只处理屏幕切换逻辑。 */
static void handle_screen_setting_event_handler(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED) {
        /* 离开主屏 → 暂停环境数据拉取 */
        real_time_data_set_main_screen_active(false);
        /* 主屏→设置屏:MOVE_LEFT(新屏从右滑入,前进感),300ms 平滑过渡
         * - auto_del=true 动画结束自动删旧屏对象,与 screen_del 标志位逻辑兼容
         * - real_time_data_set_main_screen_active 已在上方调用,与动画无关 */
        ui_load_scr_animation(&guider_ui, &guider_ui.setting_screen, guider_ui.setting_screen_del, &guider_ui.screen_del,
                              setup_scr_setting_screen, LV_SCR_LOAD_ANIM_MOVE_LEFT, 300, 200, true, false);
    }
}

/* 紧急按钮:clicked 时切态上报
 *  - pressed/released 视觉由 LV_STATE_PRESSED 样式处理(变深红 + 缩小 0.95),
 *    呼吸动画作用于 LV_STATE_DEFAULT,两者不冲突。
 *  - clicked 时调 warning_button_toggle_post_async(),
 *    由它负责翻转 s_state(默认 false ↔ true) + 立即改 label/颜色 +
 *    异步 POST {"warning": <bool>} 到云端 attributes 接口。
 *  - 离线时仍翻转状态 + 给提示,联网后自动补传最近一次。 */
static void handle_screen_emergency_btn_event_handler(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CLICKED) {
        /* 翻转状态 + 异步 POST + 内部已经会改 label 和背景色 */
        warning_button_toggle_post_async(guider_ui.screen_emergency_btn,
                                          guider_ui.screen_emergency_btn_label);
    }
}

void events_init_handle_screen(lv_ui *ui)
{
    lv_obj_add_event_cb(ui->screen_setting_btn, handle_screen_setting_event_handler, LV_EVENT_ALL, ui);
    lv_obj_add_event_cb(ui->screen_emergency_btn, handle_screen_emergency_btn_event_handler, LV_EVENT_ALL, ui);
}