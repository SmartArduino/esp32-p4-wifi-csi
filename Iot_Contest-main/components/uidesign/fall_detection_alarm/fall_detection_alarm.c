/**
 * @file fall_detection_alarm.c
 * @brief 跌倒检测弹窗警报
 *
 * 监测逻辑(lv_timer 500ms 周期,运行于 LVGL 任务线程,LVGL 操作安全):
 *   1. 拉取 csi_posture_integration_get_last()
 *   2. 若 label==1(falling)且当前未报警 → 弹窗 + 启动蜂鸣
 *   3. 若当前正在报警:
 *      - 若距离弹窗显示已 >=3 秒 且 label != 1 → 自动关闭弹窗 + 停止蜂鸣
 *      - 否则保持弹窗与蜂鸣(持续跌倒持续报警)
 *   4. 用户点"关闭"按钮 → 关闭弹窗 + 停止蜂鸣
 *      (不冷却,下个 tick 若仍 falling 会重新触发)
 *
 * 关键时序保证:
 *  - 跌倒后 1 秒恢复:弹窗保持到 3 秒后自动关闭
 *  - 跌倒持续:弹窗与蜂鸣持续,直到用户手动关或姿态恢复 + 3 秒
 */

#include "fall_detection_alarm.h"

#include <stdio.h>
#include "lvgl.h"
#include "gui_guider.h"
#include "ui_theme.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "csi_posture_integration.h"
#include "alarm_buzzer.h"

static const char *TAG = "fall_alarm";

/* 监测周期 500ms;3 秒 = 6 个 tick */
#define FDA_TICK_MS           500
#define FDA_RECOVERY_TICKS    6   /* 3 秒 / 500ms */

/* falling 在 4 类标签中的索引(与 csi_posture_detect.cpp kLabelNames 对齐) */
#define FDA_FALLING_LABEL     1

static lv_timer_t *s_timer         = NULL;
static lv_obj_t   *s_popup_obj     = NULL;
static bool        s_active        = false;
static int         s_ticks_since_popup = 0;

/* === 弹窗关闭 ===
 * 同步约定: 弹窗关闭必停蜂鸣,确保喇叭响动与弹窗显示状态完全联动
 *  - 用户点"关闭" → 关弹窗 + 停蜂鸣
 *  - 自动恢复关闭 → 关弹窗 + 停蜂鸣
 *  - 持续跌倒时弹窗保持 → 蜂鸣持续(任务循环 on/off 周期)
 */
static void close_popup(void)
{
    if (s_popup_obj) {
        lv_obj_del(s_popup_obj);
        s_popup_obj = NULL;
    }
    s_active = false;
    s_ticks_since_popup = 0;
    /* 立即停止蜂鸣(幂等;与弹窗隐藏同步) */
    alarm_buzzer_stop();
}

/* === 手动关闭按钮回调 === */
static void popup_close_btn_handler(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "manual close");
    close_popup();
}

/* === 弹窗显示 === */
static void show_popup(void)
{
    if (s_active) return;

    s_popup_obj = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_popup_obj, 440, 260);
    lv_obj_align(s_popup_obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_popup_obj, lv_color_hex(UI_COLOR_BG_CARD), 0);
    lv_obj_set_style_radius(s_popup_obj, 16, 0);
    lv_obj_set_style_border_width(s_popup_obj, 3, 0);
    lv_obj_set_style_border_color(s_popup_obj, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_set_style_shadow_width(s_popup_obj, 24, 0);
    lv_obj_set_style_shadow_color(s_popup_obj, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_set_style_shadow_opa(s_popup_obj, 120, 0);
    lv_obj_clear_flag(s_popup_obj, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题:跌倒警报 */
    lv_obj_t *title = lv_label_create(s_popup_obj);
    lv_label_set_text(title, "跌倒警报");
    lv_obj_set_style_text_font(title, &lv_font_SourceHanSerifSC_Regular_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    /* 提示文本:用 glyphs.txt 已收录的字符表达,避免字体未重新生成时乱码
     *  原文案 "检测到跌倒状态\n请确认人员安全" 中 "测到人员安全" 未收录 */
    lv_obj_t *msg = lv_label_create(s_popup_obj);
    lv_label_set_text(msg, "姿态跌倒异常\n请检查状态确认");
    lv_obj_set_style_text_font(msg, &lv_font_SourceHanSerifSC_Regular_16, 0);
    lv_obj_set_style_text_color(msg, lv_color_hex(UI_COLOR_TEXT_PRIMARY), 0);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, 400);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(msg, LV_ALIGN_CENTER, 0, -10);

    /* 关闭按钮 */
    lv_obj_t *btn = lv_btn_create(s_popup_obj);
    lv_obj_set_size(btn, 140, 44);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PRIMARY), 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, popup_close_btn_handler, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "关闭警报");
    lv_obj_set_style_text_font(btn_label, &lv_font_SourceHanSerifSC_Regular_16, 0);
    lv_obj_set_style_text_color(btn_label, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), 0);
    lv_obj_align(btn_label, LV_ALIGN_CENTER, 0, 0);

    s_active = true;
    s_ticks_since_popup = 0;

    /* 启动跌倒模式蜂鸣(最大音量、急促节奏):弹窗显示与蜂鸣同步触发 */
    alarm_buzzer_start(ALARM_MODE_FALL);
    ESP_LOGW(TAG, "FALL detected! popup + buzzer started");
}

/* === 监测定时器回调 === */
static void monitor_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    /* 姿态集成未就绪:不触发(避免误报);若已激活则保持,等用户或恢复处理 */
    if (!csi_posture_integration_is_ready()) {
        return;
    }

    csi_posture_result_t result;
    bool has_new = false;
    csi_posture_integration_get_last(&result, &has_new);

    bool is_falling = (result.label == FDA_FALLING_LABEL);

    if (!s_active) {
        /* 未报警:检测是否新触发 falling */
        if (is_falling) {
            show_popup();
        }
    } else {
        /* 正在报警:计 tick + 检查恢复条件 */
        s_ticks_since_popup++;
        if (s_ticks_since_popup >= FDA_RECOVERY_TICKS && !is_falling) {
            ESP_LOGI(TAG, "recovered after %d ticks, auto-close", s_ticks_since_popup);
            close_popup();
        }
        /* 否则:保持弹窗与蜂鸣 */
    }
}

/* === 公开 API === */
esp_err_t fall_detection_alarm_init(void)
{
    if (s_timer == NULL) {
        s_timer = lv_timer_create(monitor_timer_cb, FDA_TICK_MS, NULL);
        if (s_timer == NULL) {
            ESP_LOGE(TAG, "lv_timer_create failed");
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "fall detection alarm initialized (tick=%dms, recovery=%d ticks)",
             FDA_TICK_MS, FDA_RECOVERY_TICKS);
    return ESP_OK;
}

bool fall_detection_alarm_is_active(void)
{
    return s_active;
}
