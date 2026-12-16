/**
 * @file posture_uploader.c
 * @brief 姿态状态 3 秒周期上报任务实现。
 *
 * 数据流:
 *   csi_posture_integration_get_last()  → 当前 label / score
 *        │
 *        ▼
 *   label → 英文状态字符串(empty/sitting/walking/falling) + 颜色
 *        │
 *        ├──> screen_set_posture(英文)  ← 写到主屏姿态栏
 *        │
 *        └──> cJSON {"state": "..."} → HTTPS POST
 *                       │
 *                       ▼
 *              CSI_CLOUD_BASE_URL + PU_URL_PATH (optional)
 *
 * 联网闸门:
 *   csi_posture_uploader_on_wifi_state_change(true)  → xTaskCreate(uploader_task)
 *   csi_posture_uploader_on_wifi_state_change(false) → s_running=false → 自然退出
 *
 * 重试:
 *   每轮一次失败后立刻重试 1 次(同一轮内,共用 3s tick 内的剩余时间);
 *   仍失败则这一轮静默,等下一个 3s 周期再试。
 *   上报成功 / 上报失败(已重试) → 把状态写屏 / 仅打日志。
 */

#include "posture_uploader.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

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
#include "csi_posture_integration.h"
#include "csi_posture_detect.h"

static const char *TAG = "posture_up";

/* === 与"环境状态"模块共享的云端设备认证信息 === */
#include "csi_cloud.h"
#define PU_BASE_URL CSI_CLOUD_BASE_URL
#define PU_DEVICE_ID CSI_CLOUD_DEVICE_ID
#define PU_PROJECT_KEY CSI_CLOUD_PROJECT_KEY
/* 与"环境状态"不同的关键差异:上报 URL 末尾无 ?keys= 参数,
 * 因为这是"写 attributes",不是"读 attributes"。 */
#define PU_URL_PATH     "/app/device/v1/" PU_DEVICE_ID "/attributes"
#define PU_URL_BUF_LEN  160

/* 上报周期 3 秒 */
#define PU_REPORT_INTERVAL_MS  3000
#define PU_TASK_STACK          4096
#define PU_TASK_PRIO           3
#define PU_HTTP_TIMEOUT_MS     8000
#define PU_HTTP_RECV_BUFFER    2048
/* 单次上报超时(包含 1 次重试),本周期内完成 */
#define PU_HTTP_BUDGET_MS      6000
/* 失败重试前的退避 */
#define PU_RETRY_BACKOFF_MS    500
/* 失败 toast 节流:避免连续掉线期间刷屏 */
#define PU_ERR_TOAST_COOLDOWN_MS 10000

/* 唯一需要 POST 上报的 label 字符串(其余空/坐/走 状态只在主屏显示,不再上报云端)
 * - 节省 HTTP 流量(3s/轮 × 空坐走 ≈ 1/4 流量)
 * - 减少云端 attribute 写入次数,降低 API 限流风险 */
#define PU_POST_TARGET_LABEL   "falling"

/* 与训练侧 4 类严格对齐: 0=empty 1=falling 2=sitting 3=walking
 * (训练侧 wallking 拼写已在新模型中修正为 walking,此处不再需要映射) */
static const char *s_label_en[CSI_POSTURE_NUM_CLASSES] = {
    "empty",    /* 0 */
    "falling",  /* 1 */
    "sitting",  /* 2 */
    "walking",  /* 3 */
};

static const char *s_label_color_hex[CSI_POSTURE_NUM_CLASSES] = {
    "0x95A5A6", /* empty   - 灰 */
    "0xE74C3C", /* falling - 红 */
    "0x27AE60", /* sitting - 绿 */
    "0xF39C12", /* walking - 橙 */
};

/* === 状态 === */
static volatile bool   s_running          = false;
static TaskHandle_t    s_task_handle      = NULL;
static SemaphoreHandle_t s_mutex          = NULL;
static esp_http_client_handle_t s_http_client = NULL;

static volatile bool   s_wifi_connected   = false;
static volatile int64_t s_last_post_ok_ms = 0;
static volatile int64_t s_last_err_toast_ms = 0;
static uint32_t         s_post_ok_count   = 0;
static uint32_t         s_post_err_count  = 0;

/* 实时刷屏(主屏"姿态状态"栏)任务相关 */
#define PU_REFRESH_INTERVAL_MS  500
#define PU_REFRESH_STACK        3072
#define PU_REFRESH_PRIO         2
static TaskHandle_t        s_refresh_handle = NULL;
static volatile bool       s_refresh_running = false;
/* 最近一次成功刷屏的 label 索引,用于"无新推理时跳过 screen 写入" */
static int                 s_last_written_label = -1;

EXT_RAM_BSS_ATTR static char s_url_buffer[PU_URL_BUF_LEN];
EXT_RAM_BSS_ATTR static char s_http_output_buffer[PU_HTTP_RECV_BUFFER + 1];

/* === 内部辅助 === */

static uint32_t hex_to_rgb(const char *hex)
{
    /* "0xRRGGBB" 或 "RRGGBB" */
    if (hex == NULL) return 0xFFFFFF;
    if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
    uint32_t v = 0;
    for (int i = 0; i < 6 && hex[i]; i++) {
        char c = hex[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else break;
    }
    return v;
}

/* 把 4 类中的 label index 翻译成英文 (0..3 合法, 越界回退 empty) */
static const char *label_to_en(int label, const char *fallback)
{
    if (label >= 0 && label < CSI_POSTURE_NUM_CLASSES) {
        return s_label_en[label];
    }
    return fallback ? fallback : "empty";
}

/* 把当前 csi 推理结果转成主屏显示字符串(英文 label + score);
 * 同时落本地全局,供后续的 HTTPS POST 直接读 s_current_state。 */
static char s_current_state[32] = "empty";
static uint32_t s_current_color = 0x95A5A6;

static void refresh_state_from_inference(void)
{
    csi_posture_result_t r;
    bool has_new = false;
    bool got = csi_posture_integration_get_last(&r, &has_new);
    if (!got || r.label < 0) {
        /* 还未触发任何推理 → 维持 "empty" 默认值,不覆写屏幕。*/
        strncpy(s_current_state, "empty", sizeof(s_current_state) - 1);
        s_current_state[sizeof(s_current_state) - 1] = '\0';
        s_current_color = hex_to_rgb(s_label_color_hex[0]);
        return;
    }
    const char *en = label_to_en(r.label, "empty");
    strncpy(s_current_state, en, sizeof(s_current_state) - 1);
    s_current_state[sizeof(s_current_state) - 1] = '\0';
    if (r.label >= 0 && r.label < CSI_POSTURE_NUM_CLASSES) {
        s_current_color = hex_to_rgb(s_label_color_hex[r.label]);
    } else {
        s_current_color = hex_to_rgb("0x95A5A6");
    }
    /* 同步到主屏:用 screen_set_posture 内部会按 "正常/平稳" 字符串比绿
     * 其它都红。直接传英文 label 即可,只要颜色我们自己控,
     * 这里多走一遍 lv_obj_set_style_text_color 强制把背景色带过去。 */
    screen_set_posture_color(s_current_state, s_current_color);
}

/* === HTTP POST 主体 === */

static esp_err_t http_post_state(const char *json_body, int *out_status)
{
    if (out_status) *out_status = 0;
    if (json_body == NULL) return ESP_ERR_INVALID_ARG;

    if (s_http_client == NULL) {
        esp_http_client_config_t config = {
            .url = s_url_buffer,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            .crt_bundle_attach = esp_crt_bundle_attach,
#endif
            .buffer_size = PU_HTTP_RECV_BUFFER,
            .timeout_ms = PU_HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .max_redirection_count = 3,
        };
        s_http_client = esp_http_client_init(&config);
        if (s_http_client == NULL) {
            ESP_LOGE(TAG, "http client init failed");
            return ESP_FAIL;
        }
    }
    esp_http_client_set_url(s_http_client, s_url_buffer);
    esp_http_client_set_method(s_http_client, HTTP_METHOD_POST);
    esp_http_client_set_header(s_http_client, "Project-Key", PU_PROJECT_KEY);
    esp_http_client_set_header(s_http_client, "Content-Type", "application/json");
    esp_http_client_set_header(s_http_client, "Accept", "application/json");
    esp_http_client_set_header(s_http_client, "User-Agent", "Apifox/1.0.0 (esp32-p4-uploader)");
    esp_http_client_set_post_field(s_http_client, json_body, (int)strlen(json_body));

    esp_err_t err = esp_http_client_perform(s_http_client);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "http perform failed: %s", esp_err_to_name(err));
        return err;
    }
    int status = esp_http_client_get_status_code(s_http_client);
    if (out_status) *out_status = status;
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "http status %d (body=%s)", status, s_http_output_buffer);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t do_post_once(const char *state)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(root, "state", state);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload == NULL) return ESP_ERR_NO_MEM;

    int status = 0;
    esp_err_t err = http_post_state(payload, &status);
    ESP_LOGI(TAG, "POST state=%s status=%d err=%s",
             state, status, esp_err_to_name(err));
    free(payload);
    return err;
}

/* === 实时刷屏任务(独立于 3s 上报任务) === */

/**
 * 拉 csi_posture_integration 最新结果 → 主屏姿态栏;只在 label 变化时才写屏。
 * 4 类置信度每次都刷新(不受 label 变化限制)。
 * 周期 500ms,栈 3KB,优先级 2(低于 3s 上报任务 3)。
 */
static void screen_refresher_task(void *pv)
{
    (void)pv;
    ESP_LOGI(TAG, "posture screen refresher started, interval=%dms", PU_REFRESH_INTERVAL_MS);
    TickType_t last_wake = xTaskGetTickCount();
    while (s_refresh_running) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(PU_REFRESH_INTERVAL_MS));
        if (!s_refresh_running) break;

        csi_posture_result_t r;
        bool has_new = false;
        bool got = csi_posture_integration_get_last(&r, &has_new);
        int cur_label = (got && r.label >= 0) ? r.label : 0; /* 0=empty 默认 */

        /* 4 类置信度实时刷新(每次循环都执行,不受 label 变化限制)
         * - got=false(尚未触发推理)时 r.probs 为初始化 0,仍刷新以保持屏幕与串口一致
         * - 与串口 [POSTURE] 行的 empty/falling/sitting/walking 顺序严格对齐 */
        screen_set_posture_probs(r.probs);

        if (cur_label == s_last_written_label) {
            continue;  /* label 无变化,跳过主姿态写(避免 fade 抖动) */
        }

        const char *en = label_to_en(cur_label, "empty");
        uint32_t color = hex_to_rgb(s_label_color_hex[cur_label]);
        screen_set_posture_color(en, color);

        /* 同步本地 s_current_state,保证下一轮 3s POST 跟屏幕一致 */
        strncpy(s_current_state, en, sizeof(s_current_state) - 1);
        s_current_state[sizeof(s_current_state) - 1] = '\0';
        s_current_color = color;
        s_last_written_label = cur_label;
    }
    ESP_LOGI(TAG, "posture screen refresher exiting");
    s_refresh_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t csi_posture_uploader_start_screen_refresher(void)
{
    if (s_refresh_running && s_refresh_handle != NULL) {
        return ESP_OK;  /* 已在跑 */
    }
    s_refresh_running = true;
    s_refresh_handle = NULL;
    BaseType_t ok = xTaskCreate(screen_refresher_task, "posture_ref",
                                PU_REFRESH_STACK, NULL, PU_REFRESH_PRIO,
                                &s_refresh_handle);
    if (ok != pdPASS) {
        s_refresh_running = false;
        ESP_LOGE(TAG, "create posture screen refresher failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void csi_posture_uploader_stop_screen_refresher(void)
{
    s_refresh_running = false;
    if (s_refresh_handle != NULL) {
        const int max_wait_ms = 300;
        int waited = 0;
        while (s_refresh_handle != NULL && waited < max_wait_ms) {
            vTaskDelay(pdMS_TO_TICKS(20));
            waited += 20;
        }
        if (s_refresh_handle != NULL) {
            vTaskDelete(s_refresh_handle);
            s_refresh_handle = NULL;
        }
    }
}

/* === 周期任务 === */

/* 姿态主类型(用于"是否触发 POST"的判定):
 *   - PU_TYPE_SITTING / PU_TYPE_FALLING              : 每轮(3s)必 POST
 *   - PU_TYPE_NORMAL_WALKING / PU_TYPE_NORMAL_EMPTY  : 仅在从 SITTING/FALLING
 *     切换过来时 POST 一次(转换触发);之后维持 normal 期间不再重复 POST,
 *     即使子状态在 walking<->empty 之间跳变也不重复
 *   - PU_TYPE_INVALID                                : 异常 label(预留) */
typedef enum {
    PU_TYPE_INVALID = 0,
    PU_TYPE_SITTING,
    PU_TYPE_FALLING,
    PU_TYPE_NORMAL_WALKING,
    PU_TYPE_NORMAL_EMPTY,
} pu_posture_type_t;

/* 把 s_current_state 字符串映射为姿态主类型(供 3s 周期任务做转换判定) */
static pu_posture_type_t pu_state_to_type(const char *state)
{
    if (state == NULL) return PU_TYPE_INVALID;
    if (strcmp(state, "sitting") == 0) return PU_TYPE_SITTING;
    if (strcmp(state, "falling") == 0) return PU_TYPE_FALLING;
    if (strcmp(state, "walking") == 0) return PU_TYPE_NORMAL_WALKING;
    if (strcmp(state, "empty")   == 0) return PU_TYPE_NORMAL_EMPTY;
    return PU_TYPE_INVALID;
}

static void uploader_task(void *pv)
{
    (void)pv;
    ESP_LOGI(TAG, "posture uploader task started, interval=%dms", PU_REPORT_INTERVAL_MS);
    TickType_t last_wake = xTaskGetTickCount();
    int64_t round_start_ms = 0;

    /* 状态记忆:记录"上一周期刷新后"的姿态主类型。
     * 用于检测 "sitting/falling -> normal" 转换 → 触发 normal 的单次 POST。
     * 初始 INVALID → 首轮若读到 normal(没有"前置 sitting/falling")不会触发 POST。*/
    pu_posture_type_t prev_type = PU_TYPE_INVALID;

    while (s_running) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(PU_REPORT_INTERVAL_MS));
        if (!s_running) break;

        if (!s_wifi_connected || !wifi_is_connected()) {
            /* WiFi 闸门,断网期间静默,本轮不上报。
             * 注意:此处不更新 prev_type,以便恢复联网后状态记忆仍然正确。*/
            continue;
        }

        round_start_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

        /* 1) 拉最新推理结果 + 同步主屏姿态栏 */
        refresh_state_from_inference();

        /* 2) 判定本轮是否需要 POST:
         *    - sitting / falling            → 每轮都 POST
         *    - normal(无论 walking / empty) → 仅当 prev_type 是 sitting/falling 时
         *                                      触发单次 POST(即"转换触发");
         *                                      若 prev_type 已经是 normal,
         *                                      哪怕子状态在 walking<->empty 之间
         *                                      跳变,也不再重复 POST
         *    - invalid(异常 label)          → 不 POST */
        pu_posture_type_t cur_type = pu_state_to_type(s_current_state);

        bool need_post = false;
        if (cur_type == PU_TYPE_SITTING || cur_type == PU_TYPE_FALLING) {
            need_post = true;  /* 每轮必报 */
        } else if (cur_type == PU_TYPE_NORMAL_WALKING ||
                   cur_type == PU_TYPE_NORMAL_EMPTY) {
            /* 仅在从 sitting/falling 转换过来时上报一次 */
            if (prev_type == PU_TYPE_SITTING || prev_type == PU_TYPE_FALLING) {
                need_post = true;
            }
        }

        if (!need_post) {
            /* 非上报场景:仅主屏显示,不上报云端。
             * 每 10 轮(~30s)输出一次 INFO,便于确认任务在跑。*/
            if ((s_post_ok_count + s_post_err_count) % 10 == 0) {
                ESP_LOGI(TAG, "state=%s (skip POST: sitting/falling always upload, "
                         "normal only on edge from sitting/falling)", s_current_state);
            }
            /* 即便本轮不上报,也要推进 prev_type,以便下一轮正确检测转换。*/
            prev_type = cur_type;
            continue;
        }

        /* 3) POST 当前 state;失败则退避 500ms 重试 1 次 */
        esp_err_t err = do_post_once(s_current_state);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "first POST failed, retry in %dms", PU_RETRY_BACKOFF_MS);
            vTaskDelay(pdMS_TO_TICKS(PU_RETRY_BACKOFF_MS));
            err = do_post_once(s_current_state);
        }

        if (err == ESP_OK) {
            s_post_ok_count++;
            s_last_post_ok_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        } else {
            s_post_err_count++;
            int64_t now = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            if (now - s_last_err_toast_ms > PU_ERR_TOAST_COOLDOWN_MS) {
                s_last_err_toast_ms = now;
                ESP_LOGW(TAG, "姿态上报失败已连续累计 %u 次", (unsigned)s_post_err_count);
            }
        }

        /* 4) 关键:不论本轮 POST 成功/失败,都要把 prev_type 推进到 cur_type,
         * 这样下一轮若仍处于 normal(同一主类型)就不会重复触发 POST;
         * 后续若回到 sitting/falling,会重新打开"每轮必报"的窗口。*/
        prev_type = cur_type;

        (void)round_start_ms; /* 预留:后续按 budget 自查耗时 */
    }

    ESP_LOGI(TAG, "posture uploader task exiting (ok=%u err=%u)",
             (unsigned)s_post_ok_count, (unsigned)s_post_err_count);
    s_task_handle = NULL;
    vTaskDelete(NULL);
}

/* === 公开 API === */

esp_err_t csi_posture_uploader_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) return ESP_ERR_NO_MEM;
    }
    snprintf(s_url_buffer, sizeof(s_url_buffer), "%s%s", PU_BASE_URL, PU_URL_PATH);

    /* 默认空状态写一次屏幕 */
    s_current_color = hex_to_rgb(s_label_color_hex[0]);
    screen_set_posture_color("empty", s_current_color);
    ESP_LOGI(TAG, "posture display initialized, cloud=%d", CSI_CLOUD_ENABLED);
    return ESP_OK;
}

void csi_posture_uploader_deinit(void)
{
    csi_posture_uploader_on_wifi_state_change(false);
    if (s_http_client != NULL) {
        esp_http_client_cleanup(s_http_client);
        s_http_client = NULL;
    }
    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
}

void csi_posture_uploader_on_wifi_state_change(bool connected)
{
    if (!CSI_CLOUD_ENABLED) return;
    s_wifi_connected = connected;
    if (connected) {
        if (s_running && s_task_handle != NULL) {
            return; /* 已在跑,no-op */
        }
        s_running = true;
        s_task_handle = NULL;
        BaseType_t ok = xTaskCreate(uploader_task, "posture_up",
                                    PU_TASK_STACK, NULL, PU_TASK_PRIO, &s_task_handle);
        if (ok != pdPASS) {
            s_running = false;
            ESP_LOGE(TAG, "create uploader task failed");
        } else {
            ESP_LOGI(TAG, "WiFi connected, posture uploader task started");
        }
    } else {
        if (s_running) {
            s_running = false;
            if (s_task_handle != NULL) {
                const int max_wait_ms = 500;
                int waited = 0;
                while (s_task_handle != NULL && waited < max_wait_ms) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    waited += 20;
                }
                if (s_task_handle != NULL) {
                    vTaskDelete(s_task_handle);
                    s_task_handle = NULL;
                    ESP_LOGW(TAG, "uploader task forced-deleted after timeout");
                }
            }
            ESP_LOGI(TAG, "WiFi disconnected, posture uploader task stopped");
        }
    }
}

// esp_err_t csi_posture_uploader_post_now(void)
// {
//     if (!s_wifi_connected) return ESP_ERR_INVALID_STATE;
//     if (!s_running) return ESP_ERR_INVALID_STATE;
//     refresh_state_from_inference();
//     /* 主动触发同样受"仅 falling 才上报"约束,避免外部调用绕过过滤 */
//     if (strcmp(s_current_state, PU_POST_TARGET_LABEL) != 0) {
//         ESP_LOGD(TAG, "post_now skip: state=%s (only '%s' triggers upload)",
//                  s_current_state, PU_POST_TARGET_LABEL);
//         return ESP_ERR_NOT_SUPPORTED;
//     }
//     return do_post_once(s_current_state);
// }
