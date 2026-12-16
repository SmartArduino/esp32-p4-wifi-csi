#ifndef CONFIRM_DIALOG_H
#define CONFIRM_DIALOG_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*confirm_dialog_cb_t)(void *user_data);

/**
 * @brief 同步显示确认对话框(LVGL 线程中调用)
 * @param title          标题文本
 * @param message        提示内容
 * @param confirm_text   确认按钮文本(如 "确定")
 * @param cancel_text    取消按钮文本(如 "取消")
 * @param on_confirm     确认回调(可为 NULL)
 * @param on_cancel      取消回调(可为 NULL)
 * @param user_data      透传给回调的用户数据
 */
void confirm_dialog_show(const char *title, const char *message,
                        const char *confirm_text, const char *cancel_text,
                        confirm_dialog_cb_t on_confirm, confirm_dialog_cb_t on_cancel,
                        void *user_data);

/**
 * @brief 隐藏当前显示的确认对话框(LVGL 线程中)
 */
void confirm_dialog_hide(void);

/**
 * @brief 异步显示确认对话框(线程安全,可在 FreeRTOS 任务中调用)
 *        字符串参数会在内部 strdup 拷贝,调用者无需保留其生命周期。
 */
void confirm_dialog_show_async(const char *title, const char *message,
                               const char *confirm_text, const char *cancel_text,
                               confirm_dialog_cb_t on_confirm, confirm_dialog_cb_t on_cancel,
                               void *user_data);

/**
 * @brief 异步隐藏确认对话框(线程安全)
 */
void confirm_dialog_hide_async(void);

#ifdef __cplusplus
}
#endif

#endif
