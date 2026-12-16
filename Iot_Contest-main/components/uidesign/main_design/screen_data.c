#include "screen_data.h"
#include <stdio.h>
#include <string.h>
#include "gui_guider.h"
#include "ui_theme.h"
#include "esp_lv_adapter.h"
#include "wifi_manager.h"

/* ===== 姿态状态:英文 label → {中文, 颜色, tab 索引, 图标} 映射 ===== */
typedef struct {
    const char *en;      /* 上报/推理侧英文 label */
    const char *cn;      /* 主屏显示中文 */
    uint32_t    color;   /* UI_COLOR_* 设计 token */
    int         tab_idx; /* 4 态标签栏高亮索引(0..3,-1=无匹配) */
    const char *icon;    /* LV_SYMBOL_* 图标 */
} posture_map_t;

static const posture_map_t s_posture_map[] = {
    { "empty",   "空置", UI_COLOR_TEXT_SECONDARY, 0, LV_SYMBOL_HOME     },
    { "sitting", "坐姿", UI_COLOR_SUCCESS,        1, LV_SYMBOL_OK       },
    { "falling", "跌倒", UI_COLOR_ERROR,          2, LV_SYMBOL_WARNING  },
    { "walking", "行走", UI_COLOR_WARNING,        3, LV_SYMBOL_REFRESH  },
};
#define POSTURE_MAP_LEN  (sizeof(s_posture_map) / sizeof(s_posture_map[0]))

static const posture_map_t *posture_lookup(const char *status)
{
    if (!status) return &s_posture_map[0];
    for (int i = 0; i < (int)POSTURE_MAP_LEN; i++) {
        if (strcmp(status, s_posture_map[i].en) == 0) {
            return &s_posture_map[i];
        }
    }
    return NULL;
}

/* 更新 4 态标签栏:高亮指定索引,其余恢复默认 */
static void posture_update_tab_highlight(int active_idx)
{
    for (int i = 0; i < 4; i++) {
        if (!guider_ui.screen_posture_tab[i]) continue;
        if (i == active_idx) {
            lv_obj_set_style_bg_color(guider_ui.screen_posture_tab[i],
                                      lv_color_hex(UI_COLOR_PRIMARY_BG),
                                      LV_PART_MAIN | LV_STATE_DEFAULT);
            lv_obj_set_style_bg_opa(guider_ui.screen_posture_tab[i], 255,
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
            lv_obj_set_style_text_color(guider_ui.screen_posture_tab[i],
                                        lv_color_hex(UI_COLOR_PRIMARY_DARK),
                                        LV_PART_MAIN | LV_STATE_DEFAULT);
        } else {
            lv_obj_set_style_bg_opa(guider_ui.screen_posture_tab[i], 0,
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
            lv_obj_set_style_text_color(guider_ui.screen_posture_tab[i],
                                        lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                        LV_PART_MAIN | LV_STATE_DEFAULT);
        }
    }
}

/* ===== fade 过渡辅助(Step 18) =====
 * - posture / WiFi 状态变化时:fade_out(opa→0)→ set_text+set_color → fade_in(0→255)
 * - fade 期间若再次调用,取消旧动画,从当前 opa 重新 fade_out
 * - posture_label/icon 与 wifi_status/icon 均为 guider_ui 全局字段,主屏不销毁,动画安全
 * - fade 时长 150ms(单段),总过渡 300ms */
#define FADE_DURATION_MS  150

/* 通用 opa 动画回调:对 var 设置 opa */
static void fade_opa_cb(void *var, int32_t v)
{
    if (var) lv_obj_set_style_opa((lv_obj_t *)var, v, 0);
}

/* ---------- posture fade ---------- */
typedef struct {
    char        display[16];
    uint32_t    color;
    const char *icon;
    int         tab_idx;
} posture_pending_t;

static posture_pending_t s_posture_pending;

/* 应用 pending 值到 posture_label + posture_icon(瞬时,无动画) */
static void posture_apply_pending(void)
{
    lv_label_set_text(guider_ui.screen_posture_label, s_posture_pending.display);
    lv_obj_set_style_text_color(guider_ui.screen_posture_label,
                                lv_color_hex(s_posture_pending.color), 0);
    if (guider_ui.screen_posture_icon) {
        lv_label_set_text(guider_ui.screen_posture_icon, s_posture_pending.icon);
        lv_obj_set_style_text_color(guider_ui.screen_posture_icon,
                                    lv_color_hex(s_posture_pending.color), 0);
    }
    if (s_posture_pending.tab_idx >= 0) {
        posture_update_tab_highlight(s_posture_pending.tab_idx);
    }
}

static void posture_fade_in(void)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, guider_ui.screen_posture_label);
    lv_anim_set_values(&a, 0, 255);
    lv_anim_set_time(&a, FADE_DURATION_MS);
    lv_anim_set_exec_cb(&a, fade_opa_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
    if (guider_ui.screen_posture_icon) {
        lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, guider_ui.screen_posture_icon);
        lv_anim_set_values(&a2, 0, 255);
        lv_anim_set_time(&a2, FADE_DURATION_MS);
        lv_anim_set_exec_cb(&a2, fade_opa_cb);
        lv_anim_set_path_cb(&a2, lv_anim_path_ease_out);
        lv_anim_start(&a2);
    }
}

/* fade_out 完成后:应用 pending 值 + 启动 fade_in */
static void posture_fade_out_ready_cb(lv_anim_t *a)
{
    (void)a;
    posture_apply_pending();
    posture_fade_in();
}

/* 启动 posture fade(取消旧动画,从当前 opa 重新过渡) */
static void posture_start_fade(void)
{
    lv_anim_del(guider_ui.screen_posture_label, fade_opa_cb);
    if (guider_ui.screen_posture_icon) {
        lv_anim_del(guider_ui.screen_posture_icon, fade_opa_cb);
    }
    int32_t cur = (int32_t)lv_obj_get_style_opa(guider_ui.screen_posture_label, 0);
    if (cur == 0) {
        /* 首次显示或已隐藏:直接应用 + fade_in */
        posture_apply_pending();
        posture_fade_in();
        return;
    }
    /* fade_out: cur→0, ready 回调中应用 pending + fade_in */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, guider_ui.screen_posture_label);
    lv_anim_set_values(&a, cur, 0);
    lv_anim_set_time(&a, FADE_DURATION_MS);
    lv_anim_set_exec_cb(&a, fade_opa_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&a, posture_fade_out_ready_cb);
    lv_anim_start(&a);
    /* icon 同步 fade_out(无 ready 回调,label 的 ready 会触发 apply+fade_in) */
    if (guider_ui.screen_posture_icon) {
        int32_t cur_icon = (int32_t)lv_obj_get_style_opa(guider_ui.screen_posture_icon, 0);
        lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, guider_ui.screen_posture_icon);
        lv_anim_set_values(&a2, cur_icon, 0);
        lv_anim_set_time(&a2, FADE_DURATION_MS);
        lv_anim_set_exec_cb(&a2, fade_opa_cb);
        lv_anim_set_path_cb(&a2, lv_anim_path_ease_in);
        lv_anim_start(&a2);
    }
}

/* ---------- wifi fade ---------- */
typedef struct {
    char        buf[64];
    const char *icon;
    uint32_t    icon_color;
    uint32_t    text_color;
} wifi_pending_t;

static wifi_pending_t s_wifi_pending;

static void wifi_apply_pending(void)
{
    lv_label_set_text(guider_ui.screen_wifi_status, s_wifi_pending.buf);
    lv_obj_set_style_text_color(guider_ui.screen_wifi_status,
                                lv_color_hex(s_wifi_pending.text_color), 0);
    if (guider_ui.screen_wifi_icon) {
        lv_label_set_text(guider_ui.screen_wifi_icon, s_wifi_pending.icon);
        lv_obj_set_style_text_color(guider_ui.screen_wifi_icon,
                                    lv_color_hex(s_wifi_pending.icon_color), 0);
    }
}

static void wifi_fade_in(void)
{
    if (guider_ui.screen_wifi_status) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, guider_ui.screen_wifi_status);
        lv_anim_set_values(&a, 0, 255);
        lv_anim_set_time(&a, FADE_DURATION_MS);
        lv_anim_set_exec_cb(&a, fade_opa_cb);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }
    if (guider_ui.screen_wifi_icon) {
        lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, guider_ui.screen_wifi_icon);
        lv_anim_set_values(&a2, 0, 255);
        lv_anim_set_time(&a2, FADE_DURATION_MS);
        lv_anim_set_exec_cb(&a2, fade_opa_cb);
        lv_anim_set_path_cb(&a2, lv_anim_path_ease_out);
        lv_anim_start(&a2);
    }
}

static void wifi_fade_out_ready_cb(lv_anim_t *a)
{
    (void)a;
    wifi_apply_pending();
    wifi_fade_in();
}

static void wifi_start_fade(void)
{
    if (!guider_ui.screen_wifi_status) return;
    lv_anim_del(guider_ui.screen_wifi_status, fade_opa_cb);
    if (guider_ui.screen_wifi_icon) {
        lv_anim_del(guider_ui.screen_wifi_icon, fade_opa_cb);
    }
    int32_t cur = (int32_t)lv_obj_get_style_opa(guider_ui.screen_wifi_status, 0);
    if (cur == 0) {
        wifi_apply_pending();
        wifi_fade_in();
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, guider_ui.screen_wifi_status);
    lv_anim_set_values(&a, cur, 0);
    lv_anim_set_time(&a, FADE_DURATION_MS);
    lv_anim_set_exec_cb(&a, fade_opa_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&a, wifi_fade_out_ready_cb);
    lv_anim_start(&a);
    if (guider_ui.screen_wifi_icon) {
        int32_t cur_icon = (int32_t)lv_obj_get_style_opa(guider_ui.screen_wifi_icon, 0);
        lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, guider_ui.screen_wifi_icon);
        lv_anim_set_values(&a2, cur_icon, 0);
        lv_anim_set_time(&a2, FADE_DURATION_MS);
        lv_anim_set_exec_cb(&a2, fade_opa_cb);
        lv_anim_set_path_cb(&a2, lv_anim_path_ease_in);
        lv_anim_start(&a2);
    }
}

void screen_set_time(const char *time_str)
{
    if (!time_str || !guider_ui.screen_time_label) return;
    esp_lv_adapter_lock(200);
    lv_label_set_text(guider_ui.screen_time_label, time_str);
    esp_lv_adapter_unlock();
}

/* 设置姿态状态显示文本(自动按英文 label 映射中文 + 高亮 tab)
 * - 状态变化时走 fade 过渡(opa 255→0→set→0→255),避免文字突变 */
void screen_set_posture(const char *status)
{
    if (!status || !guider_ui.screen_posture_label) return;
    const posture_map_t *m = posture_lookup(status);
    const char *display = m ? m->cn : status;
    uint32_t color = m ? m->color : UI_COLOR_TEXT_SECONDARY;
    int tab = m ? m->tab_idx : -1;
    const char *icon = m ? m->icon : LV_SYMBOL_HOME;

    esp_lv_adapter_lock(200);
    /* 缓存 pending 值,启动 fade 过渡 */
    strncpy(s_posture_pending.display, display, sizeof(s_posture_pending.display) - 1);
    s_posture_pending.display[sizeof(s_posture_pending.display) - 1] = '\0';
    s_posture_pending.color = color;
    s_posture_pending.icon = icon;
    s_posture_pending.tab_idx = tab;
    posture_start_fade();
    esp_lv_adapter_unlock();
}

/* 设置姿态状态显示文本 + 文本颜色(走 fade 过渡)
 *  - status: 英文 label(empty/sitting/falling/walking),内部映射中文
 *  - color_rgb: 0xRRGGBB,由调用方决定颜色语义(优先于映射色) */
void screen_set_posture_color(const char *status, uint32_t color_rgb)
{
    if (!status || !guider_ui.screen_posture_label) return;
    const posture_map_t *m = posture_lookup(status);
    const char *display = m ? m->cn : status;
    int tab = m ? m->tab_idx : -1;
    const char *icon = m ? m->icon : LV_SYMBOL_HOME;

    esp_lv_adapter_lock(200);
    strncpy(s_posture_pending.display, display, sizeof(s_posture_pending.display) - 1);
    s_posture_pending.display[sizeof(s_posture_pending.display) - 1] = '\0';
    s_posture_pending.color = color_rgb;   /* 用调用方传入的颜色 */
    s_posture_pending.icon = icon;
    s_posture_pending.tab_idx = tab;
    posture_start_fade();
    esp_lv_adapter_unlock();
}

/* 设置姿态 4 类置信度实时显示(直接 set_text,不走 fade)
 *  - 格式与串口 [POSTURE] 行对齐: empty=0.000  falling=0.000  sitting=0.000  walking=0.000
 *  - 由 posture_uploader.c 的 screen_refresher_task 每 500ms 调用 */
void screen_set_posture_probs(const float probs[4])
{
    if (!probs || !guider_ui.screen_posture_probs_label) return;
    char buf[80];
    snprintf(buf, sizeof(buf),
             "empty=%.3f  falling=%.3f  sitting=%.3f  walking=%.3f",
             probs[0], probs[1], probs[2], probs[3]);
    esp_lv_adapter_lock(200);
    lv_label_set_text(guider_ui.screen_posture_probs_label, buf);
    esp_lv_adapter_unlock();
}

/* 数值阈值着色:正常 primary,警告 warning,危险 error */
static uint32_t temp_threshold_color(float v)
{
    if (v > 35.0f)  return UI_COLOR_ERROR;
    if (v > 30.0f)  return UI_COLOR_WARNING;
    return UI_COLOR_TEXT_PRIMARY;
}

static uint32_t humidity_threshold_color(float v)
{
    if (v > 80.0f)  return UI_COLOR_ERROR;
    if (v > 70.0f)  return UI_COLOR_WARNING;
    return UI_COLOR_TEXT_PRIMARY;
}

static uint32_t water_threshold_color(float v)
{
    if (v > 80.0f)  return UI_COLOR_ERROR;
    if (v > 50.0f)  return UI_COLOR_WARNING;
    return UI_COLOR_TEXT_PRIMARY;
}

static uint32_t mq2_threshold_color(float v)
{
    if (v > 300.0f) return UI_COLOR_ERROR;
    if (v > 100.0f) return UI_COLOR_WARNING;
    return UI_COLOR_TEXT_PRIMARY;
}

void screen_set_water_level(float level)
{
    if (!guider_ui.screen_water_label) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f cm", level);
    uint32_t color = water_threshold_color(level);
    esp_lv_adapter_lock(200);
    lv_label_set_text(guider_ui.screen_water_label, buf);
    lv_obj_set_style_text_color(guider_ui.screen_water_label,
                                lv_color_hex(color),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    esp_lv_adapter_unlock();
}

void screen_set_temp_humidity(float temp, float humidity)
{
    char tbuf[24];
    char hbuf[24];
    uint32_t tcolor = temp_threshold_color(temp);
    uint32_t hcolor = humidity_threshold_color(humidity);
    snprintf(tbuf, sizeof(tbuf), "%.1f℃", temp);
    snprintf(hbuf, sizeof(hbuf), "%.1f%%", humidity);

    esp_lv_adapter_lock(200);
    if (guider_ui.screen_temp_label) {
        lv_label_set_text(guider_ui.screen_temp_label, tbuf);
        lv_obj_set_style_text_color(guider_ui.screen_temp_label,
                                    lv_color_hex(tcolor),
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    if (guider_ui.screen_humidity_label) {
        lv_label_set_text(guider_ui.screen_humidity_label, hbuf);
        lv_obj_set_style_text_color(guider_ui.screen_humidity_label,
                                    lv_color_hex(hcolor),
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    esp_lv_adapter_unlock();
}

void screen_set_mq2_ppm(float value)
{
    char buf[40];
    snprintf(buf, sizeof(buf), "烟雾: %.2f ppm", value);
    uint32_t color = mq2_threshold_color(value);
    /* 进度条 0~1000ppm 映射,钳位 */
    int32_t bar_val = (int32_t)value;
    if (bar_val < 0) bar_val = 0;
    if (bar_val > 1000) bar_val = 1000;

    esp_lv_adapter_lock(200);
    if (guider_ui.screen_mq2_ppm_label) {
        lv_label_set_text(guider_ui.screen_mq2_ppm_label, buf);
        lv_obj_set_style_text_color(guider_ui.screen_mq2_ppm_label,
                                    lv_color_hex(color),
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    if (guider_ui.screen_mq2_bar) {
        lv_bar_set_value(guider_ui.screen_mq2_bar, bar_val, LV_ANIM_OFF);
    }
    esp_lv_adapter_unlock();
}

/* 设置 WiFi 状态(走 fade 过渡,图标 + 文字同步淡入淡出) */
void screen_set_wifi_status(bool connected)
{
    if (!guider_ui.screen_wifi_status) return;

    /* 准备 pending 值(在加锁外计算,减少锁持有时间) */
    if (connected) {
        const char *ssid = wifi_get_current_ssid();
        if (ssid && ssid[0]) {
            snprintf(s_wifi_pending.buf, sizeof(s_wifi_pending.buf), "WiFi: %s", ssid);
        } else {
            snprintf(s_wifi_pending.buf, sizeof(s_wifi_pending.buf), "WiFi: 已连接");
        }
        s_wifi_pending.icon = LV_SYMBOL_WIFI;
        s_wifi_pending.icon_color = UI_COLOR_SUCCESS;
        s_wifi_pending.text_color = UI_COLOR_SUCCESS;
    } else {
        snprintf(s_wifi_pending.buf, sizeof(s_wifi_pending.buf), "WiFi: 未连接");
        s_wifi_pending.icon = LV_SYMBOL_WARNING;
        s_wifi_pending.icon_color = UI_COLOR_WARNING;
        s_wifi_pending.text_color = UI_COLOR_TEXT_SECONDARY;
    }

    esp_lv_adapter_lock(200);
    wifi_start_fade();
    esp_lv_adapter_unlock();
}
