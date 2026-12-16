/*
* Copyright 2026 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and be bound by such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "lvgl.h"
#include <stdio.h>
#include "gui_guider.h"
#include "widgets_init.h"
#include "custom.h"
#include "wifi_manager.h"
#include "sntp_sync.h"
#include "brightness_control.h"
#include "setting_screen_events.h"
#include "real_time_data.h"
#include "ui_theme.h"
#include "sedentary_reminder.h"  /* SEDENTARY_THRESHOLD_MIN_SEC / MAX_SEC 用于滑块范围 */

/* 第三批:设置屏视觉重构
 * - header 固定 64 高(返回按钮 + 居中标题),内容区可滚动
 * - 卡片间距统一 16,高度两档 140/88
 * - 全部 ui_theme 统一样式,flex 布局,消除硬编码颜色
 * - 恢复出厂卡片用 ui_apply_card_danger_style + 警告图标 */

void setup_scr_setting_screen(lv_ui *ui)
{
    /* 设置屏可见,暂停 5s 拉取(避免无效请求) */
    real_time_data_set_main_screen_active(false);

    /* ===== 根:纯色背景 ===== */
    ui->setting_screen = lv_obj_create(NULL);
    lv_obj_set_size(ui->setting_screen, 1024, 600);
    lv_obj_set_scrollbar_mode(ui->setting_screen, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(ui->setting_screen, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->setting_screen, lv_color_hex(UI_COLOR_BG_PAGE),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(ui->setting_screen, LV_GRAD_DIR_NONE,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->setting_screen, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== setting_screen_cont_1:透明层级容器(不滚动) ===== */
    ui->setting_screen_cont_1 = lv_obj_create(ui->setting_screen);
    lv_obj_set_pos(ui->setting_screen_cont_1, 0, 0);
    lv_obj_set_size(ui->setting_screen_cont_1, 1024, 600);
    lv_obj_set_scrollbar_mode(ui->setting_screen_cont_1, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(ui->setting_screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ui->setting_screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui->setting_screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ui->setting_screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ui->setting_screen_cont_1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== header(固定顶部,64 高) ===== */
    lv_obj_t *header = lv_obj_create(ui->setting_screen_cont_1);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_size(header, 1024, 64);
    lv_obj_set_scrollbar_mode(header, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(header, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM,
                                 LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(header, lv_color_hex(UI_COLOR_BORDER),
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(header, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(header, UI_OPA_HEADER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(header, lv_color_hex(UI_COLOR_BG_HEADER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(header, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(header, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 返回按钮(左上角,96×40,图标+文字) */
    ui->setting_screen_back_btn = lv_btn_create(header);
    lv_obj_set_pos(ui->setting_screen_back_btn, UI_SPACING_XL, 12);
    lv_obj_set_size(ui->setting_screen_back_btn, 96, 40);
    ui_apply_btn_style(ui->setting_screen_back_btn, UI_COLOR_PRIMARY);
    lv_obj_set_style_pad_hor(ui->setting_screen_back_btn, UI_SPACING_MD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ui->setting_screen_back_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->setting_screen_back_btn, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->setting_screen_back_btn, UI_SPACING_XS,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *back_icon = lv_label_create(ui->setting_screen_back_btn);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(back_icon, &lv_font_montserrat_16, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *back_lbl = lv_label_create(ui->setting_screen_back_btn);
    lv_label_set_text(back_lbl, "返回");
    lv_obj_set_style_text_font(back_lbl, &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 标题(居中,24号) */
    ui->setting_screen_title = lv_label_create(header);
    lv_label_set_text(ui->setting_screen_title, "设置");
    lv_obj_set_style_text_font(ui->setting_screen_title,
                               &lv_font_SourceHanSerifSC_Regular_24,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_title,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui->setting_screen_title, LV_ALIGN_CENTER, 0, 0);

    /* ===== 内容滚动区(0,64,1024×536) ===== */
    lv_obj_t *content = lv_obj_create(ui->setting_screen_cont_1);
    lv_obj_set_pos(content, 0, 64);
    lv_obj_set_size(content, 1024, 536);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_style_border_width(content, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(content, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(content, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_hor(content, UI_SPACING_2XL, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_ver(content, UI_SPACING_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(content, UI_SPACING_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    /* 滚动条样式:4px 宽 + 浅灰半透明
     * LVGL 8.4 无 lv_obj_set_style_scrollbar_width,滚动条粗细由 width 属性作用于
     * LV_PART_SCROLLBAR 控制(参考 lv_theme_basic.c L72 的用法) */
    lv_obj_set_style_width(content, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(content, lv_color_hex(UI_COLOR_BORDER), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(content, 200, LV_PART_SCROLLBAR);

    /* ===== WiFi 卡片(960×140) ===== */
    ui->setting_screen_wifi_cont = lv_obj_create(content);
    lv_obj_set_size(ui->setting_screen_wifi_cont, 928, 140);
    lv_obj_set_scrollbar_mode(ui->setting_screen_wifi_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->setting_screen_wifi_cont);
    lv_obj_set_flex_flow(ui->setting_screen_wifi_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ui->setting_screen_wifi_cont, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(ui->setting_screen_wifi_cont, UI_SPACING_SM,
                             LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 行1:标题 + WiFi状态(flex row, space_between) */
    lv_obj_t *wifi_row1 = lv_obj_create(ui->setting_screen_wifi_cont);
    lv_obj_set_width(wifi_row1, lv_pct(100));
    lv_obj_set_height(wifi_row1, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(wifi_row1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(wifi_row1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(wifi_row1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(wifi_row1, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wifi_row1, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(wifi_row1, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *wifi_title = lv_label_create(wifi_row1);
    lv_label_set_text(wifi_title, "WiFi连接");
    ui_apply_card_title_style(wifi_title);

    ui->setting_screen_wifi_status = lv_label_create(wifi_row1);
    lv_label_set_text(ui->setting_screen_wifi_status, "未连接");
    lv_obj_set_style_text_font(ui->setting_screen_wifi_status,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_wifi_status,
                                lv_color_hex(UI_COLOR_ERROR),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 行2:SSID + 密码 + 开关(flex row, gap 12) */
    lv_obj_t *wifi_row2 = lv_obj_create(ui->setting_screen_wifi_cont);
    lv_obj_set_width(wifi_row2, lv_pct(100));
    lv_obj_set_height(wifi_row2, 40);
    lv_obj_set_style_bg_opa(wifi_row2, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(wifi_row2, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(wifi_row2, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(wifi_row2, UI_SPACING_MD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(wifi_row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wifi_row2, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(wifi_row2, LV_OBJ_FLAG_SCROLLABLE);

    ui->setting_screen_ssid_ta = lv_textarea_create(wifi_row2);
    lv_obj_set_flex_grow(ui->setting_screen_ssid_ta, 1);
    lv_obj_set_height(ui->setting_screen_ssid_ta, 40);
    lv_textarea_set_placeholder_text(ui->setting_screen_ssid_ta, "名称");
    lv_textarea_set_max_length(ui->setting_screen_ssid_ta, 31);
    lv_obj_set_style_text_font(ui->setting_screen_ssid_ta,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    ui_apply_input_style(ui->setting_screen_ssid_ta);

    ui->setting_screen_pwd_ta = lv_textarea_create(wifi_row2);
    lv_obj_set_flex_grow(ui->setting_screen_pwd_ta, 1);
    lv_obj_set_height(ui->setting_screen_pwd_ta, 40);
    lv_textarea_set_placeholder_text(ui->setting_screen_pwd_ta, "密码");
    lv_textarea_set_password_mode(ui->setting_screen_pwd_ta, true);
    lv_textarea_set_max_length(ui->setting_screen_pwd_ta, 63);
    lv_obj_set_style_text_font(ui->setting_screen_pwd_ta,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    ui_apply_input_style(ui->setting_screen_pwd_ta);

    ui->setting_screen_wifi_sw = lv_switch_create(wifi_row2);
    lv_obj_set_size(ui->setting_screen_wifi_sw, 80, 32);
    lv_obj_set_style_bg_color(ui->setting_screen_wifi_sw,
                              lv_color_hex(UI_COLOR_BORDER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->setting_screen_wifi_sw,
                              lv_color_hex(UI_COLOR_PRIMARY),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);

    /* 行3:提示文本 */
    lv_obj_t *wifi_hint = lv_label_create(ui->setting_screen_wifi_cont);
    lv_label_set_text(wifi_hint, "输入名称密码后打开开关连接");
    lv_obj_set_style_text_font(wifi_hint, &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(wifi_hint, lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== 亮度卡片(960×88,单行:标题+滑块+数值) ===== */
    ui->setting_screen_brightness_cont = lv_obj_create(content);
    lv_obj_set_size(ui->setting_screen_brightness_cont, 928, 88);
    lv_obj_set_scrollbar_mode(ui->setting_screen_brightness_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->setting_screen_brightness_cont);
    lv_obj_set_flex_flow(ui->setting_screen_brightness_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->setting_screen_brightness_cont, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->setting_screen_brightness_cont, UI_SPACING_LG,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *bright_title = lv_label_create(ui->setting_screen_brightness_cont);
    lv_label_set_text(bright_title, "亮度");
    ui_apply_card_title_style(bright_title);

    ui->setting_screen_brightness_slider = lv_slider_create(ui->setting_screen_brightness_cont);
    lv_obj_set_flex_grow(ui->setting_screen_brightness_slider, 1);
    lv_slider_set_range(ui->setting_screen_brightness_slider, 10, 100);
    ui_apply_slider_style(ui->setting_screen_brightness_slider);

    ui->setting_screen_brightness_label = lv_label_create(ui->setting_screen_brightness_cont);
    lv_label_set_text(ui->setting_screen_brightness_label, "80%");
    lv_obj_set_style_text_font(ui->setting_screen_brightness_label,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_brightness_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_width(ui->setting_screen_brightness_label, 56);
    lv_obj_set_style_text_align(ui->setting_screen_brightness_label, LV_TEXT_ALIGN_RIGHT,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== 时间同步卡片(960×88:标题+状态+按钮) ===== */
    ui->setting_screen_time_cont = lv_obj_create(content);
    lv_obj_set_size(ui->setting_screen_time_cont, 928, 88);
    lv_obj_set_scrollbar_mode(ui->setting_screen_time_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->setting_screen_time_cont);
    lv_obj_set_flex_flow(ui->setting_screen_time_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->setting_screen_time_cont, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->setting_screen_time_cont, UI_SPACING_LG,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *time_title = lv_label_create(ui->setting_screen_time_cont);
    lv_label_set_text(time_title, "时间同步");
    ui_apply_card_title_style(time_title);

    ui->setting_screen_time_status = lv_label_create(ui->setting_screen_time_cont);
    lv_label_set_text(ui->setting_screen_time_status, "未同步");
    lv_obj_set_style_text_font(ui->setting_screen_time_status,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_time_status,
                                lv_color_hex(UI_COLOR_ERROR),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_grow(ui->setting_screen_time_status, 1);
    lv_obj_set_style_text_align(ui->setting_screen_time_status, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    ui->setting_screen_sync_btn = lv_btn_create(ui->setting_screen_time_cont);
    lv_obj_set_size(ui->setting_screen_sync_btn, 140, 40);
    ui_apply_btn_style(ui->setting_screen_sync_btn, UI_COLOR_SUCCESS);
    lv_obj_set_style_pad_all(ui->setting_screen_sync_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *sync_lbl = lv_label_create(ui->setting_screen_sync_btn);
    lv_label_set_text(sync_lbl, "立即同步");
    lv_obj_set_style_text_font(sync_lbl, &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(sync_lbl, LV_ALIGN_CENTER, 0, 0);

    /* ===== 久坐提醒卡片(960×88:标题+开关+滑块+数值) ===== */
    ui->setting_screen_sedentary_cont = lv_obj_create(content);
    lv_obj_set_size(ui->setting_screen_sedentary_cont, 928, 88);
    lv_obj_set_scrollbar_mode(ui->setting_screen_sedentary_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_style(ui->setting_screen_sedentary_cont);
    lv_obj_set_flex_flow(ui->setting_screen_sedentary_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->setting_screen_sedentary_cont, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->setting_screen_sedentary_cont, UI_SPACING_LG,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *sedentary_title = lv_label_create(ui->setting_screen_sedentary_cont);
    lv_label_set_text(sedentary_title, "久坐提醒");
    ui_apply_card_title_style(sedentary_title);

    ui->setting_screen_sedentary_sw = lv_switch_create(ui->setting_screen_sedentary_cont);
    lv_obj_set_size(ui->setting_screen_sedentary_sw, 60, 28);
    lv_obj_set_style_bg_color(ui->setting_screen_sedentary_sw,
                              lv_color_hex(UI_COLOR_BORDER),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui->setting_screen_sedentary_sw,
                              lv_color_hex(UI_COLOR_PRIMARY),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);

    ui->setting_screen_sedentary_slider = lv_slider_create(ui->setting_screen_sedentary_cont);
    lv_obj_set_flex_grow(ui->setting_screen_sedentary_slider, 1);
    /* 单位:秒,范围 [15, 3600],允许最低 15 秒(满足快速测试场景)
     * - 不强制 step:用户可拖到任意整数秒,handler 内由 set_threshold clamp 边界
     * - 实际数值在 setting_screen_refresh_state 与 handler 中按 "<60s=Xs / 整分=X分钟 / 否则 X分Ys" 格式化 */
    lv_slider_set_range(ui->setting_screen_sedentary_slider,
                        SEDENTARY_THRESHOLD_MIN_SEC, SEDENTARY_THRESHOLD_MAX_SEC);
    ui_apply_slider_style(ui->setting_screen_sedentary_slider);

    ui->setting_screen_sedentary_label = lv_label_create(ui->setting_screen_sedentary_cont);
    lv_label_set_text(ui->setting_screen_sedentary_label, "30分钟");
    lv_obj_set_style_text_font(ui->setting_screen_sedentary_label,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_sedentary_label,
                                lv_color_hex(UI_COLOR_TEXT_PRIMARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_width(ui->setting_screen_sedentary_label, 96);
    lv_obj_set_style_text_align(ui->setting_screen_sedentary_label, LV_TEXT_ALIGN_RIGHT,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ===== 恢复出厂卡片(960×88,danger 样式:警告图标+标题+提示+按钮) ===== */
    ui->setting_screen_factory_cont = lv_obj_create(content);
    lv_obj_set_size(ui->setting_screen_factory_cont, 928, 88);
    lv_obj_set_scrollbar_mode(ui->setting_screen_factory_cont, LV_SCROLLBAR_MODE_OFF);
    ui_apply_card_danger_style(ui->setting_screen_factory_cont);
    lv_obj_set_flex_flow(ui->setting_screen_factory_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ui->setting_screen_factory_cont, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ui->setting_screen_factory_cont, UI_SPACING_LG,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 警告图标 + 标题(左侧组合) */
    lv_obj_t *factory_left = lv_obj_create(ui->setting_screen_factory_cont);
    lv_obj_set_height(factory_left, LV_SIZE_CONTENT);
    lv_obj_set_width(factory_left, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(factory_left, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(factory_left, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(factory_left, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(factory_left, UI_SPACING_SM, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(factory_left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(factory_left, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(factory_left, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *factory_icon = lv_label_create(factory_left);
    lv_label_set_text(factory_icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(factory_icon, &lv_font_montserrat_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(factory_icon, lv_color_hex(UI_COLOR_DANGER),
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *factory_title = lv_label_create(factory_left);
    lv_label_set_text(factory_title, "恢复出厂");
    ui_apply_card_title_style(factory_title);

    /* 提示文本(中间,flex_grow) */
    ui->setting_screen_factory_hint = lv_label_create(ui->setting_screen_factory_cont);
    lv_label_set_text(ui->setting_screen_factory_hint,
                      "清除WiFi凭据与亮度设置,重启生效");
    lv_obj_set_style_text_font(ui->setting_screen_factory_hint,
                               &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui->setting_screen_factory_hint,
                                lv_color_hex(UI_COLOR_TEXT_SECONDARY),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_grow(ui->setting_screen_factory_hint, 1);
    lv_obj_set_style_text_align(ui->setting_screen_factory_hint, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 恢复出厂按钮(danger 色) */
    ui->setting_screen_factory_btn = lv_btn_create(ui->setting_screen_factory_cont);
    lv_obj_set_size(ui->setting_screen_factory_btn, 160, 40);
    ui_apply_btn_style(ui->setting_screen_factory_btn, UI_COLOR_DANGER);
    lv_obj_set_style_pad_all(ui->setting_screen_factory_btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *factory_lbl = lv_label_create(ui->setting_screen_factory_btn);
    lv_label_set_text(factory_lbl, "恢复出厂设置");
    lv_obj_set_style_text_font(factory_lbl, &lv_font_SourceHanSerifSC_Regular_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(factory_lbl, LV_ALIGN_CENTER, 0, 0);

    lv_obj_update_layout(ui->setting_screen);

    /* 屏幕级键盘移除:全局键盘由 init_keyboard() 创建并挂在 lv_layer_top,
     * 在 events_init_setting_screen 中通过 ta_event_cb(LV_EVENT_ALL)
     * 绑定到 textarea,聚焦自动弹出,失焦/READY/CANCEL 自动隐藏 */

    /* 预填当前 SSID 与密码(均从 NVS 读取,wifi_reconfig 时已持久化)
     * 安全说明:密码以明文回显到 textarea,仅适用于本地调试/演示设备;
     * 若进入量产,建议把密码字段强制 placeholder-only,
     * 并把这里 lv_textarea_set_text(pwd_ta, ...) 改为留空。 */
    const char *cur_ssid = wifi_get_current_ssid();
    if (cur_ssid && cur_ssid[0]) {
        lv_textarea_set_text(ui->setting_screen_ssid_ta, cur_ssid);
    }
    const char *cur_pwd = wifi_get_current_password();
    if (cur_pwd && cur_pwd[0]) {
        lv_textarea_set_text(ui->setting_screen_pwd_ta, cur_pwd);
    }

    /* 刷新状态显示(亮度滑块/WiFi 状态/SNTP 状态由 setting_screen_refresh_state 统一处理) */
    setting_screen_refresh_state(ui);

    events_init_setting_screen(ui);
}
