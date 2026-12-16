#ifndef SNTP_SYNC_H
#define SNTP_SYNC_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 SNTP 时间同步(不阻塞,仅配置服务器与回调)
 */
void sntp_sync_init(void);

/**
 * @brief 时间是否已同步
 */
bool sntp_sync_is_time_synced(void);

/**
 * @brief 启动一次同步(阻塞当前任务直到完成或超时,应在独立任务中调用)
 */
void sntp_sync_start_sync(void);

/**
 * @brief 获取格式化时间字符串 "YYYY/MM/DD HH:MM"
 */
void sntp_sync_get_time_string(char *buf, size_t buf_size);

#ifdef __cplusplus
}
#endif

#endif /* SNTP_SYNC_H */
