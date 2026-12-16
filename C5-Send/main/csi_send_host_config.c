#include "csi_send_host_config.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"

#include "csi_send_config.h"

#define CSI_SEND_HOST_NVS_NAMESPACE "send_cfg"
#define CSI_SEND_HOST_NVS_KEY       "host"
#define CSI_SEND_HOST_RECORD_MAGIC  0x43355344U
#define CSI_SEND_HOST_RECORD_VER    1

#define CSI_SEND_HOST_FREQUENCY_MIN_HZ 1U
#define CSI_SEND_HOST_FREQUENCY_MAX_HZ 1000U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    csi_send_host_config_t config;
} csi_send_host_config_record_t;

static const char *TAG = "send_host_cfg";
static csi_send_host_config_t s_current_config;

static void config_set_error(char *buffer, size_t buffer_size, const char *message)
{
    if (buffer == NULL || buffer_size == 0 || message == NULL) {
        return;
    }

    (void)snprintf(buffer, buffer_size, "%s", message);
}

/**
 * @brief 解析 `AA:BB:CC:DD:EE:FF` 形式的 MAC 字符串。
 */
static bool parse_mac_string(const char *text, uint8_t mac[6])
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
 * @brief 将 MAC 地址格式化为 JSON 中使用的字符串。
 */
static void format_mac_string(const uint8_t mac[6], char *buffer, size_t buffer_size)
{
    if (mac == NULL || buffer == NULL || buffer_size == 0) {
        return;
    }

    (void)snprintf(buffer, buffer_size, "%02X:%02X:%02X:%02X:%02X:%02X",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

esp_err_t csi_send_host_config_validate(const csi_send_host_config_t *config,
                                        char *error_buffer,
                                        size_t error_buffer_size)
{
    if (config == NULL) {
        config_set_error(error_buffer, error_buffer_size, "config is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->wifi_band != CSI_SEND_HOST_WIFI_BAND_2G
            && config->wifi_band != CSI_SEND_HOST_WIFI_BAND_5G) {
        config_set_error(error_buffer, error_buffer_size, "sender_config.band invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->bandwidth != CSI_SEND_HOST_WIFI_BANDWIDTH_HT20
            && config->bandwidth != CSI_SEND_HOST_WIFI_BANDWIDTH_HT40) {
        config_set_error(error_buffer, error_buffer_size, "sender_config.bandwidth invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->enable_11ax && config->bandwidth != CSI_SEND_HOST_WIFI_BANDWIDTH_HT20) {
        config_set_error(error_buffer, error_buffer_size, "11AX requires HT20 bandwidth");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->bandwidth == CSI_SEND_HOST_WIFI_BANDWIDTH_HT20
            && config->second_channel != CSI_SEND_HOST_SECOND_CHAN_NONE) {
        config_set_error(error_buffer, error_buffer_size, "HT20 requires secondary channel none");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->second_channel != CSI_SEND_HOST_SECOND_CHAN_NONE
            && config->second_channel != CSI_SEND_HOST_SECOND_CHAN_BELOW
            && config->second_channel != CSI_SEND_HOST_SECOND_CHAN_ABOVE) {
        config_set_error(error_buffer, error_buffer_size, "sender_config.second_channel invalid");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->wifi_band == CSI_SEND_HOST_WIFI_BAND_2G && (config->channel < 1 || config->channel > 14)) {
        config_set_error(error_buffer, error_buffer_size, "2G sender channel must be 1..14");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->wifi_band == CSI_SEND_HOST_WIFI_BAND_5G && config->channel < 36) {
        config_set_error(error_buffer, error_buffer_size, "5G sender channel must be >=36");
        return ESP_ERR_INVALID_ARG;
    }

    if (config->send_frequency_hz < CSI_SEND_HOST_FREQUENCY_MIN_HZ
            || config->send_frequency_hz > CSI_SEND_HOST_FREQUENCY_MAX_HZ) {
        config_set_error(error_buffer, error_buffer_size, "send_frequency_hz out of range");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

void csi_send_host_config_set_defaults(void)
{
    memset(&s_current_config, 0, sizeof(s_current_config));
    s_current_config.send_default_enabled = true;
    s_current_config.wifi_band = (CSI_SEND_WIFI_BAND == CSI_SEND_WIFI_BAND_2G)
                                 ? CSI_SEND_HOST_WIFI_BAND_2G
                                 : CSI_SEND_HOST_WIFI_BAND_5G;
    s_current_config.channel = CSI_SEND_WIFI_CHANNEL;
    s_current_config.bandwidth = CSI_SEND_WIFI_BANDWIDTH;
    s_current_config.second_channel = (CSI_SEND_WIFI_BANDWIDTH == CSI_SEND_WIFI_BANDWIDTH_HT20)
                                      ? CSI_SEND_HOST_SECOND_CHAN_NONE
                                      : CSI_SEND_HOST_SECOND_CHAN_BELOW;
    s_current_config.enable_11ax = CSI_SEND_WIFI_ENABLE_11AX != 0;
    s_current_config.send_frequency_hz = CSI_SEND_FREQUENCY_HZ;
    memcpy(s_current_config.device_mac, CSI_SEND_DEVICE_MAC, sizeof(s_current_config.device_mac));
    (void)snprintf(s_current_config.user_note, sizeof(s_current_config.user_note), "c5-send");
}

esp_err_t csi_send_host_config_load(void)
{
    nvs_handle_t handle = 0;
    csi_send_host_config_record_t record = {0};
    size_t required_size = sizeof(record);
    char error_buffer[96] = {0};

    csi_send_host_config_set_defaults();

    esp_err_t ret = nvs_open(CSI_SEND_HOST_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no saved sender config, using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_open failed");

    ret = nvs_get_blob(handle, CSI_SEND_HOST_NVS_KEY, &record, &required_size);
    nvs_close(handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "sender config key not found, using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_get_blob failed");

    if (required_size != sizeof(record)
            || record.magic != CSI_SEND_HOST_RECORD_MAGIC
            || record.version != CSI_SEND_HOST_RECORD_VER
            || record.size != sizeof(record.config)
            || csi_send_host_config_validate(&record.config, error_buffer, sizeof(error_buffer)) != ESP_OK) {
        ESP_LOGW(TAG, "saved sender config invalid, using defaults: %s", error_buffer);
        csi_send_host_config_set_defaults();
        return ESP_OK;
    }

    s_current_config = record.config;
    ESP_LOGI(TAG, "sender config loaded from NVS");
    return ESP_OK;
}

esp_err_t csi_send_host_config_save(void)
{
    nvs_handle_t handle = 0;
    csi_send_host_config_record_t record = {
        .magic = CSI_SEND_HOST_RECORD_MAGIC,
        .version = CSI_SEND_HOST_RECORD_VER,
        .size = sizeof(s_current_config),
        .config = s_current_config,
    };

    esp_err_t ret = nvs_open(CSI_SEND_HOST_NVS_NAMESPACE, NVS_READWRITE, &handle);
    ESP_RETURN_ON_ERROR(ret, TAG, "nvs_open failed");

    ret = nvs_set_blob(handle, CSI_SEND_HOST_NVS_KEY, &record, sizeof(record));
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    nvs_close(handle);
    ESP_RETURN_ON_ERROR(ret, TAG, "save sender config failed");

    ESP_LOGI(TAG, "sender config saved to NVS");
    return ESP_OK;
}

void csi_send_host_config_get(csi_send_host_config_t *out_config)
{
    if (out_config == NULL) {
        return;
    }

    *out_config = s_current_config;
}

void csi_send_host_config_set(const csi_send_host_config_t *config)
{
    if (config == NULL) {
        return;
    }

    s_current_config = *config;
}

static bool json_has_key(cJSON *root, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(root, name) != NULL;
}

static esp_err_t reject_unknown_keys(cJSON *root,
                                     const char *const *allowed_keys,
                                     size_t allowed_key_count,
                                     const char *context,
                                     char *error_buffer,
                                     size_t error_buffer_size)
{
    cJSON *item = NULL;

    if (!cJSON_IsObject(root)) {
        config_set_error(error_buffer, error_buffer_size, "config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON_ArrayForEach(item, root) {
        bool allowed = false;

        if (item->string == NULL) {
            config_set_error(error_buffer, error_buffer_size, "config contains unnamed field");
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
            config_set_error(error_buffer, error_buffer_size, message);
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

static esp_err_t require_keys(cJSON *root,
                              const char *const *required_keys,
                              size_t required_key_count,
                              const char *context,
                              char *error_buffer,
                              size_t error_buffer_size)
{
    for (size_t i = 0; i < required_key_count; ++i) {
        if (!json_has_key(root, required_keys[i])) {
            char message[128] = {0};

            (void)snprintf(message, sizeof(message), "%s.%s is required", context, required_keys[i]);
            config_set_error(error_buffer, error_buffer_size, message);
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

static esp_err_t apply_bool(cJSON *root, const char *name, bool *out_value,
                            char *error_buffer, size_t error_buffer_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);

    if (item == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsBool(item)) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s must be bool", name);
        config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    *out_value = cJSON_IsTrue(item);
    return ESP_OK;
}

static esp_err_t apply_u32(cJSON *root, const char *name, uint32_t *out_value,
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
        config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    *out_value = (uint32_t)item->valuedouble;
    return ESP_OK;
}

static esp_err_t apply_string(cJSON *root, const char *name, char *out_value, size_t out_size,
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
        config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    value = item->valuestring;
    if (strlen(value) >= out_size) {
        char message[96] = {0};
        (void)snprintf(message, sizeof(message), "%s too long", name);
        config_set_error(error_buffer, error_buffer_size, message);
        return ESP_ERR_INVALID_ARG;
    }

    (void)snprintf(out_value, out_size, "%s", value);
    return ESP_OK;
}

static esp_err_t apply_enum_string(cJSON *root, const char *name,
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
        config_set_error(error_buffer, error_buffer_size, message);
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
    config_set_error(error_buffer, error_buffer_size, message);
    return ESP_ERR_INVALID_ARG;
}

/**
 * @brief 应用嵌套的 `sender_config` 更新。
 */
static esp_err_t apply_sender_config(cJSON *root,
                                     csi_send_host_config_t *config,
                                     char *error_buffer,
                                     size_t error_buffer_size)
{
    static const char *const allowed_keys[] = {
        "band",
        "channel",
        "bandwidth",
        "second_channel",
        "enable_11ax",
        "send_frequency_hz",
        "device_mac",
    };
    static const char *const band_labels[] = {"2g", "5g"};
    static const uint8_t band_values[] = {CSI_SEND_HOST_WIFI_BAND_2G, CSI_SEND_HOST_WIFI_BAND_5G};
    static const char *const bandwidth_labels[] = {"HT20", "HT40"};
    static const uint8_t bandwidth_values[] = {
        CSI_SEND_HOST_WIFI_BANDWIDTH_HT20,
        CSI_SEND_HOST_WIFI_BANDWIDTH_HT40,
    };
    static const char *const second_labels[] = {"none", "below", "above"};
    static const uint8_t second_values[] = {
        CSI_SEND_HOST_SECOND_CHAN_NONE,
        CSI_SEND_HOST_SECOND_CHAN_BELOW,
        CSI_SEND_HOST_SECOND_CHAN_ABOVE,
    };
    cJSON *sender = cJSON_GetObjectItemCaseSensitive(root, "sender_config");
    uint32_t temp_u32 = 0;
    esp_err_t ret = ESP_OK;

    if (sender == NULL) {
        return ESP_OK;
    }

    if (!cJSON_IsObject(sender) || config == NULL) {
        config_set_error(error_buffer, error_buffer_size, "sender_config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    ret = reject_unknown_keys(sender, allowed_keys, sizeof(allowed_keys) / sizeof(allowed_keys[0]),
                              "sender_config", error_buffer, error_buffer_size);
    if (ret == ESP_OK) {
        ret = apply_enum_string(sender, "band", band_labels, band_values, 2,
                                &config->wifi_band, error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        temp_u32 = config->channel;
        ret = apply_u32(sender, "channel", &temp_u32, 1U, 196U, error_buffer, error_buffer_size);
        config->channel = (uint8_t)temp_u32;
    }
    if (ret == ESP_OK) {
        ret = apply_enum_string(sender, "bandwidth", bandwidth_labels, bandwidth_values, 2,
                                &config->bandwidth, error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        ret = apply_enum_string(sender, "second_channel", second_labels, second_values, 3,
                                &config->second_channel, error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        ret = apply_bool(sender, "enable_11ax", &config->enable_11ax, error_buffer, error_buffer_size);
    }
    if (ret == ESP_OK) {
        temp_u32 = config->send_frequency_hz;
        ret = apply_u32(sender, "send_frequency_hz", &temp_u32,
                        CSI_SEND_HOST_FREQUENCY_MIN_HZ,
                        CSI_SEND_HOST_FREQUENCY_MAX_HZ,
                        error_buffer,
                        error_buffer_size);
        config->send_frequency_hz = temp_u32;
    }

    cJSON *device_mac = cJSON_GetObjectItemCaseSensitive(sender, "device_mac");
    if (ret == ESP_OK && device_mac != NULL) {
        if (!cJSON_IsString(device_mac) || !parse_mac_string(device_mac->valuestring, config->device_mac)) {
            config_set_error(error_buffer, error_buffer_size, "sender_config.device_mac invalid");
            ret = ESP_ERR_INVALID_ARG;
        }
    }

    if (ret == ESP_OK && config->bandwidth == CSI_SEND_HOST_WIFI_BANDWIDTH_HT20) {
        config->second_channel = CSI_SEND_HOST_SECOND_CHAN_NONE;
    }

    return ret;
}

esp_err_t csi_send_host_config_parse_json_update(const csi_send_host_config_t *base_config,
                                                 const uint8_t *payload,
                                                 size_t payload_len,
                                                 csi_send_host_config_t *out_config,
                                                 char *error_buffer,
                                                 size_t error_buffer_size)
{
    static const char *const envelope_allowed_keys[] = {"scope", "config"};
    static const char *const envelope_required_keys[] = {"scope", "config"};
    static const char *const wireless_allowed_keys[] = {"sender_config"};
    static const char *const system_allowed_keys[] = {"send_default_enabled", "user_note"};
    static const char *const full_allowed_keys[] = {"send_default_enabled", "sender_config", "user_note"};
    static const char *const full_sender_required_keys[] = {
        "band",
        "channel",
        "bandwidth",
        "second_channel",
        "enable_11ax",
        "send_frequency_hz",
        "device_mac",
    };
    cJSON *root = NULL;
    cJSON *scope = NULL;
    cJSON *config = NULL;
    csi_send_host_config_t candidate = {0};
    esp_err_t ret = ESP_OK;

    if (base_config == NULL || payload == NULL || payload_len == 0 || out_config == NULL) {
        config_set_error(error_buffer, error_buffer_size, "SET_CONFIG payload is empty");
        return ESP_ERR_INVALID_ARG;
    }

    root = cJSON_ParseWithLength((const char *)payload, payload_len);
    if (root == NULL) {
        config_set_error(error_buffer, error_buffer_size, "invalid JSON");
        return ESP_ERR_INVALID_ARG;
    }

    ret = reject_unknown_keys(root, envelope_allowed_keys,
                              sizeof(envelope_allowed_keys) / sizeof(envelope_allowed_keys[0]),
                              "SET_CONFIG", error_buffer, error_buffer_size);
    if (ret == ESP_OK) {
        ret = require_keys(root, envelope_required_keys,
                           sizeof(envelope_required_keys) / sizeof(envelope_required_keys[0]),
                           "SET_CONFIG", error_buffer, error_buffer_size);
    }
    if (ret != ESP_OK) {
        cJSON_Delete(root);
        return ret;
    }

    scope = cJSON_GetObjectItemCaseSensitive(root, "scope");
    config = cJSON_GetObjectItemCaseSensitive(root, "config");
    if (!cJSON_IsString(scope) || scope->valuestring == NULL) {
        cJSON_Delete(root);
        config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.scope must be string");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cJSON_IsObject(config)) {
        cJSON_Delete(root);
        config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.config must be object");
        return ESP_ERR_INVALID_ARG;
    }

    candidate = *base_config;

    if (strcmp(scope->valuestring, "wireless") == 0) {
        ret = reject_unknown_keys(config, wireless_allowed_keys,
                                  sizeof(wireless_allowed_keys) / sizeof(wireless_allowed_keys[0]),
                                  "config", error_buffer, error_buffer_size);
        if (ret == ESP_OK) {
            ret = apply_sender_config(config, &candidate, error_buffer, error_buffer_size);
        }
    } else if (strcmp(scope->valuestring, "system") == 0) {
        ret = reject_unknown_keys(config, system_allowed_keys,
                                  sizeof(system_allowed_keys) / sizeof(system_allowed_keys[0]),
                                  "config", error_buffer, error_buffer_size);
        if (ret == ESP_OK) {
            ret = apply_bool(config, "send_default_enabled", &candidate.send_default_enabled,
                             error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = apply_string(config, "user_note", candidate.user_note,
                               sizeof(candidate.user_note), error_buffer, error_buffer_size);
        }
    } else if (strcmp(scope->valuestring, "full") == 0) {
        ret = reject_unknown_keys(config, full_allowed_keys,
                                  sizeof(full_allowed_keys) / sizeof(full_allowed_keys[0]),
                                  "config", error_buffer, error_buffer_size);
        if (ret == ESP_OK) {
            ret = require_keys(config, full_allowed_keys,
                               sizeof(full_allowed_keys) / sizeof(full_allowed_keys[0]),
                               "config", error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            cJSON *sender = cJSON_GetObjectItemCaseSensitive(config, "sender_config");

            if (!cJSON_IsObject(sender)) {
                ret = ESP_ERR_INVALID_ARG;
                config_set_error(error_buffer, error_buffer_size, "config.sender_config must be object");
            } else {
                ret = require_keys(sender, full_sender_required_keys,
                                   sizeof(full_sender_required_keys) / sizeof(full_sender_required_keys[0]),
                                   "config.sender_config", error_buffer, error_buffer_size);
            }
        }
        if (ret == ESP_OK) {
            ret = apply_bool(config, "send_default_enabled", &candidate.send_default_enabled,
                             error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = apply_sender_config(config, &candidate, error_buffer, error_buffer_size);
        }
        if (ret == ESP_OK) {
            ret = apply_string(config, "user_note", candidate.user_note,
                               sizeof(candidate.user_note), error_buffer, error_buffer_size);
        }
    } else {
        ret = ESP_ERR_INVALID_ARG;
        config_set_error(error_buffer, error_buffer_size, "SET_CONFIG.scope unsupported");
    }

    if (ret == ESP_OK) {
        ret = csi_send_host_config_validate(&candidate, error_buffer, error_buffer_size);
    }

    cJSON_Delete(root);
    if (ret != ESP_OK) {
        return ret;
    }

    *out_config = candidate;
    return ESP_OK;
}

esp_err_t csi_send_host_config_build_json(const csi_send_host_config_t *config,
                                          char *buffer,
                                          size_t buffer_size)
{
    cJSON *root = NULL;
    cJSON *sender = NULL;
    char device_mac[18] = {0};
    bool printed = false;

    if (config == NULL || buffer == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (cJSON_AddBoolToObject(root, "send_default_enabled", config->send_default_enabled) == NULL
            || cJSON_AddStringToObject(root, "user_note", config->user_note) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    sender = cJSON_AddObjectToObject(root, "sender_config");
    if (sender == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    format_mac_string(config->device_mac, device_mac, sizeof(device_mac));
    const char *band = (config->wifi_band == CSI_SEND_HOST_WIFI_BAND_5G) ? "5g" : "2g";
    const char *bandwidth = (config->bandwidth == CSI_SEND_HOST_WIFI_BANDWIDTH_HT40) ? "HT40" : "HT20";
    const char *second = "none";
    if (config->second_channel == CSI_SEND_HOST_SECOND_CHAN_BELOW) {
        second = "below";
    } else if (config->second_channel == CSI_SEND_HOST_SECOND_CHAN_ABOVE) {
        second = "above";
    }

    if (cJSON_AddStringToObject(sender, "band", band) == NULL
            || cJSON_AddNumberToObject(sender, "channel", config->channel) == NULL
            || cJSON_AddStringToObject(sender, "bandwidth", bandwidth) == NULL
            || cJSON_AddStringToObject(sender, "second_channel", second) == NULL
            || cJSON_AddBoolToObject(sender, "enable_11ax", config->enable_11ax) == NULL
            || cJSON_AddNumberToObject(sender, "send_frequency_hz", config->send_frequency_hz) == NULL
            || cJSON_AddStringToObject(sender, "device_mac", device_mac) == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    printed = cJSON_PrintPreallocated(root, buffer, (int)buffer_size, false);
    cJSON_Delete(root);

    return printed ? ESP_OK : ESP_ERR_NO_MEM;
}
