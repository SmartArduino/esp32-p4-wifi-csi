#include "sedentary_reminder.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "lvgl.h"
#include "gui_guider.h"
#include "ui_theme.h"
#include "csi_posture_integration.h"
#include "brightness_control.h" // For NVS_STORAGE_NAMESPACE
#include "alarm_buzzer.h"

static const char *TAG = "sedentary";

static bool s_enabled = false;
static int s_threshold_seconds = SEDENTARY_THRESHOLD_DEFAULT_SEC;

static lv_timer_t *s_monitor_timer = NULL;
static uint32_t s_sitting_seconds = 0;

static lv_obj_t *s_popup_obj = NULL;
static bool s_popup_active = false;
static uint32_t s_cooldown_seconds = 0;
static bool s_in_cooldown = false;

/* === 把秒数格式化为显示字符串 ===
 *  - < 60s:  "Xs"
 *  - 整分钟:  "X分钟"
 *  - 否则:    "X分Ys"
 */
static void format_threshold_display(int seconds, char *buf, size_t buf_size)
{
    if (seconds < 60) {
        snprintf(buf, buf_size, "%ds", seconds);
    } else if (seconds % 60 == 0) {
        snprintf(buf, buf_size, "%d分钟", seconds / 60);
    } else {
        snprintf(buf, buf_size, "%d分%ds", seconds / 60, seconds % 60);
    }
}

/* 弹窗关闭:与蜂鸣状态完全同步
 *  - 用户点"关闭" / 姿态非坐姿自动关 / 禁用功能 → 都走此函数
 *  - 关弹窗立即停蜂鸣,确保显示状态与音频输出联动一致 */
static void close_popup(void)
{
    if (s_popup_obj) {
        lv_obj_del(s_popup_obj);
        s_popup_obj = NULL;
    }
    s_popup_active = false;
    /* 立即停止蜂鸣(幂等;与跌倒报警互不干扰:互斥锁保证) */
    alarm_buzzer_stop();
}

static void popup_close_btn_handler(lv_event_t *e)
{
    close_popup();
    s_in_cooldown = true;
    s_cooldown_seconds = 0;
}

static void show_popup(void)
{
    if (s_popup_active) return;

    char time_buf[32];
    format_threshold_display(s_threshold_seconds, time_buf, sizeof(time_buf));

    s_popup_obj = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_popup_obj, 400, 240);
    lv_obj_align(s_popup_obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_popup_obj, lv_color_hex(UI_COLOR_BG_CARD), 0);
    lv_obj_set_style_radius(s_popup_obj, 16, 0);
    lv_obj_set_style_border_width(s_popup_obj, 2, 0);
    lv_obj_set_style_border_color(s_popup_obj, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_set_style_shadow_width(s_popup_obj, 20, 0);
    lv_obj_set_style_shadow_color(s_popup_obj, lv_color_hex(UI_COLOR_SHADOW), 0);
    lv_obj_set_style_shadow_opa(s_popup_obj, 80, 0);
    lv_obj_clear_flag(s_popup_obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_popup_obj);
    lv_label_set_text(title, "久坐提醒");
    lv_obj_set_style_text_font(title, &lv_font_SourceHanSerifSC_Regular_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

    lv_obj_t *msg = lv_label_create(s_popup_obj);
    char buf[128];
    snprintf(buf, sizeof(buf), "您已久坐超过%s,请起来活动吧！", time_buf);
    lv_label_set_text(msg, buf);
    lv_obj_set_style_text_font(msg, &lv_font_SourceHanSerifSC_Regular_16, 0);
    lv_obj_set_style_text_color(msg, lv_color_hex(UI_COLOR_TEXT_PRIMARY), 0);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, 360);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(msg, LV_ALIGN_CENTER, 0, -10);

    lv_obj_t *btn = lv_btn_create(s_popup_obj);
    lv_obj_set_size(btn, 120, 40);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PRIMARY), 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, popup_close_btn_handler, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "关闭");
    lv_obj_set_style_text_font(btn_label, &lv_font_SourceHanSerifSC_Regular_16, 0);
    lv_obj_set_style_text_color(btn_label, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), 0);
    lv_obj_align(btn_label, LV_ALIGN_CENTER, 0, 0);

    s_popup_active = true;

    /* 启动久坐模式蜂鸣:1kHz, 500ms on / 1500ms off,音量 60%
     * 与弹窗显示同步触发:弹窗显示中 → 蜂鸣按周期循环;弹窗关闭 → 立即停 */
    alarm_buzzer_start(ALARM_MODE_SEDENTARY);
}

static void monitor_timer_cb(lv_timer_t *timer)
{
    if (!s_enabled) {
        s_sitting_seconds = 0;
        s_in_cooldown = false;
        close_popup();
        return;
    }

    csi_posture_result_t result;
    bool has_new = false;

    if (!csi_posture_integration_is_ready()) {
        return;
    }

    csi_posture_integration_get_last(&result, &has_new);

    /* label 2 is sitting */
    if (result.label == 2) {
        s_sitting_seconds++;

        if (s_in_cooldown) {
            s_cooldown_seconds++;
            if (s_cooldown_seconds >= 5) {
                s_in_cooldown = false;
                show_popup();
            }
        } else if (!s_popup_active) {
            if (s_sitting_seconds >= (uint32_t)s_threshold_seconds) {
                show_popup();
            }
        }
    } else {
        s_sitting_seconds = 0;
        s_in_cooldown = false;
        if (s_popup_active) {
            close_popup();
        }
    }
}

esp_err_t sedentary_reminder_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        int32_t en = 0;
        if (nvs_get_i32(h, NVS_KEY_SEDENTARY_EN, &en) == ESP_OK) {
            s_enabled = (en != 0);
        }

        /* 优先读新键(秒) */
        int32_t th_sec = SEDENTARY_THRESHOLD_DEFAULT_SEC;
        bool got = false;
        if (nvs_get_i32(h, NVS_KEY_SEDENTARY_TH_SEC, &th_sec) == ESP_OK) {
            got = true;
        } else {
            /* 新键不存在:回退旧键(分钟) × 60 做迁移 */
            int32_t th_min = 0;
            if (nvs_get_i32(h, NVS_KEY_SEDENTARY_TH_LEGACY, &th_min) == ESP_OK) {
                th_sec = th_min * 60;
                got = true;
                ESP_LOGI(TAG, "migrating legacy threshold %dmin -> %ds", (int)th_min, (int)th_sec);
            }
        }
        nvs_close(h);

        if (got) {
            s_threshold_seconds = (int)th_sec;
            if (s_threshold_seconds < SEDENTARY_THRESHOLD_MIN_SEC) {
                s_threshold_seconds = SEDENTARY_THRESHOLD_MIN_SEC;
            }
            if (s_threshold_seconds > SEDENTARY_THRESHOLD_MAX_SEC) {
                s_threshold_seconds = SEDENTARY_THRESHOLD_MAX_SEC;
            }
        }

        /* 迁移完成:写回新键,避免下次再走 legacy 路径 */
        if (got) {
            if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_i32(h, NVS_KEY_SEDENTARY_TH_SEC, (int32_t)s_threshold_seconds);
                /* 删除旧键(可选,释放 NVS 空间;失败无所谓) */
                nvs_erase_key(h, NVS_KEY_SEDENTARY_TH_LEGACY);
                nvs_commit(h);
                nvs_close(h);
            }
        }
    }

    s_monitor_timer = lv_timer_create(monitor_timer_cb, 1000, NULL);
    ESP_LOGI(TAG, "Sedentary reminder initialized: en=%d, th=%d sec",
             s_enabled, s_threshold_seconds);
    return ESP_OK;
}

esp_err_t sedentary_reminder_set_enabled(bool enabled)
{
    s_enabled = enabled;
    if (!s_enabled) {
        s_sitting_seconds = 0;
        s_in_cooldown = false;
        close_popup();
    }

    nvs_handle_t h;
    if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, NVS_KEY_SEDENTARY_EN, s_enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    return ESP_OK;
}

bool sedentary_reminder_is_enabled(void)
{
    return s_enabled;
}

esp_err_t sedentary_reminder_set_threshold(int threshold_seconds)
{
    if (threshold_seconds < SEDENTARY_THRESHOLD_MIN_SEC) {
        threshold_seconds = SEDENTARY_THRESHOLD_MIN_SEC;
    }
    if (threshold_seconds > SEDENTARY_THRESHOLD_MAX_SEC) {
        threshold_seconds = SEDENTARY_THRESHOLD_MAX_SEC;
    }
    s_threshold_seconds = threshold_seconds;

    nvs_handle_t h;
    if (nvs_open(NVS_STORAGE_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, NVS_KEY_SEDENTARY_TH_SEC, (int32_t)s_threshold_seconds);
        nvs_commit(h);
        nvs_close(h);
    }
    return ESP_OK;
}

int sedentary_reminder_get_threshold(void)
{
    return s_threshold_seconds;
}
