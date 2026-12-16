#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SD_CARD_STORAGE_MOUNT_POINT        "/sdcard"
#define SD_CARD_STORAGE_DEFAULT_DIRECTORY  "/sdcard/logs"
#define SD_CARD_STORAGE_MAX_PATH_LEN       128
#define SD_CARD_STORAGE_MAX_FREQ_KHZ       40000U

/**
 * @brief SD 卡挂载失败时是否自动尝试格式化并重试。
 *
 * 仅适合独占日志卡的场景。若文件系统损坏但卡本身可正常识别，
 * `esp_vfs_fat_sdmmc_mount()` 会按该开关尝试格式化后重新挂载。
 * 启用后如果卡里有旧数据，格式化会清空 FAT 文件系统内容。
 */
#define SD_CARD_STORAGE_FORMAT_IF_MOUNT_FAILED  false

/**
 * @brief 挂载 SD 卡并注册 FAT 文件系统。
 *
 * 当前实现使用 ESP32-S3 的 SDMMC 4-bit 模式，并根据板级引脚映射
 * 配置 CLK/CMD/D0~D3。若已经挂载，则直接返回 `ESP_OK`。如果卡可被
 * 识别但 FAT 文件系统挂载失败，且启用了 `SD_CARD_STORAGE_FORMAT_IF_MOUNT_FAILED`，
 * 底层会尝试格式化后重挂载。
 *
 * @return
 *      - ESP_OK: 挂载成功或已处于挂载状态
 *      - 其他: SDMMC 初始化、卡识别或 FAT 挂载失败
 */
esp_err_t sd_card_storage_mount(void);

/* Mount only: SD browsing/clearing must not recreate capture directories. */
esp_err_t sd_card_storage_mount_filesystem(void);

/**
 * @brief 卸载 SD 卡文件系统。
 *
 * @return
 *      - ESP_OK: 卸载成功或当前未挂载
 *      - 其他: 卸载失败
 */
esp_err_t sd_card_storage_unmount(void);

/**
 * @brief 查询 SD 卡文件系统是否已挂载。
 *
 * @return `true` 表示已挂载，`false` 表示未挂载
 */
bool sd_card_storage_is_mounted(void);

/**
 * @brief 创建一个按递增编号命名的 CSV 文件。
 *
 * 文件名格式为 `<prefix>_<index>.csv`，其中 `index` 从 `start_index`
 * 开始递增，直到找到当前目录中尚未占用的编号。该接口会确保目标目录
 * 存在，并以写入模式打开文件。
 *
 * @param[in] directory 目标目录；传入 `NULL` 时使用默认目录
 * @param[in] prefix 文件名前缀，例如 `"sample"` 会生成 `sample_0001.csv`
 * @param[in] start_index 起始文件编号，建议从 1 开始
 * @param[out] out_file 创建成功后返回文件句柄，调用方负责 `fclose`
 * @param[out] out_path 创建成功后返回完整文件路径，可传 `NULL`
 * @param[in] out_path_size `out_path` 缓冲区大小；`out_path == NULL` 时可传 0
 *
 * @return
 *      - ESP_OK: 文件创建成功
 *      - ESP_ERR_INVALID_ARG: 参数无效
 *      - ESP_ERR_INVALID_STATE: SD 卡尚未挂载
 *      - ESP_ERR_NOT_FOUND: 在允许范围内未找到可用递增文件名
 *      - ESP_FAIL: 目录创建或文件打开失败
 */
esp_err_t sd_card_storage_create_incremental_csv(const char *directory,
                                                 const char *prefix,
                                                 uint32_t start_index,
                                                 FILE **out_file,
                                                 char *out_path,
                                                 size_t out_path_size);

#ifdef __cplusplus
}
#endif
