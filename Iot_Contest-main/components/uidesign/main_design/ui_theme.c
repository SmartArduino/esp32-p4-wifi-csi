/*
 * ui_theme.c — 统一样式封装实现
 *
 * 所有界面卡片/按钮/输入框等控件应通过此处函数应用统一样式,
 * 避免在各 setup_scr_*.c 中重复定义 apply_card_style 等局部函数。
 */

#include "ui_theme.h"
#include "gui_guider.h"

/* 焦点过渡样式(复用,避免重复创建) */
static lv_style_t s_style_input_focus;
static bool s_style_inited = false;

static void ensure_focus_style_inited(void)
{
    if (s_style_inited) return;

    /* 输入框 focus 态:蓝边框 + 蓝色光环 */
    lv_style_init(&s_style_input_focus);
    lv_style_set_border_color(&s_style_input_focus, lv_color_hex(UI_COLOR_PRIMARY));
    lv_style_set_border_width(&s_style_input_focus, 2);
    lv_style_set_shadow_color(&s_style_input_focus, lv_color_hex(UI_COLOR_PRIMARY));
    lv_style_set_shadow_width(&s_style_input_focus, 10);
    lv_style_set_shadow_opa(&s_style_input_focus, UI_SHADOW_OPA_FOCUS);

    s_style_inited = true;
}

/* 卡片统一样式:白底圆角带阴影 */
void ui_apply_card_style(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, UI_OPA_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(obj, lv_color_hex(UI_COLOR_BG_CARD), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(obj, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(obj, lv_color_hex(UI_COLOR_BORDER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(obj, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(obj, UI_RADIUS_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(obj, UI_SHADOW_WIDTH_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(obj, lv_color_hex(UI_COLOR_SHADOW), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(obj, UI_SHADOW_OPA_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(obj, UI_SPACING_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
}

/* 危险卡片样式:淡红底 + 红边框(恢复出厂) */
void ui_apply_card_danger_style(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(obj, lv_color_hex(UI_COLOR_BG_DANGER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(obj, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(obj, lv_color_hex(UI_COLOR_BORDER_DANGER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(obj, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(obj, UI_RADIUS_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(obj, UI_SHADOW_WIDTH_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(obj, lv_color_hex(UI_COLOR_SHADOW), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(obj, UI_SHADOW_OPA_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(obj, UI_SPACING_LG, LV_PART_MAIN | LV_STATE_DEFAULT);
}

/* 主色按钮样式:pressed 变深 + 缩放 + 过渡动画
 * 使用 transform_zoom 实现 pressed 下沉感(LVGL 8.x 默认支持) */
void ui_apply_btn_style(lv_obj_t *btn, uint32_t bg_color)
{
    /* 计算按下态颜色:简单地向黑色偏移 20%(保持一致性,无需精确暗色) */
    uint8_t r = (uint8_t)((bg_color >> 16) & 0xFF);
    uint8_t g = (uint8_t)((bg_color >> 8) & 0xFF);
    uint8_t b = (uint8_t)(bg_color & 0xFF);
    r = (uint8_t)(r * 0.82f);
    g = (uint8_t)(g * 0.82f);
    b = (uint8_t)(b * 0.82f);
    uint32_t pressed_color = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;

    /* 默认态 */
    lv_obj_set_style_bg_opa(btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_color), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_grad_dir(btn, LV_GRAD_DIR_NONE, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(btn, UI_RADIUS_MD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(btn, UI_SHADOW_WIDTH_CARD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(btn, lv_color_hex(bg_color), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(btn, UI_SHADOW_OPA_FLOAT, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(btn, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(btn, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), LV_PART_MAIN | LV_STATE_DEFAULT);

    /* pressed 态:变深 + 缩小(下沉感) */
    lv_obj_set_style_bg_color(btn, lv_color_hex(pressed_color), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_transform_zoom(btn, 280, LV_PART_MAIN | LV_STATE_PRESSED); /* 280 = 0.875x 等效缩放 */
    lv_obj_set_style_shadow_width(btn, 3, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_opa(btn, 30, LV_PART_MAIN | LV_STATE_PRESSED);

    /* 过渡动画(让缩放/变色平滑) */
    static lv_style_prop_t props[] = {
        LV_STYLE_BG_COLOR,
        LV_STYLE_TRANSFORM_ZOOM,
        LV_STYLE_SHADOW_WIDTH,
        LV_STYLE_SHADOW_OPA,
        LV_STYLE_PROP_INV
    };
    static lv_style_transition_dsc_t trans;
    lv_style_transition_dsc_init(&trans, props, lv_anim_path_ease_out, UI_ANIM_NORMAL, 0, NULL);
    /* 直接设置 transition 属性(无需 lv_obj_add_style 占位;
     * 之前用 &((lv_style_t){0}) 会在函数返回后产生悬垂指针,
     * 导致 lv_obj_update_layout 读取已释放栈内存 → prop_cnt=垃圾 → 崩溃) */
    lv_obj_set_style_transition(btn, &trans, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_transition(btn, &trans, LV_PART_MAIN | LV_STATE_PRESSED);
}

/* 次要按钮样式:透明背景 + 边框(用于对话框"取消"等次要操作) */
void ui_apply_btn_outline_style(lv_obj_t *btn)
{
    lv_obj_set_style_bg_opa(btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_BG_CARD), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_BORDER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(btn, UI_RADIUS_MD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(btn, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(btn, lv_color_hex(UI_COLOR_TEXT_REGULAR), LV_PART_MAIN | LV_STATE_DEFAULT);

    /* pressed 态:浅灰底 */
    lv_obj_set_style_bg_opa(btn, 60, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_TEXT_SECONDARY), LV_PART_MAIN | LV_STATE_PRESSED);
}

/* 输入框样式:默认灰边 + focus 蓝边 + 蓝色光环 */
void ui_apply_input_style(lv_obj_t *ta)
{
    ensure_focus_style_inited();

    lv_obj_set_style_border_width(ta, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COLOR_BORDER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ta, UI_RADIUS_SM, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ta, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ta, lv_color_hex(UI_COLOR_BG_CARD), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ta, lv_color_hex(UI_COLOR_TEXT_PRIMARY), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_hor(ta, UI_SPACING_MD, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* focus 态:应用预定义 focus 样式 */
    lv_obj_add_style(ta, &s_style_input_focus, LV_PART_MAIN | LV_STATE_FOCUSED);
}

/* 模态遮罩样式 */
void ui_apply_overlay_style(lv_obj_t *overlay)
{
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(overlay, UI_OPA_OVERLAY, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(UI_COLOR_OVERLAY), 0);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(overlay);
}

/* 滑块统一样式 */
void ui_apply_slider_style(lv_obj_t *slider)
{
    /* 轨道 */
    lv_obj_set_style_bg_color(slider, lv_color_hex(UI_COLOR_BORDER), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(slider, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(slider, 4, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 已填充部分 */
    lv_obj_set_style_bg_color(slider, lv_color_hex(UI_COLOR_PRIMARY), LV_PART_INDICATOR | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(slider, 255, LV_PART_INDICATOR | LV_STATE_DEFAULT);

    /* 旋钮 */
    lv_obj_set_style_bg_color(slider, lv_color_hex(UI_COLOR_BG_CARD), LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(slider, lv_color_hex(UI_COLOR_PRIMARY), LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(slider, 2, LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(slider, UI_RADIUS_FULL, LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(slider, 6, LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(slider, lv_color_hex(UI_COLOR_SHADOW), LV_PART_KNOB | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(slider, UI_SHADOW_OPA_CARD, LV_PART_KNOB | LV_STATE_DEFAULT);
}

/* 卡片标题样式:18号字 + 主文字色 */
void ui_apply_card_title_style(lv_obj_t *label)
{
    lv_obj_set_style_text_font(label, &lv_font_SourceHanSerifSC_Regular_18, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(label, lv_color_hex(UI_COLOR_TEXT_PRIMARY), LV_PART_MAIN | LV_STATE_DEFAULT);
}

/* 数值小卡样式:内嵌底色 + 圆角 */
void ui_apply_value_card_style(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(obj, lv_color_hex(UI_COLOR_BG_INSET), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(obj, UI_RADIUS_MD, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(obj, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(obj, UI_SPACING_SM, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

/* 键盘统一样式:卡片底 + 主色按键 + 悬浮阴影
 * 字体由调用方在 init 中设置(此处不覆盖)。 */
void ui_apply_kb_style(lv_obj_t *kb)
{
    /* 键盘主背景:卡片白底 + 小圆角 + 悬浮阴影 */
    lv_obj_set_style_bg_opa(kb, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(kb, lv_color_hex(UI_COLOR_BG_CARD), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(kb, UI_RADIUS_SM, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(kb, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(kb, UI_SHADOW_WIDTH_FLOAT, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(kb, lv_color_hex(UI_COLOR_SHADOW), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(kb, UI_SHADOW_OPA_FLOAT, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 按键默认态:浅底 + 主文字色 */
    lv_obj_set_style_bg_opa(kb, 255, LV_PART_ITEMS | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(kb, lv_color_hex(UI_COLOR_BG_PAGE), LV_PART_ITEMS | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(kb, lv_color_hex(UI_COLOR_TEXT_PRIMARY), LV_PART_ITEMS | LV_STATE_DEFAULT);
    lv_obj_set_style_border_side(kb, LV_BORDER_SIDE_INTERNAL, LV_PART_ITEMS | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(kb, lv_color_hex(UI_COLOR_BORDER), LV_PART_ITEMS | LV_STATE_DEFAULT);

    /* 按键按下态:主色底 + 白字 */
    lv_obj_set_style_bg_color(kb, lv_color_hex(UI_COLOR_PRIMARY), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), LV_PART_ITEMS | LV_STATE_PRESSED);

    /* 按键选中态(功能键/Shift 高亮):主色底 + 白字 */
    lv_obj_set_style_bg_color(kb, lv_color_hex(UI_COLOR_PRIMARY), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(kb, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), LV_PART_ITEMS | LV_STATE_CHECKED);
}
