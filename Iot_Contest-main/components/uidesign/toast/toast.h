#ifndef TOAST_H
#define TOAST_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

/**
 * @brief Toast 提示类型
 */
typedef enum {
    TOAST_TYPE_INFO,      /**< 信息提示 */
    TOAST_TYPE_SUCCESS,   /**< 成功提示 */
    TOAST_TYPE_WARNING,   /**< 警告提示 */
    TOAST_TYPE_ERROR      /**< 错误提示 */
} toast_type_t;

/**
 * @brief 显示 Toast 提示
 * 
 * @param message 提示消息内容
 * @param type 提示类型
 * @param duration 显示持续时间（毫秒），0 表示自动消失（默认 2 秒）
 */
void toast_show(const char *message, toast_type_t type, uint32_t duration);

/**
 * @brief 显示 Toast 提示（手动控制显示和隐藏）
 * 
 * @param message 提示消息内容
 * @param type 提示类型
 * @note 显示后需要调用 toast_hide() 来隐藏
 */
void toast_show_manual(const char *message, toast_type_t type);

/**
 * @brief 显示信息提示
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_info(const char *message, uint32_t duration);

/**
 * @brief 显示信息提示（手动控制显示和隐藏）
 * 
 * @param message 提示消息内容
 * @note 显示后需要调用 toast_hide() 来隐藏
 */
void toast_info_manual(const char *message);

/**
 * @brief 显示成功提示
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_success(const char *message, uint32_t duration);

/**
 * @brief 显示成功提示（手动控制显示和隐藏）
 * 
 * @param message 提示消息内容
 * @note 显示后需要调用 toast_hide() 来隐藏
 */
void toast_success_manual(const char *message);

/**
 * @brief 显示警告提示
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_warning(const char *message, uint32_t duration);

/**
 * @brief 显示警告提示（手动控制显示和隐藏）
 * 
 * @param message 提示消息内容
 * @note 显示后需要调用 toast_hide() 来隐藏
 */
void toast_warning_manual(const char *message);

/**
 * @brief 显示错误提示
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_error(const char *message, uint32_t duration);

/**
 * @brief 显示错误提示（手动控制显示和隐藏）
 * 
 * @param message 提示消息内容
 * @note 显示后需要调用 toast_hide() 来隐藏
 */
void toast_error_manual(const char *message);

/**
 * @brief 隐藏当前显示的 Toast
 */
void toast_hide(void);

/**
 * @brief 异步显示 Toast 提示（适用于 FreeRTOS 任务中调用）
 * 
 * @param message 提示消息内容
 * @param type 提示类型
 * @param duration 显示持续时间（毫秒），0 表示自动消失（默认 2 秒）
 */
void toast_show_async(const char *message, toast_type_t type, uint32_t duration);

/**
 * @brief 异步显示成功提示（适用于 FreeRTOS 任务中调用）
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_success_async(const char *message, uint32_t duration);

/**
 * @brief 异步显示警告提示（适用于 FreeRTOS 任务中调用）
 *
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_warning_async(const char *message, uint32_t duration);

/**
 * @brief 异步显示错误提示（适用于 FreeRTOS 任务中调用）
 * 
 * @param message 提示消息内容
 * @param duration 显示持续时间（毫秒）
 */
void toast_error_async(const char *message, uint32_t duration);

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif /* TOAST_H */
