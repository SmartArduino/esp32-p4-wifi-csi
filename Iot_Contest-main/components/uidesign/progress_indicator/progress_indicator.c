#include "progress_indicator.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "esp_lv_adapter.h"
#include "gui_guider.h"
#include "ui_theme.h"

static progress_indicator_t *g_active_indicator = NULL;
static lv_obj_t *g_progress_overlay = NULL;   /* 全屏模态遮罩 */

/* 进度条容器尺寸(方案 3.3.3:宽 260→320,高 220 保持) */
#define PROGRESS_WIDTH     320
#define PROGRESS_HEIGHT    220

/* 异步调用上下文 */
typedef struct {
    char text[64];
    progress_check_cb_t check_cb;
    uint32_t timeout_ms;
    uint32_t check_interval_ms;
} progress_async_show_ctx_t;

static void progress_timer_cb(lv_timer_t *timer)
{
    progress_indicator_t *indicator = (progress_indicator_t *)timer->user_data;
    if (!indicator || indicator->is_completed) {
        return;
    }

    /* 超时 */
    uint32_t elapsed = lv_tick_elaps(indicator->start_time);
    if (elapsed >= indicator->timeout_ms) {
        progress_indicator_complete(indicator, false);
        return;
    }

    /* 纯旋转(spinner):步进按间隔计算,保持 ~360°/s 流畅转动 */
    uint32_t step = 360U * indicator->check_interval_ms / 1000U;
    if (step == 0) step = 18; /* 默认 50ms → 18° */
    indicator->angle = (indicator->angle + (int32_t)step) % 360;
    lv_arc_set_rotation(indicator->arc, indicator->angle);

    /* 回调检查 */
    if (indicator->check_callback && indicator->check_callback()) {
        progress_indicator_complete(indicator, true);
    }
}

static lv_obj_t *create_label_with_font(lv_obj_t *parent, const char *text)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text ? text : "Processing...");
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_REGULAR), 0);
    /* 中文字体:避免中文提示显示为方框 */
    lv_obj_set_style_text_font(lbl, &lv_font_SourceHanSerifSC_Regular_16, 0);
    return lbl;
}

/* 入场动画回调(transform_scale + opa) */
static void progress_scale_anim_cb(void *var, int32_t v)
{
    if (var && g_active_indicator && var == g_active_indicator->container) {
        lv_obj_set_style_transform_zoom(g_active_indicator->container, v, 0);
    }
}

static void progress_opa_anim_cb(void *var, int32_t v)
{
    if (var && g_active_indicator && var == g_active_indicator->container) {
        lv_obj_set_style_opa(g_active_indicator->container, v, 0);
    }
}

/* 入场动画: scale 0.9→1.0 + opa 0→255,300ms ease_out */
static void start_progress_enter_anim(progress_indicator_t *indicator)
{
    /* scale 230 → 256,300ms ease_out (0.9 → 1.0) */
    lv_anim_t a_scale;
    lv_anim_init(&a_scale);
    lv_anim_set_var(&a_scale, indicator->container);
    lv_anim_set_values(&a_scale, 230, 256);
    lv_anim_set_time(&a_scale, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_scale, progress_scale_anim_cb);
    lv_anim_set_path_cb(&a_scale, lv_anim_path_ease_out);
    lv_anim_start(&a_scale);

    /* opa 0 → 255,300ms ease_out */
    lv_anim_t a_opa;
    lv_anim_init(&a_opa);
    lv_anim_set_var(&a_opa, indicator->container);
    lv_anim_set_values(&a_opa, 0, 255);
    lv_anim_set_time(&a_opa, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_opa, progress_opa_anim_cb);
    lv_anim_set_path_cb(&a_opa, lv_anim_path_ease_out);
    lv_anim_start(&a_opa);
}

progress_indicator_t *progress_indicator_create(lv_obj_t *parent, const char *text,
                                                progress_check_cb_t check_cb,
                                                uint32_t timeout_ms, uint32_t check_interval_ms)
{
    if (!parent) return NULL;

    progress_indicator_t *indicator = (progress_indicator_t *)calloc(1, sizeof(progress_indicator_t));
    if (!indicator) {
        return NULL;
    }

    indicator->check_callback = check_cb;
    indicator->timeout_ms = timeout_ms;
    indicator->check_interval_ms = check_interval_ms > 0 ? check_interval_ms : 100;
    indicator->result = false;
    indicator->is_completed = false;
    indicator->angle = 0;
    indicator->start_time = lv_tick_get();

    /* === 全屏模态遮罩(原无遮罩,本次新增) === */
    g_progress_overlay = lv_obj_create(parent);
    ui_apply_overlay_style(g_progress_overlay);

    /* === 容器(320×220,白底,圆角16,阴影20) === */
    indicator->container = lv_obj_create(g_progress_overlay);
    lv_obj_remove_style_all(indicator->container);
    lv_obj_set_size(indicator->container, PROGRESS_WIDTH, PROGRESS_HEIGHT);
    lv_obj_center(indicator->container);
    lv_obj_clear_flag(indicator->container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(indicator->container, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(indicator->container, lv_color_hex(UI_COLOR_BG_CARD), 0);
    lv_obj_set_style_radius(indicator->container, UI_RADIUS_LG, 0);
    lv_obj_set_style_border_width(indicator->container, 1, 0);
    lv_obj_set_style_border_color(indicator->container, lv_color_hex(UI_COLOR_BORDER), 0);
    lv_obj_set_style_shadow_width(indicator->container, UI_SHADOW_WIDTH_MODAL, 0);
    lv_obj_set_style_shadow_color(indicator->container, lv_color_hex(UI_COLOR_SHADOW), 0);
    lv_obj_set_style_shadow_opa(indicator->container, UI_SHADOW_OPA_MODAL, 0);

    /* === 提示文本(顶部,中文字体,色 0x334155) === */
    indicator->label = create_label_with_font(indicator->container, text);
    lv_label_set_long_mode(indicator->label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(indicator->label, PROGRESS_WIDTH - 2 * UI_SPACING_LG);
    lv_obj_set_style_text_align(indicator->label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(indicator->label, LV_ALIGN_TOP_MID, 0, UI_SPACING_XL);

    /* === 旋转弧(spinner:120 直径,弧宽 10,主色 0x3B82F6) === */
    indicator->arc = lv_arc_create(indicator->container);
    lv_obj_set_size(indicator->arc, 120, 120);
    lv_obj_align(indicator->arc, LV_ALIGN_BOTTOM_MID, 0, -UI_SPACING_XL);
    lv_arc_set_bg_angles(indicator->arc, 0, 360);
    lv_arc_set_angles(indicator->arc, 0, 90);   /* 指示弧:90° 固定段 */
    lv_arc_set_rotation(indicator->arc, 0);
    lv_obj_clear_flag(indicator->arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_color(indicator->arc, lv_color_hex(UI_COLOR_BORDER), LV_PART_MAIN);
    lv_obj_set_style_arc_color(indicator->arc, lv_color_hex(UI_COLOR_PRIMARY), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(indicator->arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(indicator->arc, 10, LV_PART_INDICATOR);

    /* 不再创建百分比 label */
    indicator->percent_label = NULL;

    /* 启动定时器 */
    indicator->timer = lv_timer_create(progress_timer_cb, indicator->check_interval_ms, indicator);
    lv_timer_set_repeat_count(indicator->timer, -1);

    /* === 入场动画准备:初始 opa=0 + scale=0.9 === */
    lv_obj_set_style_opa(indicator->container, 0, 0);
    lv_obj_set_style_transform_zoom(indicator->container, 230, 0);
    /* 缩放中心设到容器中心(默认是左上角) */
    lv_obj_set_style_transform_pivot_x(indicator->container, PROGRESS_WIDTH / 2, 0);
    lv_obj_set_style_transform_pivot_y(indicator->container, PROGRESS_HEIGHT / 2, 0);

    /* 记录为活动实例,后续异步 API 引用 */
    if (g_active_indicator && g_active_indicator != indicator) {
        /* 同时只允许一个,旧实例直接销毁 */
        progress_indicator_destroy(g_active_indicator);
    }
    g_active_indicator = indicator;

    start_progress_enter_anim(indicator);

    return indicator;
}

void progress_indicator_set_text(progress_indicator_t *indicator, const char *text)
{
    if (indicator && indicator->label && text) {
        lv_label_set_text(indicator->label, text);
    }
}

static void cleanup_then_destroy_cb(lv_timer_t *timer)
{
    progress_indicator_t *indicator = (progress_indicator_t *)timer->user_data;
    if (indicator) {
        progress_indicator_destroy(indicator);
    }
    lv_timer_del(timer);
}

void progress_indicator_complete(progress_indicator_t *indicator, bool success)
{
    if (!indicator || indicator->is_completed) return;

    indicator->result = success;
    indicator->is_completed = true;

    if (indicator->timer) {
        lv_timer_del(indicator->timer);
        indicator->timer = NULL;
    }

    /* 视觉反馈:弧变满圈 + 颜色 + 中文文字(原英文 Completed/Failed) */
    if (success) {
        lv_obj_set_style_arc_color(indicator->arc, lv_color_hex(UI_COLOR_SUCCESS), LV_PART_INDICATOR);
        lv_arc_set_angles(indicator->arc, 0, 360);   /* 满圈表示完成 */
        lv_label_set_text(indicator->label, "完成");
    } else {
        lv_obj_set_style_arc_color(indicator->arc, lv_color_hex(UI_COLOR_ERROR), LV_PART_INDICATOR);
        lv_arc_set_angles(indicator->arc, 0, 360);   /* 满圈表示失败 */
        lv_label_set_text(indicator->label, "失败");
    }

    /* 600ms(成功) / 1500ms(失败) 后自动销毁 */
    uint32_t delay = success ? 600 : 1500;
    lv_timer_t *cleanup = lv_timer_create(cleanup_then_destroy_cb, delay, indicator);
    lv_timer_set_repeat_count(cleanup, 1);
}

void progress_indicator_destroy(progress_indicator_t *indicator)
{
    if (!indicator) return;

    if (indicator->timer) {
        lv_timer_del(indicator->timer);
        indicator->timer = NULL;
    }

    /* 取消可能仍在进行的入场动画 */
    if (indicator->container) {
        lv_anim_del(indicator->container, NULL);
    }

    /* 删除 overlay 会递归删除 container 及其子对象 */
    if (g_progress_overlay) {
        lv_obj_del(g_progress_overlay);
        g_progress_overlay = NULL;
        indicator->container = NULL;
        indicator->label = NULL;
        indicator->arc = NULL;
        indicator->percent_label = NULL;
    } else if (indicator->container) {
        /* 兜底:无 overlay 时直接删除 container */
        lv_obj_del(indicator->container);
        indicator->container = NULL;
    }

    if (g_active_indicator == indicator) {
        g_active_indicator = NULL;
    }
    free(indicator);
}

/* ===== 异步 API ===== */

static void progress_show_timer_cb(lv_timer_t *timer)
{
    progress_async_show_ctx_t *ctx = (progress_async_show_ctx_t *)timer->user_data;
    if (!ctx) {
        lv_timer_del(timer);
        return;
    }
    progress_indicator_create(lv_scr_act(), ctx->text, ctx->check_cb,
                              ctx->timeout_ms, ctx->check_interval_ms);
    free(ctx);
    lv_timer_del(timer);
}

void progress_indicator_show_async(const char *text,
                                   progress_check_cb_t check_cb,
                                   uint32_t timeout_ms,
                                   uint32_t check_interval_ms)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }
    progress_async_show_ctx_t *ctx = (progress_async_show_ctx_t *)calloc(1, sizeof(progress_async_show_ctx_t));
    if (!ctx) {
        esp_lv_adapter_unlock();
        return;
    }
    if (text) {
        strncpy(ctx->text, text, sizeof(ctx->text) - 1);
    } else {
        strncpy(ctx->text, "Processing...", sizeof(ctx->text) - 1);
    }
    ctx->check_cb = check_cb;
    ctx->timeout_ms = timeout_ms;
    ctx->check_interval_ms = check_interval_ms;

    lv_timer_t *t = lv_timer_create(progress_show_timer_cb, 10, ctx);
    lv_timer_set_repeat_count(t, 1);
    esp_lv_adapter_unlock();
}

void progress_indicator_hide_async(void)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }
    if (g_active_indicator) {
        progress_indicator_destroy(g_active_indicator);
    }
    esp_lv_adapter_unlock();
}

/* 异步完成上下文 */
typedef struct {
    bool success;
} progress_async_complete_ctx_t;

static void progress_complete_timer_cb(lv_timer_t *timer)
{
    progress_async_complete_ctx_t *ctx = (progress_async_complete_ctx_t *)timer->user_data;
    if (ctx && g_active_indicator) {
        progress_indicator_complete(g_active_indicator, ctx->success);
    }
    free(ctx);
    lv_timer_del(timer);
}

void progress_indicator_complete_async(bool success)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }
    progress_async_complete_ctx_t *ctx =
        (progress_async_complete_ctx_t *)calloc(1, sizeof(progress_async_complete_ctx_t));
    if (!ctx) {
        esp_lv_adapter_unlock();
        return;
    }
    ctx->success = success;
    lv_timer_t *t = lv_timer_create(progress_complete_timer_cb, 10, ctx);
    lv_timer_set_repeat_count(t, 1);
    esp_lv_adapter_unlock();
}

/* 异步更新文本上下文 */
typedef struct {
    char text[64];
} progress_async_text_ctx_t;

static void progress_set_text_timer_cb(lv_timer_t *timer)
{
    progress_async_text_ctx_t *ctx = (progress_async_text_ctx_t *)timer->user_data;
    if (ctx && g_active_indicator) {
        progress_indicator_set_text(g_active_indicator, ctx->text);
    }
    free(ctx);
    lv_timer_del(timer);
}

void progress_indicator_set_text_async(const char *text)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }
    progress_async_text_ctx_t *ctx =
        (progress_async_text_ctx_t *)calloc(1, sizeof(progress_async_text_ctx_t));
    if (!ctx) {
        esp_lv_adapter_unlock();
        return;
    }
    if (text) {
        strncpy(ctx->text, text, sizeof(ctx->text) - 1);
    }
    lv_timer_t *t = lv_timer_create(progress_set_text_timer_cb, 10, ctx);
    lv_timer_set_repeat_count(t, 1);
    esp_lv_adapter_unlock();
}
