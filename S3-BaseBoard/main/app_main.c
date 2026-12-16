#include "esp_app_desc.h"
#include "sd_file_service.h"
#include <stdbool.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "hal/i2c_types.h"
#include "nvs_flash.h"
#include "rom/ets_sys.h"

#include "ad9508.h"
#include "board_config.h"
#include "cJSON.h"
#include "csi_push.h"
#include "csi_spi_protocol.h"
#include "host_config.h"
#include "host_protocol_service.h"
#include "sd_card_storage.h"
#include "spi_link.h"
#include "usb_cdc_host_link.h"

#ifndef PROJECT_VER
#define PROJECT_VER "unknown"
#endif

#define S3_SPI_HOST               SPI2_HOST//SPI 主机
#define S3_I2C_PORT               I2C_NUM_0//I2C 端口
#define S3_SPI_CLOCK_HZ           (40 * 1000 * 1000)//SPI 时钟频率
#define S3_SPI_RESPONSE_GAP_US    200//SPI 响应间隔
#define S3_SPI_CS_SETUP_US        5//SPI CS 设置时间
#define S3_SPI_CS_HOLD_US         5//SPI CS 保持时间
#define S3_SPI_ZERO_RESPONSE_RETRY_COUNT  2//SPI 响应重试次数
#define S3_SPI_ZERO_RESPONSE_RETRY_DELAY_US  1000//SPI 响应重试延迟时间
#define S3_POLL_INTERVAL_MS       20//轮询间隔时间
#define S3_MAX_FRAME_READ_PER_DEV 20//最大每设备读取帧数
#define S3_MAX_BURST_FRAME_READ_PER_DEV S3_MAX_FRAME_READ_PER_DEV//最大每设备读取帧数
#define S3_RECEIVER_APPLY_TIMEOUT_MS  5000//接收申请超时时间
#define S3_RECEIVER_APPLY_FIRST_POLL_DELAY_MS  800//接收申请首次轮询延迟时间
#define S3_RECEIVER_APPLY_POLL_MS     50//接收申请轮询间隔

/**
 * @brief 实验日志开关。
 *
 * 高负载联调时，逐帧 `ESP_LOGI` 本身就会显著影响 S3 侧排空速度。
 * 因此把高频日志单独拆成编译期开关，便于快速切换“低干扰压测”和
 * “详细观察单帧内容”两种模式。
 */
#define S3_FRAME_READ_LOG_ENABLE  0
#define S3_POLL_ROUND_LOG_ENABLE  0
#define S3_PD_VALID_MIN_MV        8000//最小有效电压
#define S3_PD_VALID_MAX_MV        16000//最大有效电压
#define S3_PD_WAIT_RETRY_MS       1000//PD 读取重试时间
#define S3_C5_BOOTSTRAP_RETRY_COUNT     3//C5 引导重试次数
#define S3_C5_BOOTSTRAP_RETRY_DELAY_MS  20//C5 引导重试延迟时间
#define S3_SD_BATCH_FRAME_COUNT   32//SD 批次帧数
#define S3_SD_STAGE_BUFFER_SIZE   16384//SD 缓冲区大小
#define S3_SD_QUEUE_DEPTH         16//SD 队列深度
#define S3_SD_CSV_LINE_MAX_LEN    (256 + CSI_SPI_MAX_CSI_DATA_LEN * 2)
#define S3_STORAGE_TASK_STACK_WORDS 4096//存储任务栈大小
#define S3_SD_FLUSH_INTERVAL_MS   1000//SD 刷新间隔时间
#define S3_STORAGE_QUEUE_WAIT_MS  10//存储队列等待时间
#define S3_SD_ENABLE_FSYNC        1//SD 使使能同步
#define S3_HOST_FILE_CHUNK_MAX_DATA_SIZE 3000//主机文件块最大数据大小
#define S3_HOST_FILE_CHUNK_HEADER_SIZE   12//主机文件块头大小
#define S3_HOST_FILE_CHUNK_FLAG_EOF      (1U << 0)//主机文件块 EOF 标志位
#define S3_CAPTURE_ID_MAX_LEN            80//捕获ID最大长度

typedef struct {
    adc_oneshot_unit_handle_t unit;
    adc_cali_handle_t cali;
    adc_channel_t channel;
    bool calibrated;
} pd_adc_ctx_t;//PD ADC 上下文

typedef struct {
    uint8_t slot_id;
    uint64_t board_uid;
    bool online;
    bool fake_source;
    bool capture_control_supported;
    bool capture_enabled;
    uint16_t queue_depth;
    uint16_t max_frame_size;
    uint32_t features;
    uint32_t session_id;
    uint32_t poll_count;
    uint32_t read_count;
    uint32_t timeout_count;
    uint32_t crc_error_count;
    uint32_t retained_frames;
    uint32_t retained_bytes;
    uint32_t dropped_frames;
    uint32_t oldest_retained_frame_id;
    uint16_t oldest_retained_frame_len;
    uint32_t newest_retained_frame_id;
    uint16_t newest_retained_frame_len;
    uint32_t oldest_tx_seq;
    uint32_t last_consumed_frame_id;
    uint32_t max_retained_frames;
    uint32_t max_retained_bytes;
    uint8_t receiver_state;
    bool receiver_configured;
    uint32_t active_config_version;
    uint32_t pending_config_version;
    uint32_t receiver_config_error_count;
    uint32_t signal_window_start_ms;
    uint32_t signal_sample_count;
    int64_t signal_rssi_sum;
    int8_t signal_rssi_min;
    int8_t signal_rssi_max;
    int64_t signal_noise_sum;
    int8_t signal_noise_min;
    int8_t signal_noise_max;
    int8_t signal_last_rssi;
    int8_t signal_last_noise_floor;
    uint8_t signal_last_rate;
    uint8_t signal_last_channel;
    uint32_t signal_last_frame_id;
} c5_device_state_t;//C5 设备状态

typedef struct {
    uint32_t frames_read;
    uint32_t first_frame_id;
    uint32_t last_frame_id;
    uint32_t next_frame_id;
    uint16_t remaining_frames;
} c5_burst_read_result_t;//C5 批量读取结果结构体

typedef struct {
    uint8_t slot_id;
    uint64_t board_uid;
    uint32_t collector_uptime_ms;
    csi_spi_frame_hdr_t frame_header;
    uint8_t csi_data[CSI_SPI_MAX_CSI_DATA_LEN];
} storage_csi_frame_item_t;//存储 CSI 帧项结构体

static const char *TAG = "s3_collector";
static const char *S3_SD_CSV_HEADER =
    "slot_id,board_uid,session_id,frame_id,tx_seq,local_timestamp_us,collector_uptime_ms,"
    "rssi,noise_floor,channel,csi_data_len,is_fake,source_mac,csi_hex\n";
static spi_device_handle_t s_spi = NULL;
static i2c_master_bus_handle_t s_i2c_bus = NULL;
static ad9508_dev_t s_ad9508 = {0};
static c5_device_state_t s_devices[S3_C5_DEVICE_COUNT];
static pd_adc_ctx_t s_pd_adc = {0};
static uint16_t s_spi_seq = 1;
static spi_link_master_t s_spi_link = {0};
static FILE *s_sd_csv_file = NULL;
static char s_sd_csv_path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};
static char s_sd_capture_id[S3_CAPTURE_ID_MAX_LEN] = {0};
static char s_sd_stage_buffer[S3_SD_STAGE_BUFFER_SIZE] = {0};
static size_t s_sd_stage_len = 0;
static uint32_t s_sd_stage_frames = 0;
static TickType_t s_sd_last_flush_tick = 0;
static SemaphoreHandle_t s_collector_mutex = NULL;
static SemaphoreHandle_t s_collector_spi_mutex = NULL;
static SemaphoreHandle_t s_storage_file_mutex = NULL;
static QueueHandle_t s_storage_csv_queue = NULL;
static StaticQueue_t s_storage_csv_queue_buffer;
static uint8_t s_storage_csv_queue_storage[S3_SD_QUEUE_DEPTH * sizeof(storage_csi_frame_item_t)];
static StackType_t s_storage_task_stack[S3_STORAGE_TASK_STACK_WORDS];
static StaticTask_t s_storage_task_buffer;
static TaskHandle_t s_storage_task_handle = NULL;
static storage_csi_frame_item_t s_storage_enqueue_item = {0};
static csi_spi_frame_hdr_t s_burst_frame_headers[S3_MAX_BURST_FRAME_READ_PER_DEV];
static const uint8_t *s_burst_frame_payloads[S3_MAX_BURST_FRAME_READ_PER_DEV];
static size_t s_burst_frame_lens[S3_MAX_BURST_FRAME_READ_PER_DEV];
static uint32_t s_sd_queue_dropped_lines = 0;
static volatile bool s_storage_finalizing = false;
static bool s_host_capture_control_ready = false;
static char s_host_last_error[96] = "";
static char s_host_last_event[96] = "booting";

static esp_err_t storage_flush_staged_csv(void);
static esp_err_t storage_finalize_and_unmount(void);
static esp_err_t storage_prepare_sdcard_backend(void);
static esp_err_t storage_open_new_capture_csv(void);
static esp_err_t storage_close_capture_csv(void);
static void storage_generate_capture_id(char *buffer, size_t buffer_size);
static esp_err_t storage_build_capture_meta_path(const char *csv_path, char *meta_path, size_t meta_path_size);
static esp_err_t storage_write_capture_meta(const char *csv_path, const char *capture_id);
static bool storage_read_capture_id_from_meta(const char *csv_path, char *capture_id, size_t capture_id_size);
static bool storage_capture_csv_is_active(void);
static void storage_copy_csv_status(char *path,
                                    size_t path_size,
                                    char *name,
                                    size_t name_size,
                                    bool *active);
static void storage_stage_csi_frame(const c5_device_state_t *device,
                                    const csi_spi_frame_hdr_t *frame_header,
                                    const uint8_t *frame_payload,
                                    size_t frame_payload_len);
static void storage_flush_if_due(void);
static esp_err_t storage_write_csi_frame_item(const storage_csi_frame_item_t *item);
static void app_shutdown_handler(void);
static void collector_lock(void);
static void collector_unlock(void);
static void collector_spi_lock(void);
static void collector_spi_unlock(void);
static void collector_reset_device_state(c5_device_state_t *device);
static void collector_record_capture_signal_sample(c5_device_state_t *device,
                                                   const csi_spi_frame_hdr_t *frame_header);
static void collector_reset_capture_signal_window(c5_device_state_t *device, uint32_t now_ms);
static void collector_apply_config_locked(const host_config_t *config);
static uint64_t app_get_board_uid(void);
static esp_err_t app_json_appendf(char **cursor, size_t *remaining, const char *format, ...);
static void app_format_board_uid_hex(uint64_t board_uid, char *buffer, size_t buffer_size);
static esp_err_t app_append_slot_runtime_status_json(char **cursor, size_t *remaining,
                                                     const c5_device_state_t *device);
static esp_err_t app_append_slot_capture_status_json(char **cursor, size_t *remaining,
                                                     const c5_device_state_t *device,
                                                     uint32_t now_ms);
static esp_err_t app_build_device_info_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_runtime_status_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_capture_status_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_config_json(char *buffer, size_t buffer_size);
static esp_err_t app_set_config_json(const uint8_t *payload, size_t payload_len,
                                     char *buffer, size_t buffer_size);
static esp_err_t app_save_config_json(char *buffer, size_t buffer_size);
static esp_err_t app_build_capture_file_list_json(char *buffer, size_t buffer_size);
static esp_err_t app_read_capture_file_chunk(const uint8_t *payload,
                                             size_t payload_len,
                                             uint8_t *buffer,
                                             size_t buffer_size,
                                             size_t *out_payload_len);
static esp_err_t app_delete_capture_files_json(const uint8_t *payload,
                                               size_t payload_len,
                                               char *buffer,
                                               size_t buffer_size);
static esp_err_t collector_set_capture_session_enabled_all(bool enabled);
static esp_err_t app_set_capture_enabled_from_host(bool enabled);
static esp_err_t app_apply_receiver_config_from_host(char *buffer, size_t buffer_size);
static void app_apply_usb_push_state_locked(bool enabled);
static void storage_csv_writer_task(void *arg);

/**
 * @brief 判断一份 `GET_STATUS` 负载是否通过基础合理性校验。
 *
 * 当前协议的状态负载没有单独 CRC，因此这里至少过滤掉明显不可能的
 * 组合，避免主机把损坏状态直接当成读帧参数使用。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] status 最新状态负载
 *
 * @return `true` 表示状态负载通过基础校验
 */
static bool c5_status_payload_is_sane(uint8_t device_id, const csi_spi_status_payload_t *status)
{
    const c5_device_state_t *device = &s_devices[device_id];
    uint32_t queue_depth = device->queue_depth;
    uint32_t max_frame_size = device->max_frame_size;
    uint32_t min_frame_size = CSI_SPI_FRAME_OVERHEAD_BYTES;

    if (status == NULL) {
        return false;
    }

    if (queue_depth > 0 && status->retained_frames > queue_depth) {
        return false;
    }

    if (max_frame_size == 0) {
        max_frame_size = CSI_SPI_MAX_FRAME_SIZE;
    }

    if (status->retained_frames == 0) {
        return status->retained_bytes == 0
               && status->oldest_retained_frame_id == 0
               && status->oldest_retained_frame_len == 0
               && status->newest_retained_frame_id == 0
               && status->newest_retained_frame_len == 0;
    }

    if (status->oldest_retained_frame_id == 0 || status->newest_retained_frame_id == 0) {
        return false;
    }

    if (status->oldest_retained_frame_id > status->newest_retained_frame_id) {
        return false;
    }

    if (status->oldest_retained_frame_len < min_frame_size || status->oldest_retained_frame_len > max_frame_size) {
        return false;
    }

    if (status->newest_retained_frame_len < min_frame_size || status->newest_retained_frame_len > max_frame_size) {
        return false;
    }

    if (status->retained_bytes < status->oldest_retained_frame_len
            || status->retained_bytes < status->newest_retained_frame_len) {
        return false;
    }

    if (status->retained_bytes > status->retained_frames * max_frame_size) {
        return false;
    }

    return true;
}

/**
 * @brief 记录 C5 状态轮询中的实验观测值。
 *
 * 这里重点观察两类信息：
 * - 从机累计丢弃未确认帧计数是否增长
 * - 从机 retention window 占用是否不断逼近上限
 *
 * 当提高 SPI 时钟或降低 CSI 产帧频率后，如果这些指标明显改善，
 * 基本就能说明问题主要来自“主机排空速度/从机处理裕量”不足，而不是
 * 纯粹的物理层噪声。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] status 最新状态负载
 */
static void c5_record_status_observation(uint8_t device_id, const csi_spi_status_payload_t *status)
{
    c5_device_state_t *device = &s_devices[device_id];

    if (status == NULL) {
        return;
    }

    if (status->dropped_frames != device->dropped_frames) {
        uint32_t dropped_delta = 0;
        bool counter_reset = status->dropped_frames < device->dropped_frames;

        if (!counter_reset) {
            dropped_delta = status->dropped_frames - device->dropped_frames;
        } else {
            ESP_LOGI(TAG, "[C5-%u] dropped_frames counter reset: old=%" PRIu32 " new=%" PRIu32,
                     device_id, device->dropped_frames, status->dropped_frames);
        }

        if (!counter_reset) {
            ESP_LOGW(TAG,
                     "[C5-%u] dropped_frames increased: total=%" PRIu32 " delta=%" PRIu32
                     " retained_frames=%" PRIu32 " retained_bytes=%" PRIu32
                     " oldest_frame=%" PRIu32 " oldest_len=%u newest_frame=%" PRIu32 " newest_len=%u",
                     device_id,
                     status->dropped_frames,
                     dropped_delta,
                     status->retained_frames,
                     status->retained_bytes,
                     status->oldest_retained_frame_id,
                     status->oldest_retained_frame_len,
                     status->newest_retained_frame_id,
                     status->newest_retained_frame_len);
        }

        device->dropped_frames = status->dropped_frames;
    }

    if (status->retained_frames > device->max_retained_frames) {
        device->max_retained_frames = status->retained_frames;
        ESP_LOGI(TAG,
                 "[C5-%u] retained_frames watermark=%" PRIu32 " retained_bytes=%" PRIu32
                 " dropped=%" PRIu32,
                 device_id,
                 device->max_retained_frames,
                 status->retained_bytes,
                 status->dropped_frames);
    }

    if (status->retained_bytes > device->max_retained_bytes) {
        device->max_retained_bytes = status->retained_bytes;
        ESP_LOGI(TAG,
                 "[C5-%u] retained_bytes watermark=%" PRIu32 " retained_frames=%" PRIu32
                 " dropped=%" PRIu32,
                 device_id,
                 device->max_retained_bytes,
                 status->retained_frames,
                 status->dropped_frames);
    }
}

/**
 * @brief 将协议响应状态码转换为便于日志定位的字符串。
 *
 * 主机侧很多失败最终都会折叠为 `ESP_FAIL`，因此这里保留从机返回的
 * 原始状态语义，便于区分“链路收发失败”和“从机明确拒绝该请求”。
 *
 * @param[in] status 协议响应状态码
 *
 * @return 状态码对应的常量字符串
 */
static const char *c5_status_to_name(uint8_t status)
{
    switch ((csi_spi_status_t)status) {
    case CSI_SPI_STATUS_OK:
        return "OK";
    case CSI_SPI_STATUS_EMPTY:
        return "EMPTY";
    case CSI_SPI_STATUS_BAD_CMD:
        return "BAD_CMD";
    case CSI_SPI_STATUS_BAD_ARG:
        return "BAD_ARG";
    case CSI_SPI_STATUS_CRC_ERR:
        return "CRC_ERR";
    case CSI_SPI_STATUS_NOT_READY:
        return "NOT_READY";
    case CSI_SPI_STATUS_INTERNAL_ERR:
        return "INTERNAL_ERR";
    case CSI_SPI_STATUS_BAD_STATE:
        return "BAD_STATE";
    default:
        return "UNKNOWN";
    }
}

/**
 * @brief 输出协议响应头非法时的首部诊断信息。
 *
 * 当前 `c5_parse_response()` 仅返回 `ESP_FAIL`，无法直接区分是 magic、
 * CRC 还是 echoed_seq 失配。这里统一输出响应头关键字段和首部 hex，
 * 便于判断是链路噪声、片选时序过紧，还是主从事务相位错位。
 *
 * @param[in] command_name 当前命令名
 * @param[in] device_id 目标设备编号
 * @param[in] response 原始响应缓冲区
 * @param[in] response_len 响应缓冲区长度
 * @param[in] expected_seq 本次请求期望回显序号
 */
static void c5_log_invalid_response_debug(const char *command_name, uint8_t device_id,
                                          const void *response, size_t response_len,
                                          uint16_t expected_seq)
{
    const csi_spi_resp_hdr_t *header = (const csi_spi_resp_hdr_t *)response;
    size_t dump_len = response_len;
    uint16_t expected_crc = 0;

    if (response == NULL || response_len == 0) {
        ESP_LOGW(TAG, "[C5-%u] %s response is empty", device_id, command_name);
        return;
    }

    if (dump_len > sizeof(csi_spi_resp_hdr_t)) {
        dump_len = sizeof(csi_spi_resp_hdr_t);
    }

    if (response_len >= sizeof(csi_spi_resp_hdr_t)) {
        expected_crc = csi_spi_crc16_ccitt((const uint8_t *)response, offsetof(csi_spi_resp_hdr_t, crc16));
        ESP_LOGW(TAG,
                 "[C5-%u] %s invalid response: magic=0x%04x version=%u status=%u payload_len=%u "
                 "dev=%u flags=0x%02x echoed_seq=%u expected_seq=%u crc=0x%04x expected_crc=0x%04x",
                 device_id,
                 command_name,
                 header->magic,
                 header->version,
                 header->status,
                 header->payload_len,
                 header->device_id,
                 header->flags,
                 header->echoed_seq,
                 expected_seq,
                 header->crc16,
                 expected_crc);
    } else {
        ESP_LOGW(TAG, "[C5-%u] %s response too short: len=%u", device_id, command_name, (unsigned)response_len);
    }

    ESP_LOG_BUFFER_HEX_LEVEL(TAG, response, dump_len, ESP_LOG_WARN);
}

/**
 * @brief 初始化所有 C5 子板的片选引脚。
 *
 * 基板与 4 个 C5 模块共享一条 SPI 总线，因此片选必须全部配置为
 * 软件控制输出，并在初始化结束后默认拉高，避免上电阶段误选中设备。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t board_init_cs_pins(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    for (size_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        cfg.pin_bit_mask |= 1ULL << s3_c5_cs_pins[i];
    }

    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "gpio_config failed");

    for (size_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        ESP_RETURN_ON_ERROR(gpio_set_level(s3_c5_cs_pins[i], 1), TAG, "gpio_set_level failed");
    }

    return ESP_OK;
}

/**
 * @brief 初始化板载 3.3V 输出使能引脚。
 *
 * 该引脚控制基板向多个 C5 子板供电。默认先拉低，避免 SPI 和 ADC
 * 还未准备完成时目标板提前上电。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t board_init_power_control(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << S3_VOUT_EN_IO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "vout gpio_config failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(S3_VOUT_EN_IO, 0), TAG, "vout default low failed");
    return ESP_OK;
}

/**
 * @brief 控制 C5 子板电源输出。
 *
 * @param[in] enabled `true` 使能供电，`false` 关闭供电
 *
 * @return
 *      - ESP_OK: 设置成功
 *      - 其他: GPIO 设置失败
 */
static esp_err_t board_set_c5_power_enabled(bool enabled)
{
    return gpio_set_level(S3_VOUT_EN_IO, enabled ? 1 : 0);
}

/**
 * @brief 初始化用于检测 PD 输入电压的 ADC 单次采样通道。
 *
 * 该通道用于确认 Type-C/PD 输入是否达到预期电压。若芯片支持 ADC
 * 校准，则优先启用校准；否则退回到保守的线性估算，保证脚手架阶段
 * 仍可获得大致电压值。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: ADC 资源申请或配置失败
 */
static esp_err_t board_init_pd_voltage_adc(void)
{
    adc_unit_t unit_id = ADC_UNIT_1;
    adc_channel_t channel = ADC_CHANNEL_6; // GPIO7 on ESP32-S3

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = unit_id,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_pd_adc.unit), TAG, "adc new unit failed");

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_pd_adc.unit, channel, &chan_cfg), TAG, "adc channel config failed");

    s_pd_adc.channel = channel;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = unit_id,
        .chan = channel,
        .atten = chan_cfg.atten,
        .bitwidth = chan_cfg.bitwidth,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_pd_adc.cali) == ESP_OK) {
        s_pd_adc.calibrated = true;
    }
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = unit_id,
        .atten = chan_cfg.atten,
        .bitwidth = chan_cfg.bitwidth,
    };
    if (adc_cali_create_scheme_line_fitting(&cali_cfg, &s_pd_adc.cali) == ESP_OK) {
        s_pd_adc.calibrated = true;
    }
#endif

    return ESP_OK;
}

/**
 * @brief 初始化基板管理外设使用的 I2C 主机总线。
 *
 * 当前 AD9508 时钟分配器挂在该总线上，因此这里集中完成总线端口、
 * 引脚、时钟源和上拉配置。若后续增加其他板载 I2C 器件，也应优先
 * 复用这条总线而不是分散创建多份初始化逻辑。
 *
 * @return
 *      - ESP_OK: I2C 总线初始化成功
 *      - 其他: I2C 驱动创建失败
 */
static esp_err_t board_i2c_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = S3_I2C_PORT,
        .sda_io_num = S3_I2C_SDA_IO,
        .scl_io_num = S3_I2C_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = S3_I2C_GLITCH_IGNORE_CNT,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = true,
        .flags.allow_pd = false,
    };

    return i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
}

/**
 * @brief 扫描板级 I2C 总线并记录当前可探测到的设备地址。
 *
 * 该扫描用于 I2C 初始化后的联调确认，范围覆盖标准 7-bit I2C 可用
 * 地址区间。正常情况下，不存在的地址应返回 `ESP_ERR_NOT_FOUND`。
 * 若个别地址出现 `ESP_ERR_TIMEOUT` 等异常，则往往意味着总线拉高、
 * 电气连接或器件状态存在问题；这里保留错误日志，但继续完成后续
 * 地址扫描，避免单个地址异常直接中断整个启动流程。
 *
 * @return
 *      - ESP_OK: 扫描完成
 *      - ESP_ERR_INVALID_STATE: I2C 总线句柄尚未初始化
 */
static esp_err_t board_scan_i2c_bus(void)
{
    size_t found_count = 0;
    size_t error_count = 0;

    if (!s_i2c_bus) {
        return ESP_ERR_INVALID_STATE;
    }

    for (uint8_t addr = S3_I2C_SCAN_ADDR_MIN; addr <= S3_I2C_SCAN_ADDR_MAX; ++addr) {
        esp_err_t ret = i2c_master_probe(s_i2c_bus, addr, S3_I2C_PROBE_TIMEOUT_MS);

        if (ret == ESP_OK) {
            ++found_count;
            ESP_LOGI(TAG, "I2C device detected at 0x%02X", addr);
            continue;
        }

        if (ret != ESP_ERR_NOT_FOUND) {
            ++error_count;
            ESP_LOGW(TAG, "I2C scan probe error at 0x%02X: %s", addr, esp_err_to_name(ret));
        }
    }

    if (found_count == 0) {
        ESP_LOGW(TAG, "I2C scan completed, no devices detected");
    } else {
        ESP_LOGI(TAG, "I2C scan completed, found %u device(s)", (unsigned)found_count);
    }

    if (error_count > 0) {
        ESP_LOGW(TAG, "I2C scan completed with %u probe error(s), please check pull-ups and bus state",
                 (unsigned)error_count);
    }

    return ESP_OK;
}

/**
 * @brief 探测板级 I2C 总线上 AD9508 是否在线。
 *
 * 当前启动流程只关心 AD9508 是否存在，因此这里只探测目标器件的
 * 固定地址，而不枚举整条 I2C 总线。正常情况下，目标地址无响应时
 * 应返回 `ESP_ERR_NOT_FOUND`；若出现 `ESP_ERR_TIMEOUT` 等异常，则
 * 往往意味着总线拉高、电气连接或器件状态存在问题，因此这里直接
 * 记录错误并返回，避免误判为“器件不存在”。
 *
 * @param[out] ad9508_present `true` 表示目标地址已被探测到
 *
 * @return
 *      - ESP_OK: 探测完成
 *      - ESP_ERR_INVALID_ARG: 输出指针为空
 *      - 其他: I2C 总线探测过程中发生异常
 */
static esp_err_t board_probe_ad9508_presence(bool *ad9508_present)
{
    if (!ad9508_present) {
        return ESP_ERR_INVALID_ARG;
    }

    *ad9508_present = false;

    esp_err_t ret = i2c_master_probe(s_i2c_bus, S3_AD9508_I2C_ADDR, S3_I2C_PROBE_TIMEOUT_MS);
    if (ret == ESP_OK) {
        *ad9508_present = true;
        ESP_LOGI(TAG, "AD9508 detected at I2C address 0x%02X", S3_AD9508_I2C_ADDR);
        return ESP_OK;
    }

    if (ret == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "AD9508 not detected at I2C address 0x%02X", S3_AD9508_I2C_ADDR);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "AD9508 probe failed at 0x%02X: %s", S3_AD9508_I2C_ADDR, esp_err_to_name(ret));
    return ret;
}

/**
 * @brief 读取并换算当前 PD 输入电压。
 *
 * 原始 ADC 采样值先被换算为 ADC 引脚电压，再根据分压电阻比例还原为
 * 实际 VBUS 电压。调用方可用该结果判断供电是否满足多个子板同时运行。
 *
 * @param[out] vbus_mv 输出的 VBUS 电压，单位 mV
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_INVALID_ARG: 输出指针为空
 *      - 其他: ADC 读取或校准失败
 */
static esp_err_t board_read_pd_voltage_mv(uint32_t *vbus_mv)
{
    int raw = 0;
    int adc_mv = 0;

    if (!vbus_mv) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(adc_oneshot_read(s_pd_adc.unit, s_pd_adc.channel, &raw), TAG, "adc read failed");

    if (s_pd_adc.calibrated) {
        ESP_RETURN_ON_ERROR(adc_cali_raw_to_voltage(s_pd_adc.cali, raw, &adc_mv), TAG, "adc cali failed");
    } else {
        // Conservative fallback for scaffold stage when calibration is unavailable.
        adc_mv = raw * 3300 / 4095;
    }

    *vbus_mv = (uint32_t)adc_mv * S3_PD_DIVIDER_NUM / S3_PD_DIVIDER_DEN;
    return ESP_OK;
}

/**
 * @brief 等待 PD 输入电压进入允许的启动范围。
 *
 * 系统仅在 PD 输入电压处于 8V~16V 合法范围内时才继续执行后续板级
 * 初始化。若电压偏低，则周期性提示插入 PD 电源；若电压异常偏高，
 * 则持续报警并提示立即断电，避免在异常供电条件下继续初始化外设。
 *
 * @return `ESP_OK` 表示检测到合法 PD 电压，可继续启动
 */
static esp_err_t board_wait_for_valid_pd_voltage(void)
{
    TickType_t retry_ticks = pdMS_TO_TICKS(S3_PD_WAIT_RETRY_MS);

    while (true) {
        uint32_t pd_mv = 0;
        esp_err_t ret = ESP_OK;

        collector_lock();
        ret = board_read_pd_voltage_mv(&pd_mv);

        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "PD voltage read failed: %s, retry after %u ms",
                     esp_err_to_name(ret), (unsigned)S3_PD_WAIT_RETRY_MS);
            (void)snprintf(s_host_last_error,
                           sizeof(s_host_last_error),
                           "PD voltage read failed: %s",
                           esp_err_to_name(ret));
            (void)snprintf(s_host_last_event,
                           sizeof(s_host_last_event),
                           "waiting for valid PD voltage");
            collector_unlock();
        } else if (pd_mv < S3_PD_VALID_MIN_MV) {
            ESP_LOGW(TAG,
                     "PD input voltage is too low: %" PRIu32 " mV, please insert a PD power source",
                     pd_mv);
            (void)snprintf(s_host_last_error,
                           sizeof(s_host_last_error),
                           "PD voltage too low: %" PRIu32 " mV",
                           pd_mv);
            (void)snprintf(s_host_last_event,
                           sizeof(s_host_last_event),
                           "waiting for valid PD voltage");
            collector_unlock();
        } else if (pd_mv > S3_PD_VALID_MAX_MV) {
            ESP_LOGE(TAG,
                     "PD input voltage is too high: %" PRIu32 " mV, please power off the device immediately",
                     pd_mv);
            (void)snprintf(s_host_last_error,
                           sizeof(s_host_last_error),
                           "PD voltage too high: %" PRIu32 " mV",
                           pd_mv);
            (void)snprintf(s_host_last_event,
                           sizeof(s_host_last_event),
                           "waiting for valid PD voltage");
            collector_unlock();
        } else {
            ESP_LOGI(TAG, "PD input voltage is valid: %" PRIu32 " mV, continue system init", pd_mv);
            s_host_last_error[0] = '\0';
            (void)snprintf(s_host_last_event,
                           sizeof(s_host_last_event),
                           "PD voltage valid: %" PRIu32 " mV",
                           pd_mv);
            collector_unlock();
            return ESP_OK;
        }

        vTaskDelay(retry_ticks > 0 ? retry_ticks : 1);
    }
}

/**
 * @brief 初始化基板 SPI 主机和共享总线设备句柄。
 *
 * 这里将 4 个 C5 子板抽象为同一个 `spi_device_handle_t`，真正的片选
 * 由软件手动控制。这样可以简化轮询逻辑，并明确体现“共享总线、多片选”
 * 的硬件拓扑。
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: SPI 总线或设备注册失败
 */
static esp_err_t board_spi_init(void)
{
    ESP_RETURN_ON_ERROR(gpio_set_pull_mode(S3_SPI_MISO_IO, GPIO_PULLDOWN_ONLY), TAG, "miso pulldown failed");

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = S3_SPI_MOSI_IO,
        .miso_io_num = S3_SPI_MISO_IO,
        .sclk_io_num = S3_SPI_SCLK_IO,
        .quadwp_io_num = S3_SPI_WP_IO,
        .quadhd_io_num = S3_SPI_HD_IO,
        .max_transfer_sz = CSI_SPI_TRANSFER_CAPACITY,
    };

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = S3_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = -1, // CS is controlled manually to support 4 devices.
        .queue_size = 1,
    };

    ESP_RETURN_ON_ERROR(spi_bus_initialize(S3_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "spi_bus_initialize failed");
    ESP_RETURN_ON_ERROR(spi_bus_add_device(S3_SPI_HOST, &dev_cfg, &s_spi), TAG, "spi_bus_add_device failed");

    return ESP_OK;
}

/**
 * @brief 输出基板预留的 SDMMC 引脚映射。
 *
 * 当前主流程尚未启用 SD 卡，但在板级 bring-up 阶段打印这些信息有助于
 * 确认引脚资源是否与 SPI/控制信号冲突。
 */
static void board_log_sd_pins(void)
{
    ESP_LOGI(TAG, "SD 4-bit pins: clk=%d cmd=%d d0=%d d1=%d d2=%d d3=%d",
             S3_SD_CLK_IO, S3_SD_CMD_IO, S3_SD_D0_IO, S3_SD_D1_IO, S3_SD_D2_IO, S3_SD_D3_IO);
}

/**
 * @brief 扫描并初始化 AD9508 时钟分配器。
 *
 * 启动流程遵循“先探测 AD9508 目标地址，确认器件存在后再初始化模块”的
 * 原则。这样在器件未焊接、地址绑位不一致或总线尚未接通时，不会让
 * 整个系统因单个可选模块失败而中断启动。
 */
static void clock_distributor_init_if_present(void)
{
    bool ad9508_present = false;
    TickType_t delay_ticks = pdMS_TO_TICKS(S3_AD9508_STARTUP_DELAY_MS);
    esp_err_t ret;

    vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);

    ret = board_probe_ad9508_presence(&ad9508_present);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "skip AD9508 init because AD9508 probe failed: %s", esp_err_to_name(ret));
        return;
    }

    if (!ad9508_present) {
        ESP_LOGE(TAG, "AD9508 not detected at 0x%02X, skip clock distributor init", S3_AD9508_I2C_ADDR);
        return;
    }

    s_ad9508 = (ad9508_dev_t) {
        .i2c_bus = s_i2c_bus,
        .i2c_dev = NULL,
        .i2c_addr = S3_AD9508_I2C_ADDR,
        .scl_speed_hz = S3_I2C_FREQ_HZ,
        .xfer_timeout_ms = S3_AD9508_XFER_TIMEOUT_MS,
        .reset_gpio = S3_AD9508_RESET_IO,
        .sync_gpio = S3_AD9508_SYNC_IO,
    };

    ret = ad9508_init(&s_ad9508);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "AD9508 init failed at 0x%02X: %s", S3_AD9508_I2C_ADDR, esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "AD9508 clock distributor ready");
}

/**
 * @brief 选中指定的 C5 子板。
 *
 * 为避免多设备同时驱动 MISO，切换片选前会先将所有片选拉高，再单独拉低
 * 目标设备。
 *
 * @param[in] device_id 目标设备编号
 *
 * @return
 *      - ESP_OK: 片选切换成功
 *      - ESP_ERR_INVALID_ARG: 设备编号越界
 *      - 其他: GPIO 设置失败
 */
static esp_err_t c5_select_device(uint8_t device_id)
{
    if (device_id >= S3_C5_DEVICE_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    for (size_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        ESP_RETURN_ON_ERROR(gpio_set_level(s3_c5_cs_pins[i], 1), TAG, "cs high failed");
    }

    ESP_RETURN_ON_ERROR(gpio_set_level(s3_c5_cs_pins[device_id], 0), TAG, "cs low failed");
    if (S3_SPI_CS_SETUP_US > 0) {
        ets_delay_us(S3_SPI_CS_SETUP_US);
    }
    return ESP_OK;
}

/**
 * @brief 释放所有 C5 子板片选。
 *
 * @return
 *      - ESP_OK: 全部片选拉高成功
 *      - 其他: GPIO 设置失败
 */
static esp_err_t c5_deselect_all(void)
{
    for (size_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        ESP_RETURN_ON_ERROR(gpio_set_level(s3_c5_cs_pins[i], 1), TAG, "cs high failed");
    }

    return ESP_OK;
}

/**
 * @brief 执行一次同步 SPI 收发。
 *
 * 当前采集器采用最直接的 polling 方式，优先保证时序和调试可读性。
 * 等协议稳定后，如有吞吐需求，再考虑中断或队列化传输。
 *
 * @param[in] tx_data 发送缓冲区
 * @param[out] rx_data 接收缓冲区
 * @param[in] len 传输字节数
 *
 * @return SPI 传输结果
 */
static esp_err_t spi_transfer_bytes(const void *tx_data, void *rx_data, size_t len)
{
    spi_transaction_t trans = {
        .length = len * 8,
        .tx_buffer = tx_data,
        .rx_buffer = rx_data,
    };
    esp_err_t ret = spi_device_polling_transmit(s_spi, &trans);

    if (ret == ESP_OK && S3_SPI_CS_HOLD_US > 0) {
        ets_delay_us(S3_SPI_CS_HOLD_US);
    }

    return ret;
}

/**
 * @brief 适配 `spi_link` 主机模式的片选回调。
 *
 * @param[in] context 未使用
 * @param[in] device_id 目标设备编号
 *
 * @return 片选切换结果
 */
static esp_err_t c5_spi_client_select_device(void *context, uint8_t device_id)
{
    (void)context;
    return c5_select_device(device_id);
}

/**
 * @brief 适配 `spi_link` 主机模式的片选释放回调。
 *
 * @param[in] context 未使用
 *
 * @return 片选释放结果
 */
static esp_err_t c5_spi_client_deselect_all(void *context)
{
    (void)context;
    return c5_deselect_all();
}

/**
 * @brief 适配 `spi_link` 主机模式的 SPI 传输回调。
 *
 * @param[in] context 未使用
 * @param[in] tx_data 发送缓冲区
 * @param[out] rx_data 接收缓冲区
 * @param[in] len 传输字节数
 *
 * @return SPI 传输结果
 */
static esp_err_t c5_spi_client_transfer_bytes(void *context, const void *tx_data, void *rx_data, size_t len)
{
    (void)context;
    return spi_transfer_bytes(tx_data, rx_data, len);
}

/**
 * @brief 向指定 C5 发送一条命令，并通过第二个 SPI 事务取回应答。
 *
 * 标准 SPI slave 模式下，从设备无法在“收到当前命令”的同一个事务中
 * 立即生成对应响应，因此这里采用两步交互:
 * 1. 主机发送命令头
 * 2. 主机等待从设备准备好响应后，再发起一次空写读回响应内容
 *
 * @param[in] device_id 目标设备编号
 * @param[in] request 请求头
 * @param[out] response 响应缓冲区
 * @param[in] response_len 期望读取的响应长度
 *
 * @return
 *      - ESP_OK: 命令与响应事务均成功完成
 *      - 其他: SPI 或片选控制失败
 */
static esp_err_t c5_exchange_command_with_len(uint8_t device_id,
                                              const void *request,
                                              size_t request_len,
                                              void *response,
                                              size_t response_len)
{
    if (request == NULL || request_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    return spi_link_master_exchange(&s_spi_link, device_id,
                                    request, request_len,
                                    response, response_len);
}

/**
 * @brief 向指定 C5 发送一条无 payload 命令，并通过第二个 SPI 事务取回应答。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] request 请求头
 * @param[out] response 响应缓冲区
 * @param[in] response_len 期望读取的响应长度
 *
 * @return
 *      - ESP_OK: 命令与响应事务均成功完成
 *      - 其他: SPI 或片选控制失败
 */
static esp_err_t c5_exchange_command(uint8_t device_id, const csi_spi_req_hdr_t *request,
                                     void *response, size_t response_len)
{
    return c5_exchange_command_with_len(device_id, request, sizeof(*request), response, response_len);
}

static esp_err_t c5_exchange_command_with_payload_zero_retry(uint8_t device_id,
                                                             const char *op_name,
                                                             const void *request,
                                                             size_t request_len,
                                                             void *response,
                                                             size_t response_len);

/**
 * @brief 判断一帧响应头区域是否全部为 0。
 *
 * 目前残留故障主要表现为主机偶发读到“整段全 0”响应，这更像从机尚未
 * 准备好响应而非协议字段本身损坏。这里仅检查响应头覆盖范围即可，
 * 用来区分“真正拿到了一帧非零垃圾/旧响应”和“典型的全 0 瞬时空响应”。
 *
 * @param[in] response 原始响应缓冲区
 * @param[in] response_len 响应缓冲区长度
 *
 * @return
 *      - true: 响应头检查范围全部为 0
 *      - false: 检查范围内至少有一个字节非 0
 */
static bool c5_response_header_is_all_zero(const void *response, size_t response_len)
{
    const uint8_t *bytes = (const uint8_t *)response;
    size_t inspect_len = response_len;

    if (bytes == NULL || response_len == 0) {
        return true;
    }

    if (inspect_len > sizeof(csi_spi_resp_hdr_t)) {
        inspect_len = sizeof(csi_spi_resp_hdr_t);
    }

    for (size_t i = 0; i < inspect_len; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }

    return true;
}

/**
 * @brief 判断响应是否像“尚未准备好”的空占位头。
 *
 * 实测空响应并不总是严格全 0，偶尔会在 `device_id` 一类非关键字节上
 * 残留单个旧值。合法响应必须具备 `CSI_SPI_RESP_MAGIC`、协议版本、
 * echoed seq 和 CRC，因此这里把 magic/version/payload/seq/crc 均为空
 * 的头也视为可补读的占位响应，避免过早结束恢复流程。
 *
 * @param[in] response 原始响应缓冲区
 * @param[in] response_len 响应缓冲区长度
 *
 * @return `true` 表示可按空响应处理
 */
static bool c5_response_header_is_empty_placeholder(const void *response, size_t response_len)
{
    const csi_spi_resp_hdr_t *header = (const csi_spi_resp_hdr_t *)response;

    if (c5_response_header_is_all_zero(response, response_len)) {
        return true;
    }

    if (response == NULL || response_len < sizeof(*header)) {
        return true;
    }

    return header->magic == 0
           && header->version == 0
           && header->status == 0
           && header->payload_len == 0
           && header->echoed_seq == 0
           && header->session_id == 0
           && header->crc16 == 0;
}

/**
 * @brief 发送一条命令，并在检测到空占位响应头时做有限次补读。
 *
 * 两阶段 SPI 链路在高负载或相位恢复时，可能出现“从机响应尚未挂上，
 * 主机先读到占位数据”的瞬时情况。此时不能重新发送同一条请求，否则
 * 容易在 C5 仍处于 `SEND_RESPONSE` 相位时打入新请求；正确做法是延迟
 * 后只追加 dummy 事务补读响应。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] op_name 当前操作名称，仅用于日志
 * @param[in] request 请求头
 * @param[out] response 响应缓冲区
 * @param[in] response_len 期望读取的响应长度
 *
 * @return
 *      - ESP_OK: 事务完成，响应内容已写入 `response`
 *      - ESP_ERR_TIMEOUT: 已完成补读但响应仍是空占位头
 *      - 其他: SPI 事务失败
 */
static esp_err_t c5_exchange_command_with_zero_retry(uint8_t device_id, const char *op_name,
                                                     const csi_spi_req_hdr_t *request,
                                                     void *response, size_t response_len)
{
    return c5_exchange_command_with_payload_zero_retry(device_id,
                                                       op_name,
                                                       request,
                                                       sizeof(*request),
                                                       response,
                                                       response_len);
}

/**
 * @brief 发送一条可带 payload 的命令，并在空占位响应头时有限补读。
 *
 * 配置命令的请求长度不再等于 `sizeof(csi_spi_req_hdr_t)`，因此单独提供
 * 这个 helper，避免普通命令调用点都显式传长度。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] op_name 当前操作名称，仅用于日志
 * @param[in] request 请求缓冲区
 * @param[in] request_len 请求总长度
 * @param[out] response 响应缓冲区
 * @param[in] response_len 期望读取的响应长度
 *
 * @return
 *      - ESP_OK: 事务完成，响应内容已写入 `response`
 *      - ESP_ERR_TIMEOUT: 已完成补读但响应仍是空占位头
 *      - 其他: SPI 事务失败
 */
static esp_err_t c5_exchange_command_with_payload_zero_retry(uint8_t device_id,
                                                             const char *op_name,
                                                             const void *request,
                                                             size_t request_len,
                                                             void *response,
                                                             size_t response_len)
{
    esp_err_t ret;

    if (request == NULL || request_len == 0 || response == NULL || response_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(response, 0, response_len);
    ret = c5_exchange_command_with_len(device_id, request, request_len, response, response_len);
    if (ret != ESP_OK) {
        return ret;
    }

    if (!c5_response_header_is_empty_placeholder(response, response_len)) {
        return ESP_OK;
    }

    for (uint8_t attempt = 0; attempt < S3_SPI_ZERO_RESPONSE_RETRY_COUNT; ++attempt) {
        ESP_LOGW(TAG, "[C5-%u] %s empty response detected, fetch response retry %u/%u",
                 device_id,
                 op_name != NULL ? op_name : "SPI",
                 attempt + 1,
                 S3_SPI_ZERO_RESPONSE_RETRY_COUNT);
        if (S3_SPI_ZERO_RESPONSE_RETRY_DELAY_US > 0) {
            ets_delay_us(S3_SPI_ZERO_RESPONSE_RETRY_DELAY_US);
        }

        memset(response, 0, response_len);
        ret = spi_link_master_fetch_response(&s_spi_link, device_id, response, response_len);
        if (ret != ESP_OK) {
            return ret;
        }

        if (!c5_response_header_is_empty_placeholder(response, response_len)) {
            return ESP_OK;
        }
    }

    ESP_LOGW(TAG, "[C5-%u] %s response still empty after %u fetch retries",
             device_id,
             op_name != NULL ? op_name : "SPI",
             (unsigned)S3_SPI_ZERO_RESPONSE_RETRY_COUNT);
    return ESP_ERR_TIMEOUT;
}

/**
 * @brief 校验 C5 响应头，并返回 payload 指针。
 *
 * @param[in] response 原始响应缓冲区
 * @param[in] response_len 响应缓冲区长度
 * @param[in] expected_seq 期望回显的命令序号
 * @param[out] response_header 解析出的响应头
 * @param[out] payload 输出 payload 起始指针
 *
 * @param[in] device_id 目标设备编号
 *
 * @return
 *      - ESP_OK: 响应头合法
 *      - 其他: 响应格式错误
 */
static esp_err_t c5_parse_response(const void *response, size_t response_len, uint16_t expected_seq,
                                   csi_spi_resp_hdr_t *response_header, const uint8_t **payload)
{
    const csi_spi_resp_hdr_t *header = (const csi_spi_resp_hdr_t *)response;

    if (response == NULL || response_header == NULL || payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!csi_spi_validate_response(header, response_len)) {
        return ESP_FAIL;
    }

    if (header->echoed_seq != expected_seq) {
        return ESP_FAIL;
    }

    if (sizeof(*header) + header->payload_len > response_len) {
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(response_header, header, sizeof(*response_header));
    *payload = (const uint8_t *)response + sizeof(*header);
    return ESP_OK;
}

/**
 * @brief 输出 `GET_INFO` 失败时的原始响应诊断信息。
 *
 * 启动探测阶段最常见的问题是时序过紧、片选切换异常或总线模式不一致，
 * 这些问题最终都会表现为“响应头非法”。这里统一打印关键头字段、
 * 头 CRC 期望值以及首部字节转储，便于判断究竟是读到全 0、旧数据，
 * 还是从机返回了格式正确但状态异常的响应。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] response 原始响应缓冲区
 * @param[in] response_len 响应缓冲区长度
 * @param[in] expected_seq 当前请求期望的回显序号
 */
static void c5_log_get_info_response_debug(uint8_t device_id, const void *response, size_t response_len,
                                           uint16_t expected_seq)
{
    const csi_spi_resp_hdr_t *header = (const csi_spi_resp_hdr_t *)response;
    size_t dump_len = response_len;
    uint16_t expected_crc = 0;

    if (response == NULL || response_len == 0) {
        ESP_LOGW(TAG, "[C5-%u] GET_INFO response is empty", device_id);
        return;
    }

    if (dump_len > sizeof(csi_spi_resp_hdr_t)) {
        dump_len = sizeof(csi_spi_resp_hdr_t);
    }

    if (response_len >= sizeof(csi_spi_resp_hdr_t)) {
        expected_crc = csi_spi_crc16_ccitt((const uint8_t *)response, offsetof(csi_spi_resp_hdr_t, crc16));
        ESP_LOGW(TAG,
                 "[C5-%u] GET_INFO invalid response: magic=0x%04x version=%u status=%u payload_len=%u "
                 "dev=%u flags=0x%02x echoed_seq=%u expected_seq=%u crc=0x%04x expected_crc=0x%04x",
                 device_id,
                 header->magic,
                 header->version,
                 header->status,
                 header->payload_len,
                 header->device_id,
                 header->flags,
                 header->echoed_seq,
                 expected_seq,
                 header->crc16,
                 expected_crc);
    } else {
        ESP_LOGW(TAG, "[C5-%u] GET_INFO response too short: len=%u", device_id, (unsigned)response_len);
    }

    ESP_LOG_BUFFER_HEX_LEVEL(TAG, response, dump_len, ESP_LOG_WARN);
}

/**
 * @brief 校验一帧 C5 上传的 CSI 数据帧。
 *
 * 当前校验仅覆盖帧头字段一致性、头 CRC 和整帧 CRC32，足以支撑
 * 第一版 SPI 联调。更复杂的 CSI 业务解析仍可后续再增加。
 *
 * @param[in] frame_buffer 帧缓冲区
 * @param[in] frame_len 帧长度
 * @param[out] frame_header 输出解析后的帧头
 *
 * @return
 *      - ESP_OK: 帧校验通过
 *      - 其他: 帧格式或校验失败
 */
static esp_err_t c5_validate_frame_payload(const uint8_t *frame_buffer, size_t frame_len,
                                           csi_spi_frame_hdr_t *frame_header)
{
    const csi_spi_frame_hdr_t *header = (const csi_spi_frame_hdr_t *)frame_buffer;
    uint16_t expected_header_crc;
    uint32_t expected_payload_crc;
    uint32_t actual_payload_crc;

    if (frame_buffer == NULL || frame_header == NULL || frame_len < CSI_SPI_FRAME_OVERHEAD_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }

    if (header->magic != CSI_SPI_FRAME_MAGIC || header->version != CSI_SPI_PROTOCOL_VERSION) {
        return ESP_FAIL;
    }

    if (header->header_len != sizeof(csi_spi_frame_hdr_t) || header->total_len != frame_len) {
        return ESP_FAIL;
    }

    if (frame_len != sizeof(csi_spi_frame_hdr_t) + header->csi_data_len + CSI_SPI_FRAME_CRC_SIZE) {
        return ESP_FAIL;
    }

    expected_header_crc = csi_spi_crc16_ccitt(frame_buffer, offsetof(csi_spi_frame_hdr_t, header_crc16));
    if (expected_header_crc != header->header_crc16) {
        return ESP_FAIL;
    }

    memcpy(&actual_payload_crc, frame_buffer + frame_len - CSI_SPI_FRAME_CRC_SIZE, sizeof(actual_payload_crc));
    expected_payload_crc = csi_spi_crc32(frame_buffer, frame_len - CSI_SPI_FRAME_CRC_SIZE);
    if (actual_payload_crc != expected_payload_crc) {
        return ESP_FAIL;
    }

    memcpy(frame_header, header, sizeof(*frame_header));
    return ESP_OK;
}

/**
 * @brief 向指定 C5 发送 `GET_INFO`，读取其静态能力信息。
 *
 * @param[in] device_id 目标设备编号
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - 其他: SPI 访问或协议解析失败
 */
static esp_err_t c5_send_get_info(uint8_t device_id)
{
    struct {
        csi_spi_resp_hdr_t header;
        csi_spi_info_payload_t payload;
    } response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    const csi_spi_info_payload_t *info = NULL;
    csi_spi_req_hdr_t request = {0};
    esp_err_t ret = ESP_FAIL;
    TickType_t retry_delay_ticks = pdMS_TO_TICKS(S3_C5_BOOTSTRAP_RETRY_DELAY_MS);

    collector_lock();
    collector_reset_device_state(&s_devices[device_id]);
    collector_unlock();

    for (uint8_t attempt = 0; attempt < S3_C5_BOOTSTRAP_RETRY_COUNT; ++attempt) {
        memset(&response, 0, sizeof(response));
        memset(&parsed_header, 0, sizeof(parsed_header));
        payload = NULL;
        info = NULL;

        csi_spi_init_request(&request, CSI_SPI_CMD_GET_INFO, s_spi_seq++, 0, 0);
        ret = c5_exchange_command_with_zero_retry(device_id, "GET_INFO", &request,
                                                  &response, sizeof(response));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[C5-%u] GET_INFO transfer attempt %u/%u failed: %s",
                     device_id, attempt + 1, S3_C5_BOOTSTRAP_RETRY_COUNT, esp_err_to_name(ret));
            continue;
        }

        ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
        if (ret == ESP_OK && parsed_header.status == CSI_SPI_STATUS_OK && parsed_header.payload_len == sizeof(*info)) {
            info = (const csi_spi_info_payload_t *)payload;
            collector_lock();
            s_devices[device_id].online = true;
            s_devices[device_id].board_uid = info->board_uid;
            s_devices[device_id].fake_source = (info->source_mode == CSI_SPI_SOURCE_MODE_FAKE);
            s_devices[device_id].features = info->features;
            s_devices[device_id].capture_control_supported =
                (info->features & CSI_SPI_FEATURE_CAPTURE_CONTROL) != 0;
            s_devices[device_id].capture_enabled = !s_devices[device_id].capture_control_supported;
            s_devices[device_id].queue_depth = info->queue_depth;
            s_devices[device_id].max_frame_size = info->max_frame_size;
            s_devices[device_id].session_id = parsed_header.session_id;
            collector_unlock();
            return ESP_OK;
        }

        ESP_LOGW(TAG, "[C5-%u] GET_INFO response attempt %u/%u not ready", device_id,
                 attempt + 1, S3_C5_BOOTSTRAP_RETRY_COUNT);
        c5_log_get_info_response_debug(device_id, &response, sizeof(response), request.seq);
        if (attempt + 1 < S3_C5_BOOTSTRAP_RETRY_COUNT) {
            vTaskDelay(retry_delay_ticks > 0 ? retry_delay_ticks : 1);
        }
    }

    return ESP_FAIL;
}

/**
 * @brief 轮询指定 C5 子板的当前状态。
 *
 * 该状态帧会返回当前 retention window 的占用情况，以及最老/最新
 * 保留帧信息。当前 S3 仍采用“最老保留帧优先”策略，因此会优先围绕
 * `oldest_retained_frame_id` 发起 `READ_FRAME` 和 `ACK_FRAME`。
 *
 * @param[in] device_id 目标设备编号
 *
 * @return
 *      - ESP_OK: 状态轮询成功
 *      - ESP_ERR_NOT_FOUND: 目标设备当前未上线
 *      - 其他: SPI 访问失败
 */
static esp_err_t c5_poll_status(uint8_t device_id)
{
    struct {
        csi_spi_resp_hdr_t header;
        csi_spi_status_payload_t payload;
    } response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    const csi_spi_status_payload_t *status = NULL;
    csi_spi_req_hdr_t request = {0};
    esp_err_t ret;

    if (!s_devices[device_id].online) {
        return ESP_ERR_NOT_FOUND;
    }

    csi_spi_init_request(&request, CSI_SPI_CMD_GET_STATUS, s_spi_seq++, 0, 0);
    ret = c5_exchange_command_with_zero_retry(device_id, "GET_STATUS", &request,
                                              &response, sizeof(response));
    s_devices[device_id].poll_count++;

    if (ret != ESP_OK) {
        s_devices[device_id].timeout_count++;
        return ret;
    }

    ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
    if (ret != ESP_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] GET_STATUS parse failed: %s", device_id, esp_err_to_name(ret));
        c5_log_invalid_response_debug("GET_STATUS", device_id, &response, sizeof(response), request.seq);
        return ret;
    }

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] GET_STATUS rejected: status=%s(%u) retained_frames=%" PRIu32
                 " oldest_frame=%" PRIu32 " oldest_len=%u",
                 device_id,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status,
                 s_devices[device_id].retained_frames,
                 s_devices[device_id].oldest_retained_frame_id,
                 s_devices[device_id].oldest_retained_frame_len);
        return ESP_FAIL;
    }

    status = (const csi_spi_status_payload_t *)payload;
    if (parsed_header.payload_len != sizeof(*status) || !c5_status_payload_is_sane(device_id, status)) {
        ESP_LOGW(TAG,
                 "[C5-%u] GET_STATUS payload rejected: payload_len=%u retained_frames=%" PRIu32
                 " retained_bytes=%" PRIu32 " oldest_frame=%" PRIu32 " oldest_len=%u"
                 " newest_frame=%" PRIu32 " newest_len=%u",
                 device_id,
                 parsed_header.payload_len,
                 status->retained_frames,
                 status->retained_bytes,
                 status->oldest_retained_frame_id,
                 status->oldest_retained_frame_len,
                 status->newest_retained_frame_id,
                 status->newest_retained_frame_len);
        return ESP_FAIL;
    }

    collector_lock();
    c5_record_status_observation(device_id, status);
    s_devices[device_id].retained_frames = status->retained_frames;
    s_devices[device_id].retained_bytes = status->retained_bytes;
    s_devices[device_id].dropped_frames = status->dropped_frames;
    s_devices[device_id].oldest_retained_frame_id = status->oldest_retained_frame_id;
    s_devices[device_id].oldest_retained_frame_len = status->oldest_retained_frame_len;
    s_devices[device_id].newest_retained_frame_id = status->newest_retained_frame_id;
    s_devices[device_id].newest_retained_frame_len = status->newest_retained_frame_len;
    s_devices[device_id].oldest_tx_seq = status->oldest_tx_seq;
    s_devices[device_id].receiver_state = status->receiver_state;
    s_devices[device_id].receiver_configured = status->receiver_configured != 0;
    s_devices[device_id].active_config_version = status->active_config_version;
    s_devices[device_id].session_id = parsed_header.session_id;
    collector_unlock();
    return ESP_OK;
}

/**
 * @brief 发送一条 `ACK_FRAME`，通知 C5 可以出队指定帧。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] frame_id 已校验成功的帧 ID
 *
 * @return
 *      - ESP_OK: 确认成功
 *      - 其他: SPI 访问或协议解析失败
 */
static esp_err_t c5_ack_frame(uint8_t device_id, uint32_t frame_id)
{
    csi_spi_resp_hdr_t response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    csi_spi_req_hdr_t request = {0};
    esp_err_t ret;

    csi_spi_init_request(&request, CSI_SPI_CMD_ACK_FRAME, s_spi_seq++, frame_id, 0);
    ret = c5_exchange_command_with_zero_retry(device_id, "ACK_FRAME", &request,
                                              &response, sizeof(response));
    if (ret != ESP_OK) {
        return ret;
    }

    ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "[C5-%u] ACK_FRAME parse failed: frame=%" PRIu32 " err=%s",
                 device_id, frame_id, esp_err_to_name(ret));
        c5_log_invalid_response_debug("ACK_FRAME", device_id, &response, sizeof(response), request.seq);
        return ret;
    }

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        ESP_LOGW(TAG, "[C5-%u] ACK_FRAME rejected: frame=%" PRIu32 " status=%s(%u)",
                 device_id, frame_id, c5_status_to_name(parsed_header.status), parsed_header.status);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 发送 `ACK_FRAME_RANGE`，一次确认连续的一段帧。
 *
 * 批量读取路径会在整包内所有帧都校验通过后调用该接口。区间 ACK 可以
 * 把原本每帧一次的确认事务压缩为每个 burst 一次，降低 SPI 两阶段事务
 * 的固定开销。
 */
static esp_err_t c5_ack_frame_range(uint8_t device_id, uint32_t first_frame_id, uint32_t last_frame_id)
{
    csi_spi_resp_hdr_t response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    csi_spi_req_hdr_t request = {0};
    esp_err_t ret;

    if (first_frame_id == 0 || last_frame_id == 0 || first_frame_id > last_frame_id) {
        return ESP_ERR_INVALID_ARG;
    }

    csi_spi_init_request(&request, CSI_SPI_CMD_ACK_FRAME_RANGE, s_spi_seq++,
                         first_frame_id, last_frame_id);
    ret = c5_exchange_command_with_zero_retry(device_id, "ACK_FRAME_RANGE", &request,
                                              &response, sizeof(response));
    if (ret != ESP_OK) {
        return ret;
    }

    ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "[C5-%u] ACK_FRAME_RANGE parse failed: first=%" PRIu32 " last=%" PRIu32 " err=%s",
                 device_id, first_frame_id, last_frame_id, esp_err_to_name(ret));
        c5_log_invalid_response_debug("ACK_FRAME_RANGE", device_id, &response, sizeof(response), request.seq);
        return ret;
    }

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        ESP_LOGW(TAG, "[C5-%u] ACK_FRAME_RANGE rejected: first=%" PRIu32 " last=%" PRIu32
                 " status=%s(%u)",
                 device_id,
                 first_frame_id,
                 last_frame_id,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 向指定 C5 下发开始/停止采集命令。
 *
 * 当前命令主要用于解决“C5 已开始接收 CSI，但 S3 还未进入稳定轮询”
 * 的启动空档问题。支持该能力的 C5 默认启动时不会向 SPI 帧缓冲发布采样，
 * 需要在 bootstrap 完成后由 S3 显式下发 `START_CAPTURE`。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] enabled `true` 下发开始采集，`false` 下发停止采集
 *
 * @return
 *      - ESP_OK: 命令执行成功
 *      - ESP_ERR_NOT_SUPPORTED: 目标设备不支持该能力
 *      - ESP_ERR_NOT_FOUND: 目标设备当前未上线
 *      - 其他: SPI 访问或协议解析失败
 */
static esp_err_t c5_set_capture_enabled(uint8_t device_id, bool enabled)
{
    csi_spi_resp_hdr_t response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    csi_spi_req_hdr_t request = {0};
    csi_spi_cmd_t command = enabled ? CSI_SPI_CMD_START_CAPTURE : CSI_SPI_CMD_STOP_CAPTURE;
    const char *command_name = enabled ? "START_CAPTURE" : "STOP_CAPTURE";
    esp_err_t ret;
    TickType_t retry_delay_ticks = pdMS_TO_TICKS(S3_C5_BOOTSTRAP_RETRY_DELAY_MS);

    if (!s_devices[device_id].online) {
        return ESP_ERR_NOT_FOUND;
    }

    if (!s_devices[device_id].capture_control_supported) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    for (uint8_t attempt = 0; attempt < S3_C5_BOOTSTRAP_RETRY_COUNT; ++attempt) {
        csi_spi_init_request(&request, command, s_spi_seq++, 0, 0);
        ret = c5_exchange_command_with_zero_retry(device_id, command_name, &request,
                                                  &response, sizeof(response));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[C5-%u] %s transfer attempt %u/%u failed: %s",
                     device_id, command_name, attempt + 1, S3_C5_BOOTSTRAP_RETRY_COUNT,
                     esp_err_to_name(ret));
        } else {
            ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
            if (ret == ESP_OK && parsed_header.status == CSI_SPI_STATUS_OK) {
                collector_lock();
                s_devices[device_id].capture_enabled = enabled;
                s_devices[device_id].retained_frames = 0;
                s_devices[device_id].retained_bytes = 0;
                s_devices[device_id].oldest_retained_frame_id = 0;
                s_devices[device_id].oldest_retained_frame_len = 0;
                s_devices[device_id].newest_retained_frame_id = 0;
                s_devices[device_id].newest_retained_frame_len = 0;
                s_devices[device_id].oldest_tx_seq = 0;
                collector_unlock();
                return ESP_OK;
            }

            if (ret == ESP_OK) {
                ESP_LOGW(TAG, "[C5-%u] %s rejected: status=%s(%u)",
                         device_id, command_name,
                         c5_status_to_name(parsed_header.status), parsed_header.status);
                ret = ESP_FAIL;
            } else {
                ESP_LOGW(TAG, "[C5-%u] %s parse failed: %s",
                         device_id, command_name, esp_err_to_name(ret));
                c5_log_invalid_response_debug(command_name, device_id, &response, sizeof(response), request.seq);
            }
        }

        if (attempt + 1 < S3_C5_BOOTSTRAP_RETRY_COUNT) {
            vTaskDelay(retry_delay_ticks > 0 ? retry_delay_ticks : 1);
        }
    }

    return ret;
}

/**
 * @brief 向指定 C5 写入 pending Receiver 配置。
 *
 * 该命令只把配置写入 C5 RAM，不会立即重建 Wi-Fi/CSI 链路。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] receiver_config 待下发配置
 *
 * @return
 *      - ESP_OK: 写入成功
 *      - 其他: SPI 访问或 C5 拒绝
 */
static esp_err_t c5_set_receiver_config(uint8_t device_id,
                                        const csi_spi_receiver_config_payload_t *receiver_config)
{
    struct {
        csi_spi_req_hdr_t request;
        csi_spi_receiver_config_payload_t payload;
    } command = {0};
    struct {
        csi_spi_resp_hdr_t header;
        csi_spi_receiver_config_status_payload_t payload;
    } response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    esp_err_t ret;

    if (!s_devices[device_id].online || receiver_config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    command.payload = *receiver_config;
    csi_spi_finalize_receiver_config_payload(&command.payload);
    csi_spi_init_request_with_payload(&command.request,
                                      CSI_SPI_CMD_SET_RECEIVER_CONFIG,
                                      s_spi_seq++,
                                      0,
                                      0,
                                      sizeof(command.payload));

    ret = c5_exchange_command_with_payload_zero_retry(device_id,
                                                      "SET_RECEIVER_CONFIG",
                                                      &command,
                                                      sizeof(command),
                                                      &response,
                                                      sizeof(response));
    if (ret != ESP_OK) {
        return ret;
    }

    ret = c5_parse_response(&response, sizeof(response), command.request.seq, &parsed_header, &payload);
    if (ret != ESP_OK || parsed_header.payload_len != sizeof(response.payload)) {
        s_devices[device_id].crc_error_count++;
        c5_log_invalid_response_debug("SET_RECEIVER_CONFIG", device_id, &response, sizeof(response),
                                      command.request.seq);
        return ret == ESP_OK ? ESP_FAIL : ret;
    }

    memcpy(&response.payload, payload, sizeof(response.payload));
    collector_lock();
    s_devices[device_id].receiver_state = response.payload.receiver_state;
    s_devices[device_id].receiver_configured = response.payload.configured != 0;
    s_devices[device_id].active_config_version = response.payload.active_config_version;
    s_devices[device_id].pending_config_version = response.payload.pending_config_version;
    collector_unlock();

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        collector_lock();
        s_devices[device_id].receiver_config_error_count++;
        collector_unlock();
        ESP_LOGW(TAG, "[C5-%u] SET_RECEIVER_CONFIG rejected: status=%s(%u) state=%u",
                 device_id,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status,
                 response.payload.receiver_state);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 要求指定 C5 应用 pending Receiver 配置。
 */
static esp_err_t c5_apply_receiver_config(uint8_t device_id, uint32_t flags)
{
    csi_spi_req_hdr_t request = {0};
    struct {
        csi_spi_resp_hdr_t header;
        csi_spi_receiver_config_status_payload_t payload;
    } response = {0};
    csi_spi_resp_hdr_t parsed_header = {0};
    const uint8_t *payload = NULL;
    esp_err_t ret;

    if (!s_devices[device_id].online) {
        return ESP_ERR_NOT_FOUND;
    }

    csi_spi_init_request(&request, CSI_SPI_CMD_APPLY_RECEIVER_CONFIG, s_spi_seq++, flags, 0);
    ret = c5_exchange_command_with_zero_retry(device_id, "APPLY_RECEIVER_CONFIG", &request,
                                              &response, sizeof(response));
    if (ret != ESP_OK) {
        return ret;
    }

    ret = c5_parse_response(&response, sizeof(response), request.seq, &parsed_header, &payload);
    if (ret != ESP_OK || parsed_header.payload_len != sizeof(response.payload)) {
        s_devices[device_id].crc_error_count++;
        c5_log_invalid_response_debug("APPLY_RECEIVER_CONFIG", device_id, &response, sizeof(response), request.seq);
        return ret == ESP_OK ? ESP_FAIL : ret;
    }

    memcpy(&response.payload, payload, sizeof(response.payload));
    collector_lock();
    s_devices[device_id].receiver_state = response.payload.receiver_state;
    s_devices[device_id].receiver_configured = response.payload.configured != 0;
    s_devices[device_id].active_config_version = response.payload.active_config_version;
    s_devices[device_id].pending_config_version = response.payload.pending_config_version;
    collector_unlock();

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        collector_lock();
        s_devices[device_id].receiver_config_error_count++;
        collector_unlock();
        ESP_LOGW(TAG, "[C5-%u] APPLY_RECEIVER_CONFIG rejected: status=%s(%u) state=%u",
                 device_id,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status,
                 response.payload.receiver_state);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 判断指定槽位是否已经切换到目标 Receiver 配置。
 *
 * @param[in] device_id 目标设备编号
 * @param[in] expected_config_version 期望生效的配置版本
 *
 * @return `true` 表示目标配置已经成为 active config
 */
static bool c5_receiver_config_is_applied(uint8_t device_id, uint32_t expected_config_version)
{
    uint8_t state = s_devices[device_id].receiver_state;

    return s_devices[device_id].receiver_configured
           && s_devices[device_id].active_config_version == expected_config_version
           && (state == CSI_SPI_RECEIVER_STATE_CONFIGURED_IDLE
               || state == CSI_SPI_RECEIVER_STATE_CAPTURING);
}

/**
 * @brief 批量等待多个 C5 完成异步 Receiver 重配置。
 *
 * C5 的 `APPLY_RECEIVER_CONFIG` 响应只表示“已接收并开始后台应用”，
 * 不再表示 Wi-Fi/CSI 链路已经重建完成。这里支持先向多个 C5 下发
 * APPLY，再统一轮询所有待完成槽位。这样多个 C5 的 Wi-Fi/CSI 重建
 * 可以在各自芯片上并行进行，整机等待时间接近最慢的单个槽位。
 *
 * @param[in] apply_pending 哪些槽位已经成功受理 APPLY
 * @param[in] expected_config_version 期望生效的配置版本
 *
 * @return
 *      - ESP_OK: 所有目标配置均已生效
 *      - ESP_FAIL: 至少一个 C5 进入错误状态或超时未生效
 *      - 其他: 最近一次状态轮询错误
 */
static esp_err_t c5_wait_receiver_config_applied_all(const bool apply_pending[S3_C5_DEVICE_COUNT],
                                                     uint32_t expected_config_version)
{
    TickType_t start_tick = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(S3_RECEIVER_APPLY_TIMEOUT_MS);
    TickType_t first_poll_delay_ticks = pdMS_TO_TICKS(S3_RECEIVER_APPLY_FIRST_POLL_DELAY_MS);
    TickType_t poll_ticks = pdMS_TO_TICKS(S3_RECEIVER_APPLY_POLL_MS);
    bool waiting[S3_C5_DEVICE_COUNT] = {0};
    uint8_t waiting_count = 0;
    esp_err_t first_error = ESP_OK;
    esp_err_t last_error = ESP_OK;

    if (apply_pending == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (poll_ticks == 0) {
        poll_ticks = 1;
    }

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        waiting[i] = apply_pending[i];
        if (waiting[i]) {
            waiting_count++;
        }
    }

    if (waiting_count == 0) {
        return ESP_OK;
    }

    /*
     * APPLY 只表示 C5 已经受理重配置。Wi-Fi/ESP-NOW/CSI 重建期间，
     * C5 可能短时间无法稳定挂起 SPI slave 事务；过早轮询只会读到
     * 全 0 占位响应。先等待一个经验窗口，再批量用 GET_STATUS 确认
     * 所有目标槽位的最终状态。
     */
    if (first_poll_delay_ticks > 0) {
        vTaskDelay(first_poll_delay_ticks);
    }

    while ((xTaskGetTickCount() - start_tick) <= timeout_ticks && waiting_count > 0) {
        for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
            if (!waiting[i]) {
                continue;
            }

            esp_err_t ret = c5_poll_status(i);
            if (ret != ESP_OK) {
                last_error = ret;
                continue;
            }

            if (c5_receiver_config_is_applied(i, expected_config_version)) {
                waiting[i] = false;
                waiting_count--;
                ESP_LOGI(TAG, "[C5-%u] receiver config applied version=%" PRIu32,
                         i, expected_config_version);
                continue;
            }

            if (s_devices[i].receiver_state == CSI_SPI_RECEIVER_STATE_ERROR) {
                ESP_LOGW(TAG, "[C5-%u] receiver config apply entered ERROR, active_cfg=%" PRIu32
                         " expected=%" PRIu32,
                         i,
                         s_devices[i].active_config_version,
                         expected_config_version);
                waiting[i] = false;
                waiting_count--;
                if (first_error == ESP_OK) {
                    first_error = ESP_FAIL;
                }
            }
        }

        if (waiting_count > 0) {
            vTaskDelay(poll_ticks);
        }
    }

    if (waiting_count > 0) {
        for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
            if (!waiting[i]) {
                continue;
            }

            ESP_LOGW(TAG, "[C5-%u] receiver config apply timeout, state=%u active_cfg=%" PRIu32
                     " pending_cfg=%" PRIu32 " expected=%" PRIu32,
                     i,
                     s_devices[i].receiver_state,
                     s_devices[i].active_config_version,
                     s_devices[i].pending_config_version,
                     expected_config_version);
        }

        if (first_error == ESP_OK) {
            first_error = last_error != ESP_OK ? last_error : ESP_FAIL;
        }
    }

    return first_error;
}

/**
 * @brief 从指定 C5 子板读取当前“最老保留帧”并完成确认。
 *
 * 当前实现依然采用顺序消费，因此读取目标来自最近一次 `GET_STATUS`
 * 观察到的 `oldest_retained_frame_id/len`。底层协议已经允许未来切换到
 * “按任意保留 frame_id 读取”，这里只先保持主控侧策略简单稳定。
 *
 * @param[in] device_id 目标设备编号
 *
 * @return
 *      - ESP_OK: 读取并确认成功
 *      - ESP_ERR_NOT_FOUND: 目标设备当前未上线
 *      - 其他: SPI 访问、协议解析或校验失败
 */
static esp_err_t c5_read_one_frame(uint8_t device_id)
{
    static uint8_t response[CSI_SPI_TRANSFER_CAPACITY];
    csi_spi_resp_hdr_t parsed_header = {0};
    csi_spi_frame_hdr_t frame_header = {0};
    const uint8_t *payload = NULL;
    csi_spi_req_hdr_t request = {0};
    esp_err_t ret;

    if (!s_devices[device_id].online) {
        return ESP_ERR_NOT_FOUND;
    }

    if (s_devices[device_id].oldest_retained_frame_len == 0
            || (sizeof(csi_spi_resp_hdr_t) + s_devices[device_id].oldest_retained_frame_len) > sizeof(response)) {
        return ESP_ERR_INVALID_SIZE;
    }

    csi_spi_init_request(&request, CSI_SPI_CMD_READ_FRAME, s_spi_seq++,
                         s_devices[device_id].oldest_retained_frame_id,
                         s_devices[device_id].oldest_retained_frame_len);
    ret = c5_exchange_command_with_zero_retry(device_id, "READ_FRAME", &request,
                                              response,
                                              sizeof(csi_spi_resp_hdr_t) + s_devices[device_id].oldest_retained_frame_len);
    if (ret != ESP_OK) {
        s_devices[device_id].timeout_count++;
        return ret;
    }

    ret = c5_parse_response(response,
                            sizeof(csi_spi_resp_hdr_t) + s_devices[device_id].oldest_retained_frame_len,
                            request.seq, &parsed_header, &payload);
    if (ret != ESP_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] READ_FRAME parse failed: req_frame=%" PRIu32 " req_len=%u err=%s",
                 device_id,
                 s_devices[device_id].oldest_retained_frame_id,
                 s_devices[device_id].oldest_retained_frame_len,
                 esp_err_to_name(ret));
        c5_log_invalid_response_debug("READ_FRAME", device_id, response,
                                      sizeof(csi_spi_resp_hdr_t) + s_devices[device_id].oldest_retained_frame_len,
                                      request.seq);
        return ret;
    }

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] READ_FRAME rejected: req_frame=%" PRIu32 " req_len=%u status=%s(%u)",
                 device_id,
                 s_devices[device_id].oldest_retained_frame_id,
                 s_devices[device_id].oldest_retained_frame_len,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status);
        return ESP_FAIL;
    }

    ret = c5_validate_frame_payload(payload, parsed_header.payload_len, &frame_header);
    if (ret != ESP_OK) {
        s_devices[device_id].crc_error_count++;
        return ret;
    }

    ret = c5_ack_frame(device_id, frame_header.frame_id);
    if (ret != ESP_OK) {
        return ret;
    }

    c5_device_state_t device_snapshot = {0};

    collector_lock();
    s_devices[device_id].read_count++;
    s_devices[device_id].last_consumed_frame_id = frame_header.frame_id;
    collector_record_capture_signal_sample(&s_devices[device_id], &frame_header);
    device_snapshot = s_devices[device_id];
    collector_unlock();

    storage_stage_csi_frame(&device_snapshot, &frame_header, payload, parsed_header.payload_len);

    // 推流只携带 CSI 有效数据:跳过 csi_spi_frame_hdr_t,排除尾部 4 字节
    // frame_crc32。frame_header.csi_data_len 才是真正的 CSI 字节数。
    // 否则推流 payload 会是 hdr+data+crc32 拼接,头 45 字节重复且 CRC32
    // 也被喂给消费方做训练。
    if (frame_header.csi_data_len > 0 &&
        frame_header.csi_data_len <= CSI_SPI_MAX_CSI_DATA_LEN) {
        csi_push_try_enqueue((uint8_t)device_id,
                             &frame_header,
                             payload + sizeof(csi_spi_frame_hdr_t),
                             frame_header.csi_data_len);
    }

#if S3_FRAME_READ_LOG_ENABLE
    ESP_LOGI(TAG,
             "[C5-%u] frame=%" PRIu32 " len=%u tx_seq=%" PRIu32 " fake=%d rssi=%d channel=%u csi_len=%u",
             device_id,
             frame_header.frame_id,
             frame_header.total_len,
             frame_header.tx_seq,
             (frame_header.flags & CSI_SPI_FRAME_FLAG_FAKE_DATA) != 0,
             frame_header.rssi,
             frame_header.channel,
             frame_header.csi_data_len);
#endif
    return ESP_OK;
}

/**
 * @brief 批量读取指定 C5 的一段连续保留帧。
 *
 * 本函数只在设备通过 `GET_INFO.features` 声明 `CSI_SPI_FEATURE_BURST_READ`
 * 后使用。C5 会在单个 `READ_FRAMES_BURST` 响应中尽量塞入多帧，S3 先
 * 完成整包所有帧的格式和 CRC 校验，再用一次 `ACK_FRAME_RANGE` 确认
 * 这段连续帧，最后写入 CSV staging buffer。
 */
static esp_err_t c5_read_frames_burst(uint8_t device_id, uint32_t start_frame_id,
                                      uint32_t max_frames, c5_burst_read_result_t *result)
{
    static uint8_t response[CSI_SPI_TRANSFER_CAPACITY];
    csi_spi_resp_hdr_t parsed_header = {0};
    csi_spi_req_hdr_t request = {0};
    const uint8_t *payload = NULL;
    const csi_spi_burst_payload_hdr_t *burst_header = NULL;
    const uint8_t *cursor = NULL;
    const uint8_t *payload_end = NULL;
    uint32_t expected_frame_id = 0;
    esp_err_t ret;

    if (result == NULL || max_frames == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(result, 0, sizeof(*result));

    if (!s_devices[device_id].online) {
        return ESP_ERR_NOT_FOUND;
    }

    if ((s_devices[device_id].features & CSI_SPI_FEATURE_BURST_READ) == 0U) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (max_frames > S3_MAX_BURST_FRAME_READ_PER_DEV) {
        max_frames = S3_MAX_BURST_FRAME_READ_PER_DEV;
    }

    csi_spi_init_request(&request, CSI_SPI_CMD_READ_FRAMES_BURST, s_spi_seq++,
                         start_frame_id, max_frames);
    ret = c5_exchange_command_with_zero_retry(device_id, "READ_FRAMES_BURST", &request,
                                              response, sizeof(response));
    if (ret != ESP_OK) {
        s_devices[device_id].timeout_count++;
        return ret;
    }

    ret = c5_parse_response(response, sizeof(response), request.seq, &parsed_header, &payload);
    if (ret != ESP_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] READ_FRAMES_BURST parse failed: start=%" PRIu32 " max=%" PRIu32 " err=%s",
                 device_id, start_frame_id, max_frames, esp_err_to_name(ret));
        c5_log_invalid_response_debug("READ_FRAMES_BURST", device_id, response, sizeof(response), request.seq);
        return ret;
    }

    if (parsed_header.status == CSI_SPI_STATUS_EMPTY) {
        return ESP_ERR_NOT_FOUND;
    }

    if (parsed_header.status != CSI_SPI_STATUS_OK) {
        s_devices[device_id].crc_error_count++;
        ESP_LOGW(TAG, "[C5-%u] READ_FRAMES_BURST rejected: start=%" PRIu32 " max=%" PRIu32
                 " status=%s(%u)",
                 device_id,
                 start_frame_id,
                 max_frames,
                 c5_status_to_name(parsed_header.status),
                 parsed_header.status);
        return ESP_FAIL;
    }

    if (parsed_header.payload_len < sizeof(*burst_header)) {
        s_devices[device_id].crc_error_count++;
        return ESP_ERR_INVALID_SIZE;
    }

    burst_header = (const csi_spi_burst_payload_hdr_t *)payload;
    if (burst_header->frame_count == 0
            || burst_header->frame_count > max_frames
            || burst_header->frame_count > S3_MAX_BURST_FRAME_READ_PER_DEV
            || sizeof(*burst_header) + burst_header->payload_bytes != parsed_header.payload_len) {
        s_devices[device_id].crc_error_count++;
        return ESP_ERR_INVALID_SIZE;
    }

    cursor = payload + sizeof(*burst_header);
    payload_end = payload + parsed_header.payload_len;
    expected_frame_id = burst_header->first_frame_id;
    for (uint16_t index = 0; index < burst_header->frame_count; ++index) {
        csi_spi_burst_frame_desc_t descriptor = {0};

        if ((size_t)(payload_end - cursor) < sizeof(descriptor)) {
            s_devices[device_id].crc_error_count++;
            return ESP_ERR_INVALID_SIZE;
        }

        memcpy(&descriptor, cursor, sizeof(descriptor));
        cursor += sizeof(descriptor);

        if (descriptor.frame_id != expected_frame_id
                || descriptor.frame_len < CSI_SPI_FRAME_OVERHEAD_BYTES
                || (size_t)(payload_end - cursor) < descriptor.frame_len) {
            s_devices[device_id].crc_error_count++;
            return ESP_ERR_INVALID_SIZE;
        }

        ret = c5_validate_frame_payload(cursor, descriptor.frame_len, &s_burst_frame_headers[index]);
        if (ret != ESP_OK || s_burst_frame_headers[index].frame_id != descriptor.frame_id) {
            s_devices[device_id].crc_error_count++;
            return ret != ESP_OK ? ret : ESP_FAIL;
        }

        s_burst_frame_payloads[index] = cursor;
        s_burst_frame_lens[index] = descriptor.frame_len;
        cursor += descriptor.frame_len;
        expected_frame_id++;
    }

    if (cursor != payload_end || burst_header->last_frame_id != expected_frame_id - 1U) {
        s_devices[device_id].crc_error_count++;
        return ESP_ERR_INVALID_SIZE;
    }

    ret = c5_ack_frame_range(device_id, burst_header->first_frame_id, burst_header->last_frame_id);
    if (ret != ESP_OK) {
        return ret;
    }

    for (uint16_t index = 0; index < burst_header->frame_count; ++index) {
        c5_device_state_t device_snapshot = {0};

        collector_lock();
        s_devices[device_id].read_count++;
        s_devices[device_id].last_consumed_frame_id = s_burst_frame_headers[index].frame_id;
        collector_record_capture_signal_sample(&s_devices[device_id], &s_burst_frame_headers[index]);
        device_snapshot = s_devices[device_id];
        collector_unlock();

        storage_stage_csi_frame(&device_snapshot, &s_burst_frame_headers[index],
                                s_burst_frame_payloads[index], s_burst_frame_lens[index]);

        // burst 路径补齐推流:与 c5_read_one_frame 保持一致,确保所有进
        // 入系统的 CSI 帧都能在 usb_push_enabled 时通过 host_link 推送。
        // payload 同样是"完整 SPI 帧":跳过 csi_spi_frame_hdr_t 后才是
        // 真正的 csi_data,长度用 frame_header.csi_data_len。
        if (s_burst_frame_headers[index].csi_data_len > 0 &&
            s_burst_frame_headers[index].csi_data_len <= CSI_SPI_MAX_CSI_DATA_LEN) {
            csi_push_try_enqueue((uint8_t)device_id,
                                 &s_burst_frame_headers[index],
                                 s_burst_frame_payloads[index] + sizeof(csi_spi_frame_hdr_t),
                                 s_burst_frame_headers[index].csi_data_len);
        }
    }

    result->frames_read = burst_header->frame_count;
    result->first_frame_id = burst_header->first_frame_id;
    result->last_frame_id = burst_header->last_frame_id;
    result->next_frame_id = burst_header->next_frame_id;
    result->remaining_frames = burst_header->remaining_frames;
    return ESP_OK;
}

/**
 * @brief 上电后依次探测所有 C5 子板。
 *
 * 该步骤会初始化每个设备的软件状态，并记录首次探测结果，
 * 方便后续轮询时直接跳过离线设备。
 */
static void collector_bootstrap_devices(void)
{
    host_config_t config = {0};

    host_config_get(&config);
    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        s_devices[i].slot_id = i;
        if (!host_config_slot_enabled(&config, i)) {
            collector_reset_device_state(&s_devices[i]);
            ESP_LOGI(TAG, "[C5-%u] bootstrap skipped by slot_enable_mask=0x%08" PRIx32,
                     i, config.slot_enable_mask);
            continue;
        }

        esp_err_t ret = c5_send_get_info(i);
        if (ret == ESP_OK && s_devices[i].online) {
            ESP_LOGI(TAG, "[C5-%u] bootstrap ok board_uid=0x%012" PRIx64, i, s_devices[i].board_uid);
            for (uint8_t j = 0; j < i; ++j) {
                if (s_devices[j].online && s_devices[j].board_uid == s_devices[i].board_uid) {
                    ESP_LOGW(TAG,
                             "[C5-%u] board_uid duplicates C5-%u: 0x%012" PRIx64
                             ", check C5 Wi-Fi STA MAC or configured MAC",
                             i,
                             j,
                             s_devices[i].board_uid);
                }
            }
        } else if (ret == ESP_OK) {
            ESP_LOGI(TAG, "[C5-%u] no device detected", i);
        } else {
            ESP_LOGW(TAG, "[C5-%u] bootstrap failed: %s", i, esp_err_to_name(ret));
        }
    }
}

/**
 * @brief 为所有在线设备统一下发开始/停止采集命令。
 *
 * 若某个设备不支持显式采集控制，则保留兼容路径：默认认为它已经在
 * 自主采集，不把这类设备当成失败。
 *
 * @param[in] enabled `true` 开始采集，`false` 停止采集
 *
 * @return
 *      - ESP_OK: 所有在线设备均已完成处理，或仅遇到兼容性的“不支持”
 *      - 其他: 至少一个在线设备在下发过程中返回失败
 */
static esp_err_t collector_set_capture_enabled_all(bool enabled)
{
    const char *action_name = enabled ? "start capture" : "stop capture";
    host_config_t config = {0};
    esp_err_t first_error = ESP_OK;

    host_config_get(&config);
    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        esp_err_t ret;

        if (!host_config_slot_enabled(&config, i)) {
            continue;
        }

        if (!s_devices[i].online) {
            continue;
        }

        ret = c5_set_capture_enabled(i, enabled);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "[C5-%u] %s ok", i, action_name);
            continue;
        }

        if (ret == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGI(TAG, "[C5-%u] %s unsupported, keep legacy always-on behavior", i, action_name);
            if (enabled) {
                collector_lock();
                s_devices[i].capture_enabled = true;
                collector_unlock();
            }
            continue;
        }

        ESP_LOGW(TAG, "[C5-%u] %s failed: %s", i, action_name, esp_err_to_name(ret));
        if (first_error == ESP_OK) {
            first_error = ret;
        }
    }

    return first_error;
}

/**
 * @brief 查询是否仍有任一槽位处于采集使能态。
 *
 * 该状态用于决定 `STOP_CAPTURE` 后是否可以关闭当前 CSV。若存在不支持
 * 显式停止的旧设备，采集仍会被视为运行中，文件保持打开以避免丢数据。
 *
 * @return `true` 表示至少一个槽位仍处于采集使能态
 */
static bool collector_any_capture_enabled(void)
{
    bool any_enabled = false;

    collector_lock();
    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        if (s_devices[i].capture_enabled) {
            any_enabled = true;
            break;
        }
    }
    collector_unlock();

    return any_enabled;
}

/**
 * @brief 设置采集会话状态，并同步维护 S3 端 CSV 文件生命周期。
 *
 * 从停止态开始采集时会先创建新的 CSV 文件，再向在线 C5 下发
 * `START_CAPTURE`；重复开始保持幂等，继续使用当前已打开的 CSV。
 * 停止采集后若所有槽位都已停止，则刷盘并关闭当前 CSV，让下一次开始
 * 采集自然滚动到新的文件编号。若兼容旧设备导致状态显示为采集中但
 * 当前没有打开的 CSV，则下一次开始请求会补开新的落盘文件。
 *
 * @param[in] enabled `true` 开始采集，`false` 停止采集
 *
 * @return
 *      - ESP_OK: 会话状态和 CSV 生命周期处理成功
 *      - 其他: CSV 创建/关闭或 C5 启停命令失败
 */
static esp_err_t collector_set_capture_session_enabled_all(bool enabled)
{
    esp_err_t ret = ESP_OK;

    if (enabled) {
        if (!collector_any_capture_enabled() || !storage_capture_csv_is_active()) {
            ret = storage_open_new_capture_csv();
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "start capture aborted because csv create failed: %s", esp_err_to_name(ret));
                return ret;
            }
        }

        ret = collector_set_capture_enabled_all(true);
        if (!collector_any_capture_enabled()) {
            (void)storage_close_capture_csv();
        }
        return ret;
    }

    ret = collector_set_capture_enabled_all(false);
    ESP_LOGI(TAG, "capture stop sync finished, checking active capture state");
    bool any_enabled = collector_any_capture_enabled();
    ESP_LOGI(TAG, "capture stop sync state: any_enabled=%u", any_enabled ? 1U : 0U);
    if (!any_enabled) {
        ESP_LOGI(TAG, "capture stop sync closing current csv if present");
        esp_err_t close_ret = storage_close_capture_csv();
        if (close_ret != ESP_OK && ret == ESP_OK) {
            ret = close_ret;
        }
        ESP_LOGI(TAG, "capture stop sync close completed: %s", esp_err_to_name(close_ret));
    }

    return ret;
}

/**
 * @brief 将当前 S3 RAM 中的 Receiver 配置下发并应用到所有在线 C5。
 *
 * 该流程会先确保采集停止，然后分三段执行：
 * 1. 给所有在线槽位下发 `SET_RECEIVER_CONFIG`
 * 2. 给所有 SET 成功的槽位下发 `APPLY_RECEIVER_CONFIG`
 * 3. 统一等待所有 APPLY 成功受理的槽位进入目标配置版本
 *
 * 这样多个 C5 的 Wi-Fi/CSI 重建可以并行重叠，避免把每块板的重配置
 * 时间串行累加。应用成功后 C5 停留在 configured idle，由后续
 * `START_CAPTURE` 统一进入正式采集。
 *
 * @return
 *      - ESP_OK: 所有在线目标均应用成功
 *      - 其他: 至少一个目标失败
 */
static esp_err_t collector_apply_receiver_config_all(void)
{
    host_config_t config = {0};
    bool config_ready[S3_C5_DEVICE_COUNT] = {0};
    bool apply_pending[S3_C5_DEVICE_COUNT] = {0};
    esp_err_t first_error = ESP_OK;
    esp_err_t wait_ret;

    host_config_get(&config);
    ESP_LOGI(TAG, "apply receiver config begin: version=%" PRIu32 " slot_mask=0x%08" PRIx32,
             config.receiver_config.config_version,
             config.slot_enable_mask);
    (void)collector_set_capture_session_enabled_all(false);

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        esp_err_t ret;

        if (!host_config_slot_enabled(&config, i) || !s_devices[i].online) {
            continue;
        }

        if ((s_devices[i].features & CSI_SPI_FEATURE_RECEIVER_CONFIG) == 0U) {
            ESP_LOGW(TAG, "[C5-%u] receiver runtime config unsupported", i);
            if (first_error == ESP_OK) {
                first_error = ESP_ERR_NOT_SUPPORTED;
            }
            continue;
        }

        ESP_LOGI(TAG, "[C5-%u] set receiver config begin: version=%" PRIu32,
                 i, config.receiver_config.config_version);
        ret = c5_set_receiver_config(i, &config.receiver_config);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[C5-%u] set receiver config failed: %s", i, esp_err_to_name(ret));
            if (first_error == ESP_OK) {
                first_error = ret;
            }
            continue;
        }

        ESP_LOGI(TAG, "[C5-%u] set receiver config ok: state=%u active_cfg=%" PRIu32
                 " pending_cfg=%" PRIu32,
                 i,
                 s_devices[i].receiver_state,
                 s_devices[i].active_config_version,
                 s_devices[i].pending_config_version);
        config_ready[i] = true;
    }

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        esp_err_t ret;

        if (!config_ready[i]) {
            continue;
        }

        ESP_LOGI(TAG, "[C5-%u] apply receiver config begin: version=%" PRIu32,
                 i, config.receiver_config.config_version);
        ret = c5_apply_receiver_config(i, 0);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[C5-%u] apply receiver config failed: %s", i, esp_err_to_name(ret));
            if (first_error == ESP_OK) {
                first_error = ret;
            }
            continue;
        }

        ESP_LOGI(TAG, "[C5-%u] apply receiver config accepted: state=%u active_cfg=%" PRIu32
                 " pending_cfg=%" PRIu32,
                 i,
                 s_devices[i].receiver_state,
                 s_devices[i].active_config_version,
                 s_devices[i].pending_config_version);
        apply_pending[i] = true;
    }

    ESP_LOGI(TAG, "wait receiver config applied begin: version=%" PRIu32,
             config.receiver_config.config_version);
    wait_ret = c5_wait_receiver_config_applied_all(apply_pending, config.receiver_config.config_version);
    if (wait_ret != ESP_OK) {
        ESP_LOGW(TAG, "wait receiver config applied failed: %s", esp_err_to_name(wait_ret));
        if (first_error == ESP_OK) {
            first_error = wait_ret;
        }
    }

    ESP_LOGI(TAG, "apply receiver config finished: %s", esp_err_to_name(first_error));
    return first_error;
}

/**
 * @brief 执行一轮所有在线子板的状态轮询与读帧流程。
 *
 * 当前策略是“先轮询状态，再按上限读取待处理帧”，这样实现简单，
 * 也便于后续逐步替换为真正的协议解析逻辑。
 *
 * @return 本轮轮询中成功读取的 CSI 帧数量
 */
static uint32_t collector_poll_once(void)
{
    host_config_t config = {0};
    uint32_t total_frames_read = 0;

    host_config_get(&config);
    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        uint32_t frames_to_read;

        if (!host_config_slot_enabled(&config, i)) {
            continue;
        }

        if (!s_devices[i].online) {
            continue;
        }

        esp_err_t ret = c5_poll_status(i);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[C5-%u] status failed: %s", i, esp_err_to_name(ret));
            continue;
        }

        ESP_LOGD(TAG, "[C5-%u] retained_frames=%" PRIu32 " retained_bytes=%" PRIu32,
                 i, s_devices[i].retained_frames, s_devices[i].retained_bytes);

        frames_to_read = s_devices[i].retained_frames;
        if (frames_to_read > S3_MAX_FRAME_READ_PER_DEV) {
            frames_to_read = S3_MAX_FRAME_READ_PER_DEV;
        }

        if ((s_devices[i].features & CSI_SPI_FEATURE_BURST_READ) != 0U && frames_to_read > 0) {
            uint32_t frames_left = frames_to_read;
            uint32_t next_frame_id = s_devices[i].oldest_retained_frame_id;
            uint32_t burst_frames_read = 0;
            bool burst_failed = false;

            while (frames_left > 0 && next_frame_id != 0) {
                c5_burst_read_result_t burst = {0};

                ret = c5_read_frames_burst(i, next_frame_id, frames_left, &burst);
                if (ret == ESP_ERR_NOT_FOUND) {
                    break;
                }

                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "[C5-%u] burst read failed: %s, fallback to single-frame path",
                             i, esp_err_to_name(ret));
                    burst_failed = true;
                    break;
                }

                if (burst.frames_read == 0) {
                    break;
                }

                total_frames_read += burst.frames_read;
                burst_frames_read += burst.frames_read;
                frames_left -= burst.frames_read;

                if (frames_left == 0 || burst.remaining_frames == 0) {
                    break;
                }

                next_frame_id = burst.next_frame_id;
            }

            if (!burst_failed || burst_frames_read > 0) {
                continue;
            }
        }

        for (uint32_t n = 0; n < frames_to_read; ++n) {
            ret = c5_read_one_frame(i);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "[C5-%u] read failed: %s", i, esp_err_to_name(ret));
                break;
            }

            total_frames_read++;

            if ((n + 1U) >= frames_to_read) {
                break;
            }

            ret = c5_poll_status(i);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "[C5-%u] status refresh after read failed: %s", i, esp_err_to_name(ret));
                break;
            }

            if (s_devices[i].retained_frames == 0 || s_devices[i].oldest_retained_frame_len == 0) {
                break;
            }
        }
    }

    return total_frames_read;
}

/**
 * @brief 初始化 NVS 存储。
 *
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - 其他: 初始化失败，对应 ESP-IDF 错误码
 */
static esp_err_t storage_init(void)
{
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs_flash_erase failed");
        ret = nvs_flash_init();
    }

    return ret;
}

/**
 * @brief 输出基板当前的重要硬件配置。
 */
static void board_log_configuration(void)
{
    ESP_LOGI(TAG, "S3 collector scaffold ready");
    ESP_LOGI(TAG,
             "SPI host=%d sclk=%d mosi=%d miso=%d hd=%d wp=%d clock=%dHz gap=%uus cs_setup=%uus cs_hold=%uus",
             S3_SPI_HOST,
             S3_SPI_SCLK_IO,
             S3_SPI_MOSI_IO,
             S3_SPI_MISO_IO,
             S3_SPI_HD_IO,
             S3_SPI_WP_IO,
             S3_SPI_CLOCK_HZ,
             S3_SPI_RESPONSE_GAP_US,
             S3_SPI_CS_SETUP_US,
             S3_SPI_CS_HOLD_US);
    ESP_LOGI(TAG, "I2C port=%d scl=%d sda=%d freq=%d ad9508_addr=0x%02X",
             S3_I2C_PORT, S3_I2C_SCL_IO, S3_I2C_SDA_IO, S3_I2C_FREQ_HZ, S3_AD9508_I2C_ADDR);
    ESP_LOGI(TAG, "CS pins: %d %d %d %d",
             S3_C5_CS0_IO, S3_C5_CS1_IO, S3_C5_CS2_IO, S3_C5_CS3_IO);
    ESP_LOGI(TAG, "VOUT_EN=%d PD_ADC=%d reserved=%d",
             S3_VOUT_EN_IO, S3_PD_ADC_IO, S3_RESERVED_IO);
    ESP_LOGI(TAG, "poll_interval=%ums max_frame_read_per_dev=%u",
             S3_POLL_INTERVAL_MS, (unsigned)S3_MAX_FRAME_READ_PER_DEV);
    ESP_LOGI(TAG, "zero_response_retry=%u retry_delay=%uus",
             (unsigned)S3_SPI_ZERO_RESPONSE_RETRY_COUNT,
             (unsigned)S3_SPI_ZERO_RESPONSE_RETRY_DELAY_US);
    board_log_sd_pins();
}

/**
 * @brief 读取并打印当前 PD 输入电压。
 */
static void board_log_pd_voltage(void)
{
    uint32_t pd_mv = 0;
    esp_err_t ret = board_read_pd_voltage_mv(&pd_mv);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "PD input voltage: %" PRIu32 " mV", pd_mv);
    } else {
        ESP_LOGW(TAG, "PD voltage read failed: %s", esp_err_to_name(ret));
    }
}

/**
 * @brief 获取采集器共享状态锁。
 *
 * 该锁只用于保护 `s_devices`、上位机最近错误/事件等短生命周期状态快照。
 * 不应在持有该锁时执行 SPI 事务、SD 写入或其他可能长时间阻塞的操作，
 * 避免 `GET_RUNTIME_STATUS` 等控制面查询被采集路径拖住。
 */
static void collector_lock(void)
{
    if (s_collector_mutex != NULL) {
        xSemaphoreTake(s_collector_mutex, portMAX_DELAY);
    }
}

/**
 * @brief 释放采集器共享状态锁。
 */
static void collector_unlock(void)
{
    if (s_collector_mutex != NULL) {
        xSemaphoreGive(s_collector_mutex);
    }
}

/**
 * @brief 获取采集器 SPI/控制操作锁。
 *
 * 主循环轮询、上位机启停采集和 Receiver 重配置都会访问同一条 SPI 总线。
 * 该锁只串行化这些会触发 SPI 事务的长操作，不阻塞只读取状态快照的
 * UART 控制面命令。
 */
static void collector_spi_lock(void)
{
    if (s_collector_spi_mutex != NULL) {
        xSemaphoreTake(s_collector_spi_mutex, portMAX_DELAY);
    }
}

/**
 * @brief 释放采集器 SPI/控制操作锁。
 */
static void collector_spi_unlock(void)
{
    if (s_collector_spi_mutex != NULL) {
        xSemaphoreGive(s_collector_spi_mutex);
    }
}

/**
 * @brief 获取 SD CSV 文件访问锁。
 *
 * CSV 文件句柄由存储任务负责常规写入，但关机回调也需要执行最终刷盘和
 * 关闭文件。该锁用于串行化这些文件系统操作，避免在 `fsync/fclose`
 * 期间被另一个任务同时访问。
 */
static void storage_file_lock(void)
{
    if (s_storage_file_mutex != NULL) {
        xSemaphoreTake(s_storage_file_mutex, portMAX_DELAY);
    }
}

/**
 * @brief 释放 SD CSV 文件访问锁。
 */
static void storage_file_unlock(void)
{
    if (s_storage_file_mutex != NULL) {
        xSemaphoreGive(s_storage_file_mutex);
    }
}

/**
 * @brief 为新建 CSV 生成一次采集的稳定标识。
 *
 * 该标识用于上位机判断同一个设备端 CSV 是否已经下载过。它不依赖墙钟
 * 时间，因此即使 S3 尚未与 PC 同步时间，也能在同一张 SD 卡上的新文件
 * 中提供低碰撞概率的唯一 ID。
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 输出缓冲区容量
 */
static void storage_generate_capture_id(char *buffer, size_t buffer_size)
{
    uint64_t board_uid = app_get_board_uid();
    uint32_t random_a = esp_random();
    uint32_t random_b = esp_random();
    uint32_t uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    if (buffer == NULL || buffer_size == 0) {
        return;
    }

    (void)snprintf(buffer,
                   buffer_size,
                   "s3-%012" PRIX64 "-%08" PRIX32 "-%08" PRIX32 "-%08" PRIX32,
                   board_uid,
                   random_a,
                   random_b,
                   uptime_ms);
}

/**
 * @brief 生成 CSV sidecar 元数据文件路径。
 *
 * 元数据文件与 CSV 同目录，使用 `<csv>.meta` 命名。这样不改变 CSV 内容，
 * 也不会影响现有离线解析器对第一行表头的假设。
 *
 * @param[in] csv_path CSV 完整路径
 * @param[out] meta_path 元数据路径输出缓冲区
 * @param[in] meta_path_size 输出缓冲区容量
 *
 * @return
 *      - ESP_OK: 路径生成成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_INVALID_SIZE: 输出缓冲区不足
 */
static esp_err_t storage_build_capture_meta_path(const char *csv_path, char *meta_path, size_t meta_path_size)
{
    int written = 0;

    if (csv_path == NULL || csv_path[0] == '\0' || meta_path == NULL || meta_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    written = snprintf(meta_path, meta_path_size, "%s.meta", csv_path);
    if (written < 0 || (size_t)written >= meta_path_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

/**
 * @brief 写入 CSV sidecar 元数据。
 *
 * 当前只持久化 `capture_id`，后续若增加 CRC32、开始/结束时间，也可以在
 * 不破坏 CSV 格式的情况下扩展该 JSON。
 *
 * @param[in] csv_path CSV 完整路径
 * @param[in] capture_id 本次采集 ID
 *
 * @return
 *      - ESP_OK: 写入成功
 *      - 其他: 文件系统写入失败
 */
static esp_err_t storage_write_capture_meta(const char *csv_path, const char *capture_id)
{
    char meta_path[SD_CARD_STORAGE_MAX_PATH_LEN + 6] = {0};
    FILE *meta_file = NULL;
    int written = 0;
    esp_err_t ret = storage_build_capture_meta_path(csv_path, meta_path, sizeof(meta_path));

    if (ret != ESP_OK || capture_id == NULL || capture_id[0] == '\0') {
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_ARG;
    }

    meta_file = fopen(meta_path, "wb");
    if (meta_file == NULL) {
        return ESP_FAIL;
    }

    written = fprintf(meta_file, "{\"capture_id\":\"%s\"}\n", capture_id);
    if (written <= 0 || fflush(meta_file) != 0) {
        fclose(meta_file);
        return ESP_FAIL;
    }

#if S3_SD_ENABLE_FSYNC
    int meta_fd = fileno(meta_file);
    if (meta_fd < 0 || fsync(meta_fd) != 0) {
        fclose(meta_file);
        return ESP_FAIL;
    }
#endif

    if (fclose(meta_file) != 0) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 读取 CSV sidecar 中的 capture id。
 *
 * @param[in] csv_path CSV 完整路径
 * @param[out] capture_id 输出缓冲区
 * @param[in] capture_id_size 输出缓冲区容量
 *
 * @return `true` 表示成功读取到非空 `capture_id`
 */
static bool storage_read_capture_id_from_meta(const char *csv_path, char *capture_id, size_t capture_id_size)
{
    char meta_path[SD_CARD_STORAGE_MAX_PATH_LEN + 6] = {0};
    char json_buffer[160] = {0};
    FILE *meta_file = NULL;
    size_t read_len = 0;
    cJSON *root = NULL;
    const cJSON *capture_id_item = NULL;
    bool ok = false;

    if (capture_id == NULL || capture_id_size == 0
            || storage_build_capture_meta_path(csv_path, meta_path, sizeof(meta_path)) != ESP_OK) {
        return false;
    }

    meta_file = fopen(meta_path, "rb");
    if (meta_file == NULL) {
        return false;
    }

    read_len = fread(json_buffer, 1, sizeof(json_buffer) - 1, meta_file);
    fclose(meta_file);
    if (read_len == 0) {
        return false;
    }
    json_buffer[read_len] = '\0';

    root = cJSON_Parse(json_buffer);
    if (root == NULL) {
        return false;
    }

    capture_id_item = cJSON_GetObjectItemCaseSensitive(root, "capture_id");
    if (cJSON_IsString(capture_id_item) && capture_id_item->valuestring != NULL
            && capture_id_item->valuestring[0] != '\0') {
        (void)snprintf(capture_id, capture_id_size, "%s", capture_id_item->valuestring);
        ok = true;
    }

    cJSON_Delete(root);
    return ok;
}

/**
 * @brief 查询当前是否已有打开的采集 CSV 文件。
 *
 * 该状态用于区分“采集已在运行且文件正在写入”和“设备兼容路径显示
 * 为采集中但尚未准备落盘文件”的情况，避免重复 `START_CAPTURE` 时
 * 无意义轮转，同时确保缺失文件时能补开新 CSV。
 *
 * @return `true` 表示当前存在打开的 CSV 文件句柄
 */
static bool storage_capture_csv_is_active(void)
{
    bool active = false;

    storage_file_lock();
    active = (s_sd_csv_file != NULL);
    storage_file_unlock();

    return active;
}

/**
 * @brief 复制当前或最近一次采集 CSV 的状态快照。
 *
 * 上位机运行状态查询会读取该信息，用于显示本次采集对应的 CSV 文件名。
 * 文件路径本身由本模块固定生成，不需要额外 JSON 转义处理。
 *
 * @param[out] path CSV 完整路径缓冲区，可传 `NULL`
 * @param[in] path_size `path` 缓冲区长度
 * @param[out] name CSV 文件名缓冲区，可传 `NULL`
 * @param[in] name_size `name` 缓冲区长度
 * @param[out] active 当前 CSV 是否仍处于打开写入状态，可传 `NULL`
 */
static void storage_copy_csv_status(char *path,
                                    size_t path_size,
                                    char *name,
                                    size_t name_size,
                                    bool *active)
{
    char path_snapshot[sizeof(s_sd_csv_path)] = {0};
    const char *basename = "";

    storage_file_lock();
    (void)snprintf(path_snapshot, sizeof(path_snapshot), "%s", s_sd_csv_path);
    if (active != NULL) {
        *active = (s_sd_csv_file != NULL);
    }
    storage_file_unlock();

    basename = strrchr(path_snapshot, '/');
    basename = (basename != NULL) ? basename + 1 : path_snapshot;

    if (path != NULL && path_size > 0) {
        (void)snprintf(path, path_size, "%s", path_snapshot);
    }

    if (name != NULL && name_size > 0) {
        (void)snprintf(name, name_size, "%s", basename);
    }
}

/**
 * @brief 清空一个槽位的运行时状态，保留固定 `slot_id`。
 *
 * 随着逐槽位状态会直接上报给上位机，启动探测或重新探测失败时不能再
 * 继续沿用旧值，否则 GUI 会把过期状态误认为当前状态。这里统一在
 * `GET_INFO` 前先清空动态字段，再根据新探测结果重新填充。
 *
 * @param[in,out] device 目标槽位状态对象
 */
static void collector_reset_device_state(c5_device_state_t *device)
{
    uint8_t slot_id = 0;

    if (device == NULL) {
        return;
    }

    slot_id = device->slot_id;
    memset(device, 0, sizeof(*device));
    device->slot_id = slot_id;
    device->signal_window_start_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

/**
 * @brief 记录一帧 CSI 的采集链路遥测字段。
 *
 * `GET_CAPTURE_STATUS` 使用独立的读取后清窗模型。S3 在正常消费 CSI
 * frame 时只累加 RSSI、噪声底、rate 和 frame_id 等轻量元数据，不保存
 * CSI 载荷本身，从而让 GUI 可以高频观察信号质量而不额外占用串口带宽。
 *
 * @param[in,out] device 当前槽位状态
 * @param[in] frame_header 已通过 CRC 校验的 CSI frame 头
 */
static void collector_record_capture_signal_sample(c5_device_state_t *device,
                                                   const csi_spi_frame_hdr_t *frame_header)
{
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    if (device == NULL || frame_header == NULL) {
        return;
    }

    if (device->signal_sample_count == 0) {
        device->signal_window_start_ms = now_ms;
        device->signal_rssi_min = frame_header->rssi;
        device->signal_rssi_max = frame_header->rssi;
        device->signal_noise_min = frame_header->noise_floor;
        device->signal_noise_max = frame_header->noise_floor;
    } else {
        if (frame_header->rssi < device->signal_rssi_min) {
            device->signal_rssi_min = frame_header->rssi;
        }
        if (frame_header->rssi > device->signal_rssi_max) {
            device->signal_rssi_max = frame_header->rssi;
        }
        if (frame_header->noise_floor < device->signal_noise_min) {
            device->signal_noise_min = frame_header->noise_floor;
        }
        if (frame_header->noise_floor > device->signal_noise_max) {
            device->signal_noise_max = frame_header->noise_floor;
        }
    }

    device->signal_sample_count++;
    device->signal_rssi_sum += frame_header->rssi;
    device->signal_noise_sum += frame_header->noise_floor;
    device->signal_last_rssi = frame_header->rssi;
    device->signal_last_noise_floor = frame_header->noise_floor;
    device->signal_last_rate = frame_header->rate;
    device->signal_last_channel = frame_header->channel;
    device->signal_last_frame_id = frame_header->frame_id;
}

/**
 * @brief 清空一个槽位的采集遥测窗口。
 *
 * 该函数只清除窗口累计量，不影响槽位在线状态、累计读帧数或 C5 上报的
 * `dropped_frames` 等长期计数。
 *
 * @param[in,out] device 当前槽位状态
 * @param[in] now_ms 新窗口起始时间
 */
static void collector_reset_capture_signal_window(c5_device_state_t *device, uint32_t now_ms)
{
    if (device == NULL) {
        return;
    }

    device->signal_window_start_ms = now_ms;
    device->signal_sample_count = 0;
    device->signal_rssi_sum = 0;
    device->signal_rssi_min = 0;
    device->signal_rssi_max = 0;
    device->signal_noise_sum = 0;
    device->signal_noise_min = 0;
    device->signal_noise_max = 0;
}

/**
 * @brief 将当前控制面配置应用到采集器运行态。
 *
 * 目前需要立即生效的是 `slot_enable_mask`：被禁用的槽位会从运行状态中
 * 清空，后续轮询也会跳过。其他字段仍主要作为下次启动或后续功能的
 * 配置输入保存。
 *
 * @param[in] config 当前控制面配置
 */
static void collector_apply_config_locked(const host_config_t *config)
{
    if (config == NULL) {
        return;
    }

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        if (host_config_slot_enabled(config, i)) {
            continue;
        }

        collector_reset_device_state(&s_devices[i]);
    }
}

/**
 * @brief 计算当前 S3 基板的唯一标识。
 *
 * 当前实现直接使用 eFuse 默认 MAC 组合成 48-bit `board_uid`，便于
 * 上位机在串口握手阶段区分不同 S3 实体。
 *
 * @return 48-bit 板级唯一标识；若读取失败则返回 `0`
 */
static uint64_t app_get_board_uid(void)
{
    uint8_t mac[6] = {0};
    uint64_t board_uid = 0;

    if (esp_efuse_mac_get_default(mac) != ESP_OK) {
        return 0;
    }

    for (size_t i = 0; i < sizeof(mac); ++i) {
        board_uid = (board_uid << 8) | mac[i];
    }

    return board_uid;
}

/**
 * @brief 向 JSON 输出缓冲区追加一段格式化文本。
 *
 * 逐槽位状态的 JSON 由多个片段拼接而成，使用统一的追加接口可以把
 * “剩余空间检查”和“写指针推进”集中处理，避免各处分散手写边界判断。
 *
 * @param[in,out] cursor 当前写指针
 * @param[in,out] remaining 缓冲区剩余字节数
 * @param[in] format `printf` 风格格式串
 *
 * @return
 *      - ESP_OK: 追加成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 剩余缓冲区不足
 */
static esp_err_t app_json_appendf(char **cursor, size_t *remaining, const char *format, ...)
{
    va_list args;
    int written = 0;

    if (cursor == NULL || *cursor == NULL || remaining == NULL || format == NULL || *remaining == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    va_start(args, format);
    written = vsnprintf(*cursor, *remaining, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= *remaining) {
        return ESP_ERR_NO_MEM;
    }

    *cursor += (size_t)written;
    *remaining -= (size_t)written;
    return ESP_OK;
}

/**
 * @brief 按协议要求写入 16 bit 小端整数。
 *
 * CSV 分块响应使用固定二进制头，不能依赖 CPU 对结构体的内存布局，
 * 因此这里显式逐字节写入。
 *
 * @param[out] data 输出缓冲区
 * @param[in] value 待写入数值
 */
static void app_write_u16_le(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value & 0xFFU);
    data[1] = (uint8_t)((value >> 8) & 0xFFU);
}

/**
 * @brief 按协议要求写入 32 bit 小端整数。
 *
 * @param[out] data 输出缓冲区
 * @param[in] value 待写入数值
 */
static void app_write_u32_le(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)(value & 0xFFU);
    data[1] = (uint8_t)((value >> 8) & 0xFFU);
    data[2] = (uint8_t)((value >> 16) & 0xFFU);
    data[3] = (uint8_t)((value >> 24) & 0xFFU);
}

/**
 * @brief 判断 CSV 文件名是否位于允许的安全字符集合中。
 *
 * 上位机下载第一版只开放 `/sdcard/logs` 目录下的 CSV，文件名必须是普通
 * ASCII 名称，不能包含路径分隔符、驱动器前缀或 `..` 这类路径穿越片段。
 * 这样即使上位机传入恶意路径，也不会越过采集日志目录。
 *
 * @param[in] name 文件名，不含目录
 *
 * @return `true` 表示可作为采集 CSV 文件名使用
 */
static bool app_capture_csv_name_is_safe(const char *name)
{
    size_t name_len = 0;

    if (name == NULL || name[0] == '\0') {
        return false;
    }

    name_len = strlen(name);
    if (name_len < 5 || strcmp(name + name_len - 4, ".csv") != 0 || strstr(name, "..") != NULL) {
        return false;
    }

    for (size_t i = 0; i < name_len; ++i) {
        unsigned char ch = (unsigned char)name[i];

        if (isalnum(ch) || ch == '_' || ch == '-' || ch == '.') {
            continue;
        }

        return false;
    }

    return true;
}

/**
 * @brief 校验并复制上位机请求的 CSV 完整路径。
 *
 * 该函数只接受 `/sdcard/logs/<safe-name>.csv`，不接受相对路径或其他
 * SD 卡目录，避免文件下载命令变成任意文件读取接口。
 *
 * @param[in] path 请求路径
 * @param[out] out_path 输出路径缓冲区
 * @param[in] out_path_size 输出路径缓冲区大小
 *
 * @return
 *      - ESP_OK: 路径可用
 *      - ESP_ERR_INVALID_ARG: 路径非法
 *      - ESP_ERR_INVALID_SIZE: 输出缓冲区不足
 */
static esp_err_t app_capture_csv_validate_path(const char *path, char *out_path, size_t out_path_size)
{
    const char *prefix = SD_CARD_STORAGE_DEFAULT_DIRECTORY "/";
    size_t prefix_len = strlen(prefix);
    size_t path_len = 0;
    const char *name = NULL;

    if (path == NULL || out_path == NULL || out_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    path_len = strlen(path);
    if (path_len + 1 > out_path_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (strncmp(path, prefix, prefix_len) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    name = path + prefix_len;
    if (!app_capture_csv_name_is_safe(name)) {
        return ESP_ERR_INVALID_ARG;
    }

    (void)snprintf(out_path, out_path_size, "%s", path);
    return ESP_OK;
}

/**
 * @brief 判断指定路径是否为当前正在写入的采集 CSV。
 *
 * 下载 active CSV 会读到不稳定内容，也可能与停止采集时的同步刷盘互相
 * 干扰，因此第一版直接返回 BUSY，要求用户先停止采集再导出。
 *
 * @param[in] path 已校验的 CSV 完整路径
 *
 * @return `true` 表示该文件仍处于写入中
 */
static bool app_capture_csv_path_is_active(const char *path)
{
    char active_path[sizeof(s_sd_csv_path)] = {0};
    bool active = false;

    storage_copy_csv_status(active_path, sizeof(active_path), NULL, 0, &active);
    return active && path != NULL && strcmp(path, active_path) == 0;
}

/**
 * @brief 生成旧 CSV 的兼容 capture id。
 *
 * 新 CSV 会通过 sidecar 元数据持久化随机 `capture_id`。历史文件没有该
 * 元数据时，列表仍返回一个稳定 fallback，便于上位机继续做低成本去重；
 * 该 fallback 不提供强唯一保证。
 *
 * @param[in] name CSV 文件名
 * @param[in] file_size CSV 文件大小
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 输出缓冲区容量
 */
static void app_build_legacy_capture_id(const char *name, uint32_t file_size, char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return;
    }

    (void)snprintf(buffer,
                   buffer_size,
                   "legacy:%012" PRIX64 ":%s:%" PRIu32,
                   app_get_board_uid(),
                   name != NULL ? name : "",
                   file_size);
}

/**
 * @brief 将 `board_uid` 格式化为协议约定的十六进制字符串。
 *
 * 当前串口协议的设备身份字段统一使用 `0x` 前缀十六进制文本，逐槽位
 * 状态也保持同一展示风格；离线槽位则输出空字符串。
 *
 * @param[in] board_uid 原始板身份
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 */
static void app_format_board_uid_hex(uint64_t board_uid, char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        return;
    }

    if (board_uid == 0) {
        buffer[0] = '\0';
        return;
    }

    (void)snprintf(buffer, buffer_size, "0x%012" PRIX64, board_uid);
}

/**
 * @brief 将单个槽位状态追加为一段 JSON object。
 *
 * 这里输出的是协议文档中 `slots[]` 的单项对象，字段尽量直接映射
 * S3 当前已经维护的设备状态，避免为了 GUI 展示再额外引入一层难以
 * 对照的中间语义。
 *
 * @param[in,out] cursor 当前 JSON 写指针
 * @param[in,out] remaining 缓冲区剩余字节数
 * @param[in] device 槽位状态快照
 *
 * @return
 *      - ESP_OK: 追加成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
static esp_err_t app_append_slot_runtime_status_json(char **cursor, size_t *remaining,
                                                     const c5_device_state_t *device)
{
    char board_uid_text[20] = {0};

    if (cursor == NULL || remaining == NULL || device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    app_format_board_uid_hex(device->online ? device->board_uid : 0, board_uid_text, sizeof(board_uid_text));

    return app_json_appendf(
        cursor,
        remaining,
        "{\"slot_id\":%u,\"online\":%s,\"board_uid\":\"%s\","
        "\"capture_enabled\":%s,\"capture_control_supported\":%s,\"fake_source\":%s,"
        "\"session_id\":%" PRIu32 ",\"queue_depth\":%u,\"max_frame_size\":%u,"
        "\"retained_frames\":%" PRIu32 ",\"retained_bytes\":%" PRIu32
        ",\"dropped_frames\":%" PRIu32 ",\"oldest_retained_frame_id\":%" PRIu32
        ",\"oldest_retained_frame_len\":%u,\"newest_retained_frame_id\":%" PRIu32
        ",\"newest_retained_frame_len\":%u,\"last_consumed_frame_id\":%" PRIu32
        ",\"poll_count\":%" PRIu32 ",\"read_count\":%" PRIu32
        ",\"timeout_count\":%" PRIu32 ",\"crc_error_count\":%" PRIu32
        ",\"receiver_state\":%u,\"receiver_configured\":%s"
        ",\"active_config_version\":%" PRIu32 "}",
        (unsigned)device->slot_id,
        device->online ? "true" : "false",
        board_uid_text,
        (device->online && device->capture_enabled) ? "true" : "false",
        (device->online && device->capture_control_supported) ? "true" : "false",
        (device->online && device->fake_source) ? "true" : "false",
        device->online ? device->session_id : 0,
        device->online ? device->queue_depth : 0,
        device->online ? device->max_frame_size : 0,
        device->online ? device->retained_frames : 0,
        device->online ? device->retained_bytes : 0,
        device->online ? device->dropped_frames : 0,
        device->online ? device->oldest_retained_frame_id : 0,
        device->online ? device->oldest_retained_frame_len : 0,
        device->online ? device->newest_retained_frame_id : 0,
        device->online ? device->newest_retained_frame_len : 0,
        device->online ? device->last_consumed_frame_id : 0,
        device->online ? device->poll_count : 0,
        device->online ? device->read_count : 0,
        device->online ? device->timeout_count : 0,
        device->online ? device->crc_error_count : 0,
        device->online ? device->receiver_state : CSI_SPI_RECEIVER_STATE_WAIT_CONFIG,
        (device->online && device->receiver_configured) ? "true" : "false",
        device->online ? device->active_config_version : 0);
}

/**
 * @brief 将单个槽位的采集遥测窗口追加为 JSON object。
 *
 * 该对象面向 `GET_CAPTURE_STATUS`，只描述采集链路质量和窗口速率，
 * 不重复输出系统概览字段。窗口累计量会在构造响应时被清空，因此
 * `sample_count` 与 `frame_rate` 会自然跟随上位机轮询频率变化。
 *
 * @param[in,out] cursor 当前 JSON 写指针
 * @param[in,out] remaining 缓冲区剩余字节数
 * @param[in] device 槽位状态快照
 * @param[in] now_ms 构造响应时的系统时间
 *
 * @return
 *      - ESP_OK: 追加成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
static esp_err_t app_append_slot_capture_status_json(char **cursor, size_t *remaining,
                                                     const c5_device_state_t *device,
                                                     uint32_t now_ms)
{
    uint32_t window_ms = 0;
    double rssi_avg = 0.0;
    double noise_avg = 0.0;
    double frame_rate = 0.0;

    if (cursor == NULL || remaining == NULL || device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    window_ms = now_ms - device->signal_window_start_ms;
    if (window_ms == 0) {
        window_ms = 1;
    }

    if (device->signal_sample_count > 0) {
        rssi_avg = (double)device->signal_rssi_sum / (double)device->signal_sample_count;
        noise_avg = (double)device->signal_noise_sum / (double)device->signal_sample_count;
        frame_rate = (double)device->signal_sample_count * 1000.0 / (double)window_ms;
    }

    return app_json_appendf(
        cursor,
        remaining,
        "{\"slot_id\":%u,\"online\":%s,\"capture_enabled\":%s"
        ",\"sample_count\":%" PRIu32 ",\"window_ms\":%" PRIu32
        ",\"last_frame_id\":%" PRIu32 ",\"last_rssi\":%d"
        ",\"rssi_min\":%d,\"rssi_max\":%d,\"rssi_avg\":%.2f"
        ",\"last_noise_floor\":%d,\"noise_floor_min\":%d"
        ",\"noise_floor_max\":%d,\"noise_floor_avg\":%.2f"
        ",\"last_rate\":%u,\"last_channel\":%u"
        ",\"frame_rate\":%.2f,\"dropped_frames_total\":%" PRIu32 "}",
        (unsigned)device->slot_id,
        device->online ? "true" : "false",
        (device->online && device->capture_enabled) ? "true" : "false",
        device->online ? device->signal_sample_count : 0,
        window_ms,
        device->online ? device->signal_last_frame_id : 0,
        device->online ? device->signal_last_rssi : 0,
        (device->online && device->signal_sample_count > 0) ? device->signal_rssi_min : 0,
        (device->online && device->signal_sample_count > 0) ? device->signal_rssi_max : 0,
        device->online ? rssi_avg : 0.0,
        device->online ? device->signal_last_noise_floor : 0,
        (device->online && device->signal_sample_count > 0) ? device->signal_noise_min : 0,
        (device->online && device->signal_sample_count > 0) ? device->signal_noise_max : 0,
        device->online ? noise_avg : 0.0,
        device->online ? device->signal_last_rate : 0,
        device->online ? device->signal_last_channel : 0,
        device->online ? frame_rate : 0.0,
        device->online ? device->dropped_frames : 0);
}

/**
 * @brief 构造 `HELLO / GET_DEVICE_INFO` 所需的 JSON 负载。
 *
 * 当前负载优先保持与 `csi_tool` 的 JSON 协议一致，便于先打通真机联调。
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 *
 * @return
 *      - ESP_OK: 构造成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
static esp_err_t app_build_device_info_json(char *buffer, size_t buffer_size)
{
    uint64_t board_uid = app_get_board_uid();
    int written = 0;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    written = snprintf(buffer,
                       buffer_size,
                       "{\"product_name\":\"S3-BaseBoard\",\"board_uid\":\"0x%012" PRIX64
                       "\",\"firmware_version\":\"%s\",\"serial_protocol_version\":3,"
                       "\"sd_file_api_version\":1,"
                       "\"capture_control_supported\":true,\"slot_count\":%u,"
                       "\"description\":\"S3 serial control service\"}",
                       board_uid,
                       esp_app_get_description()->version,
                       (unsigned)S3_C5_DEVICE_COUNT);
    if (written < 0 || (size_t)written >= buffer_size) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

/**
 * @brief 构造 `GET_RUNTIME_STATUS` 与 `STATUS_PUSH` 的 JSON 负载。
 *
 * 这里既保留 S3 聚合视角下的摘要状态，也追加 `slots[]` 数组，把当前
 * 已维护的逐槽位在线状态、采集状态、保留窗口和累计通信统计一起输出。
 * 为避免在字符串拼接期间长时间持有共享状态锁，函数会先复制一份
 * 槽位状态快照，再在锁外完成 JSON 构造。
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 *
 * @return
 *      - ESP_OK: 构造成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
static esp_err_t app_build_runtime_status_json(char *buffer, size_t buffer_size)
{
    c5_device_state_t device_snapshot[S3_C5_DEVICE_COUNT] = {0};
    uint32_t pd_mv = 0;
    uint32_t uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t online_slots = 0;
    bool capture_running = false;
    char last_error[sizeof(s_host_last_error)] = {0};
    char last_event[sizeof(s_host_last_event)] = {0};
    char capture_csv_path[sizeof(s_sd_csv_path)] = {0};
    char capture_csv_name[sizeof(s_sd_csv_path)] = {0};
    bool capture_csv_active = false;
    char *cursor = buffer;
    size_t remaining = buffer_size;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (board_read_pd_voltage_mv(&pd_mv) != ESP_OK) {
        pd_mv = 0;
    }

    collector_lock();
    memcpy(device_snapshot, s_devices, sizeof(device_snapshot));
    (void)snprintf(last_error, sizeof(last_error), "%s", s_host_last_error);
    (void)snprintf(last_event, sizeof(last_event), "%s", s_host_last_event);
    collector_unlock();
    storage_copy_csv_status(capture_csv_path,
                            sizeof(capture_csv_path),
                            capture_csv_name,
                            sizeof(capture_csv_name),
                            &capture_csv_active);

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        if (!device_snapshot[i].online) {
            continue;
        }

        online_slots++;
        if (device_snapshot[i].capture_enabled) {
            capture_running = true;
        }
    }

    if (app_json_appendf(&cursor,
                         &remaining,
                         "{\"capture_running\":%s,\"online_slots\":%" PRIu32
                         ",\"pd_voltage_mv\":%" PRIu32 ",\"uptime_ms\":%" PRIu32
                         ",\"capture_csv_name\":\"%s\",\"capture_csv_path\":\"%s\",\"capture_csv_active\":%s"
                         ",\"last_error\":\"%s\",\"last_event\":\"%s\",\"slots\":[",
                         capture_running ? "true" : "false",
                         online_slots,
                         pd_mv,
                         uptime_ms,
                         capture_csv_name,
                         capture_csv_path,
                         capture_csv_active ? "true" : "false",
                         last_error,
                         last_event) != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        if (i > 0) {
            if (app_json_appendf(&cursor, &remaining, ",") != ESP_OK) {
                return ESP_ERR_NO_MEM;
            }
        }

        if (app_append_slot_runtime_status_json(&cursor, &remaining, &device_snapshot[i]) != ESP_OK) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (app_json_appendf(&cursor, &remaining, "]}") != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

/**
 * @brief 构造 `GET_CAPTURE_STATUS` 的 JSON 负载。
 *
 * 该命令服务于 GUI 的“采集状态”页，返回每个槽位自上次读取以来的
 * RSSI、噪声底、rate、读帧速率等轻量遥测摘要。函数会先在锁内复制
 * 当前窗口，再立即清空窗口累计量，避免上位机用较高频率刷新时重复
 * 统计同一批样本。
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 *
 * @return
 *      - ESP_OK: 构造成功
 *      - ESP_ERR_INVALID_ARG: 参数非法
 *      - ESP_ERR_NO_MEM: 缓冲区不足
 */
static esp_err_t app_build_capture_status_json(char *buffer, size_t buffer_size)
{
    c5_device_state_t device_snapshot[S3_C5_DEVICE_COUNT] = {0};
    uint32_t uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    char *cursor = buffer;
    size_t remaining = buffer_size;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    collector_lock();
    memcpy(device_snapshot, s_devices, sizeof(device_snapshot));
    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        collector_reset_capture_signal_window(&s_devices[i], uptime_ms);
    }
    collector_unlock();

    if (app_json_appendf(&cursor,
                         &remaining,
                         "{\"uptime_ms\":%" PRIu32 ",\"slots\":[",
                         uptime_ms) != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t i = 0; i < S3_C5_DEVICE_COUNT; ++i) {
        if (i > 0 && app_json_appendf(&cursor, &remaining, ",") != ESP_OK) {
            return ESP_ERR_NO_MEM;
        }

        if (app_append_slot_capture_status_json(&cursor, &remaining, &device_snapshot[i], uptime_ms) != ESP_OK) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (app_json_appendf(&cursor, &remaining, "]}") != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

/**
 * @brief 构造 `GET_CONFIG` 响应 JSON。
 *
 * 当前配置保存在 RAM 中，S3 启动时会先从 NVS 加载。这里返回的是 RAM
 * 中的即时配置，因此 `SET_CONFIG` 成功后即使尚未 `SAVE_CONFIG`，也能
 * 通过 `GET_CONFIG` 读回刚下发的值。
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] buffer_size 缓冲区容量
 *
 * @return
 *      - ESP_OK: 构造成功
 *      - 其他: JSON 构造失败
 */
static esp_err_t app_build_config_json(char *buffer, size_t buffer_size)
{
    host_config_t config = {0};

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    collector_lock();
    host_config_get(&config);
    collector_unlock();

    return host_config_build_json(&config, buffer, buffer_size);
}

/**
 * @brief 处理 `SET_CONFIG` 请求。
 *
 * `SET_CONFIG` 只更新 RAM 配置，不写入 NVS。协议 v2 要求请求使用
 * `scope/config` envelope；系统 scope 中的 `slot_enable_mask` 会立即
 * 应用，被禁用槽位会从运行状态中清空。采集 scope 中的接收端配置只保存
 * 草案，仍需 `APPLY_RECEIVER_CONFIG` 才会下发到在线 C5。
 *
 * @param[in] payload 请求 JSON 负载
 * @param[in] payload_len 请求 JSON 负载长度
 * @param[out] buffer 响应 JSON 缓冲区
 * @param[in] buffer_size 响应 JSON 缓冲区容量
 *
 * @return
 *      - ESP_OK: 配置更新成功
 *      - ESP_ERR_INVALID_ARG: 请求配置非法
 *      - 其他: 响应构造失败
 */
static esp_err_t app_set_config_json(const uint8_t *payload, size_t payload_len,
                                     char *buffer, size_t buffer_size)
{
    host_config_t current_config = {0};
    host_config_t new_config = {0};
    char error_buffer[160] = {0};
    esp_err_t ret = ESP_OK;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    collector_lock();
    host_config_get(&current_config);
    collector_unlock();

    ret = host_config_parse_json_update(&current_config,
                                        payload,
                                        payload_len,
                                        &new_config,
                                        error_buffer,
                                        sizeof(error_buffer));
    if (ret != ESP_OK) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"%s\"}", error_buffer);
        return ret;
    }

    collector_lock();
    host_config_set(&new_config);
    collector_apply_config_locked(&new_config);
    if (current_config.sd_write_enabled != new_config.sd_write_enabled) {
        ESP_LOGI(TAG,
                 "sd_write_enabled switch changed: %u -> %u (capture+SD %s)",
                 current_config.sd_write_enabled ? 1U : 0U,
                 new_config.sd_write_enabled ? 1U : 0U,
                 new_config.sd_write_enabled ? "ENABLED" : "DISABLED");
    }
    if (current_config.usb_push_enabled != new_config.usb_push_enabled) {
        ESP_LOGI(TAG,
                 "usb_push_enabled switch changed: %u -> %u (USB push %s, take effect on next CSI frame)",
                 current_config.usb_push_enabled ? 1U : 0U,
                 new_config.usb_push_enabled ? 1U : 0U,
                 new_config.usb_push_enabled ? "ENABLED" : "DISABLED");
        app_apply_usb_push_state_locked(new_config.usb_push_enabled);
    }
    s_host_last_error[0] = '\0';
    (void)snprintf(s_host_last_event, sizeof(s_host_last_event), "config updated by host");
    collector_unlock();

    // SET_CONFIG 成功后立即把新配置持久化到 NVS,避免设备重启后丢配置。
    // 之前 host_config_set 只更新 RAM,如果上位机只发 SET_CONFIG 不发
    // SAVE_CONFIG,设备重启后 host_config_load 会回退到默认值,这就是
    // "应用配置后重启丢失" 的根因。NVS 写在锁外执行(5-10 ms),且写失败
    // 不影响 SET_CONFIG 整体返回值(配置已在 RAM 生效,仅下次重启失效)。
    esp_err_t save_ret = host_config_save();
    if (save_ret != ESP_OK) {
        ESP_LOGW(TAG, "host_config_save after SET_CONFIG failed: %s", esp_err_to_name(save_ret));
    }

    return host_config_build_json(&new_config, buffer, buffer_size);
}

/**
 * @brief 在 `collector_lock` 已持有的情况下应用 USB 推流开关。
 *
 * 该函数只根据传入的 bool 启停 csi_push 任务；不直接获取锁，避免与
 * `app_set_config_json` 内的递归锁发生死锁。`csi_push_start/stop`
 * 本身幂等,反复调用安全。
 */
static void app_apply_usb_push_state_locked(bool enabled)
{
    if (enabled) {
        esp_err_t err = csi_push_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "csi_push_start failed: %s", esp_err_to_name(err));
        }
    } else {
        csi_push_stop();
    }
}

/**
 * @brief 处理 `SAVE_CONFIG` 请求，将当前 RAM 配置写入 NVS。
 *
 * @param[out] buffer 响应 JSON 缓冲区
 * @param[in] buffer_size 响应 JSON 缓冲区容量
 *
 * @return
 *      - ESP_OK: 保存成功
 *      - 其他: NVS 写入失败
 */
static esp_err_t app_save_config_json(char *buffer, size_t buffer_size)
{
    esp_err_t ret = ESP_OK;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ret = host_config_save();
    if (ret != ESP_OK) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"save config failed: %s\"}", esp_err_to_name(ret));
        return ret;
    }

    collector_lock();
    s_host_last_error[0] = '\0';
    (void)snprintf(s_host_last_event, sizeof(s_host_last_event), "config saved to NVS");
    collector_unlock();

    (void)snprintf(buffer, buffer_size, "{\"saved\":true}");
    return ESP_OK;
}

/**
 * @brief 生成可供上位机导出的采集 CSV 文件列表。
 *
 * 当前仅枚举 `/sdcard/logs` 下安全命名的 `.csv` 文件，并标记当前仍在
 * 写入的文件。列表 JSON 直接使用协议响应缓冲区拼接，避免在嵌入式端为
 * 文件列表额外引入不可控的动态内存生命周期。
 *
 * @param[out] buffer 响应 JSON 缓冲区
 * @param[in] buffer_size 响应 JSON 缓冲区容量
 *
 * @return
 *      - ESP_OK: 列表生成成功
 *      - ESP_ERR_NO_MEM: 响应缓冲区不足
 *      - 其他: 目录访问失败
 */

static esp_err_t app_sd_file_request(uint8_t command, const uint8_t *payload, size_t payload_len,
                                      uint8_t *buffer, size_t capacity, size_t *output_len)
{
    /* Same lock order as START/STOP. A stale GUI state cannot bypass the guard. */
    collector_spi_lock();
    esp_err_t ret=ESP_ERR_INVALID_STATE;
    if (!collector_any_capture_enabled() && !storage_capture_csv_is_active()) {
        storage_file_lock();
        ret=sd_card_storage_mount_filesystem();
        if (ret==ESP_OK) {
            ret=sd_file_service_request(command,payload,payload_len,buffer,capacity,output_len);
        }
        storage_file_unlock();
    }
    collector_spi_unlock();
    if (ret!=ESP_OK) {
        snprintf((char *)buffer,capacity,
                 "{\"error\":\"SD file operation failed: %s; stop capture, close CSV and check SD card\"}",
                 esp_err_to_name(ret));
        *output_len=strlen((char *)buffer);
    }
    return ret;
}

static esp_err_t app_build_capture_file_list_json(char *buffer, size_t buffer_size)
{
    DIR *dir = NULL;
    struct dirent *entry = NULL;
    char *cursor = buffer;
    size_t remaining = buffer_size;
    bool first = true;
    esp_err_t ret = ESP_OK;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(storage_prepare_sdcard_backend(), TAG, "SD unavailable for file list");
    dir = opendir(SD_CARD_STORAGE_DEFAULT_DIRECTORY);
    if (dir == NULL) {
        (void)snprintf(buffer,
                       buffer_size,
                       "{\"error\":\"open capture log dir failed\"}");
        return ESP_FAIL;
    }

    ret = app_json_appendf(&cursor, &remaining, "{\"files\":[");
    if (ret != ESP_OK) {
        closedir(dir);
        return ret;
    }

    while ((entry = readdir(dir)) != NULL) {
        char path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};
        char capture_id[S3_CAPTURE_ID_MAX_LEN] = {0};
        struct stat file_stat = {0};
        bool active = false;

        if (!app_capture_csv_name_is_safe(entry->d_name)) {
            continue;
        }

        if (snprintf(path, sizeof(path), "%s/%s", SD_CARD_STORAGE_DEFAULT_DIRECTORY, entry->d_name)
                >= (int)sizeof(path)) {
            ESP_LOGW(TAG, "skip csv with too long path: %s", entry->d_name);
            continue;
        }

        if (stat(path, &file_stat) != 0 || !S_ISREG(file_stat.st_mode)) {
            continue;
        }

        if (file_stat.st_size < 0 || file_stat.st_size > UINT32_MAX) {
            ESP_LOGW(TAG, "skip unsupported csv size: %s size=%lld", path, (long long)file_stat.st_size);
            continue;
        }

        active = app_capture_csv_path_is_active(path);
        if (!storage_read_capture_id_from_meta(path, capture_id, sizeof(capture_id))) {
            app_build_legacy_capture_id(entry->d_name, (uint32_t)file_stat.st_size, capture_id, sizeof(capture_id));
        }
        ret = app_json_appendf(&cursor,
                               &remaining,
                               "%s{\"name\":\"%s\",\"path\":\"%s\",\"size\":%lu,\"active\":%s,\"capture_id\":\"%s\"}",
                               first ? "" : ",",
                               entry->d_name,
                               path,
                               (unsigned long)file_stat.st_size,
                               active ? "true" : "false",
                               capture_id);
        if (ret != ESP_OK) {
            closedir(dir);
            return ret;
        }
        first = false;
    }

    closedir(dir);
    return app_json_appendf(&cursor, &remaining, "]}");
}

/**
 * @brief 读取采集 CSV 的一个二进制分块。
 *
 * 请求 payload 为 JSON，包含 `path/offset/length`。响应 payload 使用固定
 * 12 字节头加原始 CSV 字节，避免把文件内容 base64 后浪费 CDC 带宽。
 * 正在写入的 CSV 会返回 `ESP_ERR_INVALID_STATE`，由协议层映射为 BUSY。
 *
 * @param[in] payload 请求 JSON 字节
 * @param[in] payload_len 请求 JSON 长度
 * @param[out] buffer 响应二进制 payload 缓冲区
 * @param[in] buffer_size 响应缓冲区容量
 * @param[out] out_payload_len 实际响应 payload 长度
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_INVALID_ARG: 请求非法
 *      - ESP_ERR_INVALID_STATE: 请求文件仍在写入
 *      - ESP_FAIL: 文件访问失败
 */
static esp_err_t app_read_capture_file_chunk(const uint8_t *payload,
                                             size_t payload_len,
                                             uint8_t *buffer,
                                             size_t buffer_size,
                                             size_t *out_payload_len)
{
    char request_json[256] = {0};
    char path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};
    const cJSON *path_item = NULL;
    const cJSON *offset_item = NULL;
    const cJSON *length_item = NULL;
    cJSON *root = NULL;
    FILE *file = NULL;
    struct stat file_stat = {0};
    uint32_t offset = 0;
    uint32_t requested_len = 0;
    uint32_t file_size = 0;
    size_t read_len = 0;
    uint8_t flags = 0;
    esp_err_t ret = ESP_OK;

    if (payload == NULL || buffer == NULL || out_payload_len == NULL
            || payload_len == 0 || payload_len >= sizeof(request_json)
            || buffer_size < S3_HOST_FILE_CHUNK_HEADER_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(request_json, payload, payload_len);
    request_json[payload_len] = '\0';

    root = cJSON_Parse(request_json);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    path_item = cJSON_GetObjectItemCaseSensitive(root, "path");
    offset_item = cJSON_GetObjectItemCaseSensitive(root, "offset");
    length_item = cJSON_GetObjectItemCaseSensitive(root, "length");
    if (!cJSON_IsString(path_item) || path_item->valuestring == NULL
            || !cJSON_IsNumber(offset_item) || !cJSON_IsNumber(length_item)
            || offset_item->valuedouble < 0 || length_item->valuedouble <= 0
            || offset_item->valuedouble > UINT32_MAX || length_item->valuedouble > UINT32_MAX) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    offset = (uint32_t)offset_item->valuedouble;
    requested_len = (uint32_t)length_item->valuedouble;
    if (requested_len > S3_HOST_FILE_CHUNK_MAX_DATA_SIZE) {
        requested_len = S3_HOST_FILE_CHUNK_MAX_DATA_SIZE;
    }
    if (requested_len > buffer_size - S3_HOST_FILE_CHUNK_HEADER_SIZE) {
        requested_len = (uint32_t)(buffer_size - S3_HOST_FILE_CHUNK_HEADER_SIZE);
    }

    ret = app_capture_csv_validate_path(path_item->valuestring, path, sizeof(path));
    cJSON_Delete(root);
    if (ret != ESP_OK) {
        return ret;
    }

    if (app_capture_csv_path_is_active(path)) {
        return ESP_ERR_INVALID_STATE;
    }

    storage_file_lock();
    if (stat(path, &file_stat) != 0 || !S_ISREG(file_stat.st_mode)
            || file_stat.st_size < 0 || file_stat.st_size > UINT32_MAX) {
        storage_file_unlock();
        return ESP_FAIL;
    }

    file_size = (uint32_t)file_stat.st_size;
    if (offset > file_size) {
        storage_file_unlock();
        return ESP_ERR_INVALID_ARG;
    }

    file = fopen(path, "rb");
    if (file == NULL) {
        storage_file_unlock();
        return ESP_FAIL;
    }

    if (fseek(file, (long)offset, SEEK_SET) != 0) {
        fclose(file);
        storage_file_unlock();
        return ESP_FAIL;
    }

    if (requested_len > file_size - offset) {
        requested_len = file_size - offset;
    }

    read_len = fread(buffer + S3_HOST_FILE_CHUNK_HEADER_SIZE, 1, requested_len, file);
    if (ferror(file)) {
        fclose(file);
        storage_file_unlock();
        return ESP_FAIL;
    }

    fclose(file);
    storage_file_unlock();

    if (offset + read_len >= file_size) {
        flags |= S3_HOST_FILE_CHUNK_FLAG_EOF;
    }

    app_write_u32_le(buffer, offset);
    app_write_u32_le(buffer + 4, file_size);
    app_write_u16_le(buffer + 8, (uint16_t)read_len);
    buffer[10] = flags;
    buffer[11] = 0;
    *out_payload_len = S3_HOST_FILE_CHUNK_HEADER_SIZE + read_len;
    return ESP_OK;
}

/**
 * @brief 删除一个已校验的设备端采集 CSV 及其 sidecar 元数据。
 *
 * 删除操作只允许作用于 `/sdcard/logs` 下的 `.csv`，并且拒绝当前仍处于 active
 * 写入状态的文件。调用者负责把每个文件的结果写入协议响应，便于上位机
 * 多选操作时看到部分成功和部分失败的明细。
 *
 * @param[in] path 已通过 `app_capture_csv_validate_path` 校验的 CSV 路径
 * @param[out] error_buffer 删除失败时的人类可读错误
 * @param[in] error_buffer_size 错误缓冲区容量
 *
 * @return
 *      - ESP_OK: CSV 已删除，sidecar 若存在也已尽量删除
 *      - ESP_ERR_INVALID_STATE: 目标 CSV 当前仍在写入
 *      - ESP_ERR_NOT_FOUND: 目标 CSV 不存在
 *      - ESP_FAIL: 文件系统删除失败
 */
static esp_err_t app_delete_one_capture_file(const char *path, char *error_buffer, size_t error_buffer_size)
{
    char meta_path[SD_CARD_STORAGE_MAX_PATH_LEN + 6] = {0};
    struct stat file_stat = {0};

    if (path == NULL || error_buffer == NULL || error_buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (app_capture_csv_path_is_active(path)) {
        (void)snprintf(error_buffer, error_buffer_size, "active");
        return ESP_ERR_INVALID_STATE;
    }

    storage_file_lock();
    if (stat(path, &file_stat) != 0 || !S_ISREG(file_stat.st_mode)) {
        storage_file_unlock();
        (void)snprintf(error_buffer, error_buffer_size, "missing");
        return ESP_ERR_NOT_FOUND;
    }

    if (unlink(path) != 0) {
        int saved_errno = errno;

        storage_file_unlock();
        (void)snprintf(error_buffer, error_buffer_size, "unlink csv failed: errno=%d", saved_errno);
        return ESP_FAIL;
    }

    if (storage_build_capture_meta_path(path, meta_path, sizeof(meta_path)) == ESP_OK) {
        if (unlink(meta_path) != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "delete csv meta failed: %s errno=%d", meta_path, errno);
        }
    }
    storage_file_unlock();

    error_buffer[0] = '\0';
    return ESP_OK;
}

/**
 * @brief 处理 `DELETE_CAPTURE_FILES` 请求。
 *
 * 请求负载为 `{"paths":[...]}`。固件逐项校验路径并执行删除，响应中分别
 * 返回 `deleted[]` 与 `failed[]`，这样 GUI 的多选删除不会因为单个文件
 * active 或缺失而丢失其他文件的处理结果。
 *
 * @param[in] payload 请求 JSON 字节
 * @param[in] payload_len 请求 JSON 长度
 * @param[out] buffer 响应 JSON 缓冲区
 * @param[in] buffer_size 响应 JSON 缓冲区容量
 *
 * @return
 *      - ESP_OK: 请求已处理，逐文件结果见响应 JSON
 *      - ESP_ERR_INVALID_ARG: 请求负载非法
 *      - ESP_ERR_NO_MEM: 响应缓冲区不足
 */
static esp_err_t app_delete_capture_files_json(const uint8_t *payload,
                                               size_t payload_len,
                                               char *buffer,
                                               size_t buffer_size)
{
    enum {
        DELETE_CAPTURE_FILES_MAX_ITEMS = 16,
        DELETE_CAPTURE_FILE_ERROR_MAX_LEN = 64,
    };
    typedef struct {
        char path[SD_CARD_STORAGE_MAX_PATH_LEN];
        char error[DELETE_CAPTURE_FILE_ERROR_MAX_LEN];
        bool deleted;
    } delete_capture_file_result_t;

    char request_json[512] = {0};
    char path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};
    char error_buffer[64] = {0};
    /* The former 3088-byte local array overflowed host_proto_task on real hardware. */
    delete_capture_file_result_t *results = NULL;
    cJSON *root = NULL;
    const cJSON *paths = NULL;
    const cJSON *path_item = NULL;
    char *cursor = buffer;
    size_t remaining = buffer_size;
    bool first_deleted = true;
    bool first_failed = true;
    uint32_t result_count = 0;
    uint32_t deleted_count = 0;
    esp_err_t ret = ESP_OK;

    if (payload == NULL || buffer == NULL || buffer_size == 0
            || payload_len == 0 || payload_len >= sizeof(request_json)) {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(request_json, payload, payload_len);
    request_json[payload_len] = '\0';

    root = cJSON_Parse(request_json);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    paths = cJSON_GetObjectItemCaseSensitive(root, "paths");
    if (!cJSON_IsArray(paths) || cJSON_GetArraySize(paths) <= 0
            || cJSON_GetArraySize(paths) > DELETE_CAPTURE_FILES_MAX_ITEMS) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    ret = storage_prepare_sdcard_backend();
    if (ret != ESP_OK) {
        cJSON_Delete(root);
        return ret;
    }
    results = calloc((size_t)cJSON_GetArraySize(paths), sizeof(*results));
    if (results == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    cJSON_ArrayForEach(path_item, paths) {
        const char *requested_path = NULL;
        delete_capture_file_result_t *result = NULL;

        if (result_count >= DELETE_CAPTURE_FILES_MAX_ITEMS) {
            break;
        }
        result = &results[result_count++];

        if (!cJSON_IsString(path_item) || path_item->valuestring == NULL) {
            (void)snprintf(result->error, sizeof(result->error), "invalid path");
            continue;
        }

        requested_path = path_item->valuestring;
        ret = app_capture_csv_validate_path(requested_path, path, sizeof(path));
        if (ret != ESP_OK) {
            (void)snprintf(result->error, sizeof(result->error), "invalid path");
            continue;
        }
        (void)snprintf(result->path, sizeof(result->path), "%s", path);

        ret = app_delete_one_capture_file(path, error_buffer, sizeof(error_buffer));
        if (ret == ESP_OK) {
            result->deleted = true;
            deleted_count++;
        } else {
            (void)snprintf(result->error,
                           sizeof(result->error),
                           "%s",
                           error_buffer[0] != '\0' ? error_buffer : esp_err_to_name(ret));
        }
    }

    cJSON_Delete(root);

    ret = app_json_appendf(&cursor, &remaining, "{\"deleted\":[");
    if (ret != ESP_OK) {
        free(results);
        return ret;
    }

    for (uint32_t i = 0; i < result_count; ++i) {
        if (!results[i].deleted) {
            continue;
        }

        ret = app_json_appendf(&cursor,
                               &remaining,
                               "%s{\"path\":\"%s\",\"deleted\":true}",
                               first_deleted ? "" : ",",
                               results[i].path);
        if (ret != ESP_OK) {
            free(results);
            return ret;
        }
        first_deleted = false;
    }

    ret = app_json_appendf(&cursor, &remaining, "],\"failed\":[");
    if (ret != ESP_OK) {
        free(results);
        return ret;
    }

    for (uint32_t i = 0; i < result_count; ++i) {
        if (results[i].deleted) {
            continue;
        }

        ret = app_json_appendf(&cursor,
                               &remaining,
                               "%s{\"path\":\"%s\",\"error\":\"%s\"}",
                               first_failed ? "" : ",",
                               results[i].path,
                               results[i].error);
        if (ret != ESP_OK) {
            free(results);
            return ret;
        }
        first_failed = false;
    }

    ret = app_json_appendf(&cursor, &remaining, "]}");
    free(results);
    if (ret != ESP_OK) {
        return ret;
    }

    if (deleted_count > 0) {
        collector_lock();
        s_host_last_error[0] = '\0';
        (void)snprintf(s_host_last_event,
                       sizeof(s_host_last_event),
                       "deleted %" PRIu32 " capture csv file(s)",
                       deleted_count);
        collector_unlock();
    }

    return ESP_OK;
}

/**
 * @brief 响应上位机的开始/停止采集请求。
 *
 * 该接口先用短状态锁检查采集控制是否就绪，再用 SPI 操作锁串行化
 * C5 启停命令，最后回到短状态锁更新 `last_error/last_event` 字段。
 *
 * @param[in] enabled `true` 开始采集，`false` 停止采集
 *
 * @return
 *      - ESP_OK: 控制命令处理完成
 *      - 其他: 至少一个在线设备执行失败
 */
static esp_err_t app_set_capture_enabled_from_host(bool enabled)
{
    esp_err_t ret = ESP_OK;
    bool ready = false;
    const char *action_name = enabled ? "start capture" : "stop capture";

    collector_lock();
    ready = s_host_capture_control_ready;
    if (!ready) {
        (void)snprintf(s_host_last_error,
                       sizeof(s_host_last_error),
                       "capture control is not ready");
        (void)snprintf(s_host_last_event,
                       sizeof(s_host_last_event),
                       "waiting for board initialization");
        ESP_LOGW(TAG, "%s rejected: capture control is not ready", action_name);
        collector_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    collector_unlock();

    collector_spi_lock();
    ret = collector_set_capture_session_enabled_all(enabled);
    collector_spi_unlock();

    collector_lock();
    if (ret == ESP_OK) {
        s_host_last_error[0] = '\0';
        (void)snprintf(s_host_last_event,
                       sizeof(s_host_last_event),
                       "%s requested by host",
                       enabled ? "start capture" : "stop capture");
    } else {
        (void)snprintf(s_host_last_error,
                       sizeof(s_host_last_error),
                       "%s failed: %s",
                       action_name,
                       esp_err_to_name(ret));
        (void)snprintf(s_host_last_event,
                       sizeof(s_host_last_event),
                       "%s request failed",
                       action_name);
        ESP_LOGW(TAG, "%s request failed: %s", action_name, esp_err_to_name(ret));
    }
    collector_unlock();

    return ret;
}

/**
 * @brief 响应上位机的 Receiver 配置应用请求。
 *
 * `SET_CONFIG` 只更新 S3 RAM 中的配置草案；该接口才会把当前草案下发到
 * 各在线 C5，并触发 C5 重建 Wi-Fi/CSI 接收链路。
 *
 * @param[out] buffer 响应 JSON 缓冲区
 * @param[in] buffer_size 响应 JSON 缓冲区容量
 *
 * @return
 *      - ESP_OK: 应用完成
 *      - 其他: 至少一个槽位失败
 */
static esp_err_t app_apply_receiver_config_from_host(char *buffer, size_t buffer_size)
{
    esp_err_t ret;
    bool ready = false;

    if (buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    collector_lock();
    ready = s_host_capture_control_ready;
    if (!ready) {
        (void)snprintf(buffer, buffer_size, "{\"error\":\"capture control is not ready\"}");
        collector_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    collector_unlock();

    collector_spi_lock();
    ret = collector_apply_receiver_config_all();
    collector_spi_unlock();

    collector_lock();
    if (ret == ESP_OK) {
        s_host_last_error[0] = '\0';
        (void)snprintf(s_host_last_event, sizeof(s_host_last_event), "receiver config applied by host");
        (void)snprintf(buffer, buffer_size, "{\"applied\":true}");
    } else {
        (void)snprintf(s_host_last_error, sizeof(s_host_last_error),
                       "receiver config apply failed: %s", esp_err_to_name(ret));
        (void)snprintf(s_host_last_event, sizeof(s_host_last_event), "receiver config apply failed");
        (void)snprintf(buffer, buffer_size, "{\"applied\":false,\"error\":\"%s\"}", esp_err_to_name(ret));
    }
    collector_unlock();

    return ret;
}

/**
 * @brief 将 C 标准库缓冲区和文件系统缓存同步到 SD 介质。
 *
 * 先执行 `fflush`，再按配置执行 `fsync`。该顺序可以覆盖“进程内缓冲”
 * 和“文件系统页缓存”两层缓存，降低突然断电时的数据丢失概率。
 *
 * @return
 *      - ESP_OK: 同步成功
 *      - ESP_ERR_INVALID_STATE: CSV 文件句柄无效
 *      - ESP_FAIL: 同步失败
 */
static esp_err_t storage_sync_csv_file(void)
{
    if (s_sd_csv_file == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (fflush(s_sd_csv_file) != 0) {
        ESP_LOGE(TAG, "sd csv fflush failed: path=%s errno=%d", s_sd_csv_path, errno);
        clearerr(s_sd_csv_file);
        return ESP_FAIL;
    }

#if S3_SD_ENABLE_FSYNC
    int fd = fileno(s_sd_csv_file);
    if (fd < 0) {
        ESP_LOGE(TAG, "sd csv fileno failed: path=%s", s_sd_csv_path);
        return ESP_FAIL;
    }

    if (fsync(fd) != 0) {
        ESP_LOGE(TAG, "sd csv fsync failed: path=%s errno=%d", s_sd_csv_path, errno);
        return ESP_FAIL;
    }
#endif

    return ESP_OK;
}

/**
 * @brief 将缓存中的 CSV 文本批量写入 SD 卡。
 *
 * 该函数仅由存储任务或受 `storage_file_lock()` 保护的收尾流程调用。
 * 写入后会执行 `fflush + fsync`（可配置），尽量缩小掉电数据丢失窗口。
 */
static esp_err_t storage_flush_staged_csv(void)
{
    size_t written = 0;

    if (s_sd_csv_file == NULL || s_sd_stage_len == 0) {
        return ESP_OK;
    }

    written = fwrite(s_sd_stage_buffer, 1, s_sd_stage_len, s_sd_csv_file);
    if (written != s_sd_stage_len) {
        ESP_LOGE(TAG, "sd csv write failed: path=%s expect=%u actual=%u",
                 s_sd_csv_path, (unsigned)s_sd_stage_len, (unsigned)written);
        clearerr(s_sd_csv_file);
        s_sd_stage_len = 0;
        s_sd_stage_frames = 0;
        return ESP_FAIL;
    }

    if (storage_sync_csv_file() != ESP_OK) {
        s_sd_stage_len = 0;
        s_sd_stage_frames = 0;
        return ESP_FAIL;
    }

    s_sd_stage_len = 0;
    s_sd_stage_frames = 0;
    s_sd_last_flush_tick = xTaskGetTickCount();
    return ESP_OK;
}

/**
 * @brief 将单行 CSV 文本写入内存缓存，并按阈值触发批量刷盘。
 *
 * 该函数运行在异步存储任务中，允许在此处执行 `fwrite/fflush/fsync`。
 * 采集轮询路径只负责把完整 CSV 行投递到队列，不直接调用本函数。
 *
 * 刷盘触发条件：
 * 1. 缓存即将写满
 * 2. 缓存的帧数达到 `S3_SD_BATCH_FRAME_COUNT`
 * 3. 当前行长度超过缓存容量（会先刷旧缓存，再直接写入该行）
 *
 * @param[in] line CSV 单行文本
 * @param[in] line_len 文本长度（字节）
 *
 * @return
 *      - ESP_OK: 缓存/写入成功
 *      - ESP_ERR_INVALID_STATE: CSV 文件尚未准备好
 *      - ESP_ERR_INVALID_ARG: 输入参数无效
 *      - 其他: 刷盘失败
 */
static esp_err_t storage_stage_csv_line(const char *line, size_t line_len)
{
    if (s_sd_csv_file == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (line == NULL || line_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (line_len > sizeof(s_sd_stage_buffer)) {
        size_t written = 0;
        ESP_RETURN_ON_ERROR(storage_flush_staged_csv(), TAG, "flush before oversized line failed");
        written = fwrite(line, 1, line_len, s_sd_csv_file);
        if (written != line_len || storage_sync_csv_file() != ESP_OK) {
            ESP_LOGE(TAG, "sd csv direct write failed: path=%s len=%u", s_sd_csv_path, (unsigned)line_len);
            clearerr(s_sd_csv_file);
            return ESP_FAIL;
        }
        s_sd_last_flush_tick = xTaskGetTickCount();
        return ESP_OK;
    }

    if (s_sd_stage_len + line_len > sizeof(s_sd_stage_buffer)) {
        ESP_RETURN_ON_ERROR(storage_flush_staged_csv(), TAG, "flush on buffer full failed");
    }

    memcpy(s_sd_stage_buffer + s_sd_stage_len, line, line_len);
    s_sd_stage_len += line_len;
    s_sd_stage_frames++;

    if (s_sd_stage_frames >= S3_SD_BATCH_FRAME_COUNT) {
        ESP_RETURN_ON_ERROR(storage_flush_staged_csv(), TAG, "flush on frame batch failed");
    }

    return ESP_OK;
}

/**
 * @brief 将一帧 CSI 数据整理成轻量快照并投递到 SD 写入队列。
 *
 * 这里运行在 C5 SPI 轮询所在的 `main` 任务中，只做边界校验和定长拷贝。
 * CSV 文本格式化和可能阻塞的文件操作交给 `sd_csv_writer`，避免高频采集时
 * 在 main 栈上叠加大字符串缓冲。
 *
 * @param[in] device 当前槽位对应的设备状态
 * @param[in] frame_header 解析后的 CSI 帧头
 * @param[in] frame_payload SPI 返回的完整帧数据（帧头 + CSI + CRC）
 * @param[in] frame_payload_len 完整帧长度
 */
static void storage_stage_csi_frame(const c5_device_state_t *device,
                                    const csi_spi_frame_hdr_t *frame_header,
                                    const uint8_t *frame_payload,
                                    size_t frame_payload_len)
{
    static uint32_t s_sd_skip_log_throttle = 0;
    const uint8_t *csi_data = NULL;

    if (device == NULL || frame_header == NULL || frame_payload == NULL) {
        return;
    }

    if (!host_config_is_sd_write_enabled()) {
        if (((++s_sd_skip_log_throttle) & 0x1FU) == 1U) {
            ESP_LOGD(TAG, "sd stage skipped: sd_write_enabled=false (slot=%u frame_id=%u)",
                     (unsigned)device->slot_id,
                     (unsigned)frame_header->frame_id);
        }
        return;
    }

    if (s_storage_csv_queue == NULL || s_sd_csv_file == NULL || s_storage_finalizing) {
        return;
    }

    if (frame_payload_len < CSI_SPI_FRAME_OVERHEAD_BYTES
            || frame_header->csi_data_len > CSI_SPI_MAX_CSI_DATA_LEN
            || (size_t)frame_header->csi_data_len + CSI_SPI_FRAME_OVERHEAD_BYTES != frame_payload_len) {
        ESP_LOGW(TAG, "skip sd csv stage: invalid frame payload len=%u csi_len=%u",
                 (unsigned)frame_payload_len, frame_header->csi_data_len);
        return;
    }

    csi_data = frame_payload + sizeof(csi_spi_frame_hdr_t);

    s_storage_enqueue_item.slot_id = device->slot_id;
    s_storage_enqueue_item.board_uid = device->board_uid;
    s_storage_enqueue_item.collector_uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    s_storage_enqueue_item.frame_header = *frame_header;
    memcpy(s_storage_enqueue_item.csi_data, csi_data, frame_header->csi_data_len);

    if (xQueueSend(s_storage_csv_queue, &s_storage_enqueue_item, 0) != pdTRUE) {
        uint32_t dropped = ++s_sd_queue_dropped_lines;

        if ((dropped & 0x3FU) == 1U) {
            ESP_LOGW(TAG, "sd csv queue full, dropped_lines=%" PRIu32, dropped);
        }
    }
}

/**
 * @brief 在低流量场景按时间阈值触发一次缓存刷盘。
 */
static void storage_flush_if_due(void)
{
    TickType_t interval_ticks = pdMS_TO_TICKS(S3_SD_FLUSH_INTERVAL_MS);
    TickType_t now = xTaskGetTickCount();

    if (s_sd_csv_file == NULL || s_sd_stage_len == 0) {
        return;
    }

    if (interval_ticks == 0 || (now - s_sd_last_flush_tick) >= interval_ticks) {
        esp_err_t ret = storage_flush_staged_csv();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "periodic sd csv flush failed: %s", esp_err_to_name(ret));
        }
    }
}

/**
 * @brief 将当前队列中尚未写入的 CSI frame 全部写入当前 CSV。
 *
 * 调用方必须已经通过 `storage_file_lock()` 独占文件访问。该函数用于
 * 采集停止、CSV 轮转和关机收尾，确保切换文件前不会把上一轮采集的
 * 队列残留写进下一轮 CSV。
 *
 * @return
 *      - ESP_OK: 队列已清空且全部写入成功
 *      - 其他: 首个写入失败的错误码
 */
static esp_err_t storage_drain_csv_queue_locked(void)
{
    esp_err_t first_error = ESP_OK;

    if (s_storage_csv_queue == NULL) {
        return ESP_OK;
    }

    while (true) {
        storage_csi_frame_item_t item = {0};

        if (xQueueReceive(s_storage_csv_queue, &item, 0) != pdTRUE) {
            break;
        }

        esp_err_t write_ret = storage_write_csi_frame_item(&item);
        if (write_ret != ESP_OK && first_error == ESP_OK) {
            first_error = write_ret;
        }
    }

    return first_error;
}

/**
 * @brief 在持锁状态下刷盘并关闭当前 CSV 文件。
 *
 * 文件关闭后保留 `s_sd_csv_path`，使上位机仍能看到最近一次采集对应的
 * CSV 名称；下一次 `START_CAPTURE` 会重新创建递增编号的新文件。
 *
 * @return
 *      - ESP_OK: 当前没有文件或关闭成功
 *      - 其他: 队列写入、刷盘或关闭失败
 */
static esp_err_t storage_close_csv_file_locked(void)
{
    if (s_sd_csv_file == NULL) {
        if (s_storage_csv_queue != NULL) {
            xQueueReset(s_storage_csv_queue);
        }
        s_sd_stage_len = 0;
        s_sd_stage_frames = 0;
        return ESP_OK;
    }

    esp_err_t first_error = storage_drain_csv_queue_locked();

    esp_err_t flush_ret = storage_flush_staged_csv();
    if (flush_ret != ESP_OK && first_error == ESP_OK) {
        first_error = flush_ret;
    }

    if (fclose(s_sd_csv_file) != 0 && first_error == ESP_OK) {
        ESP_LOGE(TAG, "sd csv fclose failed: path=%s errno=%d", s_sd_csv_path, errno);
        first_error = ESP_FAIL;
    }

    s_sd_csv_file = NULL;
    s_sd_stage_len = 0;
    s_sd_stage_frames = 0;

    return first_error;
}

/**
 * @brief 将队列中的 CSI frame 记录格式化并写入 CSV staging buffer。
 *
 * 大块 CSV 行缓冲只存在于存储任务栈上，避免 C5 SPI 轮询所在的 `main`
 * 任务在 burst 读帧路径中叠加大局部数组后发生栈溢出。
 */
static esp_err_t storage_write_csi_frame_item(const storage_csi_frame_item_t *item)
{
    static const char hex_table[] = "0123456789ABCDEF";
    char line[S3_SD_CSV_LINE_MAX_LEN] = {0};
    char source_mac[18] = {0};
    const csi_spi_frame_hdr_t *frame_header = NULL;
    int offset = 0;

    if (item == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    frame_header = &item->frame_header;
    if (frame_header->csi_data_len > CSI_SPI_MAX_CSI_DATA_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    (void)snprintf(source_mac, sizeof(source_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                   frame_header->source_mac[0],
                   frame_header->source_mac[1],
                   frame_header->source_mac[2],
                   frame_header->source_mac[3],
                   frame_header->source_mac[4],
                   frame_header->source_mac[5]);

    offset = snprintf(line, sizeof(line),
                      "%u,%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%d,%d,%u,%u,%u,%s,",
                      (unsigned)item->slot_id,
                      item->board_uid,
                      frame_header->session_id,
                      frame_header->frame_id,
                      frame_header->tx_seq,
                      frame_header->local_timestamp_us,
                      item->collector_uptime_ms,
                      frame_header->rssi,
                      frame_header->noise_floor,
                      (unsigned)frame_header->channel,
                      frame_header->csi_data_len,
                      (frame_header->flags & CSI_SPI_FRAME_FLAG_FAKE_DATA) != 0,
                      source_mac);
    if (offset <= 0 || (size_t)offset >= sizeof(line)) {
        ESP_LOGW(TAG, "skip sd csv stage: metadata line too long");
        return ESP_ERR_INVALID_SIZE;
    }

    for (uint16_t i = 0; i < frame_header->csi_data_len; ++i) {
        if ((size_t)offset + 2 >= sizeof(line)) {
            ESP_LOGW(TAG, "skip sd csv stage: csi hex exceeds line buffer");
            return ESP_ERR_INVALID_SIZE;
        }

        line[offset++] = hex_table[item->csi_data[i] >> 4];
        line[offset++] = hex_table[item->csi_data[i] & 0x0F];
    }

    if ((size_t)offset + 1 >= sizeof(line)) {
        ESP_LOGW(TAG, "skip sd csv stage: no room for line ending");
        return ESP_ERR_INVALID_SIZE;
    }
    line[offset++] = '\n';

    return storage_stage_csv_line(line, (size_t)offset);
}

/**
 * @brief 异步 CSV 写入任务。
 *
 * 采集轮询路径只把 CSI frame 快照投递到固定容量队列；本任务独占执行
 * CSV 文本格式化以及 `fwrite/fflush/fsync` 等可能阻塞的文件系统操作。
 * 取队列项和写文件共用同一把锁，避免已取出的旧会话数据在关闭/换文件
 * 后写进新文件。只做非阻塞取队列，空闲等待必须放在文件锁之外。
 */
static void storage_csv_writer_task(void *arg)
{
    TickType_t wait_ticks = pdMS_TO_TICKS(S3_STORAGE_QUEUE_WAIT_MS);
    storage_csi_frame_item_t item = {0};

    (void)arg;

    if (wait_ticks == 0) {
        wait_ticks = 1;
    }

    while (true) {
        esp_err_t ret = ESP_OK;

        if (s_storage_finalizing) {
            vTaskDelay(wait_ticks);
            continue;
        }

        storage_file_lock();
        bool received = xQueueReceive(s_storage_csv_queue, &item, 0) == pdTRUE;
        if (received) {
            ret = storage_write_csi_frame_item(&item);
        }
        storage_flush_if_due();
        storage_file_unlock();

        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "async sd csv write failed: %s", esp_err_to_name(ret));
        }
        if (!received) {
            vTaskDelay(wait_ticks);
        }
    }
}

/**
 * @brief 将缓存数据安全落盘并卸载 SD 卡。
 *
 * 该接口用于重启/关机前的收尾动作，按“刷缓存 -> 关闭文件 -> 卸载文件系统”
 * 的顺序执行。若其中某一步失败，函数会继续尝试后续步骤，并返回首个错误码。
 *
 * @return
 *      - ESP_OK: 全部步骤成功
 *      - 其他: 首个失败步骤对应的错误码
 */
static esp_err_t storage_finalize_and_unmount(void)
{
    esp_err_t first_error = ESP_OK;

    s_storage_finalizing = true;
    storage_file_lock();
    esp_err_t close_ret = storage_close_csv_file_locked();
    if (close_ret != ESP_OK && first_error == ESP_OK) {
        first_error = close_ret;
    }
    storage_file_unlock();

    if (sd_card_storage_is_mounted()) {
        esp_err_t unmount_ret = sd_card_storage_unmount();
        if (unmount_ret != ESP_OK && first_error == ESP_OK) {
            first_error = unmount_ret;
        }
    }

    return first_error;
}

/**
 * @brief 系统重启/关机前触发的安全落盘处理。
 *
 * 该回调在 `esp_restart` 等受控退出路径下执行，用于把缓存数据写入 SD 并
 * 卸载文件系统，减少“异常完整但未落盘”的情况。
 */
static void app_shutdown_handler(void)
{
    csi_push_stop();

    esp_err_t ret = storage_finalize_and_unmount();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "shutdown storage finalize completed");
    } else {
        ESP_LOGW(TAG, "shutdown storage finalize failed: %s", esp_err_to_name(ret));
    }
}

/**
 * @brief 初始化 SD 卡文件系统和异步 CSV 写入后台资源。
 *
 * 这里只准备挂载点、队列和写入任务，不在启动阶段创建具体 CSV 文件。
 * 每次 `START_CAPTURE` 会通过 `storage_open_new_capture_csv()` 创建一个
 * 新的递增编号文件，从而让一次采集对应一个独立 CSV。
 *
 * @return
 *      - ESP_OK: 后台资源准备完成
 *      - 其他: SD 卡挂载、队列或任务创建失败
 */
static esp_err_t storage_prepare_sdcard_backend(void)
{
    storage_file_lock();
    esp_err_t ret = sd_card_storage_mount();

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "sdcard mount skipped: %s", esp_err_to_name(ret));
        storage_file_unlock();
        return ret;
    }

    if (s_storage_csv_queue == NULL) {
        s_storage_csv_queue = xQueueCreateStatic(S3_SD_QUEUE_DEPTH,
                                                 sizeof(storage_csi_frame_item_t),
                                                 s_storage_csv_queue_storage,
                                                 &s_storage_csv_queue_buffer);
    }

    if (s_storage_csv_queue == NULL) {
        ESP_LOGE(TAG, "csv queue create failed");
        storage_file_unlock();
        return ESP_ERR_NO_MEM;
    }

    if (s_storage_task_handle == NULL) {
        s_storage_task_handle = xTaskCreateStatic(storage_csv_writer_task,
                                                  "sd_csv_writer",
                                                  S3_STORAGE_TASK_STACK_WORDS,
                                                  NULL,
                                                  tskIDLE_PRIORITY + 2,
                                                  s_storage_task_stack,
                                                  &s_storage_task_buffer);
    }

    if (s_storage_task_handle == NULL) {
        ESP_LOGE(TAG, "csv writer task create failed");
        storage_file_unlock();
        return ESP_ERR_NO_MEM;
    }

    s_storage_finalizing = false;
    storage_file_unlock();
    ESP_LOGI(TAG, "csv backend ready (batch=%u, stage=%u bytes, queue_depth=%u)",
             (unsigned)S3_SD_BATCH_FRAME_COUNT,
             (unsigned)S3_SD_STAGE_BUFFER_SIZE,
             (unsigned)S3_SD_QUEUE_DEPTH);
    return ESP_OK;
}

/**
 * @brief 为一次新的采集创建 CSV 文件并写入表头。
 *
 * 调用方通常已经暂停 C5 轮询；本函数仍会持有存储锁，先创建并验证
 * 新文件，再把上一轮采集的队列残留和 staging buffer 写完并切换句柄。
 * 如果新文件创建失败，旧文件会继续保持原状，避免正在采集时失去落盘
 * 目标。
 *
 * @return
 *      - ESP_OK: 新 CSV 已准备好
 *      - 其他: 后台资源、文件创建或表头写入失败
 */
static esp_err_t storage_open_new_capture_csv(void)
{
    char csv_path[SD_CARD_STORAGE_MAX_PATH_LEN] = {0};
    char capture_id[S3_CAPTURE_ID_MAX_LEN] = {0};
    FILE *csv_file = NULL;
    esp_err_t meta_ret = ESP_OK;
    esp_err_t ret;

    if (!host_config_is_sd_write_enabled()) {
        ESP_LOGI(TAG, "csv open skipped: sd_write_enabled=false, capture will run without persisting");
        return ESP_OK;
    }

    ret = storage_prepare_sdcard_backend();
    if (ret != ESP_OK) {
        return ret;
    }

    storage_file_lock();
    ret = sd_card_storage_create_incremental_csv(NULL, "collector", 1, &csv_file, csv_path, sizeof(csv_path));
    if (ret != ESP_OK) {
        storage_file_unlock();
        ESP_LOGW(TAG, "csv create failed: %s", esp_err_to_name(ret));
        return ret;
    }

    (void)setvbuf(csv_file, NULL, _IOFBF, 4096);

    if (fwrite(S3_SD_CSV_HEADER, 1, strlen(S3_SD_CSV_HEADER), csv_file) != strlen(S3_SD_CSV_HEADER)
            || fflush(csv_file) != 0) {
        ESP_LOGE(TAG, "csv header write failed: %s", csv_path);
        fclose(csv_file);
        storage_file_unlock();
        return ESP_FAIL;
    }

#if S3_SD_ENABLE_FSYNC
    int csv_fd = fileno(csv_file);
    if (csv_fd < 0 || fsync(csv_fd) != 0) {
        ESP_LOGE(TAG, "csv header fsync failed: %s errno=%d", csv_path, errno);
        fclose(csv_file);
        storage_file_unlock();
        return ESP_FAIL;
    }
#endif

    storage_generate_capture_id(capture_id, sizeof(capture_id));
    meta_ret = storage_write_capture_meta(csv_path, capture_id);
    if (meta_ret != ESP_OK) {
        ESP_LOGW(TAG, "csv capture metadata write failed: path=%s err=%s",
                 csv_path,
                 esp_err_to_name(meta_ret));
    }

    ret = storage_close_csv_file_locked();
    if (ret != ESP_OK) {
        (void)fclose(csv_file);
        storage_file_unlock();
        return ret;
    }

    s_sd_csv_file = csv_file;
    s_sd_stage_len = 0;
    s_sd_stage_frames = 0;
    s_sd_last_flush_tick = xTaskGetTickCount();
    (void)snprintf(s_sd_csv_path, sizeof(s_sd_csv_path), "%s", csv_path);
    (void)snprintf(s_sd_capture_id, sizeof(s_sd_capture_id), "%s", capture_id);
    storage_file_unlock();

    ESP_LOGI(TAG, "csv file ready for capture: %s capture_id=%s", s_sd_csv_path, s_sd_capture_id);
    return ESP_OK;
}

/**
 * @brief 结束当前采集 CSV 的写入并关闭文件。
 *
 * 停止采集后调用该接口，可以让本轮 CSV 尽快落盘并释放文件句柄。路径
 * 会继续保留在运行状态中，供上位机显示最近一次采集文件。
 *
 * @return
 *      - ESP_OK: 当前没有文件或关闭成功
 *      - 其他: 队列写入、刷盘或关闭失败
 */
static esp_err_t storage_close_capture_csv(void)
{
    esp_err_t ret;

    storage_file_lock();
    ret = storage_close_csv_file_locked();
    storage_file_unlock();

    if (ret == ESP_OK && s_sd_csv_path[0] != '\0') {
        ESP_LOGI(TAG, "csv file closed after capture: %s", s_sd_csv_path);
    }

    return ret;
}

/**
 * @brief 应用入口。
 *
 * 启动阶段先初始化 NVS、共享状态锁、PD 电压检测 ADC 和 USB CDC
 * 上位机控制面，然后再阻塞等待 PD 输入电压进入 8V~16V 合法范围。
 * 这样即使外部 PD 供电不足，上位机也能通过 `GET_RUNTIME_STATUS`
 * 看到当前电压和等待原因；确认供电正常后，再继续执行 GPIO、I2C、
 * SPI、C5 供电与轮询相关初始化。
 */
void app_main(void)
{
    esp_err_t ret;
    spi_link_master_config_t spi_client_config = {
        .context = NULL,
        .select_device = c5_spi_client_select_device,
        .deselect_all = c5_spi_client_deselect_all,
        .transfer_bytes = c5_spi_client_transfer_bytes,
        .response_gap_us = S3_SPI_RESPONSE_GAP_US,
        .transfer_capacity = CSI_SPI_TRANSFER_CAPACITY,
    };
    host_protocol_service_callbacks_t host_callbacks = {
        .build_device_info_json = app_build_device_info_json,
        .build_runtime_status_json = app_build_runtime_status_json,
        .build_capture_status_json = app_build_capture_status_json,
        .build_config_json = app_build_config_json,
        .set_config_json = app_set_config_json,
        .save_config_json = app_save_config_json,
        .build_capture_file_list_json = app_build_capture_file_list_json,
        .read_capture_file_chunk = app_read_capture_file_chunk,
        .delete_capture_files_json = app_delete_capture_files_json,
        .sd_file_request = app_sd_file_request,
        .set_capture_enabled = app_set_capture_enabled_from_host,
        .apply_receiver_config = app_apply_receiver_config_from_host,
    };
    host_link_t host_link = {
        .name = "usb_cdc",
        .init = usb_cdc_host_link_init,
        .read = usb_cdc_host_link_read,
        .write = usb_cdc_host_link_write,
        .context = NULL,
    };
    host_config_t startup_config = {0};

    board_log_configuration();
    ESP_LOGI(TAG, "s3-storage-v4 2026-11-24: optional SD, bounded file operations, serialized USB TX");

    ret = esp_register_shutdown_handler(app_shutdown_handler);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "register shutdown handler failed: %s", esp_err_to_name(ret));
    }

    // 板载存储初始化
    ESP_ERROR_CHECK(storage_init());
    ESP_ERROR_CHECK(host_config_load());
    ESP_ERROR_CHECK(csi_push_init());

    s_collector_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_collector_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    s_collector_spi_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_collector_spi_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    s_storage_file_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_storage_file_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_LOGI(TAG, "USB CDC Starting. ESP Monitor will disconnect later.");
    /*
     * 先初始化 PD ADC 和 USB CDC 控制面，再等待 PD 电压合法。
     * 否则 PD 电压不足时主任务会卡在等待循环，上位机无法连接查看原因。
     */
    ESP_ERROR_CHECK(board_init_pd_voltage_adc());
    ret = host_protocol_service_start(&host_link, &host_callbacks);
    ESP_ERROR_CHECK(ret);

    // 协议服务就绪后，按 NVS 中的开关决定是否启动 USB 推流任务
    if (host_config_is_usb_push_enabled()) {
        esp_err_t push_err = csi_push_start();
        if (push_err != ESP_OK) {
            ESP_LOGE(TAG, "start csi_push on boot failed: %s", esp_err_to_name(push_err));
        }
    }

    // PD 电压不在范围内则不继续往下执行，但上位机此时已经可以查询状态。
    // ESP_ERROR_CHECK(board_wait_for_valid_pd_voltage());

    // @Todo: 上位机增加开关：手动上电，可跳过PD检测，手动上电用于升级等用途
    // 启用对外输出3.3V
    ESP_ERROR_CHECK(board_init_power_control());
    ESP_ERROR_CHECK(board_set_c5_power_enabled(true));
    vTaskDelay(pdMS_TO_TICKS(3000));

    // 供电确认正常后，再初始化默认 GPIO 状态以及共享总线资源。
    ESP_ERROR_CHECK(board_init_cs_pins());
    ESP_ERROR_CHECK(board_spi_init());
    ESP_ERROR_CHECK(board_i2c_init());

    ESP_ERROR_CHECK(c5_deselect_all());

    ESP_ERROR_CHECK(spi_link_master_init(&s_spi_link, &spi_client_config));

    // I2C 扫描仅用于联调辅助，探测异常不应直接中断整机启动。
    ret = board_scan_i2c_bus();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "skip I2C bus scan because scan setup failed: %s", esp_err_to_name(ret));
    }


    board_log_pd_voltage();
    clock_distributor_init_if_present();
    ret = host_config_is_sd_write_enabled() ? storage_prepare_sdcard_backend() : ESP_OK;
    if (ret != ESP_OK) {
        collector_lock();
        (void)snprintf(s_host_last_error,
                       sizeof(s_host_last_error),
                       "csv backend: %s",
                       esp_err_to_name(ret));
        collector_unlock();
    }

    collector_spi_lock();
    collector_bootstrap_devices();
    host_config_get(&startup_config);
    ret = collector_apply_receiver_config_all();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "initial receiver config apply finished with warning: %s", esp_err_to_name(ret));
        collector_lock();
        (void)snprintf(s_host_last_error,
                       sizeof(s_host_last_error),
                       "initial receiver config: %s",
                       esp_err_to_name(ret));
        collector_unlock();
    }
    ret = collector_set_capture_session_enabled_all(startup_config.capture_default_enabled);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG,
                 "initial %s capture sync finished with warning: %s",
                 startup_config.capture_default_enabled ? "start" : "stop",
                 esp_err_to_name(ret));
        collector_lock();
        (void)snprintf(s_host_last_error,
                       sizeof(s_host_last_error),
                       "initial %s capture: %s",
                       startup_config.capture_default_enabled ? "start" : "stop",
                       esp_err_to_name(ret));
        collector_unlock();
    }
    collector_spi_unlock();

    collector_lock();
    s_host_capture_control_ready = true;
    (void)snprintf(s_host_last_event, sizeof(s_host_last_event), "bootstrap completed");
    collector_unlock();

    while (true) {
#if S3_POLL_ROUND_LOG_ENABLE
        TickType_t round_start_tick = xTaskGetTickCount();
        uint32_t round_frames_read = 0;
        uint32_t round_elapsed_ms = 0;
#endif

        collector_spi_lock();
#if S3_POLL_ROUND_LOG_ENABLE
        round_frames_read = collector_poll_once();
#else
        (void)collector_poll_once();
#endif
        collector_spi_unlock();
#if S3_POLL_ROUND_LOG_ENABLE
        round_elapsed_ms = (uint32_t)((xTaskGetTickCount() - round_start_tick) * portTICK_PERIOD_MS);
        ESP_LOGI(TAG, "poll round: elapsed=%" PRIu32 "ms read_frames=%" PRIu32,
                 round_elapsed_ms, round_frames_read);
#endif

        TickType_t delay_ticks = pdMS_TO_TICKS(S3_POLL_INTERVAL_MS);
        vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);
    }
}
