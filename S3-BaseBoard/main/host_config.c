#include "host_config.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"

#define HOST_CONFIG_NVS_NAMESPACE "csi_cfg"
#define HOST_CONFIG_NVS_KEY       "host"
#define HOST_CONFIG_RECORD_MAGIC  0x53434647U
#define HOST_CONFIG_RECORD_VER    3
#define HOST_CONFIG_RECORD_VER_LEGACY 2

#define HOST_CONFIG_STATUS_INTERVAL_MIN_MS 100U
#define HOST_CONFIG_STATUS_INTERVAL_MAX_MS 60000U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    host_config_t config;
} host_config_record_t;

/**
 * @brief 旧版 v2 配置镜像。
 *
 * 仅用于 NVS 反序列化兼容；`sd_write_enabled` / `usb_push_enabled` 在 v2
 * 中不存在，迁移时按默认值补齐。
 */
typedef struct {
    bool capture_default_enabled;
    uint32_t slot_enable_mask;
    uint32_t status_report_interval_ms;
    char source_mode[HOST_CONFIG_SOURCE_MODE_MAX_LEN];
    bool event_log_enabled;
    char user_note[HOST_CONFIG_USER_NOTE_MAX_LEN];
    csi_spi_receiver_config_payload_t receiver_config;
} host_config_v2_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    host_config_v2_t config;
} host_config_v2_record_t;

static const char *TAG = "host_config";
static host_config_t s_current_config;

static esp_err_t host_config_validate_compatible_v2(const host_config_v2_t *config,
                                                    char *error_buffer,
                                                    size_t error_buffer_size);

static void host_config_set_error(char *buffer, size_t buffer_size, const char *message)
{
    if (buffer == NULL || buffer_size == 0 || message == NULL) {
        return;
    }

    (void)snprintf(buffer, buffer_size, "%s", message);
}

/**
 * @brief 将默认 Receiver 运行期配置写入 host 配置。
 *
 * 默认值与 `C5-Send/main/csi_send_config.h` 的当前发送端默认链路保持一致：
 * 5 GHz、ch36、HT20、secondary none、802.11n、ESP-NOW MCS0，并过滤
 * 固定发送端 MAC。已有 NVS 配置会优先加载，因此这里仅决定首次启动或
 * NVS 无有效配置时的回退行为。
 *
 * @param[out] config 待填充配置
 */
static void host_config_set_default_receiver_config(host_config_t *config)
{
    static const uint8_t default_source_mac[6] = {0x1a, 0x00, 0x00, 0x00, 0x00, 0x00};

    if (config == NULL) {
        return;
    }

    memset(&config->receiver_config, 0, sizeof(config->receiver_config));
    config->receiver_config.config_version = 1;
    config->receiver_config.source_mode = CSI_SPI_SOURCE_MODE_WIFI;
    config->receiver_config.wifi_band = CSI_SPI_WIFI_BAND_5G;
    config->receiver_config.channel = 36;
    config->receiver_config.bandwidth = CSI_SPI_WIFI_BANDWIDTH_HT20;
    config->receiver_config.second_channel = CSI_SPI_WIFI_SECOND_CHAN_NONE;
    config->receiver_config.protocol_flags = CSI_SPI_WIFI_PROTOCOL_11N;
    config->receiver_config.esp_now_phymode = CSI_SPI_ESPNOW_PHY_HT20;
    config->receiver_config.esp_now_rate = CSI_SPI_ESPNOW_RATE_MCS0_LGI;
    config->receiver_config.force_lltf = 0;
    config->receiver_config.acquire_ht20 = 1;
    config->receiver_config.acquire_ht40 = 0;
    config->receiver_config.acquire_vht = 0;
    config->receiver_config.acquire_he_su = 0;
    config->receiver_config.acquire_he_mu = 0;
    config->receiver_config.dump_ack = 0;
    config->receiver_config.gain_control_enabled = 1;
    config->receiver_config.gain_lock_after_frames = 100;
    memcpy(config->receiver_config.source_mac, default_source_mac, sizeof(default_source_mac));
    csi_spi_finalize_receiver_config_payload(&config->receiver_config);
}

/**
 * @brief 解析 `AA:BB:CC:DD:EE:FF` 形式的 MAC 字符串。
 */
static bool host_config_parse_mac_string(const char *text, uint8_t mac[6])
{
    unsigned values[6] = {0};

    if (text == NULL || mac == NULL) {
        return false;
    }

    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x",
               &values[0], &values[1], &values[2], &values[3], &values[4], &values[5]) != 6) {
        return false;
    }

    for (size_t i = 0; i < 6; ++i) {
        if (values[i] > 0xFFU) {
            return false;
        }
        mac[i] = (uint8_t)values[i];
    }

    return true;
}

/**
 * @brief 将 MAC 地址格式化为人可读字符串。
 */
static void host_config_format_mac_string(const uint8_t mac[6], char *buffer, size_t buffer_size)
{
    if (mac == NULL || buffer == NULL || buffer_size == 0) {
        return;
    }

    (void)snprintf(buffer, buffer_size, "%02X:%02X:%02X:%02X:%02X:%02X",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/**
 * @brief 校验配置字段范围和字符串枚举。
 *
 * @param[in] config 待校验配置
 * @param[out] error_buffer 错误信息缓冲区
 * @param[in] error_buffer_size 错误信息缓冲区容量
 *
 * @return
 *      - ESP_OK: 配置有效
 *      - ESP_ERR_INVALID_ARG: 字段非法
 */
static esp_err_t host_config_validate(const host_config_t *config, char *error_buffer, size_t error_buffer_size)
{
    if (config == NULL) {
        host_config_set_error(error_buffer, error_buffer_size, "config is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->status_report_interval_ms < HOST_CONFIG_STATUS_INTERVAL_MIN_MS
            || config->status_report_interval_ms > HOST_CONFIG_STATUS_INTERVAL_MAX_MS) {
        host_config_set_error(error_buffer, error_buffer_size, "status_report_interval_ms out of range");
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(config->source_mode, "wifi") != 0
            && strcmp(config->source_mode, "fake") != 0
            && strcmp(config->source_mode, "auto") != 0) {
        host_config_set_error(error_buffer, error_buffer_size, "source_mode must be wifi/fake/auto");
        return ESP_ERR_INVALID_ARG;
    }

    if (!csi_spi_validate_receiver_config_payload(&config->receiver_config)) {
        host_config_set_error(error_buffer, error_buffer_size, "receiver_config crc invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->receiver_config.source_mode != CSI_SPI_SOURCE_MODE_WIFI) {
        host_config_set_error(error_buffer, error_buffer_size, "receiver_config.source_mode must be wifi");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->receiver_config.wifi_band != CSI_SPI_WIFI_BAND_2G
            && config->receiver_config.wifi_band != CSI_SPI_WIFI_BAND_5G) {
        host_config_set_error(error_buffer, error_buffer_size, "receiver_config.wifi_band invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->receiver_config.bandwidth != CSI_SPI_WIFI_BANDWIDTH_HT20
            && config->receiver_config.bandwidth != CSI_SPI_WIFI_BANDWIDTH_HT40) {
        host_config_set_error(error_buffer, error_buffer_size, "receiver_config.bandwidth invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->receiver_config.bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT20
            && config->receiver_config.second_channel != CSI_SPI_WIFI_SECOND_CHAN_NONE) {
        host_config_set_error(error_buffer, error_buffer_size, "HT20 requires secondary channel none");
        return ESP_ERR_INVALID_ARG;
    }

    if ((config->receiver_config.protocol_flags & CSI_SPI_WIFI_PROTOCOL_11AX) != 0U) {
        if (config->receiver_config.bandwidth != CSI_SPI_WIFI_BANDWIDTH_HT20
                || config->receiver_config.second_channel != CSI_SPI_WIFI_SECOND_CHAN_NONE) {
            host_config_set_error(error_buffer, error_buffer_size, "11AX/HE20 requires HT20 and secondary none");
            return ESP_ERR_INVALID_ARG;
        }
        if (config->receiver_config.esp_now_phymode != CSI_SPI_ESPNOW_PHY_HE20) {
            host_config_set_error(error_buffer, error_buffer_size, "11AX requires HE20 ESP-NOW PHY");
            return ESP_ERR_INVALID_ARG;
        }
        if (config->receiver_config.acquire_he_su == 0U && config->receiver_config.acquire_he_mu == 0U) {
            host_config_set_error(error_buffer, error_buffer_size, "11AX requires HE CSI acquisition");
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (config->receiver_config.wifi_band == CSI_SPI_WIFI_BAND_2G
            && (config->receiver_config.channel < 1 || config->receiver_config.channel > 14)) {
        host_config_set_error(error_buffer, error_buffer_size, "2G receiver channel must be 1..14");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->receiver_config.wifi_band == CSI_SPI_WIFI_BAND_5G
            && config->receiver_config.channel < 36) {
        host_config_set_error(error_buffer, error_buffer_size, "5G receiver channel must be >=36");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

void host_config_set_defaults(void)
{
    memset(&s_current_config, 0, sizeof(s_current_config));
    s_current_config.capture_default_enabled = false;
    s_current_config.slot_enable_mask = 0x0FU;
    s_current_config.status_report_interval_ms = 1000U;
    (void)snprintf(s_current_config.source_mode, sizeof(s_current_config.source_mode), "wifi");
    s_current_config.event_log_enabled = true;
    (void)snprintf(s_current_config.user_note, sizeof(s_current_config.user_note), "draft-template");
    s_current_config.sd_write_enabled = true;
    s_current_config.usb_push_enabled = false;
    host_config_set_default_receiver_config(&s_current_config);
}

esp_err_t host_config_load(void)
{
    nvs_handle_t handle = 0;
    host_config_record_t record = {0};
    size_t required_size = sizeof(record);
    esp_err_t ret = ESP_OK;
    char error_buffer[96] = {0};

    host_config_set_defaults();

    ret = nvs_open(HOST_CONFIG_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no saved host config, using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_open failed");

    ret = nvs_get_blob(handle, HOST_CONFIG_NVS_KEY, &record, &required_size);
    nvs_close(handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "host config key not found, using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_get_blob failed");

    if (record.magic == HOST_CONFIG_RECORD_MAGIC
            && record.version == HOST_CONFIG_RECORD_VER
            && required_size == sizeof(record)
            && record.size == sizeof(record.config)) {
        if (host_config_validate(&record.config, error_buffer, sizeof(error_buffer)) != ESP_OK) {
            ESP_LOGW(TAG, "saved host config invalid, using defaults: %s", error_buffer);
            host_config_set_defaults();
            return ESP_OK;
        }
        s_current_config = record.config;
        ESP_LOGI(TAG,
                 "host config loaded from NVS: sd_write=%u usb_push=%u",
                 s_current_config.sd_write_enabled ? 1U : 0U,
                 s_current_config.usb_push_enabled ? 1U : 0U);
        return ESP_OK;
    }

    if (record.magic == HOST_CONFIG_RECORD_MAGIC
            && record.version == HOST_CONFIG_RECORD_VER_LEGACY
            && required_size == sizeof(host_config_v2_record_t)) {
        host_config_v2_record_t legacy = {0};
        size_t legacy_size = sizeof(legacy);
        esp_err_t legacy_ret = nvs_open(HOST_CONFIG_NVS_NAMESPACE, NVS_READONLY, &handle);

        if (legacy_ret == ESP_OK) {
            legacy_ret = nvs_get_blob(handle, HOST_CONFIG_NVS_KEY, &legacy, &legacy_size);
            nvs_close(handle);
        }

        if (legacy_ret == ESP_OK
                && legacy.magic == HOST_CONFIG_RECORD_MAGIC
                && legacy.version == HOST_CONFIG_RECORD_VER_LEGACY
                && legacy.size == sizeof(legacy.config)
                && host_config_validate_compatible_v2(&legacy.config,
                                                     error_buffer,
                                                     sizeof(error_buffer)) == ESP_OK) {
            memset(&s_current_config, 0, sizeof(s_current_config));
            s_current_config.capture_default_enabled = legacy.config.capture_default_enabled;
            s_current_config.slot_enable_mask = legacy.config.slot_enable_mask;
            s_current_config.status_report_interval_ms = legacy.config.status_report_interval_ms;
            (void)snprintf(s_current_config.source_mode,
                           sizeof(s_current_config.source_mode),
                           "%s",
                           legacy.config.source_mode);
            s_current_config.event_log_enabled = legacy.config.event_log_enabled;
            (void)snprintf(s_current_config.user_note,
                           sizeof(s_current_config.user_note),
                           "%s",
                           legacy.config.user_note);
            s_current_config.receiver_config = legacy.config.receiver_config;
            s_current_config.sd_write_enabled = true;
            s_current_config.usb_push_enabled = false;
            ESP_LOGW(TAG,
                     "migrated host config from v2: sd_write=%u usb_push=%u (defaults applied)",
                     s_current_config.sd_write_enabled ? 1U : 0U,
                     s_current_config.usb_push_enabled ? 1U : 0U);
            return ESP_OK;
        }

        ESP_LOGW(TAG, "legacy v2 host config invalid, using defaults: %s", error_buffer);
        host_config_set_defaults();
        return ESP_OK;
    }

    ESP_LOGW(TAG,
             "saved host config version/size mismatch: got ver=%u size=%u expected ver=%u size=%u, using defaults",
             (unsigned)record.version,
             (unsigned)required_size,
             (unsigned)HOST_CONFIG_RECORD_VER,
             (unsigned)sizeof(host_config_record_t));
    host_config_set_defaults();
    return ESP_OK;
}

esp_err_t host_config_save(void)
{
    nvs_handle_t handle = 0;
    host_config_record_t record = {
        .magic = HOST_CONFIG_RECORD_MAGIC,
        .version = HOST_CONFIG_RECORD_VER,
        .size = sizeof(s_current_config),
        .config = s_current_config,
    };
    esp_err_t ret = nvs_open(HOST_CONFIG_NVS_NAMESPACE, NVS_READWRITE, &handle);

    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_open failed");
    ret = nvs_set_blob(handle, HOST_CONFIG_NVS_KEY, &record, sizeof(record));
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    nvs_close(handle);
    ESP_RETURN_ON_ERROR(ret, TAG, "save host config failed");

    ESP_LOGI(TAG, "host config saved to NVS");
    return ESP_OK;
}

void host_config_get(host_config_t *out_config)
{
    if (out_config == NULL) {
        return;
    }

    *out_config = s_current_config;
}

void host_config_set(const host_config_t *config)
{
    if (config == NULL) {
        return;
    }

    s_current_config = *config;
}

bool host_config_slot_enabled(const host_config_t *config, uint8_t slot_id)
{
    if (config == NULL || slot_id >= 32) {
        return false;
    }

    return (config->slot_enable_mask & (1UL << slot_id)) != 0;
}

bool host_config_is_sd_write_enabled(void)
{
    return s_current_config.sd_write_enabled;
}

bool host_config_is_usb_push_enabled(void)
{
    return s_current_config.usb_push_enabled;
}

/**
 * @brief 对 v2 旧版配置做兼容校验。
 *
 * 该函数复用了与新版本完全一致的字段范围校验路径（`source_mode`、
 * `status_report_interval_ms`、receiver_config CRC 等），目的是让升级
 * 到 v3 时只处理真实异常，不会因历史脏数据导致启动失败。
 */
static esp_err_t host_config_validate_compatible_v2(const host_config_v2_t *config,
                                                    char *error_buffer,
                                                    size_t error_buffer_size)
{
    host_config_t projected = {0};

    if (config == NULL) {
        host_config_set_error(error_buffer, error_buffer_size, "legacy config is null");
        return ESP_ERR_INVALID_ARG;
    }

    projected.capture_default_enabled = config->capture_default_enabled;
    projected.slot_enable_mask = config->slot_enable_mask;
    projected.status_report_interval_ms = config->status_report_interval_ms;
    (void)snprintf(projected.source_mode, sizeof(projected.source_mode), "%s", config->source_mode);
    projected.event_log_enabled = config->event_log_enabled;
    (void)snprintf(projected.user_note, sizeof(projected.user_note), "%s", config->user_note);
    projected.receiver_config = config->receiver_config;
    projected.sd_write_enabled = true;
    projected.usb_push_enabled = false;

    return host_config_validate(&projected, error_buffer, error_buffer_size);
}

static esp_err_t host_config_apply_bool(cJSON *root, const char *name, bool *out_value,
                                        char *error_buffer, size_t error_buffer_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);

    if (item == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsBool(item)) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s must be bool", name);
        host_config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    *out_value = cJSON_IsTrue(item);
    return ESP_OK;
}

static esp_err_t host_config_apply_u32(cJSON *root, const char *name, uint32_t *out_value,
                                       uint32_t min_value, uint32_t max_value,
                                       char *error_buffer, size_t error_buffer_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);

    if (item == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsNumber(item)
            || item->valuedouble < (double)min_value
            || item->valuedouble > (double)max_value
            || item->valuedouble != (double)((uint32_t)item->valuedouble)) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s out of range", name);
        host_config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    *out_value = (uint32_t)item->valuedouble;
    return ESP_OK;
}

static esp_err_t host_config_apply_string(cJSON *root, const char *name, char *out_value, size_t out_size,
                                          char *error_buffer, size_t error_buffer_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    const char *value = NULL;

    if (item == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s must be string", name);
        host_config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    value = item->valuestring;
    if (strlen(value) >= out_size) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s too long", name);
        host_config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    (void)snprintf(out_value, out_size, "%s", value);
    return ESP_OK;
}

/**
 * @brief 判断 JSON object 是否包含指定字段。
 */
static bool host_config_json_has_key(cJSON *root, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(root, name) != NULL;
}

/**
 * @brief 检查 JSON object 是否只包含允许字段。
 *
 * `SET_CONFIG` v2 使用显式 scope，若某个页面把不属于该 scope 的字段
 * 下发给固件，应立即拒绝，避免“局部配置”误改其他业务域。
 */
static esp_err_t host_config_reject_unknown_keys(cJSON *root,
                                                 const char *const *allowed_keys,
                                                 size_t allowed_key_count,
                                                 const char *context,
                                                 char *error_buffer,
                                                 size_t error_buffer_size)
{
    cJSON *item = NULL;

    if (!cJSON_IsObject(root)) {
        host_config_set_error(error_buffer, error_buffer_size, "config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON_ArrayForEach(item, root) {
        bool allowed = false;

        if (item->string == NULL) {
            host_config_set_error(error_buffer, error_buffer_size, "config contains unnamed field");
            return ESP_ERR_INVALID_ARG;
        }

        for (size_t i = 0; i < allowed_key_count; ++i) {
            if (strcmp(item->string, allowed_keys[i]) == 0) {
                allowed = true;
                break;
            }
        }

        if (!allowed) {
            char message[128] = {0};

            (void)snprintf(message, sizeof(message), "%s.%s is not allowed", context, item->string);
            host_config_set_error(error_buffer, error_buffer_size, message);
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

/**
 * @brief 检查 JSON object 是否包含所有必填字段。
 */
static esp_err_t host_config_require_keys(cJSON *root,
                                          const char *const *required_keys,
                                          size_t required_key_count,
                                          const char *context,
                                          char *error_buffer,
                                          size_t error_buffer_size)
{
    for (size_t i = 0; i < required_key_count; ++i) {
        if (!host_config_json_has_key(root, required_keys[i])) {
            char message[128] = {0};

            (void)snprintf(message, sizeof(message), "%s.%s is required", context, required_keys[i]);
            host_config_set_error(error_buffer, error_buffer_size, message);
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

/**
 * @brief 从字符串枚举中匹配一个无符号值。
 */
static esp_err_t host_config_apply_enum_string(cJSON *root, const char *name,
                                               const char *const *labels, const uint8_t *values, size_t count,
                                               uint8_t *out_value,
                                               char *error_buffer, size_t error_buffer_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);

    if (item == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s must be string", name);
        host_config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    for (size_t i = 0; i < count; ++i) {
        if (strcmp(item->valuestring, labels[i]) == 0) {
            *out_value = values[i];
            return ESP_OK;
        }
    }

    char message[96] = {0};
    (void)snprintf(message, sizeof(message), "%s has unsupported value", name);
    host_config_set_error(error_buffer, error_buffer_size, message);
    return ESP_ERR_INVALID_ARG;
}

/**
 * @brief 应用嵌套的 `receiver_config` JSON 更新。
 */
static esp_err_t host_config_apply_receiver_config(cJSON *root,
                                                   csi_spi_receiver_config_payload_t *receiver_config,
                                                   char *error_buffer,
                                                   size_t error_buffer_size)
{
    static const char *const receiver_allowed_keys[] = {
        "band",
        "channel",
        "bandwidth",
        "second_channel",
        "enable_11ax",
        "force_lltf",
        "acquire_ht20",
        "acquire_ht40",
        "gain_lock_after_frames",
        "source_mac",
    };
    static const char *const band_labels[] = {"2g", "5g"};
    static const uint8_t band_values[] = {CSI_SPI_WIFI_BAND_2G, CSI_SPI_WIFI_BAND_5G};
    static const char *const bandwidth_labels[] = {"HT20", "HT40"};
    static const uint8_t bandwidth_values[] = {CSI_SPI_WIFI_BANDWIDTH_HT20, CSI_SPI_WIFI_BANDWIDTH_HT40};
    static const char *const second_labels[] = {"none", "below", "above"};
    static const uint8_t second_values[] = {
        CSI_SPI_WIFI_SECOND_CHAN_NONE,
        CSI_SPI_WIFI_SECOND_CHAN_BELOW,
        CSI_SPI_WIFI_SECOND_CHAN_ABOVE,
    };
    cJSON *receiver = cJSON_GetObjectItemCaseSensitive(root, "receiver_config");
    uint32_t temp_u32 = 0;
    bool temp_bool = false;
    bool enable_11ax = false;
    esp_err_t ret = ESP_OK;

    if (receiver == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsObject(receiver) || receiver_config == NULL) {
        host_config_set_error(error_buffer, error_buffer_size, "receiver_config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    ret = host_config_reject_unknown_keys(receiver,
                                          receiver_allowed_keys,
                                          sizeof(receiver_allowed_keys) / sizeof(receiver_allowed_keys[0]),
                                          "receiver_config",
                                          error_buffer,
                                          error_buffer_size);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = host_config_apply_enum_string(receiver, "band",
                                        band_labels, band_values, 2,
                                        &receiver_config->wifi_band,
                                        error_buffer, error_buffer_size);
    if (ret == ESP_OK) {
        temp_u32 = receiver_config->channel;
        ret = host_config_apply_u32(receiver, "channel", &temp_u32, 1U, 196U, error_buffer, error_buffer_size);
        receiver_config->channel = (uint8_t)temp_u32;
    }
    if (ret == ESP_OK) {
        ret = host_config_apply_enum_string(receiver, "bandwidth",
                                            bandwidth_labels, bandwidth_values, 2,
                                            &receiver_config->bandwidth,
                                            error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        ret = host_config_apply_enum_string(receiver, "second_channel",
                                            second_labels, second_values, 3,
                                            &receiver_config->second_channel,
                                            error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        enable_11ax = (receiver_config->protocol_flags & CSI_SPI_WIFI_PROTOCOL_11AX) != 0U;
        ret = host_config_apply_bool(receiver, "enable_11ax", &enable_11ax, error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        temp_bool = receiver_config->force_lltf != 0;
        ret = host_config_apply_bool(receiver, "force_lltf", &temp_bool, error_buffer, error_buffer_size);
        receiver_config->force_lltf = temp_bool ? 1 : 0;
    }
    if (ret == ESP_OK) {
        temp_bool = receiver_config->acquire_ht20 != 0;
        ret = host_config_apply_bool(receiver, "acquire_ht20", &temp_bool, error_buffer, error_buffer_size);
        receiver_config->acquire_ht20 = temp_bool ? 1 : 0;
    }
    if (ret == ESP_OK) {
        temp_bool = receiver_config->acquire_ht40 != 0;
        ret = host_config_apply_bool(receiver, "acquire_ht40", &temp_bool, error_buffer, error_buffer_size);
        receiver_config->acquire_ht40 = temp_bool ? 1 : 0;
    }
    if (ret == ESP_OK) {
        temp_u32 = receiver_config->gain_lock_after_frames;
        ret = host_config_apply_u32(receiver, "gain_lock_after_frames", &temp_u32, 1U, 10000U,
                                    error_buffer, error_buffer_size);
        receiver_config->gain_lock_after_frames = (uint16_t)temp_u32;
    }

    cJSON *source_mac = cJSON_GetObjectItemCaseSensitive(receiver, "source_mac");
    if (ret == ESP_OK && source_mac != NULL) {
        if (!cJSON_IsString(source_mac) || !host_config_parse_mac_string(source_mac->valuestring,
                                                                         receiver_config->source_mac)) {
            host_config_set_error(error_buffer, error_buffer_size, "receiver_config.source_mac invalid");
            ret = ESP_ERR_INVALID_ARG;
        }
    }

    if (ret == ESP_OK) {
        receiver_config->config_version++;
        receiver_config->source_mode = CSI_SPI_SOURCE_MODE_WIFI;
        receiver_config->protocol_flags = CSI_SPI_WIFI_PROTOCOL_11N;
        receiver_config->acquire_he_su = 0;
        receiver_config->acquire_he_mu = 0;
        receiver_config->acquire_vht = 0;
        receiver_config->esp_now_rate = CSI_SPI_ESPNOW_RATE_MCS0_LGI;
        if (enable_11ax) {
            receiver_config->protocol_flags |= CSI_SPI_WIFI_PROTOCOL_11AX;
            receiver_config->esp_now_phymode = CSI_SPI_ESPNOW_PHY_HE20;
            receiver_config->acquire_he_su = 1;
            receiver_config->bandwidth = CSI_SPI_WIFI_BANDWIDTH_HT20;
            receiver_config->second_channel = CSI_SPI_WIFI_SECOND_CHAN_NONE;
            receiver_config->acquire_ht40 = 0;
        } else {
            receiver_config->esp_now_phymode = (receiver_config->bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT40)
                                               ? CSI_SPI_ESPNOW_PHY_HT40
                                               : CSI_SPI_ESPNOW_PHY_HT20;
            if (receiver_config->bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT20) {
                receiver_config->second_channel = CSI_SPI_WIFI_SECOND_CHAN_NONE;
            }
        }
        csi_spi_finalize_receiver_config_payload(receiver_config);
    }

    return ret;
}

esp_err_t host_config_parse_json_update(const host_config_t *base_config,
                                        const uint8_t *payload,
                                        size_t payload_len,
                                        host_config_t *out_config,
                                        char *error_buffer,
                                        size_t error_buffer_size)
{
    static const char *const envelope_allowed_keys[] = {"scope", "config"};
    static const char *const envelope_required_keys[] = {"scope", "config"};
    static const char *const capture_allowed_keys[] = {"source_mode", "receiver_config"};
    static const char *const system_allowed_keys[] = {
        "capture_default_enabled",
        "slot_enable_mask",
        "status_report_interval_ms",
        "event_log_enabled",
        "user_note",
        "sd_write_enabled",
        "usb_push_enabled",
    };
    static const char *const full_allowed_keys[] = {
        "capture_default_enabled",
        "slot_enable_mask",
        "status_report_interval_ms",
        "source_mode",
        "receiver_config",
        "event_log_enabled",
        "user_note",
        "sd_write_enabled",
        "usb_push_enabled",
    };
    static const char *const full_receiver_required_keys[] = {
        "band",
        "channel",
        "bandwidth",
        "second_channel",
        "enable_11ax",
        "force_lltf",
        "acquire_ht20",
        "acquire_ht40",
        "gain_lock_after_frames",
        "source_mac",
    };
    cJSON *root = NULL;
    cJSON *scope = NULL;
    cJSON *config = NULL;
    host_config_t candidate = {0};
    esp_err_t ret = ESP_OK;

    if (base_config == NULL || out_config == NULL || payload == NULL || payload_len == 0) {
        host_config_set_error(error_buffer, error_buffer_size, "SET_CONFIG payload is empty");
        return ESP_ERR_INVALID_ARG;
    }

    root = cJSON_ParseWithLength((const char *)payload, payload_len);
    if (root == NULL) {
        host_config_set_error(error_buffer, error_buffer_size, "invalid JSON");
        return ESP_ERR_INVALID_ARG;
    }

    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        host_config_set_error(error_buffer, error_buffer_size, "config root must be object");
        return ESP_ERR_INVALID_ARG;
    }

    ret = host_config_reject_unknown_keys(root,
                                          envelope_allowed_keys,
                                          sizeof(envelope_allowed_keys) / sizeof(envelope_allowed_keys[0]),
                                          "SET_CONFIG",
                                          error_buffer,
                                          error_buffer_size);
    if (ret == ESP_OK) {
        ret = host_config_require_keys(root,
                                       envelope_required_keys,
                                       sizeof(envelope_required_keys) / sizeof(envelope_required_keys[0]),
                                       "SET_CONFIG",
                                       error_buffer,
                                       error_buffer_size);
    }
    if (ret != ESP_OK) {
        cJSON_Delete(root);
        return ret;
    }

    scope = cJSON_GetObjectItemCaseSensitive(root, "scope");
    config = cJSON_GetObjectItemCaseSensitive(root, "config");
    if (!cJSON_IsString(scope) || scope->valuestring == NULL) {
        cJSON_Delete(root);
        host_config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.scope must be string");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cJSON_IsObject(config)) {
        cJSON_Delete(root);
        host_config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    candidate = *base_config;

    if (strcmp(scope->valuestring, "capture") == 0) {
        ret = host_config_reject_unknown_keys(config,
                                              capture_allowed_keys,
                                              sizeof(capture_allowed_keys) / sizeof(capture_allowed_keys[0]),
                                              "config",
                                              error_buffer,
                                              error_buffer_size);
        if (ret == ESP_OK) {
            ret = host_config_apply_string(config, "source_mode", candidate.source_mode,
                                           sizeof(candidate.source_mode), error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_receiver_config(config, &candidate.receiver_config,
                                                    error_buffer, error_buffer_size);
        }
    } else if (strcmp(scope->valuestring, "system") == 0) {
        ret = host_config_reject_unknown_keys(config,
                                              system_allowed_keys,
                                              sizeof(system_allowed_keys) / sizeof(system_allowed_keys[0]),
                                              "config",
                                              error_buffer,
                                              error_buffer_size);
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "capture_default_enabled", &candidate.capture_default_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_u32(config, "slot_enable_mask", &candidate.slot_enable_mask, 0U, 0xFFFFFFFFU,
                                        error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_u32(config,
                                        "status_report_interval_ms",
                                        &candidate.status_report_interval_ms,
                                        HOST_CONFIG_STATUS_INTERVAL_MIN_MS,
                                        HOST_CONFIG_STATUS_INTERVAL_MAX_MS,
                                        error_buffer,
                                        error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "event_log_enabled", &candidate.event_log_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_string(config, "user_note", candidate.user_note, sizeof(candidate.user_note),
                                           error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "sd_write_enabled", &candidate.sd_write_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "usb_push_enabled", &candidate.usb_push_enabled,
                                         error_buffer, error_buffer_size);
        }
    } else if (strcmp(scope->valuestring, "full") == 0) {
        ret = host_config_reject_unknown_keys(config,
                                              full_allowed_keys,
                                              sizeof(full_allowed_keys) / sizeof(full_allowed_keys[0]),
                                              "config",
                                              error_buffer,
                                              error_buffer_size);
        if (ret == ESP_OK) {
            ret = host_config_require_keys(config,
                                           full_allowed_keys,
                                           sizeof(full_allowed_keys) / sizeof(full_allowed_keys[0]),
                                           "config",
                                           error_buffer,
                                           error_buffer_size);
        }
        if (ret == ESP_OK) {
            cJSON *receiver = cJSON_GetObjectItemCaseSensitive(config, "receiver_config");

            if (!cJSON_IsObject(receiver)) {
                ret = ESP_ERR_INVALID_ARG;
                host_config_set_error(error_buffer, error_buffer_size, "config.receiver_config must be object");
            } else {
                ret = host_config_require_keys(receiver,
                                               full_receiver_required_keys,
                                               sizeof(full_receiver_required_keys) / sizeof(full_receiver_required_keys[0]),
                                               "config.receiver_config",
                                               error_buffer,
                                               error_buffer_size);
            }
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "capture_default_enabled", &candidate.capture_default_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_u32(config, "slot_enable_mask", &candidate.slot_enable_mask, 0U, 0xFFFFFFFFU,
                                        error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_u32(config,
                                        "status_report_interval_ms",
                                        &candidate.status_report_interval_ms,
                                        HOST_CONFIG_STATUS_INTERVAL_MIN_MS,
                                        HOST_CONFIG_STATUS_INTERVAL_MAX_MS,
                                        error_buffer,
                                        error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_string(config, "source_mode", candidate.source_mode,
                                           sizeof(candidate.source_mode), error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_receiver_config(config, &candidate.receiver_config,
                                                    error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "event_log_enabled", &candidate.event_log_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_string(config, "user_note", candidate.user_note, sizeof(candidate.user_note),
                                           error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "sd_write_enabled", &candidate.sd_write_enabled,
                                         error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = host_config_apply_bool(config, "usb_push_enabled", &candidate.usb_push_enabled,
                                         error_buffer, error_buffer_size);
        }
    } else {
        ret = ESP_ERR_INVALID_ARG;
        host_config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.scope unsupported");
    }

    if (ret == ESP_OK) {
        ret = host_config_validate(&candidate, error_buffer, error_buffer_size);
    }

    cJSON_Delete(root);
    if (ret != ESP_OK) {
        return ret;
    }

    *out_config = candidate;
    return ESP_OK;
}

esp_err_t host_config_build_json(const host_config_t *config, char *buffer, size_t buffer_size)
{
    cJSON *root = NULL;
    cJSON *receiver = NULL;
    bool printed = false;
    char source_mac[18] = {0};

    if (config == NULL || buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (cJSON_AddBoolToObject(root, "capture_default_enabled", config->capture_default_enabled) == NULL
            || cJSON_AddNumberToObject(root, "slot_enable_mask", config->slot_enable_mask) == NULL
            || cJSON_AddNumberToObject(root, "status_report_interval_ms", config->status_report_interval_ms) == NULL
            || cJSON_AddStringToObject(root, "source_mode", config->source_mode) == NULL
            || cJSON_AddBoolToObject(root, "event_log_enabled", config->event_log_enabled) == NULL
            || cJSON_AddStringToObject(root, "user_note", config->user_note) == NULL
            || cJSON_AddBoolToObject(root, "sd_write_enabled", config->sd_write_enabled) == NULL
            || cJSON_AddBoolToObject(root, "usb_push_enabled", config->usb_push_enabled) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    receiver = cJSON_AddObjectToObject(root, "receiver_config");
    if (receiver == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    host_config_format_mac_string(config->receiver_config.source_mac, source_mac, sizeof(source_mac));
    const char *band = (config->receiver_config.wifi_band == CSI_SPI_WIFI_BAND_5G) ? "5g" : "2g";
    const char *bandwidth = (config->receiver_config.bandwidth == CSI_SPI_WIFI_BANDWIDTH_HT40) ? "HT40" : "HT20";
    bool enable_11ax = (config->receiver_config.protocol_flags & CSI_SPI_WIFI_PROTOCOL_11AX) != 0U;
    const char *second = "none";
    if (config->receiver_config.second_channel == CSI_SPI_WIFI_SECOND_CHAN_BELOW) {
        second = "below";
    } else if (config->receiver_config.second_channel == CSI_SPI_WIFI_SECOND_CHAN_ABOVE) {
        second = "above";
    }

    if (cJSON_AddNumberToObject(receiver, "config_version", config->receiver_config.config_version) == NULL
            || cJSON_AddStringToObject(receiver, "band", band) == NULL
            || cJSON_AddNumberToObject(receiver, "channel", config->receiver_config.channel) == NULL
            || cJSON_AddStringToObject(receiver, "bandwidth", bandwidth) == NULL
            || cJSON_AddStringToObject(receiver, "second_channel", second) == NULL
            || cJSON_AddBoolToObject(receiver, "enable_11ax", enable_11ax) == NULL
            || cJSON_AddBoolToObject(receiver, "force_lltf", config->receiver_config.force_lltf != 0) == NULL
            || cJSON_AddBoolToObject(receiver, "acquire_ht20", config->receiver_config.acquire_ht20 != 0) == NULL
            || cJSON_AddBoolToObject(receiver, "acquire_ht40", config->receiver_config.acquire_ht40 != 0) == NULL
            || cJSON_AddNumberToObject(receiver, "gain_lock_after_frames",
                                       config->receiver_config.gain_lock_after_frames) == NULL
            || cJSON_AddStringToObject(receiver, "source_mac", source_mac) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    printed = cJSON_PrintPreallocated(root, buffer, (int)buffer_size, false);
    cJSON_Delete(root);

    return printed ? ESP_OK : ESP_ERR_NO_MEM;
}
