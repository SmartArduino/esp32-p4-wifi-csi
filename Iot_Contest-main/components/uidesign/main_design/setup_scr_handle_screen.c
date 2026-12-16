/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by such license terms.  If you do not agree to be bound by the applicable
* license terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "lvgl.h"
#include <stdio.h>
#include "gui_guider.h"
#include "widgets_init.h"
#include "custom.h"
#include "handle_screen_events.h"
#include "real_time_data.h"
#include "ui_theme.h"

/* ===== 紧急按钮呼吸动画回调 =====
 * scale 1.0 ↔ 1.04 (zoom 256 ↔ 266),2s 周期 ease_in_out
 * 动画句柄设为静态全局,供紧急按键模块在 toggle 时暂停/恢复,
 * 避免按键态 transform_zoom 与呼吸动画 zoom 冲突导致频繁 invalidation */
static lv_anim_t s_emergency_breathing_anim;
static bool s_emergency_breathing_inited = false;

static void emergency_breathing_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_transform_zoom((lv_obj_t *)var, v,
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
}

void setup_scr_handle_screen(lv_ui *ui)
{
    /* 主屏可见,允许 5s 节拍拉取数据 */
    real_time_data_set_main_screen_active(true);

    /* ===== handle_screen 根:纯色背景(合并原双层) ===== */
    ui->screen = lv_obj_create(NULL);
    lv_obj_set_size(ui->screen, 1024, 600);
    lv_obj_set_scrollbar_mode(ui->screen, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(ui->screen, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->screen, lv_color_hex(UI_COLOR_BG_PAGE),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(ui->screen, LV_GRAD_DIR_NONE,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->screen, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== screen_cont_1 主容器:透明,仅作层级容器 ===== */
    ui->screen_cont_1 = lv_obj_create(ui->screen);
    lv_obj_set_pos(ui->screen_cont_1, 0, 0);
    lv_obj_set_size(ui->screen_cont_1, 1024, 600);
    lv_obj_set_scrollbar_mode(ui->screen_cont_1, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(ui->screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ui->screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== header 容器(顶部条,64 高) ===== */
    ui->screen_header_cont = lv_obj_create(ui->screen_cont_1);
    lv_obj_set_pos(ui->screen_header_cont, 0, 0);
    lv_obj_set_size(ui->screen_header_cont, 1024, 64);
    lv_obj_set_scrollbar_mode(ui->screen_header_cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(ui->screen_header_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    /* 底部 1px 分割线 */
    lv_obj_set_style_border_side(ui->screen_header_cont, LV_BORDER_SIDE_BOTTOM,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ui->screen_header_cont, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ui->screen_header_cont,
                                  lv_color_hex(UI_COLOR_BORDER),
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->screen_header_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_header_cont, UI_OPA_HEADER,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->screen_header_cont, lv_color_hex(UI_COLOR_BG_HEADER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->screen_header_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ui->screen_header_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== 时间图标 + 时间信息(左上角) =====
     * 注:LVGL 8.4 未提供 LV_SYMBOL_CLOCK(9.x 才有),且 montserrat_16 字体
     * 未覆盖 fa-clock-o (U+F017) 字形。这里改用 LV_SYMBOL_BELL(闹钟/通知
     * 语义,与时间显示贴合,字体中已包含)。 */
    ui->screen_time_icon = lv_label_create(ui->screen_header_cont);
    lv_label_set_text(ui->screen_time_icon, LV_SYMBOL_BELL);
    lv_obj_set_style_text_font(ui->screen_time_icon, &lv_font_montserrat_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_time_icon,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_time_icon, LV_ALIGN_LEFT_MID, UI_SPACING_XL, 0);

    ui->screen_time_label = lv_label_create(ui->screen_header_cont);
    lv_label_set_text(ui->screen_time_label, "时间 --/-- --:--");
    lv_obj_set_style_text_font(ui->screen_time_label,
                               &lv_font_SourceHanSerifSC_Regular_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_time_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align_to(ui->screen_time_label, ui->screen_time_icon,
                    LV_ALIGN_OUT_RIGHT_MID, UI_SPACING_XS, 0);

    /* ===== WiFi 图标 + 状态(顶部居中) ===== */
    ui->screen_wifi_icon = lv_label_create(ui->screen_header_cont);
    lv_label_set_text(ui->screen_wifi_icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(ui->screen_wifi_icon, &lv_font_montserrat_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_wifi_icon,
                                lv_color_hex(UI_COLOR_WARNING),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_wifi_icon, LV_ALIGN_LEFT_MID, 520, 0);

    ui->screen_wifi_status = lv_label_create(ui->screen_header_cont);
    lv_label_set_text(ui->screen_wifi_status, "WiFi: 未连接");
    lv_obj_set_style_text_font(ui->screen_wifi_status,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_wifi_status,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align_to(ui->screen_wifi_status, ui->screen_wifi_icon,
                    LV_ALIGN_OUT_RIGHT_MID, UI_SPACING_XS, 0);

    /* ===== 设置跳转按钮(右上角,96×40,图标+文字) ===== */
    ui->screen_setting_btn = lv_btn_create(ui->screen_header_cont);
    lv_obj_set_pos(ui->screen_setting_btn, 904, 12);
    lv_obj_set_size(ui->screen_setting_btn, 96, 40);
    ui_apply_btn_style(ui->screen_setting_btn, UI_COLOR_PRIMARY);
    /* flex 行:图标 + 文字并排 */
    lv_obj_set_flex_flow(ui->screen_setting_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->screen_setting_btn,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->screen_setting_btn, UI_SPACING_XS,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *setting_btn_icon = lv_label_create(ui->screen_setting_btn);
    lv_label_set_text(setting_btn_icon, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_font(setting_btn_icon, &lv_font_montserrat_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(setting_btn_icon,
                                lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *setting_btn_label = lv_label_create(ui->screen_setting_btn);
    lv_label_set_text(setting_btn_label, "设置");
    lv_obj_set_style_text_font(setting_btn_label,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(setting_btn_label,
                                lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== 圆形紧急按钮(居中,220×220,双层圆环 + 呼吸动画) ===== */
    ui->screen_emergency_btn = lv_btn_create(ui->screen_cont_1);
    lv_obj_set_pos(ui->screen_emergency_btn, 402, 104);
    lv_obj_set_size(ui->screen_emergency_btn, 220, 220);
    lv_obj_set_style_radius(ui->screen_emergency_btn, LV_RADIUS_CIRCLE,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_emergency_btn, 255,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->screen_emergency_btn,
                              lv_color_hex(UI_COLOR_DANGER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(ui->screen_emergency_btn, LV_GRAD_DIR_NONE,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ui->screen_emergency_btn, 0,
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    /* 强浮阴影:彩色红阴影更立体 */
    lv_obj_set_style_shadow_width(ui->screen_emergency_btn, UI_SHADOW_WIDTH_DANGER,
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(ui->screen_emergency_btn,
                                  lv_color_hex(UI_COLOR_SHADOW_DANGER),
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(ui->screen_emergency_btn, UI_SHADOW_OPA_MODAL,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->screen_emergency_btn, 0, LV_STATE_DEFAULT);

    /* pressed 态:变深红 + 缩小 0.95(下沉感) */
    lv_obj_set_style_bg_color(ui->screen_emergency_btn,
                              lv_color_hex(UI_COLOR_DANGER_DARK),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_transform_zoom(ui->screen_emergency_btn, 243,
                                    LV_PART_MAIN | LV_STATE_PRESSED);

    /* 内圈:180×180 深红圆,纯装饰 */
    ui->screen_emergency_btn_inner = lv_obj_create(ui->screen_emergency_btn);
    lv_obj_set_size(ui->screen_emergency_btn_inner, 180, 180);
    lv_obj_set_style_radius(ui->screen_emergency_btn_inner, LV_RADIUS_CIRCLE,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_emergency_btn_inner, 255,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->screen_emergency_btn_inner,
                              lv_color_hex(UI_COLOR_DANGER_DARK),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ui->screen_emergency_btn_inner, 0,
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(ui->screen_emergency_btn_inner,
                      LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(ui->screen_emergency_btn_inner);

    /* 警告图标(内圈上方) */
    ui->screen_emergency_btn_icon = lv_label_create(ui->screen_emergency_btn);
    lv_label_set_text(ui->screen_emergency_btn_icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(ui->screen_emergency_btn_icon,
                               &lv_font_montserrat_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_emergency_btn_icon,
                                lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_emergency_btn_icon, LV_ALIGN_CENTER, 0, -22);

    /* 文字标签 "紧急\n按钮"(内圈下方) */
    ui->screen_emergency_btn_label = lv_label_create(ui->screen_emergency_btn);
    lv_label_set_text(ui->screen_emergency_btn_label, "紧急\n按钮");
    lv_label_set_long_mode(ui->screen_emergency_btn_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(ui->screen_emergency_btn_label,
                               &lv_font_SourceHanSerifSC_Regular_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_emergency_btn_label,
                                lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ui->screen_emergency_btn_label,
                                LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_emergency_btn_label, LV_ALIGN_CENTER, 0, 18);

    /* 呼吸动画已移至 lv_obj_update_layout 之后启动(见函数末尾),
     * 避免 early_apply 默认 true 导致回调在屏幕构建期间立即触发
     * style 修改,引发 lv_obj_refresh_style → 布局重入崩溃 */

    /* ===== 姿态状态卡片(左下,460×200) ===== */
    ui->screen_posture_cont = lv_obj_create(ui->screen_cont_1);
    lv_obj_set_pos(ui->screen_posture_cont, 32, 360);
    lv_obj_set_size(ui->screen_posture_cont, 460, 200);
    lv_obj_set_scrollbar_mode(ui->screen_posture_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->screen_posture_cont);
    /* 覆盖卡片内边距为 SM(8px),给 posture_center 多腾 16px 空间
     * 用于容纳 icon/label/probs 三层布局,避免 probs 被 tabs_cont 挡住 */
    lv_obj_set_style_pad_all(ui->screen_posture_cont, UI_SPACING_SM,
                             LV_PART_MAIN | LV_STATE_DEFAULT);
    /* flex 列:标题 → 分割线 → 中央区(flex grow) → 4态标签栏 */
    lv_obj_set_flex_flow(ui->screen_posture_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui->screen_posture_cont,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(ui->screen_posture_cont, UI_SPACING_SM,
                             LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 标题 18 号 */
    ui->screen_posture_title = lv_label_create(ui->screen_posture_cont);
    lv_label_set_text(ui->screen_posture_title, "姿态状态");
    ui_apply_card_title_style(ui->screen_posture_title);

    /* 分割线 */
    lv_obj_t *posture_div = lv_obj_create(ui->screen_posture_cont);
    lv_obj_set_size(posture_div, LV_PCT(100), 1);
    lv_obj_set_style_bg_opa(posture_div, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(posture_div, lv_color_hex(UI_COLOR_DIVIDER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(posture_div, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(posture_div, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(posture_div, LV_OBJ_FLAG_SCROLLABLE);

    /* 中央区域(flex grow,含图标 + 状态文字) */
    lv_obj_t *posture_center = lv_obj_create(ui->screen_posture_cont);
    lv_obj_set_width(posture_center, LV_PCT(100));
    lv_obj_set_flex_grow(posture_center, 1);
    lv_obj_set_style_bg_opa(posture_center, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(posture_center, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(posture_center, LV_OBJ_FLAG_SCROLLABLE);

    ui->screen_posture_icon = lv_label_create(posture_center);
    lv_label_set_text(ui->screen_posture_icon, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(ui->screen_posture_icon, &lv_font_montserrat_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_posture_icon,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_posture_icon, LV_ALIGN_CENTER, 0, -18);

    ui->screen_posture_label = lv_label_create(posture_center);
    lv_label_set_text(ui->screen_posture_label, "空置");
    lv_obj_set_style_text_font(ui->screen_posture_label,
                               &lv_font_SourceHanSerifSC_Regular_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_posture_label,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_posture_label, LV_ALIGN_CENTER, 0, 14);

    /* 4 类置信度实时显示(12号小字,位于姿态文字下方)
     * - 格式与串口 [POSTURE] 行对齐: empty=0.000 falling=0.000 sitting=0.000 walking=0.000
     * - 由 posture_uploader.c 的 screen_refresher_task 每 500ms 刷新
     * - 不走 fade 动画(频繁刷新会卡顿),直接 set_text */
    ui->screen_posture_probs_label = lv_label_create(posture_center);
    lv_label_set_text(ui->screen_posture_probs_label,
                      "empty=0.000  falling=0.000  sitting=0.000  walking=0.000");
    lv_obj_set_style_text_font(ui->screen_posture_probs_label,
                               &lv_font_SourceHanSerifSC_Regular_12,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_posture_probs_label,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->screen_posture_probs_label, LV_ALIGN_CENTER, 0, 46);

    /* 4 态标签栏(底部,空置/坐姿/跌倒/行走) */
    ui->screen_posture_tabs_cont = lv_obj_create(ui->screen_posture_cont);
    lv_obj_set_width(ui->screen_posture_tabs_cont, LV_PCT(100));
    lv_obj_set_height(ui->screen_posture_tabs_cont, 28);
    lv_obj_set_style_bg_opa(ui->screen_posture_tabs_cont, 0,
                            LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ui->screen_posture_tabs_cont, 0,
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->screen_posture_tabs_cont, 0,
                             LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(ui->screen_posture_tabs_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(ui->screen_posture_tabs_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->screen_posture_tabs_cont,
                          LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    static const char *tab_names[4] = {"空置", "坐姿", "跌倒", "行走"};
    for (int i = 0; i < 4; i++) {
        ui->screen_posture_tab[i] = lv_label_create(ui->screen_posture_tabs_cont);
        lv_label_set_text(ui->screen_posture_tab[i], tab_names[i]);
        lv_obj_set_style_text_font(ui->screen_posture_tab[i],
                                   &lv_font_SourceHanSerifSC_Regular_16,
                                   LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_text_color(ui->screen_posture_tab[i],
                                    lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                    LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_pad_hor(ui->screen_posture_tab[i], UI_SPACING_SM,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_pad_ver(ui->screen_posture_tab[i], UI_SPACING_XS,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_radius(ui->screen_posture_tab[i], UI_RADIUS_SM,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    }

    /* ===== 环境状态卡片(右下,460×200) ===== */
    ui->screen_env_cont = lv_obj_create(ui->screen_cont_1);
    lv_obj_set_pos(ui->screen_env_cont, 532, 360);
    lv_obj_set_size(ui->screen_env_cont, 460, 200);
    lv_obj_set_scrollbar_mode(ui->screen_env_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->screen_env_cont);
    lv_obj_set_flex_flow(ui->screen_env_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui->screen_env_cont,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(ui->screen_env_cont, UI_SPACING_SM,
                             LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 标题 */
    ui->screen_env_title = lv_label_create(ui->screen_env_cont);
    lv_label_set_text(ui->screen_env_title, "环境状态");
    ui_apply_card_title_style(ui->screen_env_title);

    /* 分割线 */
    lv_obj_t *env_div = lv_obj_create(ui->screen_env_cont);
    lv_obj_set_size(env_div, LV_PCT(100), 1);
    lv_obj_set_style_bg_opa(env_div, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(env_div, lv_color_hex(UI_COLOR_DIVIDER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(env_div, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(env_div, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(env_div, LV_OBJ_FLAG_SCROLLABLE);

    /* 3 个数值小卡(温/湿/水位) flex row */
    lv_obj_t *env_values_cont = lv_obj_create(ui->screen_env_cont);
    lv_obj_set_width(env_values_cont, LV_PCT(100));
    lv_obj_set_height(env_values_cont, 72);
    lv_obj_set_style_bg_opa(env_values_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(env_values_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(env_values_cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(env_values_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(env_values_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(env_values_cont,
                          LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    /* 温度小卡 */
    lv_obj_t *temp_card = lv_obj_create(env_values_cont);
    lv_obj_set_size(temp_card, 124, 72);
    ui_apply_value_card_style(temp_card);
    lv_obj_set_flex_flow(temp_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(temp_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(temp_card, 2, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *temp_caption = lv_label_create(temp_card);
    lv_label_set_text(temp_caption, "温度");
    lv_obj_set_style_text_font(temp_caption, &lv_font_SourceHanSerifSC_Regular_12,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(temp_caption, lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    ui->screen_temp_label = lv_label_create(temp_card);
    lv_label_set_text(ui->screen_temp_label, "0.0℃");
    lv_obj_set_style_text_font(ui->screen_temp_label,
                               &lv_font_SourceHanSerifSC_Regular_18,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_temp_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 湿度小卡 */
    lv_obj_t *hum_card = lv_obj_create(env_values_cont);
    lv_obj_set_size(hum_card, 124, 72);
    ui_apply_value_card_style(hum_card);
    lv_obj_set_flex_flow(hum_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hum_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hum_card, 2, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *hum_caption = lv_label_create(hum_card);
    lv_label_set_text(hum_caption, "湿度");
    lv_obj_set_style_text_font(hum_caption, &lv_font_SourceHanSerifSC_Regular_12,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(hum_caption, lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    ui->screen_humidity_label = lv_label_create(hum_card);
    lv_label_set_text(ui->screen_humidity_label, "0.0%");
    lv_obj_set_style_text_font(ui->screen_humidity_label,
                               &lv_font_SourceHanSerifSC_Regular_18,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_humidity_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 水位小卡 */
    lv_obj_t *water_card = lv_obj_create(env_values_cont);
    lv_obj_set_size(water_card, 124, 72);
    ui_apply_value_card_style(water_card);
    lv_obj_set_flex_flow(water_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(water_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(water_card, 2, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *water_caption = lv_label_create(water_card);
    lv_label_set_text(water_caption, "水位");
    lv_obj_set_style_text_font(water_caption, &lv_font_SourceHanSerifSC_Regular_12,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(water_caption, lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    ui->screen_water_label = lv_label_create(water_card);
    lv_label_set_text(ui->screen_water_label, "0.0 cm");
    lv_obj_set_style_text_font(ui->screen_water_label,
                               &lv_font_SourceHanSerifSC_Regular_18,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_water_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 烟雾行:数值 + 进度条 */
    lv_obj_t *mq2_row = lv_obj_create(ui->screen_env_cont);
    lv_obj_set_width(mq2_row, LV_PCT(100));
    lv_obj_set_height(mq2_row, 36);
    lv_obj_set_style_bg_opa(mq2_row, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(mq2_row, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(mq2_row, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(mq2_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(mq2_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mq2_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(mq2_row, UI_SPACING_SM,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    ui->screen_mq2_ppm_label = lv_label_create(mq2_row);
    lv_label_set_text(ui->screen_mq2_ppm_label, "烟雾: 0.00 ppm");
    lv_obj_set_style_text_font(ui->screen_mq2_ppm_label,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->screen_mq2_ppm_label,
                                lv_color_hex(UI_COLOR_TEXT_REGULAR),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_grow(ui->screen_mq2_ppm_label, 0);

    ui->screen_mq2_bar = lv_bar_create(mq2_row);
    lv_obj_set_size(ui->screen_mq2_bar, 180, 8);
    lv_obj_set_flex_grow(ui->screen_mq2_bar, 1);
    lv_bar_set_range(ui->screen_mq2_bar, 0, 1000);
    lv_bar_set_value(ui->screen_mq2_bar, 0, LV_ANIM_OFF);
    /* 进度条样式:轨道灰 + 填充主色 */
    lv_obj_set_style_bg_color(ui->screen_mq2_bar, lv_color_hex(UI_COLOR_BORDER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_mq2_bar, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->screen_mq2_bar, 4, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->screen_mq2_bar, lv_color_hex(UI_COLOR_PRIMARY),
                              LV_PART_INDICATOR | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->screen_mq2_bar, 255,
                            LV_PART_INDICATOR | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->screen_mq2_bar, 4,
                            LV_PART_INDICATOR | LV_STATE_DEFAULT);

    /* Update current screen layout. */
    lv_obj_update_layout(ui->screen);

    /* 呼吸动画:scale 1.0 ↔ 1.023 (zoom 256 ↔ 262),3s 周期
     * 优化:原 256↔266 + 1s 周期导致每 ~30ms 触发 transform_zoom invalidation,
     * 按钮带阴影的整块重绘叠加其他 lv_timer 回调,使 LVGL 任务持锁 > 50ms,
     * screen_refresher_task 的 esp_lv_adapter_lock(50) 超时失败。
     * 改动:
     *  - zoom 幅度 266→262(缩小 4 单位,视觉差异小但 invalidation 区域更小)
     *  - 周期 1s→1.5s(降低 invalidation 频率 33%)
     *  - 配合 screen_data.c lock 超时 50→200ms,彻底消除 lock 失败 */
    lv_anim_init(&s_emergency_breathing_anim);
    lv_anim_set_var(&s_emergency_breathing_anim, ui->screen_emergency_btn);
    lv_anim_set_values(&s_emergency_breathing_anim, 256, 262);
    lv_anim_set_time(&s_emergency_breathing_anim, 1500);
    lv_anim_set_playback_time(&s_emergency_breathing_anim, 1500);
    lv_anim_set_repeat_count(&s_emergency_breathing_anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&s_emergency_breathing_anim, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&s_emergency_breathing_anim, emergency_breathing_anim_cb);
    lv_anim_set_early_apply(&s_emergency_breathing_anim, false);
    lv_anim_start(&s_emergency_breathing_anim);
    s_emergency_breathing_inited = true;

    /* Init events for handle screen. */
    events_init_handle_screen(ui);
}

/* 对外暴露:暂停/恢复紧急按钮呼吸动画(供 warning_button 模块调用) */
void emergency_btn_pause_breathing(void)
{
    if (s_emergency_breathing_inited) {
        lv_anim_del(guider_ui.screen_emergency_btn, emergency_breathing_anim_cb);
    }
}

void emergency_btn_resume_breathing(void)
{
    if (s_emergency_breathing_inited && guider_ui.screen_emergency_btn) {
        /* 重新启动动画(使用相同的配置) */
        lv_anim_start(&s_emergency_breathing_anim);
    }
}
