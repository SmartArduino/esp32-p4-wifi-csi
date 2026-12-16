#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "wifi_manager.h"

static const char *TAG = "wifi_manager";

#define WIFI_NVS_NS       "wifi"
#define WIFI_NVS_KEY_SSID "ssid"
#define WIFI_NVS_KEY_PASS "pass"
#define WIFI_CONNECT_TIMEOUT_MS  30000
#define WIFI_CONNECT_TASK_STACK  4096

static EventGroupHandle_t s_wifi_event_group;
static char current_ssid[32] = DEFAULT_SSID;
static char current_password[64] = DEFAULT_PASSWORD;
static bool wifi_enabled = false;
static int s_retry_num = 0;
static SemaphoreHandle_t s_semph_get_ip_addrs = NULL;
static TaskHandle_t s_connect_task_handle = NULL;

/* 状态回调(单槽) */
static wifi_status_cb_t s_status_cb = NULL;
static void *s_status_cb_user_data = NULL;

/* === 状态机变量(用于识别"用户主动断开" vs "网络被动丢失") === */
static bool s_was_connected = false;            /* 实际连接状态(供下次事件参考) */
static bool s_user_intiated_disconnect = false; /* 用户主动调用 wifi_stop_connect 时置位 */
static bool s_session_in_progress = false;      /* 是否有 start_connect 启动的会话正在进行 */
static bool s_notified_connected = false;       /* 本会话是否已向应用层发过 connected=true */

/* NVS 凭据读写 */
static void load_credentials_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(current_ssid);
        if (nvs_get_str(h, WIFI_NVS_KEY_SSID, current_ssid, &len) != ESP_OK) {
            snprintf(current_ssid, sizeof(current_ssid), "%s", DEFAULT_SSID);
        }
        len = sizeof(current_password);
        if (nvs_get_str(h, WIFI_NVS_KEY_PASS, current_password, &len) != ESP_OK) {
            snprintf(current_password, sizeof(current_password), "%s", DEFAULT_PASSWORD);
        }
        nvs_close(h);
        ESP_LOGI(TAG, "Loaded WiFi creds from NVS: SSID=%s", current_ssid);
    } else {
        snprintf(current_ssid, sizeof(current_ssid), "%s", DEFAULT_SSID);
        snprintf(current_password, sizeof(current_password), "%s", DEFAULT_PASSWORD);
    }
}

static void save_credentials_to_nvs(const char *ssid, const char *password)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, WIFI_NVS_KEY_SSID, ssid);
        nvs_set_str(h, WIFI_NVS_KEY_PASS, password);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Saved WiFi creds to NVS: SSID=%s", ssid);
    } else {
        ESP_LOGW(TAG, "Failed to open NVS for WiFi creds");
    }
}

static void notify_status(bool connected)
{
    if (s_status_cb) {
        s_status_cb(connected, s_status_cb_user_data);
    }
}

/* WiFi 事件处理
 * 关键变更:
 *  - DISCONNECTED 重试耗尽:当会话在进度中(s_session_in_progress)且非用户主动断开时,
 *    主动通知应用层(避免"已连接→掉线"无感知)
 *  - GOT_IP:通知应用层连接成功
 *  - s_was_connected 跟踪实际连接状态,用于下一次事件对比
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        /* 用户主动断开(wifi_stop_connect / wifi_reconfig):不重试、不通知,
         * 避免 esp_wifi_stop() 触发的 DISCONNECTED 被 event handler 自动重连,
         * 导致 s_session_in_progress=false 时 GOT_IP 不发通知,业务永久卡死 */
        if (s_user_intiated_disconnect) {
            ESP_LOGI(TAG, "WiFi disconnect (user-initiated), skip retry");
            s_retry_num = 0;
            xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
            return;
        }
        if (s_retry_num < WIFI_MAX_RETRY) {
            ESP_LOGI(TAG, "WiFi disconnect, retrying... (%d/%d)", s_retry_num + 1, WIFI_MAX_RETRY);
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_wifi_connect();
            s_retry_num++;
        } else {
            ESP_LOGE(TAG, "WiFi connect failed (max retries)");
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);

            /* 重试耗尽:
             *  - 会话进行中 且 非用户主动断开 → 通知应用层(被动断连 / 初始连接失败)
             *  - 会话已结束(stop_connect 清理过)或用户主动断开 → 不通知
             */
            if (s_session_in_progress && !s_user_intiated_disconnect) {
                notify_status(false);
            }
            s_was_connected = false;
            s_session_in_progress = false;
            s_notified_connected = false;   /* 重置,允许下次会话重新通知 */
        }
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        /* 关键修复:先设 s_was_connected 再 give semaphore,
         * 避免 wifi_connect_task 兜底逻辑读到 !s_was_connected 而重复通知 */
        s_was_connected = true;
        if (s_semph_get_ip_addrs != NULL) {
            xSemaphoreGive(s_semph_get_ip_addrs);
        }
        /* 连接成功:通知应用层(仅在尚未通知时)
         * s_notified_connected 去重,防止 GOT_IP + 兜底双重通知 */
        if (s_session_in_progress && !s_notified_connected) {
            s_notified_connected = true;
            notify_status(true);
        }
    }
}

esp_err_t wifi_init_sta(void)
{
    if (s_wifi_event_group != NULL) {
        return ESP_OK;  /* 已初始化 */
    }

    s_wifi_event_group = xEventGroupCreate();
    if (s_wifi_event_group == NULL) {
        ESP_LOGE(TAG, "Create event group failed");
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 5;
    cfg.dynamic_rx_buf_num = 16;
    cfg.wifi_task_core_id = 1;
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL,
                                                        &instance_got_ip));

    /* 从 NVS 读取凭据 */
    load_credentials_from_nvs();

    wifi_config_t wifi_config = {0};
    snprintf((char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", current_ssid);
    snprintf((char *)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", current_password);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "WiFi STA initialized (SSID=%s), not started", current_ssid);
    return ESP_OK;
}

/* WiFi 连接任务(非阻塞,内部等待 IP)
 * 不再调用 notify_status,通知完全由事件处理器负责(避免重复)
 */
static void wifi_connect_task(void *pv)
{
    if (s_semph_get_ip_addrs != NULL) {
        vSemaphoreDelete(s_semph_get_ip_addrs);
    }
    s_semph_get_ip_addrs = xSemaphoreCreateBinary();
    if (s_semph_get_ip_addrs == NULL) {
        ESP_LOGE(TAG, "Create semaphore failed");
        s_connect_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_retry_num = 0;
    ESP_ERROR_CHECK(esp_wifi_start());
    wifi_enabled = true;
    ESP_LOGI(TAG, "WiFi started, connecting to SSID: %s", current_ssid);

    /* 等待 IP,事件处理器负责通知 */
    if (xSemaphoreTake(s_semph_get_ip_addrs, pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS)) == pdTRUE) {
        ESP_LOGI(TAG, "WiFi connected (semaphore released by GOT_IP event)");
    } else {
        ESP_LOGE(TAG, "WiFi connect timeout (event handler should have notified)");
    }

    /* 兜底:若 WiFi 已连接但尚未通知(极端竞争场景:
     * wifi_stop_connect 的 esp_wifi_stop 触发 DISCONNECTED 后,
     * event handler 违背预期地重连成功发出 GOT_IP,但 session 尚未
     * 重新 set),此处补发一次通知。s_notified_connected 去重确保
     * GOT_IP handler 通知过就不会重复发。 */
    if ((xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT) &&
        !s_notified_connected && s_session_in_progress) {
        ESP_LOGW(TAG, "WiFi connected but not notified, notifying now (fallback)");
        s_notified_connected = true;
        notify_status(true);
    }

    vSemaphoreDelete(s_semph_get_ip_addrs);
    s_semph_get_ip_addrs = NULL;

    s_connect_task_handle = NULL;
    vTaskDelete(NULL);
}

void wifi_start_connect(void)
{
    if (s_connect_task_handle != NULL) {
        ESP_LOGW(TAG, "WiFi connect task already running");
        return;
    }
    /* 新会话开始:
     *  - 清除"用户主动断开"标志
     *  - 标记会话进行中(供事件处理器判断是否要通知)
     *  - 重置通知标志,允许本次会话的 GOT_IP 触发 notify_status(true)
     */
    s_user_intiated_disconnect = false;
    s_session_in_progress = true;
    s_notified_connected = false;
    xTaskCreate(wifi_connect_task, "wifi_connect", WIFI_CONNECT_TASK_STACK,
                NULL, 5, &s_connect_task_handle);
}

void wifi_stop_connect(void)
{
    /* 用户主动断开:
     *  - 标记主动断开(抑制事件处理器回调)
     *  - 清除会话进行中标志
     *  - 状态置为未连接(但不回调,避免与 setting 切换开关的本地提示重复)
     */
    s_user_intiated_disconnect = true;
    s_session_in_progress = false;
    s_was_connected = false;
    s_notified_connected = false;   /* 重置,允许下次会话重新通知 */

    /* 唤醒可能在等待信号量的连接任务,使其能自行清理并退出 */
    if (s_semph_get_ip_addrs != NULL) {
        xSemaphoreGive(s_semph_get_ip_addrs);
    }

    if (s_connect_task_handle != NULL) {
        /* 等待任务自行退出(最多 500ms),避免强制删除导致资源泄漏 */
        int waited = 0;
        while (s_connect_task_handle != NULL && waited < 500) {
            vTaskDelay(pdMS_TO_TICKS(20));
            waited += 20;
        }
        if (s_connect_task_handle != NULL) {
            /* 兜底:强制删除(极少数情况下任务未及时退出) */
            vTaskDelete(s_connect_task_handle);
            s_connect_task_handle = NULL;
            ESP_LOGW(TAG, "WiFi connect task force-deleted");
        }
    }

    /* 信号量应由任务自行清理,此处做兜底 */
    if (s_semph_get_ip_addrs != NULL) {
        vSemaphoreDelete(s_semph_get_ip_addrs);
        s_semph_get_ip_addrs = NULL;
    }

    esp_wifi_stop();
    wifi_enabled = false;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    ESP_LOGI(TAG, "WiFi stopped (user-initiated)");
}

void wifi_reconfig(const char *ssid, const char *password)
{
    ESP_LOGI(TAG, "Reconfig WiFi: SSID=%s", ssid);

    /* 持久化 */
    save_credentials_to_nvs(ssid, password);
    snprintf(current_ssid, sizeof(current_ssid), "%s", ssid);
    snprintf(current_password, sizeof(current_password), "%s", password);

    /* 更新配置 */
    wifi_config_t wifi_config = {0};
    snprintf((char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", ssid);
    snprintf((char *)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", password);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    /* stop 再 start(会清主动断开标志、置会话进行中) */
    wifi_stop_connect();
    vTaskDelay(pdMS_TO_TICKS(500));
    wifi_start_connect();
}

bool wifi_is_connected(void)
{
    if (!wifi_enabled || s_wifi_event_group == NULL) {
        return false;
    }
    EventBits_t bits = xEventGroupGetBits(s_wifi_event_group);
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

bool wifi_is_enabled(void)
{
    return wifi_enabled;
}

const char *wifi_get_current_ssid(void)
{
    return current_ssid;
}

const char *wifi_get_current_password(void)
{
    return current_password;
}

int wifi_get_rssi(void)
{
    if (!wifi_enabled) {
        return 0;
    }
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return 0;
}

void wifi_register_status_cb(wifi_status_cb_t cb, void *user_data)
{
    s_status_cb = cb;
    s_status_cb_user_data = user_data;
}
