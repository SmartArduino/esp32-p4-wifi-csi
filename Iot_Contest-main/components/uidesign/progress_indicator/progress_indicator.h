#ifndef PROGRESS_INDICATOR_H
#define PROGRESS_INDICATOR_H

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 进度检查回调:返回 true 表示已完成
 * 该回调在 LVGL 定时器线程中调用,不可在其中做耗时操作
 */
typedef bool (*progress_check_cb_t)(void);

typedef struct {
    lv_obj_t *container;
    lv_obj_t *label;            /* 顶部状态文字,如 "Connecting to WiFi..." */
    lv_obj_t *arc;
    lv_obj_t *percent_label;    /* 弧中央百分比,如 "45%" */
    lv_timer_t *timer;
    progress_check_cb_t check_callback;
    uint32_t timeout_ms;
    uint32_t check_interval_ms;
    uint32_t start_time;
    int32_t angle;          /* 每个实例独立,不再用 static 共享 */
    bool result;
    bool is_completed;
} progress_indicator_t;

/**
 * @brief 创建并显示一个旋转进度环(线程不安全,必须在 LVGL 任务中调用)
 * @param parent      父对象(通常为 lv_scr_act())
 * @param text        提示文本,如 "正在连接WiFi..."
 * @param check_cb    周期性检查的回调,返回 true 表示完成
 * @param timeout_ms  超时时间,超时后自动销毁(并返回 false)
 * @param check_interval_ms 轮询间隔
 */
progress_indicator_t *progress_indicator_create(lv_obj_t *parent, const char *text,
                                                progress_check_cb_t check_cb,
                                                uint32_t timeout_ms, uint32_t check_interval_ms);

/**
 * @brief 更新提示文本
 */
void progress_indicator_set_text(progress_indicator_t *indicator, const char *text);

/**
 * @brief 主动完成(成功/失败),完成后会自动销毁
 * @param success 成功则把弧线变绿并显示 "完成",失败变红并显示 "失败"
 */
void progress_indicator_complete(progress_indicator_t *indicator, bool success);

/**
 * @brief 销毁并释放资源(若已完成会先做一次淡出)
 */
void progress_indicator_destroy(progress_indicator_t *indicator);

/**
 * @brief 异步显示一个旋转进度环(线程安全,可在 FreeRTOS 任务中调用)
 *
 * 内部通过 bsp_display_lock 加锁后调度一个 LVGL 定时器,在定时器回调中
 * 实际创建并显示 UI。check_cb/timeout/check_interval 含义同 create。
 */
void progress_indicator_show_async(const char *text,
                                   progress_check_cb_t check_cb,
                                   uint32_t timeout_ms,
                                   uint32_t check_interval_ms);

/**
 * @brief 异步隐藏当前正在显示的进度环(线程安全)
 */
void progress_indicator_hide_async(void);

/**
 * @brief 异步完成进度环(线程安全),显示成功/失败视觉反馈后自动销毁
 * @param success true=绿色"Completed", false=红色"Failed"
 */
void progress_indicator_complete_async(bool success);

/**
 * @brief 异步更新当前进度环的提示文本(线程安全)
 */
void progress_indicator_set_text_async(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* PROGRESS_INDICATOR_H */
