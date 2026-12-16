/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#ifndef GUI_GUIDER_H
#define GUI_GUIDER_H
#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

typedef struct
{
    /* ===== 主屏 ===== */
    lv_obj_t *screen;
    bool screen_del;
    lv_obj_t *screen_cont_1;
    lv_obj_t *screen_header_cont;
    lv_obj_t *screen_time_icon;         /* 时间时钟图标 (montserrat_16) */
    lv_obj_t *screen_time_label;        /* 左上角时间 */
    lv_obj_t *screen_wifi_icon;         /* WiFi 状态图标 (montserrat_16) */
    lv_obj_t *screen_wifi_status;       /* 顶部 WiFi 状态:已连接(SSID)/未连接 */
    lv_obj_t *screen_setting_btn;       /* 右上角设置跳转按钮 */
    lv_obj_t *screen_emergency_btn;     /* 居中圆形紧急按钮(外圈 220) */
    lv_obj_t *screen_emergency_btn_inner; /* 紧急按钮内圈(180,深红) */
    lv_obj_t *screen_emergency_btn_icon;  /* 紧急按钮警告图标 */
    lv_obj_t *screen_emergency_btn_label;
    lv_obj_t *screen_posture_cont;      /* 姿态状态卡片 */
    lv_obj_t *screen_posture_title;
    lv_obj_t *screen_posture_icon;      /* 姿态状态中央图标 */
    lv_obj_t *screen_posture_label;     /* 姿态值(中文) */
    lv_obj_t *screen_posture_probs_label; /* 姿态4类置信度实时显示(12号) */
    lv_obj_t *screen_posture_tabs_cont; /* 姿态4态标签容器 */
    lv_obj_t *screen_posture_tab[4];    /* 空置/坐姿/跌倒/行走 */
    lv_obj_t *screen_env_cont;          /* 环境状态卡片 */
    lv_obj_t *screen_env_title;
    lv_obj_t *screen_water_label;       /* 水位数值 */
    lv_obj_t *screen_temp_label;        /* 温度数值(原 temp_hum 拆分) */
    lv_obj_t *screen_humidity_label;    /* 湿度数值(原 temp_hum 拆分) */
    lv_obj_t *screen_mq2_ppm_label;     /* 烟雾(MQ2,ppm)数值 */
    lv_obj_t *screen_mq2_bar;           /* 烟雾进度条(0~1000ppm 映射) */

    /* ===== 设置屏 ===== */
    lv_obj_t *setting_screen;
    bool setting_screen_del;
    lv_obj_t *setting_screen_cont_1;
    lv_obj_t *setting_screen_back_btn;          /* 返回 */
    lv_obj_t *setting_screen_title;
    lv_obj_t *setting_screen_wifi_cont;
    lv_obj_t *setting_screen_ssid_ta;           /* SSID 输入框 */
    lv_obj_t *setting_screen_pwd_ta;            /* 密码输入框 */
    lv_obj_t *setting_screen_wifi_sw;           /* WiFi 开关 */
    lv_obj_t *setting_screen_wifi_status;       /* WiFi 状态文本 */
    lv_obj_t *setting_screen_brightness_cont;
    lv_obj_t *setting_screen_brightness_slider; /* 亮度滑块 */
    lv_obj_t *setting_screen_brightness_label;  /* 亮度数值 */
    lv_obj_t *setting_screen_time_cont;
    lv_obj_t *setting_screen_time_status;       /* 时间同步状态 */
    lv_obj_t *setting_screen_sync_btn;          /* 同步按钮 */
    lv_obj_t *setting_screen_factory_cont;      /* 恢复出厂卡片 */
    lv_obj_t *setting_screen_factory_btn;       /* 恢复出厂按钮 */
    lv_obj_t *setting_screen_factory_hint;      /* 恢复出厂提示 */
    lv_obj_t *setting_screen_sedentary_cont;    /* 久坐提醒卡片 */
    lv_obj_t *setting_screen_sedentary_sw;      /* 久坐提醒开关 */
    lv_obj_t *setting_screen_sedentary_slider;  /* 久坐提醒时长滑块 */
    lv_obj_t *setting_screen_sedentary_label;   /* 久坐提醒时长文本 */

    /* 全局键盘(挂在 lv_layer_top 上,跨屏幕复用,
     * 隐藏/弹出由各 textarea 的 ta_event_cb 控制) */
    lv_obj_t *g_kb_top_layer;
} lv_ui;

typedef void (*ui_setup_scr_t)(lv_ui * ui);

void ui_init_style(lv_style_t * style);

void ui_load_scr_animation(lv_ui *ui, lv_obj_t ** new_scr, bool new_scr_del, bool * old_scr_del, ui_setup_scr_t setup_scr,
                           lv_scr_load_anim_t anim_type, uint32_t time, uint32_t delay, bool is_clean, bool auto_del);

void ui_animation(void *var, int32_t duration, int32_t delay, int32_t start_value, int32_t end_value, lv_anim_path_cb_t path_cb,
                  uint16_t repeat_cnt, uint32_t repeat_delay, uint32_t playback_time, uint32_t playback_delay,
                  lv_anim_exec_xcb_t exec_cb, lv_anim_start_cb_t start_cb, lv_anim_ready_cb_t ready_cb, lv_anim_deleted_cb_t deleted_cb);

void init_scr_del_flag(lv_ui *ui);

void setup_ui(lv_ui *ui);

void init_keyboard(lv_ui *ui);

extern lv_ui guider_ui;

void setup_scr_handle_screen(lv_ui *ui);
void setup_scr_setting_screen(lv_ui *ui);

/* 紧急按钮呼吸动画控制:供 warning_button 模块在 toggle 时调用,
 * 避免 PRESSED 态 transform_zoom 与呼吸动画冲突导致渲染风暴 */
void emergency_btn_pause_breathing(void);
void emergency_btn_resume_breathing(void);

LV_IMG_DECLARE(_image_1024x600);

LV_FONT_DECLARE(lv_font_SourceHanSerifSC_Regular_16)
LV_FONT_DECLARE(lv_font_SourceHanSerifSC_Regular_12)
LV_FONT_DECLARE(lv_font_SourceHanSerifSC_Regular_24)
LV_FONT_DECLARE(lv_font_SourceHanSerifSC_Regular_18)



#ifdef __cplusplus
}
#endif
#endif
