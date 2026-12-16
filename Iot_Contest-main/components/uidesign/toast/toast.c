#include "toast.h"
#include <stdio.h>
#include <string.h>
#include "esp_lv_adapter.h"
#include "gui_guider.h"
#include "ui_theme.h"

static lv_obj_t *g_toast_label = NULL;
static lv_obj_t *g_toast_container = NULL;
static bool g_toast_animating = false;

/* 显示态/隐藏态 y 坐标(避开 header,显示时上移 10px 进入) */
#define TOAST_Y_SHOW    80
#define TOAST_Y_HIDE    90

/* === 异步 toast 队列(深度 4,避免快速调用时丢失提示) === */
#define TOAST_QUEUE_SIZE 4

typedef struct {
    char message[128];
    toast_type_t type;
    uint32_t duration;
} toast_queue_entry_t;

static toast_queue_entry_t s_toast_queue[TOAST_QUEUE_SIZE];
static volatile int s_toast_head = 0;
static volatile int s_toast_tail = 0;
static lv_timer_t *toast_async_timer = NULL;

static bool toast_queue_is_empty(void)  { return s_toast_head == s_toast_tail; }
static bool toast_queue_is_full(void)   { return ((s_toast_tail + 1) % TOAST_QUEUE_SIZE) == s_toast_head; }

static bool toast_queue_enqueue(const char *message, toast_type_t type, uint32_t duration)
{
    if (toast_queue_is_full()) return false;
    int idx = s_toast_tail;
    strncpy(s_toast_queue[idx].message, message, sizeof(s_toast_queue[0].message) - 1);
    s_toast_queue[idx].message[sizeof(s_toast_queue[0].message) - 1] = '\0';
    s_toast_queue[idx].type = type;
    s_toast_queue[idx].duration = duration;
    s_toast_tail = (s_toast_tail + 1) % TOAST_QUEUE_SIZE;
    return true;
}

static bool toast_queue_dequeue(char *msg, int msg_len, toast_type_t *type, uint32_t *duration)
{
    if (toast_queue_is_empty()) return false;
    int idx = s_toast_head;
    s_toast_head = (s_toast_head + 1) % TOAST_QUEUE_SIZE;
    strncpy(msg, s_toast_queue[idx].message, msg_len - 1);
    msg[msg_len - 1] = '\0';
    *type = s_toast_queue[idx].type;
    *duration = s_toast_queue[idx].duration;
    return true;
}

static void toast_async_timer_cb(lv_timer_t *timer)
{
    char msg[128];
    toast_type_t type = TOAST_TYPE_INFO;
    uint32_t duration = 2000;

    if (toast_queue_dequeue(msg, sizeof(msg), &type, &duration)) {
        toast_show(msg, type, duration);
    }

    /* 队列中还有待显示的 toast:等当前 toast 播放完毕后再显示下一个 */
    if (!toast_queue_is_empty()) {
        uint32_t delay = duration + 900; /* fade_in(300) + display(duration) + fade_out(500) + margin(100) */
        toast_async_timer = lv_timer_create(toast_async_timer_cb, delay, NULL);
        lv_timer_set_repeat_count(toast_async_timer, 1);
    } else {
        toast_async_timer = NULL;
    }

    if (timer) lv_timer_del(timer);
}

void toast_show_async(const char *message, toast_type_t type, uint32_t duration)
{
    if (esp_lv_adapter_lock(100) != ESP_OK) {
        return;
    }

    if (toast_queue_enqueue(message, type, duration)) {
        /* 仅在没有待处理定时器时创建新定时器(已有则在回调中自动链式处理) */
        if (toast_async_timer == NULL) {
            toast_async_timer = lv_timer_create(toast_async_timer_cb, 10, NULL);
            lv_timer_set_repeat_count(toast_async_timer, 1);
        }
    }

    esp_lv_adapter_unlock();
}

void toast_success_async(const char *message, uint32_t duration)
{
    toast_show_async(message, TOAST_TYPE_SUCCESS, duration);
}

void toast_warning_async(const char *message, uint32_t duration)
{
    toast_show_async(message, TOAST_TYPE_WARNING, duration);
}

void toast_error_async(const char *message, uint32_t duration)
{
    toast_show_async(message, TOAST_TYPE_ERROR, duration);
}

static lv_timer_t *g_toast_delete_timer = NULL; /* 异步删除定时器 */

static void toast_opa_anim_cb(void *var, int32_t v)
{
    if (var && g_toast_container && var == g_toast_container) {
        lv_obj_set_style_opa(var, v, 0);
    }
}

static void toast_y_anim_cb(void *var, int32_t v)
{
    if (var && g_toast_container && var == g_toast_container) {
        lv_obj_align(var, LV_ALIGN_TOP_MID, 0, v);
    }
}

static void cancel_toast_animations(void)
{
    if (g_toast_container) {
        /* 删除所有 var==g_toast_container 的动画(opa + y) */
        lv_anim_del(g_toast_container, NULL);
    }
    if (g_toast_delete_timer) {
        lv_timer_del(g_toast_delete_timer);
        g_toast_delete_timer = NULL;
    }
}

static void toast_delete_timer_cb(lv_timer_t *timer)
{
    if (g_toast_container) {
        lv_obj_del(g_toast_container);
        g_toast_container = NULL;
        g_toast_label = NULL;
        g_toast_animating = false;
    }
    g_toast_delete_timer = NULL;
}

/* 根据 toast 类型返回色条颜色 + 图标符号 */
static void toast_get_type_visual(toast_type_t type, uint32_t *color, const char **icon)
{
    switch (type) {
    case TOAST_TYPE_SUCCESS:
        *color = UI_COLOR_SUCCESS;
        *icon  = LV_SYMBOL_OK;
        break;
    case TOAST_TYPE_WARNING:
        *color = UI_COLOR_WARNING;
        *icon  = LV_SYMBOL_WARNING;
        break;
    case TOAST_TYPE_ERROR:
        *color = UI_COLOR_ERROR;
        *icon  = LV_SYMBOL_CLOSE;
        break;
    case TOAST_TYPE_INFO:
    default:
        /* LVGL 8.4 未定义 LV_SYMBOL_INFO, 用 BELL(通知语义)替代;
           BELL 字形 U+F0F3 在 montserrat_16 字体子集内 */
        *color = UI_COLOR_PRIMARY;
        *icon  = LV_SYMBOL_BELL;
        break;
    }
}

static void create_toast_container(const char *message, toast_type_t type)
{
    uint32_t type_color = UI_COLOR_PRIMARY;
    const char *type_icon = LV_SYMBOL_BELL;
    toast_get_type_visual(type, &type_color, &type_icon);

    if (g_toast_container) {
        cancel_toast_animations();
        lv_obj_del(g_toast_container);
        g_toast_container = NULL;
        g_toast_label = NULL;
        g_toast_animating = false;
        g_toast_delete_timer = NULL;
    }

    /* 容器:深色底 + 圆角 12 + 阴影 */
    g_toast_container = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(g_toast_container);
    lv_obj_set_size(g_toast_container, LV_PCT(60), 56);
    lv_obj_align(g_toast_container, LV_ALIGN_TOP_MID, 0, TOAST_Y_HIDE);
    lv_obj_set_style_bg_opa(g_toast_container, 230, 0);
    lv_obj_set_style_bg_color(g_toast_container, lv_color_hex(UI_COLOR_SHADOW), 0);
    lv_obj_set_style_radius(g_toast_container, UI_RADIUS_MD, 0);
    lv_obj_set_style_pad_left(g_toast_container, UI_SPACING_SM, 0);
    lv_obj_set_style_pad_right(g_toast_container, UI_SPACING_LG, 0);
    lv_obj_set_style_pad_top(g_toast_container, UI_SPACING_SM, 0);
    lv_obj_set_style_pad_bottom(g_toast_container, UI_SPACING_SM, 0);
    lv_obj_set_style_pad_column(g_toast_container, UI_SPACING_SM, 0);
    lv_obj_set_flex_flow(g_toast_container, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(g_toast_container,
                          LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_shadow_width(g_toast_container, UI_SHADOW_WIDTH_FLOAT, 0);
    lv_obj_set_style_shadow_color(g_toast_container, lv_color_hex(UI_COLOR_SHADOW), 0);
    lv_obj_set_style_shadow_opa(g_toast_container, UI_SHADOW_OPA_FLOAT, 0);

    /* 左侧色条:4 宽,full 高,类型色(用于一眼区分 toast 类型) */
    lv_obj_t *bar = lv_obj_create(g_toast_container);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 4, LV_PCT(100));
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(type_color), 0);
    lv_obj_set_style_radius(bar, UI_RADIUS_SM, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    /* 图标 label(montserrat_16,因 SourceHanSerifSC 不含 Symbol 字形) */
    lv_obj_t *icon_label = lv_label_create(g_toast_container);
    lv_label_set_text(icon_label, type_icon);
    lv_obj_set_style_text_color(icon_label, lv_color_hex(type_color), 0);
    lv_obj_set_style_text_font(icon_label, &lv_font_montserrat_16, 0);

    /* 文字 label(中文字体,白色) */
    g_toast_label = lv_label_create(g_toast_container);
    lv_label_set_text(g_toast_label, message);
    /* 使用 DOT 模式替代 SCROLL_CIRCULAR,避免滚动动画每帧分配绘制缓冲区
     * (在 SRAM 紧张时曾导致 lv_mem_buf_get 分配失败触发断言崩溃) */
    lv_label_set_long_mode(g_toast_label, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(g_toast_label, 1);
    lv_obj_set_style_text_color(g_toast_label, lv_color_hex(UI_COLOR_TEXT_ON_PRIMARY), 0);
    lv_obj_set_style_text_align(g_toast_label, LV_TEXT_ALIGN_LEFT, 0);
    /* 中文字体:默认 Montserrat 不含中文字形 */
    lv_obj_set_style_text_font(g_toast_label, &lv_font_SourceHanSerifSC_Regular_16, 0);

    lv_obj_set_style_opa(g_toast_container, 0, 0);
}

static void start_fade_in_anim(void)
{
    /* opa 0 → 255, 300ms ease_out */
    lv_anim_t a_opa;
    lv_anim_init(&a_opa);
    lv_anim_set_var(&a_opa, g_toast_container);
    lv_anim_set_values(&a_opa, 0, 255);
    lv_anim_set_time(&a_opa, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_opa, toast_opa_anim_cb);
    lv_anim_set_path_cb(&a_opa, lv_anim_path_ease_out);
    lv_anim_start(&a_opa);

    /* y 90 → 80, 300ms ease_out (上移 10px 进入) */
    lv_anim_t a_y;
    lv_anim_init(&a_y);
    lv_anim_set_var(&a_y, g_toast_container);
    lv_anim_set_values(&a_y, TOAST_Y_HIDE, TOAST_Y_SHOW);
    lv_anim_set_time(&a_y, UI_ANIM_NORMAL);
    lv_anim_set_exec_cb(&a_y, toast_y_anim_cb);
    lv_anim_set_path_cb(&a_y, lv_anim_path_ease_out);
    lv_anim_start(&a_y);
}

static void start_fade_out_anim(uint32_t duration)
{
    /* opa 255 → 0, 500ms ease_in, delay=duration */
    lv_anim_t a_opa;
    lv_anim_init(&a_opa);
    lv_anim_set_var(&a_opa, g_toast_container);
    lv_anim_set_values(&a_opa, 255, 0);
    lv_anim_set_time(&a_opa, 500);
    lv_anim_set_delay(&a_opa, duration);
    lv_anim_set_exec_cb(&a_opa, toast_opa_anim_cb);
    lv_anim_set_path_cb(&a_opa, lv_anim_path_ease_in);
    lv_anim_start(&a_opa);

    /* y 80 → 90, 500ms ease_in, delay=duration (下移 10px 离开) */
    lv_anim_t a_y;
    lv_anim_init(&a_y);
    lv_anim_set_var(&a_y, g_toast_container);
    lv_anim_set_values(&a_y, TOAST_Y_SHOW, TOAST_Y_HIDE);
    lv_anim_set_time(&a_y, 500);
    lv_anim_set_delay(&a_y, duration);
    lv_anim_set_exec_cb(&a_y, toast_y_anim_cb);
    lv_anim_set_path_cb(&a_y, lv_anim_path_ease_in);
    lv_anim_start(&a_y);

    g_toast_animating = true;

    uint32_t total_time = duration + 500 + 10;
    g_toast_delete_timer = lv_timer_create(toast_delete_timer_cb, total_time, NULL);
    lv_timer_set_repeat_count(g_toast_delete_timer, 1);
}

void toast_show(const char *message, toast_type_t type, uint32_t duration)
{
    toast_hide(); /* 显示新的 toast 前先隐藏旧的 toast 容器 */
    if (duration == 0) {
        duration = 2000;
    }

    create_toast_container(message, type);
    start_fade_in_anim();
    start_fade_out_anim(duration);
}

void toast_show_manual(const char *message, toast_type_t type)
{
    toast_hide(); /* 显示新的 toast 前先隐藏旧的 toast 容器 */
    create_toast_container(message, type);
    start_fade_in_anim();
}

void toast_info(const char *message, uint32_t duration)
{
    toast_show(message, TOAST_TYPE_INFO, duration);
}

void toast_info_manual(const char *message)
{
    toast_show_manual(message, TOAST_TYPE_INFO);
}

void toast_success(const char *message, uint32_t duration)
{
    toast_show(message, TOAST_TYPE_SUCCESS, duration);
}

void toast_success_manual(const char *message)
{
    toast_show_manual(message, TOAST_TYPE_SUCCESS);
}

void toast_warning(const char *message, uint32_t duration)
{
    toast_show(message, TOAST_TYPE_WARNING, duration);
}

void toast_warning_manual(const char *message)
{
    toast_show_manual(message, TOAST_TYPE_WARNING);
}

void toast_error(const char *message, uint32_t duration)
{
    toast_show(message, TOAST_TYPE_ERROR, duration);
}

void toast_error_manual(const char *message)
{
    toast_show_manual(message, TOAST_TYPE_ERROR);
}

void toast_hide(void)
{
    if (g_toast_container) {
        cancel_toast_animations();
        lv_obj_del(g_toast_container);
        g_toast_container = NULL;
        g_toast_label = NULL;
        g_toast_animating = false;
        g_toast_delete_timer = NULL;
    }
}
