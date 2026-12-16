#include "real_time_data.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_http_client.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include "cJSON.h"

#include "wifi_manager.h"
#include "screen_data.h"
#include "toast.h"

static const char *TAG = "real_time_data";

/* === 设备云端配置(参考 user 提供的 API 调用) === */
#include "csi_cloud.h"
#define RT_BASE_URL CSI_CLOUD_BASE_URL
#define RT_DEVICE_ID CSI_CLOUD_DEVICE_ID
#define RT_PROJECT_KEY CSI_CLOUD_PROJECT_KEY
/* 完整 URL 形如:
 *   /app/device/v1/<device_id>/attributes?keys=temperature
 */
#define RT_URL_PREFIX   "/app/device/v1/" RT_DEVICE_ID "/attributes"
/* 路径长度估算:前缀 ~74B + "?keys=" + 4个key逗号分隔 ~46B = ~120B, 128 足够 */
#define RT_URL_BUF_LEN  128
/* HTTP 输出缓冲:返回 JSON 通常 < 256B,预留 1024B */
#define RT_HTTP_OUTPUT_BUFFER  1024
#define RT_HTTP_TIMEOUT_MS     12000
/* 单次请求接收 buffer,与 history_data 保持相近以避免 PSRAM/内部 RAM 反复切分 */
#define RT_HTTP_RECV_BUFFER    4096

/* 任务/刷新节流 */
#define RT_REFRESH_INTERVAL_MS 5000  /* 顺序获取:每种数据间隔 5s */
#define RT_TASK_STACK          4096
#define RT_TASK_PRIO           4
/* 错误 toast 去抖 */
#define RT_ERR_TOAST_COOLDOWN_MS 10000
/* 字段间最小间隔(顺序模式下,实际间隔由主循环 5s 决定,这里仅作收尾抖动缓冲) */
#define RT_FIELD_INTERVAL_MS   200

/* 主屏活动标志:仅在主屏可见时才发起请求,降低进入设置屏后的无效流量 */
static volatile bool s_main_screen_active = true;

/* 字段名 → screen_data 写入 */
static const char *s_data_keys[RT_DATA_TYPE_MAX] = {
    "temperature",  /* RT_DATA_TEMPERATURE */
    "humidity",     /* RT_DATA_HUMIDITY */
    "water_level",  /* RT_DATA_WATER_LEVEL */
    "mq2_ppm",      /* RT_DATA_MQ2_PPM */
};

static rt_data_snapshot_t s_snapshot;
static SemaphoreHandle_t  s_snap_mutex = NULL;
static TaskHandle_t       s_task_handle = NULL;
static esp_http_client_handle_t s_http_client = NULL;
static bool s_running = false;

/* 记录各类字段最近一次成功更新的时间(ms) */
static int64_t s_last_success_ms[RT_DATA_TYPE_MAX] = {0};
/* 记录各类字段连续失败次数,仅在失败时判断是否弹 toast */
static uint32_t s_fail_streak[RT_DATA_TYPE_MAX] = {0};
/* 上次 toast 时间戳(节流) */
static int64_t s_last_toast_ms = 0;

/* HTTP 接收 buffer */
EXT_RAM_BSS_ATTR static char s_http_output_buffer[RT_HTTP_OUTPUT_BUFFER + 1];
EXT_RAM_BSS_ATTR static char s_url_buffer[RT_URL_BUF_LEN];

static void update_snapshot_locked(rt_data_type_t type, float fval, int ival, bool has_value)
{
    if (s_snap_mutex == NULL) return;
    xSemaphoreTake(s_snap_mutex, portMAX_DELAY);
    switch (type) {
    case RT_DATA_TEMPERATURE:
        s_snapshot.temperature = fval;
        s_snapshot.has_temperature = has_value;
        break;
    case RT_DATA_HUMIDITY:
        s_snapshot.humidity = fval;
        s_snapshot.has_humidity = has_value;
        break;
    case RT_DATA_WATER_LEVEL:
        /* water_level 现在为 float,ival 仅作兼容占位(保持签名不变) */
        (void)ival;
        s_snapshot.water_level = fval;
        s_snapshot.has_water_level = has_value;
        break;
    case RT_DATA_MQ2_PPM:
        /* mq2_ppm 现在为 float,ival 仅作兼容占位(保持签名不变) */
        (void)ival;
        s_snapshot.mq2_ppm = fval;
        s_snapshot.has_mq2_ppm = has_value;
        break;
    default:
        break;
    }
    if (has_value) {
        s_snapshot.last_update_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    }
    xSemaphoreGive(s_snap_mutex);
}

static void push_to_ui(rt_data_type_t type)
{
    if (s_snap_mutex == NULL) return;
    xSemaphoreTake(s_snap_mutex, portMAX_DELAY);
    rt_data_snapshot_t snap = s_snapshot;
    xSemaphoreGive(s_snap_mutex);

    /* screen_data_* 内部自带 esp_lv_adapter_lock,任务线程可调用 */
    switch (type) {
    case RT_DATA_TEMPERATURE:
        if (snap.has_temperature) {
            /* 与湿度合并显示,避免覆盖 */
            screen_set_temp_humidity(snap.temperature, snap.has_humidity ? snap.humidity : 0.0f);
        }
        break;
    case RT_DATA_HUMIDITY:
        if (snap.has_humidity) {
            screen_set_temp_humidity(snap.has_temperature ? snap.temperature : 0.0f, snap.humidity);
        }
        break;
    case RT_DATA_WATER_LEVEL:
        if (snap.has_water_level) {
            screen_set_water_level(snap.water_level);
        }
        break;
    case RT_DATA_MQ2_PPM:
        if (snap.has_mq2_ppm) {
            screen_set_mq2_ppm(snap.mq2_ppm);
        }
        break;
    default:
        break;
    }
}

/* 提取 cJSON 节点中的数值(支持 number / numeric string) */
static bool extract_number(const cJSON *node, double *out)
{
    if (node == NULL || out == NULL) return false;
    if (cJSON_IsNumber(node)) {
        *out = node->valuedouble;
        return true;
    }
    if (cJSON_IsString(node) && node->valuestring != NULL) {
        char *end = NULL;
        double v = strtod(node->valuestring, &end);
        if (end != node->valuestring) {
            *out = v;
            return true;
        }
    }
    return false;
}

/* 解析 API 响应,提取指定 key 的数值
 * 服务器针对单 key 请求的响应格式为:
 *   { "result": 1, "attributes": { "temperature": 30.2 } }
 * 兼容:
 *   1) attributes 为对象: { "attributes": { "temperature": 30.2, ... } }
 *   2) attributes 为数组: { "attributes": [{ "key": "temperature", "value": 30.2 }, ...] }
 *   3) data 对象:        { "data": { "temperature": 30.2 } }
 *   4) 顶层扁平:         { "temperature": 30.2 }
 *   5) 单值:             { "value": 30.2 }
 * 注:result 可能是 bool (true/false) 或整数 (1/0),均视为成功/失败标记
 */
static bool parse_response(const char *json_str, rt_data_type_t type, double *out_value)
{
    if (json_str == NULL || out_value == NULL) return false;
    cJSON *root = cJSON_Parse(json_str);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON parse failed: %s", json_str);
        return false;
    }

    /* 检查 result 字段(可能为 bool true/false 或整数 1/0) */
    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (result != NULL) {
        bool result_is_false = false;
        if (cJSON_IsBool(result)) {
            result_is_false = cJSON_IsFalse(result);
        } else if (cJSON_IsNumber(result)) {
            result_is_false = (result->valueint == 0);
        }
        if (result_is_false) {
            ESP_LOGW(TAG, "API result=fail: %s", json_str);
            cJSON_Delete(root);
            return false;
        }
    }

    const char *target_key = s_data_keys[type];
    bool found = false;

    /* 1) attributes 为对象(本项目实际格式):{ "attributes": { "temperature": 30.2 } } */
    cJSON *attrs = cJSON_GetObjectItem(root, "attributes");
    if (attrs != NULL && cJSON_IsObject(attrs)) {
        cJSON *v = cJSON_GetObjectItem(attrs, target_key);
        if (extract_number(v, out_value)) {
            found = true;
        }
    }

    /* 2) attributes 为数组:[{ "key": "temperature", "value": 30.2 }, ...] */
    if (!found && attrs != NULL && cJSON_IsArray(attrs)) {
        int n = cJSON_GetArraySize(attrs);
        for (int i = 0; i < n; i++) {
            cJSON *item = cJSON_GetArrayItem(attrs, i);
            if (item == NULL) continue;
            cJSON *k = cJSON_GetObjectItem(item, "key");
            cJSON *v = cJSON_GetObjectItem(item, "value");
            if (k != NULL && cJSON_IsString(k) && strcmp(k->valuestring, target_key) == 0) {
                if (extract_number(v, out_value)) {
                    found = true;
                    break;
                }
            }
        }
    }

    /* 3) data 对象 */
    if (!found) {
        cJSON *data = cJSON_GetObjectItem(root, "data");
        if (data != NULL && cJSON_IsObject(data)) {
            cJSON *v = cJSON_GetObjectItem(data, target_key);
            if (extract_number(v, out_value)) {
                found = true;
            }
        }
    }

    /* 4) 顶层扁平: { "temperature": 25.5 } */
    if (!found) {
        cJSON *v = cJSON_GetObjectItem(root, target_key);
        if (extract_number(v, out_value)) {
            found = true;
        }
    }

    /* 5) 单值: { "value": 25.5 } */
    if (!found) {
        cJSON *v = cJSON_GetObjectItem(root, "value");
        if (extract_number(v, out_value)) {
            found = true;
        }
    }

    cJSON_Delete(root);
    return found;
}

/* 批量解析:从单个响应中提取所有 4 个属性值(一次 JSON parse,避免重复解析)
 * 响应格式:
 *   { "result": 1, "attributes": { "temperature": 30.2, "humidity": 65.0,
 *                                  "water_level": 12, "mq2_ppm": 400 } }
 * 兼容 attributes 为对象/数组、data 对象、顶层扁平等格式(同 parse_response)
 * out_values[i] 对应 s_data_keys[i],未找到的保持 0 */
static bool parse_response_all(const char *json_str, double out_values[RT_DATA_TYPE_MAX])
{
    if (json_str == NULL || out_values == NULL) return false;
    cJSON *root = cJSON_Parse(json_str);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON parse failed: %s", json_str);
        return false;
    }

    /* 检查 result 字段 */
    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (result != NULL) {
        bool result_is_false = false;
        if (cJSON_IsBool(result)) {
            result_is_false = cJSON_IsFalse(result);
        } else if (cJSON_IsNumber(result)) {
            result_is_false = (result->valueint == 0);
        }
        if (result_is_false) {
            ESP_LOGW(TAG, "API result=fail: %s", json_str);
            cJSON_Delete(root);
            return false;
        }
    }

    cJSON *attrs = cJSON_GetObjectItem(root, "attributes");
    cJSON *data = cJSON_GetObjectItem(root, "data");
    bool any_found = false;

    for (int i = 0; i < RT_DATA_TYPE_MAX; i++) {
        double v = 0.0;
        bool found = false;

        /* 1) attributes 为对象 */
        if (!found && attrs != NULL && cJSON_IsObject(attrs)) {
            cJSON *item = cJSON_GetObjectItem(attrs, s_data_keys[i]);
            if (extract_number(item, &v)) found = true;
        }
        /* 2) attributes 为数组 */
        if (!found && attrs != NULL && cJSON_IsArray(attrs)) {
            int n = cJSON_GetArraySize(attrs);
            for (int j = 0; j < n; j++) {
                cJSON *item = cJSON_GetArrayItem(attrs, j);
                if (item == NULL) continue;
                cJSON *k = cJSON_GetObjectItem(item, "key");
                cJSON *val = cJSON_GetObjectItem(item, "value");
                if (k != NULL && cJSON_IsString(k) && strcmp(k->valuestring, s_data_keys[i]) == 0) {
                    if (extract_number(val, &v)) { found = true; break; }
                }
            }
        }
        /* 3) data 对象 */
        if (!found && data != NULL && cJSON_IsObject(data)) {
            cJSON *item = cJSON_GetObjectItem(data, s_data_keys[i]);
            if (extract_number(item, &v)) found = true;
        }
        /* 4) 顶层扁平 */
        if (!found) {
            cJSON *item = cJSON_GetObjectItem(root, s_data_keys[i]);
            if (extract_number(item, &v)) found = true;
        }

        if (found) {
            out_values[i] = v;
            any_found = true;
        }
    }

    cJSON_Delete(root);
    return any_found;
}

static esp_err_t do_http_get(const char *url, char *out_buf, int out_buf_len, int *out_total_read)
{
    if (out_buf == NULL || out_total_read == NULL) return ESP_ERR_INVALID_ARG;
    memset(out_buf, 0, out_buf_len);
    *out_total_read = 0;

    if (s_http_client == NULL) {
        esp_http_client_config_t config = {
            .url = url,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            .crt_bundle_attach = esp_crt_bundle_attach,
#endif
            .buffer_size = RT_HTTP_RECV_BUFFER,
            .timeout_ms = RT_HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .max_redirection_count = 3,
        };
        s_http_client = esp_http_client_init(&config);
        if (s_http_client == NULL) {
            ESP_LOGE(TAG, "Failed to init HTTP client");
            return ESP_FAIL;
        }
    } else {
        esp_http_client_set_url(s_http_client, url);
    }

    /* 使用 Project-Key 鉴权(与 user 提供的请求头一致) */
    esp_http_client_set_header(s_http_client, "Project-Key", RT_PROJECT_KEY);
    esp_http_client_set_header(s_http_client, "Content-Type", "application/json");
    esp_http_client_set_header(s_http_client, "Accept", "application/json");
    esp_http_client_set_method(s_http_client, HTTP_METHOD_GET);

    esp_err_t err = esp_http_client_open(s_http_client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP open failed: %s (0x%x)", esp_err_to_name(err), err);
        return err;
    }

    int64_t content_length = esp_http_client_fetch_headers(s_http_client);
    int status_code = esp_http_client_get_status_code(s_http_client);
    ESP_LOGD(TAG, "HTTP status=%d, content_length=%" PRId64, status_code, content_length);
    ESP_LOGI(TAG, "HTTP GET %s → status=%d len=%" PRId64, url, status_code, content_length);

    if (status_code < 200 || status_code >= 300) {
        ESP_LOGW(TAG, "HTTP status %d for %s", status_code, url);
        esp_http_client_close(s_http_client);
        return ESP_FAIL;
    }

    int total = 0;
    int data_read = 0;
    do {
        int remaining = out_buf_len - 1 - total;
        if (remaining <= 0) break;
        data_read = esp_http_client_read(s_http_client, out_buf + total, remaining);
        if (data_read > 0) total += data_read;
    } while (data_read > 0);

    esp_http_client_close(s_http_client);
    if (total <= 0) {
        return ESP_FAIL;
    }
    out_buf[total] = '\0';
    *out_total_read = total;
    return ESP_OK;
}

bool real_time_data_fetch_one(rt_data_type_t type)
{
    if (!CSI_CLOUD_ENABLED) return false;
    if (type >= RT_DATA_TYPE_MAX) return false;
    if (!wifi_is_connected()) {
        return false;
    }

    snprintf(s_url_buffer, sizeof(s_url_buffer),
             "%s%s?keys=%s", RT_BASE_URL, RT_URL_PREFIX, s_data_keys[type]);

    int total = 0;
    esp_err_t err = do_http_get(s_url_buffer, s_http_output_buffer, sizeof(s_http_output_buffer), &total);
    if (err != ESP_OK) {
        s_fail_streak[type]++;
        return false;
    }

    double v = 0.0;
    if (!parse_response(s_http_output_buffer, type, &v)) {
        ESP_LOGW(TAG, "Failed to extract %s from response", s_data_keys[type]);
        s_fail_streak[type]++;
        return false;
    }

    /* 更新快照 + UI
     * 注意:water_level / mq2_ppm 必须保持 float 精度(云端返回 18.2 / 6.77 等),
     *      改为强转 int 会丢精度,显示成 18 / 6 与云端不一致 */
    if (type == RT_DATA_TEMPERATURE || type == RT_DATA_HUMIDITY) {
        update_snapshot_locked(type, (float)v, 0, true);
    } else {
        update_snapshot_locked(type, (float)v, 0, true);
    }
    push_to_ui(type);

    s_fail_streak[type] = 0;
    s_last_success_ms[type] = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    ESP_LOGD(TAG, "Fetched %s = %.3f", s_data_keys[type], v);
    return true;
}

/* 批量获取:一次 HTTP 请求拉取全部 4 个属性,刷新速度提升 4 倍(5s 内全部更新)
 * 流量不变(4 倍数据/请求 ÷ 1 请求/5s = 原 4 请求/20s 的数据量) */
static bool real_time_data_fetch_all(void)
{
    if (!wifi_is_connected()) {
        return false;
    }

    /* 构建 URL:一次请求拉全部 4 个属性(逗号分隔) */
    snprintf(s_url_buffer, sizeof(s_url_buffer),
             "%s%s?keys=%s,%s,%s,%s",
             RT_BASE_URL, RT_URL_PREFIX,
             s_data_keys[0], s_data_keys[1], s_data_keys[2], s_data_keys[3]);

    int total = 0;
    esp_err_t err = do_http_get(s_url_buffer, s_http_output_buffer,
                                sizeof(s_http_output_buffer), &total);
    if (err != ESP_OK) {
        for (int i = 0; i < RT_DATA_TYPE_MAX; i++) {
            s_fail_streak[i]++;
        }
        return false;
    }

    /* 批量解析:一次 cJSON_Parse 提取全部 4 个值 */
    double values[RT_DATA_TYPE_MAX] = {0};
    if (!parse_response_all(s_http_output_buffer, values)) {
        ESP_LOGW(TAG, "Failed to extract any attribute from batch response");
        for (int i = 0; i < RT_DATA_TYPE_MAX; i++) {
            s_fail_streak[i]++;
        }
        return false;
    }

    /* 更新快照 + UI
     * 注意:water_level / mq2_ppm 必须保持 float 精度(云端返回 18.2 / 6.77 等),
     *      改为强转 int 会丢精度,显示成 18 / 6 与云端不一致 */
    int64_t now_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    for (int i = 0; i < RT_DATA_TYPE_MAX; i++) {
        rt_data_type_t type = (rt_data_type_t)i;
        if (type == RT_DATA_TEMPERATURE || type == RT_DATA_HUMIDITY) {
            update_snapshot_locked(type, (float)values[i], 0, true);
        } else {
            update_snapshot_locked(type, (float)values[i], 0, true);
        }
        push_to_ui(type);
        s_fail_streak[i] = 0;
        s_last_success_ms[i] = now_ms;
    }

    ESP_LOGI(TAG, "Fetched all %d attributes in one request", RT_DATA_TYPE_MAX);
    return true;
}

/* 周期任务:批量获取 — 每 5s 一次请求拉取全部 4 个属性,刷新速度提升 4 倍
 * 旧实现:顺序获取 4 种,每种间隔 5s,一轮 20s(0.2 req/s)
 * 新实现:一次请求拉全部 4 种,5s 一轮(0.2 req/s,流量不变,刷新快 4 倍)
 *
 * 重要:失败也会等待 5s 后重试,不会卡住流程;
 *      失败时只更新失败计数,连续失败 ≥ 2 次才弹 toast(10s 节流)
 */
static void real_time_data_task(void *pv)
{
    ESP_LOGI(TAG, "Real-time data task started, interval=%dms (batch)", RT_REFRESH_INTERVAL_MS);

    while (s_running) {
        if (!wifi_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(RT_REFRESH_INTERVAL_MS));
            continue;
        }

        /* 主屏不可见时跳过本轮(典型场景:用户在设置屏操作,
         * 屏幕数据不会被看到,白白消耗 HTTP 请求/电费) */
        if (!s_main_screen_active) {
            vTaskDelay(pdMS_TO_TICKS(RT_REFRESH_INTERVAL_MS));
            continue;
        }

        int64_t now_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        bool failed = !real_time_data_fetch_all();

        /* toast 节流:连续失败 ≥ 2 次 且 距上次 toast 已过冷却 */
        if (failed) {
            if (s_fail_streak[0] >= 2 &&
                (now_ms - s_last_toast_ms) > RT_ERR_TOAST_COOLDOWN_MS) {
                s_last_toast_ms = now_ms;
                toast_warning_async("数据获取失败,请检查网络", 2500);
            }
        } else {
            s_last_toast_ms = 0;  /* 成功后清零,让下次失败立即提示一次 */
        }

        vTaskDelay(pdMS_TO_TICKS(RT_REFRESH_INTERVAL_MS));
    }

    ESP_LOGI(TAG, "Real-time data task exiting");
    s_task_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t real_time_data_init(void)
{
    if (s_snap_mutex == NULL) {
        s_snap_mutex = xSemaphoreCreateMutex();
        if (s_snap_mutex == NULL) {
            ESP_LOGE(TAG, "Create snapshot mutex failed");
            return ESP_FAIL;
        }
    }
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    memset(s_fail_streak, 0, sizeof(s_fail_streak));
    memset(s_last_success_ms, 0, sizeof(s_last_success_ms));
    s_last_toast_ms = 0;
    ESP_LOGI(TAG, "Real-time data module initialized");
    return ESP_OK;
}

esp_err_t real_time_data_start(void)
{
    if (!CSI_CLOUD_ENABLED) return ESP_ERR_NOT_SUPPORTED;
    if (s_running && s_task_handle != NULL) {
        return ESP_OK;
    }
    s_running = true;
    s_task_handle = NULL;
    BaseType_t ok = xTaskCreate(real_time_data_task, "rt_data",
                                RT_TASK_STACK, NULL, RT_TASK_PRIO, &s_task_handle);
    if (ok != pdPASS) {
        s_running = false;
        ESP_LOGE(TAG, "Failed to create rt_data task");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void real_time_data_stop(void)
{
    s_running = false;
    /* 等待旧任务退出(防止 stop→start 边界出现两个并发任务共享 s_http_client) */
    if (s_task_handle != NULL) {
        const int max_wait_ms = 500;
        int waited = 0;
        while (s_task_handle != NULL && waited < max_wait_ms) {
            vTaskDelay(pdMS_TO_TICKS(20));
            waited += 20;
        }
        if (s_task_handle != NULL) {
            /* 兜底:若仍存在,强制删除(理论不应发生) */
            vTaskDelete(s_task_handle);
            s_task_handle = NULL;
            ESP_LOGW(TAG, "Task forced-deleted after timeout");
        }
    }
}

void real_time_data_deinit(void)
{
    real_time_data_stop();
    if (s_http_client != NULL) {
        esp_http_client_cleanup(s_http_client);
        s_http_client = NULL;
    }
    if (s_snap_mutex != NULL) {
        vSemaphoreDelete(s_snap_mutex);
        s_snap_mutex = NULL;
    }
}

void real_time_data_on_wifi_state_change(bool connected)
{
    if (connected) {
        /* 已联网 → 启动任务(若已在跑则幂等 no-op) */
        if (real_time_data_start() == ESP_OK) {
            ESP_LOGI(TAG, "WiFi connected, real-time data task started");
        }
    } else {
        /* 断网 → 停任务,释放 CPU;WiFi 恢复后会再次被调用启动 */
        if (s_running) {
            real_time_data_stop();
            ESP_LOGI(TAG, "WiFi disconnected, real-time data task stopped");
        }
        /* 清空失败计数,避免下次联网瞬间立刻弹 toast */
        memset(s_fail_streak, 0, sizeof(s_fail_streak));
    }
}

void real_time_data_set_main_screen_active(bool active)
{
    s_main_screen_active = active;
    ESP_LOGD(TAG, "Main screen active = %d", active);
}

const rt_data_snapshot_t *real_time_data_get_snapshot(void)
{
    return &s_snapshot;
}
