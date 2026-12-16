#include "confirm_dialog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_lv_adapter.h"
#include "gui_guider.h"
#include "ui_theme.h"

/* 对话框尺寸(方案 3.3.2:480×240 → 520×260) */
#define DIALOG_WIDTH    520
#define DIALOG_HEIGHT   260

static lv_obj_t *g_overlay = NULL;   /* 全屏模态遮罩 */
static lv_obj_t *g_dialog = NULL;    /* 对话框主体(overlay 子对象) */
static confirm_dialog_cb_t g_on_confirm = NULL;
static confirm_dialog_cb_t g_on_cancel = NULL;
static void *g_user_data = NULL;

static void dialog_destroy_internal(void)
{
    if (g_overlay) {
        /* lv_obj_del 会递归删除子对象 g_dialog */
        lv_obj_del(g_overlay);
        g_overlay = NULL;
        g_dialog = NULL;
    }
    g_on_confirm = NULL;
    g_on_cancel = NULL;
    g_user_data = NULL;
}

static void confirm_btn_event_handler(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    confirm_dialog_cb_t cb = g_on_confirm;
    void *ud = g_user_data;
    dialog_destroy_internal();
    if (cb) cb(ud);
}

static void cancel_btn_event_handler(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    confirm_dialog_cb_t cb = g_on_cancel;
    void *ud = g_user_data;
    dialog_destroy_internal();
    if (cb) cb(ud);
}

/* 缩放动画回调(transform_scale,256=1.0x 基准) */
static void dialog_scale_anim_cb(void *var, int32_t v)
{
    if (var && g_dialog && var == g_dialog) {
        lv_obj_set_style_transform_zoom(g_dialog, v, 0);
    }
}

/* 透明度动画回调 */
static void dialog_opa_anim_cb(void *var, int32_t v)
{
    if (var && g_dialog && var == g_dialog) {
        lv_obj_set_style_opa(g_dialog, v, 0);
    }
}

/* 入场动画: scale 0.9→1.0 + opa 0→255,300ms ease_out */
static void start_dialog_enter_anim(void)
{
    /* scale 230 → 256,300ms ease_out (0.9 → 1.0) */
    lv_anim_t a_scale;
    lv_anim_init(&a_scale);
    lv_anim_set_var(&a_scale, g_dialog);
    lv_anim_set_values(&a_scale, 230, 256);
    lv_anim_set_time(&a_scale, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_scale, dialog_scale_anim_cb);
    lv_anim_set_path_cb(&a_scale, lv_anim_path_ease_out);
    lv_anim_start(&a_scale);

    /* opa 0 → 255,300ms ease_out */
    lv_anim_t a_opa;
    lv_anim_init(&a_opa);
    lv_anim_set_var(&a_opa, g_dialog);
    lv_anim_set_values(&a_opa, 0, 255);
    lv_anim_set_time(&a_opa, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_opa, dialog_opa_anim_cb);
    lv_anim_set_path_cb(&a_opa, lv_anim_path_ease_out);
    lv_anim_start(&a_opa);
}

void confirm_dialog_show(const char *title, const char *message,
                        const char *confirm_text, const char *cancel_text,
                        confirm_dialog_cb_t on_confirm, confirm_dialog_cb_t on_cancel,
                        void *user_data)
{
    if (g_overlay) {
        dialog_destroy_internal();
    }

    g_on_confirm = on_confirm;
    g_on_cancel = on_cancel;
    g_user_data = user_data;

    /* === 模态遮罩(全屏半透明黑) === */
    g_overlay = lv_obj_create(lv_scr_act());
    ui_apply_overlay_style(g_overlay);

    /* === 对话框主体(520×260,白底,圆角16,阴影20) === */
    g_dialog = lv_obj_create(g_overlay);
    lv_obj_remove_style_all(g_dialog);
    lv_obj_set_size(g_dialog, DIALOG_WIDTH, DIALOG_HEIGHT);
    lv_obj_center(g_dialog);
    lv_obj_clear_flag(g_dialog, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(g_dialog, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g_dialog, lv_color_hex(UI_COLOR_BG_CARD), 0);
    lv_obj_set_style_radius(g_dialog, UI_RADIUS_LG, 0);
    lv_obj_set_style_border_width(g_dialog, 1, 0);
    lv_obj_set_style_border_color(g_dialog, lv_color_hex(UI_COLOR_BORDER), 0);
    lv_obj_set_style_shadow_width(g_dialog, UI_SHADOW_WIDTH_MODAL, 0);
    lv_obj_set_style_shadow_color(g_dialog, lv_color_hex(UI_COLOR_SHADOW), 0);
    lv_obj_set_style_shadow_opa(g_dialog, UI_SHADOW_OPA_MODAL, 0);
    lv_obj_set_style_pad_left(g_dialog, UI_SPACING_XL, 0);
    lv_obj_set_style_pad_right(g_dialog, UI_SPACING_XL, 0);
    lv_obj_set_style_pad_top(g_dialog, UI_SPACING_XL, 0);
    lv_obj_set_style_pad_bottom(g_dialog, UI_SPACING_XL, 0);
    lv_obj_set_style_pad_column(g_dialog, UI_SPACING_LG, 0);

    /* 内部 flex column 布局:标题 / 内容 / 按钮行,space_between 让标题在顶,按钮在底 */
    lv_obj_set_flex_flow(g_dialog, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_dialog,
                          LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    /* === 标题行: 图标 + 标题文字 === */
    lv_obj_t *title_row = lv_obj_create(g_dialog);
    lv_obj_remove_style_all(title_row);
    lv_obj_set_width(title_row, LV_PCT(100));
    lv_obj_set_height(title_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(title_row,
                          LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(title_row, UI_SPACING_SM, 0);
    lv_obj_clear_flag(title_row, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题图标(危险操作用 WARNING,红色) */
    lv_obj_t *title_icon = lv_label_create(title_row);
    lv_label_set_text(title_icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_color(title_icon, lv_color_hex(UI_COLOR_ERROR), 0);
    lv_obj_set_style_text_font(title_icon, &lv_font_montserrat_16, 0);

    /* 标题文字(用 18 号 SourceHanSerifSC,项目无 20 号字体) */
    lv_obj_t *title_label = lv_label_create(title_row);
    lv_label_set_text(title_label, title ? title : "提示");
    lv_obj_set_style_text_color(title_label, lv_color_hex(UI_COLOR_TEXT_PRIMARY), 0);
    lv_obj_set_style_text_font(title_label, &lv_font_SourceHanSerifSC_Regular_18, 0);

    /* === 内容行:16号,色 0x334155,wrap,flex_grow 占满中间 === */
    lv_obj_t *msg_label = lv_label_create(g_dialog);
    lv_label_set_text(msg_label, message ? message : "");
    lv_label_set_long_mode(msg_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg_label, DIALOG_WIDTH - 2 * UI_SPACING_XL);
    lv_obj_set_style_text_color(msg_label, lv_color_hex(UI_COLOR_TEXT_REGULAR), 0);
    lv_obj_set_style_text_font(msg_label, &lv_font_SourceHanSerifSC_Regular_16, 0);
    lv_obj_set_style_text_align(msg_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_flex_grow(msg_label, 1);

    /* === 按钮行: 取消(outline 次要) + 确认(实色红 主要),space_between === */
    lv_obj_t *btn_row = lv_obj_create(g_dialog);
    lv_obj_remove_style_all(btn_row);
    lv_obj_set_size(btn_row, LV_PCT(100), 50);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row,
                          LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);

    /* 取消按钮(次要:透明 + 边框,文字常规色) */
    lv_obj_t *cancel_btn = lv_btn_create(btn_row);
    lv_obj_set_size(cancel_btn, 200, 44);
    ui_apply_btn_outline_style(cancel_btn);
    lv_obj_add_event_cb(cancel_btn, cancel_btn_event_handler, LV_EVENT_ALL, NULL);
    lv_obj_t *cancel_label = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_label, cancel_text ? cancel_text : "取消");
    lv_obj_center(cancel_label);
    lv_obj_set_style_text_font(cancel_label, &lv_font_SourceHanSerifSC_Regular_16, 0);

    /* 确认按钮(主要:实色 0xEF4444 红 + 白字,危险操作) */
    lv_obj_t *confirm_btn = lv_btn_create(btn_row);
    lv_obj_set_size(confirm_btn, 200, 44);
    ui_apply_btn_style(confirm_btn, UI_COLOR_ERROR);
    lv_obj_add_event_cb(confirm_btn, confirm_btn_event_handler, LV_EVENT_ALL, NULL);
    lv_obj_t *confirm_label = lv_label_create(confirm_btn);
    lv_label_set_text(confirm_label, confirm_text ? confirm_text : "确定");
    lv_obj_center(confirm_label);
    lv_obj_set_style_text_font(confirm_label, &lv_font_SourceHanSerifSC_Regular_16, 0);

    /* === 入场动画准备:初始 opa=0 + scale=0.9 === */
    lv_obj_set_style_opa(g_dialog, 0, 0);
    lv_obj_set_style_transform_zoom(g_dialog, 230, 0);
    /* 缩放中心设到对话框中心(默认是左上角) */
    lv_obj_set_style_transform_pivot_x(g_dialog, DIALOG_WIDTH / 2, 0);
    lv_obj_set_style_transform_pivot_y(g_dialog, DIALOG_HEIGHT / 2, 0);

    start_dialog_enter_anim();
}

void confirm_dialog_hide(void)
{
    dialog_destroy_internal();
}

/* ===== 异步 API ===== */

typedef struct {
    char title[64];
    char message[256];
    char confirm_text[32];
    char cancel_text[32];
    confirm_dialog_cb_t on_confirm;
    confirm_dialog_cb_t on_cancel;
    void *user_data;
} confirm_async_ctx_t;

static void confirm_show_timer_cb(lv_timer_t *timer)
{
    confirm_async_ctx_t *ctx = (confirm_async_ctx_t *)timer->user_data;
    if (!ctx) {
        lv_timer_del(timer);
        return;
    }
    confirm_dialog_show(ctx->title, ctx->message,
                        ctx->confirm_text, ctx->cancel_text,
                        ctx->on_confirm, ctx->on_cancel,
                        ctx->user_data);
    free(ctx);
    lv_timer_del(timer);
}

void confirm_dialog_show_async(const char *title, const char *message,
                               const char *confirm_text, const char *cancel_text,
                               confirm_dialog_cb_t on_confirm, confirm_dialog_cb_t on_cancel,
                               void *user_data)
{
    confirm_async_ctx_t *ctx = (confirm_async_ctx_t *)calloc(1, sizeof(confirm_async_ctx_t));
    if (!ctx) return;

    if (title)        strncpy(ctx->title,       title,       sizeof(ctx->title) - 1);
    if (message)      strncpy(ctx->message,     message,     sizeof(ctx->message) - 1);
    if (confirm_text) strncpy(ctx->confirm_text, confirm_text, sizeof(ctx->confirm_text) - 1);
    if (cancel_text)  strncpy(ctx->cancel_text,  cancel_text,  sizeof(ctx->cancel_text) - 1);
    ctx->on_confirm = on_confirm;
    ctx->on_cancel  = on_cancel;
    ctx->user_data  = user_data;

    if (esp_lv_adapter_lock(100) != ESP_OK) {
        free(ctx);
        return;
    }
    lv_timer_t *t = lv_timer_create(confirm_show_timer_cb, 10, ctx);
    lv_timer_set_repeat_count(t, 1);
    esp_lv_adapter_unlock();
}

void confirm_dialog_hide_async(void)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }
    confirm_dialog_hide();
    esp_lv_adapter_unlock();
}
