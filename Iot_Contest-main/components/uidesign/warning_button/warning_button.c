/**
 * @file warning_button.c
 * @brief 紧急按钮双态上报 — 翻转 + 异步 POST + 重试。
 *
 * 数据流:
 *   LVGL 事件回调(pressed/clicked)
 *     │
 *     ▼
 *   warning_button_toggle_post_async(btn, label)
 *     │  翻转 s_state(互斥锁保护)
 *     │  立即更新 btn label/颜色(视觉反馈)
 *     │  立即弹一次 toast
 *     │  xTaskCreate(warning_post_task) → 系统任务里跑 HTTPS POST
 *     ▼
 *   warning_post_task:
 *      1) 等待 s_connected==true
 *      2) cJSON {"warning": s_state} → HTTPS POST
 *      3) 失败 → 退避 500ms → 重试 1 次
 *      4) 仍失败 → 保留 s_state, 下次 toggle 重传
 */

#include "warning_button.h"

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

#include "lvgl.h"
#include "gui_guider.h"
#include "ui_theme.h"
#include "wifi_manager.h"
#include "toast.h"

static const char *TAG = "warn_btn";

/* 与"环境状态"模块共享的云端设备认证信息 */
#include "csi_cloud.h"
#define WB_BASE_URL CSI_CLOUD_BASE_URL
#define WB_DEVICE_ID CSI_CLOUD_DEVICE_ID
#define WB_PROJECT_KEY CSI_CLOUD_PROJECT_KEY
#define WB_URL_PATH     "/app/device/v1/" WB_DEVICE_ID "/attributes"
#define WB_URL_BUF_LEN  160

#define WB_HTTP_TIMEOUT_MS   6000
#define WB_HTTP_RECV_BUFFER  2048
#define WB_RETRY_BACKOFF_MS  500
/* 5s 错误 toast 节流 */
#define WB_ERR_TOAST_COOLDOWN_MS 5000

/* === 状态 === */
static SemaphoreHandle_t  s_mutex = NULL;
static SemaphoreHandle_t  s_http_mutex = NULL;      /* 串行化 HTTP 客户端访问 */
static esp_http_client_handle_t s_http_client = NULL; /* 复用,避免内存碎片 */
static volatile bool      s_state = false;          /* false=正常, true=已触发 */
static volatile bool      s_connected = false;
static volatile bool      s_pending = false;        /* 有未成功上报的 toggle */
static int64_t            s_last_err_toast_ms = 0;
static uint32_t           s_post_ok_count  = 0;
static uint32_t           s_post_err_count = 0;

EXT_RAM_BSS_ATTR static char s_url_buffer[WB_URL_BUF_LEN];
EXT_RAM_BSS_ATTR static char s_http_output_buffer[WB_HTTP_RECV_BUFFER + 1];

/* === 内部辅助 === */

static void set_btn_visual(bool triggered)
{
    /* 在 LVGL 线程里调, 调用方须确保此时在 LVGL 事件回调上下文;
     * 异步 POST 任务里如果需要改样式, 走 esp_lv_adapter_lock 包一层。 */
    if (guider_ui.screen_emergency_btn) {
        /* 外圈:正常 UI_COLOR_DANGER,已触发 UI_COLOR_DANGER_DARK */
        uint32_t outer = triggered ? UI_COLOR_DANGER_DARK : UI_COLOR_DANGER;
        lv_obj_set_style_bg_color(guider_ui.screen_emergency_btn,
                                  lv_color_hex(outer), LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_shadow_color(guider_ui.screen_emergency_btn,
                                      lv_color_hex(UI_COLOR_SHADOW_DANGER),
                                      LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    if (guider_ui.screen_emergency_btn_inner) {
        /* 内圈:正常 UI_COLOR_DANGER_DARK,已触发更深 0x7F1D1D */
        uint32_t inner = triggered ? 0x7F1D1D : UI_COLOR_DANGER_DARK;
        lv_obj_set_style_bg_color(guider_ui.screen_emergency_btn_inner,
                                  lv_color_hex(inner), LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    if (guider_ui.screen_emergency_btn_label) {
        lv_label_set_text(guider_ui.screen_emergency_btn_label,
                          triggered ? "已触发" : "紧急\n按钮");
    }
}

static esp_err_t http_post_warning(bool value, int *out_status)
{
    if (out_status) *out_status = 0;
    if (s_http_client == NULL || s_http_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return ESP_ERR_NO_MEM;
    cJSON_AddBoolToObject(root, "warning", value);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload == NULL) return ESP_ERR_NO_MEM;

    /* 串行化 HTTP 客户端访问(多个 warning_post_task 可能并发) */
    if (xSemaphoreTake(s_http_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        free(payload);
        ESP_LOGW(TAG, "HTTP mutex timeout, skip POST");
        return ESP_ERR_TIMEOUT;
    }

    esp_http_client_set_method(s_http_client, HTTP_METHOD_POST);
    esp_http_client_set_header(s_http_client, "Project-Key",  WB_PROJECT_KEY);
    esp_http_client_set_header(s_http_client, "Content-Type", "application/json");
    esp_http_client_set_header(s_http_client, "Accept",       "*/*");
    esp_http_client_set_post_field(s_http_client, payload, (int)strlen(payload));

    esp_err_t err = esp_http_client_perform(s_http_client);
    int status = 0;
    if (err == ESP_OK) {
        status = esp_http_client_get_status_code(s_http_client);
    }
    if (out_status) *out_status = status;

    /* 关闭连接(保留客户端实例,下次 perform 会自动重连) */
    esp_http_client_close(s_http_client);

    xSemaphoreGive(s_http_mutex);
    free(payload);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "http perform failed: %s", esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "http status %d", status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* 后台 POST 任务:复制当前 s_state 上报;失败 1 次重试;最终无论成功失败都退出 */
static void warning_post_task(void *pv)
{
    bool value = false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        value = s_state;
        xSemaphoreGive(s_mutex);
    }

    /* 等联网;若 wait 超时直接退出,留待 wifi_status_cb 重试 */
    const int max_wait_ms = 3000;
    int waited = 0;
    while (!s_connected && waited < max_wait_ms) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    if (!s_connected) {
        ESP_LOGW(TAG, "no network, postpone upload of warning=%d", value);
        vTaskDelete(NULL);
        return;
    }

    int status = 0;
    esp_err_t err = http_post_warning(value, &status);
    ESP_LOGI(TAG, "POST warning=%d status=%d err=%s",
             value, status, esp_err_to_name(err));

    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(WB_RETRY_BACKOFF_MS));
        err = http_post_warning(value, &status);
        ESP_LOGI(TAG, "POST retry warning=%d status=%d err=%s",
                 value, status, esp_err_to_name(err));
    }

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (err == ESP_OK) {
            s_pending = false;
            s_post_ok_count++;
        } else {
            s_pending = true;
            s_post_err_count++;
            int64_t now = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            if (now - s_last_err_toast_ms > WB_ERR_TOAST_COOLDOWN_MS) {
                s_last_err_toast_ms = now;
                ESP_LOGW(TAG, "紧急按钮上报失败已累计 %u 次", (unsigned)s_post_err_count);
            }
        }
        xSemaphoreGive(s_mutex);
    }
    vTaskDelete(NULL);
}

/* === 公开 API === */

esp_err_t warning_button_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) return ESP_ERR_NO_MEM;
    }
    if (s_http_mutex == NULL) {
        s_http_mutex = xSemaphoreCreateMutex();
        if (s_http_mutex == NULL) return ESP_ERR_NO_MEM;
    }
    if (!CSI_CLOUD_ENABLED) return ESP_OK;
    snprintf(s_url_buffer, sizeof(s_url_buffer), "%s%s", WB_BASE_URL, WB_URL_PATH);

    /* 创建可复用的 HTTP 客户端(避免每次 POST 都 init/cleanup 产生内存碎片) */
    if (s_http_client == NULL) {
        esp_http_client_config_t config = {
            .url = s_url_buffer,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            .crt_bundle_attach = esp_crt_bundle_attach,
#endif
            .buffer_size = WB_HTTP_RECV_BUFFER,
            .timeout_ms = WB_HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .max_redirection_count = 3,
        };
        s_http_client = esp_http_client_init(&config);
        if (s_http_client == NULL) {
            ESP_LOGE(TAG, "http client init failed");
            return ESP_FAIL;
        }
    }

    s_state = false;
    s_pending = false;
    s_connected = false;
    s_post_ok_count = 0;
    s_post_err_count = 0;
    ESP_LOGI(TAG, "warning button module initialized");
    return ESP_OK;
}

void warning_button_deinit(void)
{
    s_state = false;
    s_pending = false;
    s_connected = false;
    if (s_http_client != NULL) {
        esp_http_client_cleanup(s_http_client);
        s_http_client = NULL;
    }
    if (s_http_mutex != NULL) {
        vSemaphoreDelete(s_http_mutex);
        s_http_mutex = NULL;
    }
    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
}

bool warning_button_get_state(void)
{
    bool v = false;
    if (s_mutex == NULL) return false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        v = s_state;
        xSemaphoreGive(s_mutex);
    }
    return v;
}

esp_err_t warning_button_toggle_post_async(void *btn_obj, void *btn_label)
{
    (void)btn_obj;
    (void)btn_label;
    if (s_mutex == NULL) return ESP_ERR_INVALID_STATE;

    bool new_state = false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_state = !s_state;
        s_pending = CSI_CLOUD_ENABLED;
        new_state = s_state;
        xSemaphoreGive(s_mutex);
    }

    /* 视觉反馈 — 在 LVGL 事件回调里直接调是安全的 */
    set_btn_visual(new_state);

    /* 暂停呼吸动画:按下/松开态 transform_zoom 与呼吸动画 zoom 冲突会引发
     * 频繁 invalidation + toast 阴影渲染,叠加导致 lv_mem_buf_get 分配失败崩溃。
     * 触发态保持静止,恢复态时再恢复呼吸动画 */
    if (new_state) {
        emergency_btn_pause_breathing();
    } else {
        emergency_btn_resume_breathing();
    }

    /* 用户反馈 toast */
    toast_warning_async(new_state ? "紧急按钮已触发" : "紧急按钮已恢复", 2000);

    if (!CSI_CLOUD_ENABLED) return ESP_OK;

    /* 离线状态提示:仅在离线时多弹一条,避免每次都刷 */
    if (!s_connected) {
        toast_warning_async("网络未连接, 上报将在联网后自动补传", 2000);
    }

    /* 起一个一次性后台任务跑 POST, 不阻塞 UI */
    BaseType_t ok = xTaskCreate(warning_post_task, "warn_post",
                                4096, NULL, 3, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create warn_post task failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void warning_button_on_wifi_state_change(bool connected)
{
    if (!CSI_CLOUD_ENABLED) return;
    s_connected = connected;
    if (!connected) {
        ESP_LOGI(TAG, "WiFi disconnected, warning state held (state=%d)", s_state);
        return;
    }
    /* 联网恢复:检查是否有 pending, 有则补传一次 */
    if (s_pending) {
        ESP_LOGI(TAG, "WiFi up, flushing pending warning state=%d", s_state);
        BaseType_t ok = xTaskCreate(warning_post_task, "warn_post",
                                    4096, NULL, 3, NULL);
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "flush task create failed");
        }
    }
}
