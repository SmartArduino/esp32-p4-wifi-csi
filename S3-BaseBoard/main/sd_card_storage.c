#include "sd_card_storage.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

#include "board_config.h"

#define SD_CARD_STORAGE_HOST_SLOT          SDMMC_HOST_SLOT_0
#define SD_CARD_STORAGE_BUS_WIDTH          4
#define SD_CARD_STORAGE_MAX_FILES          5
#define SD_CARD_STORAGE_ALLOCATION_UNIT    (16 * 1024)
#define SD_CARD_STORAGE_MAX_FILE_INDEX     999999U

static const char *TAG = "sd_card_storage";

static sdmmc_card_t *s_sd_card = NULL;
static bool s_sd_mounted = false;

/**
 * @brief 检查给定路径是否已经存在。
 *
 * @param[in] path 待检查路径
 *
 * @return `true` 表示存在，`false` 表示不存在或检查失败
 */
static bool sd_card_storage_path_exists(const char *path)
{
    struct stat st = {0};

    if (path == NULL) {
        return false;
    }

    return stat(path, &st) == 0;
}

/**
 * @brief 确保 SD 卡上的目标目录存在。
 *
 * 当前目录层级通常较浅，直接按完整路径创建一次即可满足日志文件场景。
 *
 * @param[in] directory 目标目录
 *
 * @return
 *      - ESP_OK: 目录已存在或创建成功
 *      - ESP_ERR_INVALID_ARG: 输入为空
 *      - ESP_FAIL: 目录创建失败
 */
static esp_err_t sd_card_storage_ensure_directory(const char *directory)
{
    if (directory == NULL || directory[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    if (sd_card_storage_path_exists(directory)) {
        return ESP_OK;
    }

    if (mkdir(directory, 0775) != 0) {
        ESP_LOGE(TAG, "mkdir failed: dir=%s", directory);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 生成指定编号对应的 CSV 完整路径。
 *
 * @param[in] directory 目标目录
 * @param[in] prefix 文件名前缀
 * @param[in] index 文件编号
 * @param[out] out_path 输出缓冲区
 * @param[in] out_path_size 输出缓冲区大小
 *
 * @return
 *      - ESP_OK: 路径生成成功
 *      - ESP_ERR_INVALID_ARG: 参数无效
 *      - ESP_ERR_INVALID_SIZE: 输出缓冲区不足
 */
static esp_err_t sd_card_storage_build_csv_path(const char *directory,
                                                const char *prefix,
                                                uint32_t index,
                                                char *out_path,
                                                size_t out_path_size)
{
    int written = 0;

    if (directory == NULL || prefix == NULL || out_path == NULL || out_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    written = snprintf(out_path, out_path_size, "%s/%s_%04" PRIu32 ".csv", directory, prefix, index);
    if (written < 0 || (size_t)written >= out_path_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

esp_err_t sd_card_storage_mount_filesystem(void)
{
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = SD_CARD_STORAGE_FORMAT_IF_MOUNT_FAILED,
        .max_files = SD_CARD_STORAGE_MAX_FILES,
        .allocation_unit_size = SD_CARD_STORAGE_ALLOCATION_UNIT,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();

    if (s_sd_mounted) {
        return ESP_OK;
    }

    host.slot = SD_CARD_STORAGE_HOST_SLOT;
    host.max_freq_khz = SD_CARD_STORAGE_MAX_FREQ_KHZ;
    slot_config.width = SD_CARD_STORAGE_BUS_WIDTH;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    if (mount_config.format_if_mount_failed) {
        ESP_LOGW(TAG, "sdcard mount will auto-format FAT if mount fails");
    }

    ESP_LOGI(TAG, "sdcard target max frequency: %" PRIu32 " kHz", (uint32_t)host.max_freq_khz);

#ifdef CONFIG_SOC_SDMMC_USE_GPIO_MATRIX
    slot_config.clk = S3_SD_CLK_IO;
    slot_config.cmd = S3_SD_CMD_IO;
    slot_config.d0 = S3_SD_D0_IO;
    slot_config.d1 = S3_SD_D1_IO;
    slot_config.d2 = S3_SD_D2_IO;
    slot_config.d3 = S3_SD_D3_IO;
#endif

    ESP_LOGI(TAG, "mount sdcard: slot=%d clk=%d cmd=%d d0=%d d1=%d d2=%d d3=%d",
             host.slot, S3_SD_CLK_IO, S3_SD_CMD_IO, S3_SD_D0_IO, S3_SD_D1_IO, S3_SD_D2_IO, S3_SD_D3_IO);

    esp_err_t ret = esp_vfs_fat_sdmmc_mount(SD_CARD_STORAGE_MOUNT_POINT, &host, &slot_config, &mount_config, &s_sd_card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "sdcard mount failed: %s", esp_err_to_name(ret));
        s_sd_card = NULL;
        return ret;
    }

    s_sd_mounted = true;
    ESP_LOGI(TAG, "sdcard filesystem mounted: %s", SD_CARD_STORAGE_MOUNT_POINT);
    sdmmc_card_print_info(stdout, s_sd_card);
    /* Listing files must work on an empty card before the first capture. */
    return ESP_OK;
}

esp_err_t sd_card_storage_mount(void)
{
    esp_err_t ret=sd_card_storage_mount_filesystem();
    if (ret!=ESP_OK) return ret;
    return sd_card_storage_ensure_directory(SD_CARD_STORAGE_DEFAULT_DIRECTORY);
}

esp_err_t sd_card_storage_unmount(void)
{
    if (!s_sd_mounted) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(esp_vfs_fat_sdcard_unmount(SD_CARD_STORAGE_MOUNT_POINT, s_sd_card),
                        TAG, "sdcard unmount failed");

    s_sd_card = NULL;
    s_sd_mounted = false;
    ESP_LOGI(TAG, "sdcard filesystem unmounted");
    return ESP_OK;
}

bool sd_card_storage_is_mounted(void)
{
    return s_sd_mounted;
}

esp_err_t sd_card_storage_create_incremental_csv(const char *directory,
                                                 const char *prefix,
                                                 uint32_t start_index,
                                                 FILE **out_file,
                                                 char *out_path,
                                                 size_t out_path_size)
{
    const char *target_directory = directory ? directory : SD_CARD_STORAGE_DEFAULT_DIRECTORY;
    char candidate_path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};

    if (prefix == NULL || prefix[0] == '\0' || out_file == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_sd_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    *out_file = NULL;

    ESP_RETURN_ON_ERROR(sd_card_storage_ensure_directory(target_directory), TAG, "ensure dir failed");

    for (uint32_t index = start_index; index <= SD_CARD_STORAGE_MAX_FILE_INDEX; ++index) {
        ESP_RETURN_ON_ERROR(sd_card_storage_build_csv_path(target_directory,
                                                           prefix,
                                                           index,
                                                           candidate_path,
                                                           sizeof(candidate_path)),
                            TAG, "build csv path failed");

        if (sd_card_storage_path_exists(candidate_path)) {
            continue;
        }

        FILE *file = fopen(candidate_path, "w");
        if (file == NULL) {
            ESP_LOGE(TAG, "open csv failed: path=%s", candidate_path);
            return ESP_FAIL;
        }

        if (out_path != NULL && out_path_size > 0) {
            size_t candidate_len = strnlen(candidate_path, sizeof(candidate_path));
            if (candidate_len + 1 > out_path_size) {
                fclose(file);
                return ESP_ERR_INVALID_SIZE;
            }
            memcpy(out_path, candidate_path, candidate_len + 1);
        }

        *out_file = file;
        ESP_LOGI(TAG, "csv created: path=%s index=%" PRIu32, candidate_path, index);
        return ESP_OK;
    }

    ESP_LOGW(TAG, "no available incremental csv name: dir=%s prefix=%s start=%" PRIu32,
             target_directory, prefix, start_index);
    return ESP_ERR_NOT_FOUND;
}
