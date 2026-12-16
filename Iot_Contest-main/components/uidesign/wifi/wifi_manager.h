#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* WiFi 默认凭据(当 NVS 无记录时回退使用) */
#define DEFAULT_SSID           ""
#define DEFAULT_PASSWORD       ""

/* 事件组标志位 */
#define WIFI_CONNECTED_BIT     BIT0
#define WIFI_FAIL_BIT          BIT1
#define WIFI_SCANNING_BIT      BIT2

/* WiFi连接重试配置 */
#define WIFI_MAX_RETRY         3

/* WiFi 连接状态回调(单槽)
 * connected=true 表示连接成功(已获取 IP)
 * connected=false 表示连接失败或断开
 */
typedef void (*wifi_status_cb_t)(bool connected, void *user_data);

/**
 * @brief 初始化 WiFi STA 模式
 *        仅初始化 netif/event/wifi_config,不调用 esp_wifi_start。
 *        SSID/密码从 NVS 读取(若无则用 DEFAULT_*)。
 * @return ESP_OK 成功
 */
esp_err_t wifi_init_sta(void);

/**
 * @brief 启动 WiFi 连接(非阻塞,内部创建任务)
 *        调用者立即返回,连接结果通过 wifi_status_cb 回调上报。
 */
void wifi_start_connect(void);

/**
 * @brief 停止 WiFi 连接
 */
void wifi_stop_connect(void);

/**
 * @brief 重新配置 WiFi 凭据并连接(写入 NVS,stop 再 start)
 * @param ssid WiFi 名称
 * @param password WiFi 密码
 */
void wifi_reconfig(const char *ssid, const char *password);

/**
 * @brief 获取 WiFi 连接状态
 */
bool wifi_is_connected(void);

/**
 * @brief 获取 WiFi 启用状态
 */
bool wifi_is_enabled(void);

/**
 * @brief 获取当前 SSID
 */
const char *wifi_get_current_ssid(void);

/**
 * @brief 获取当前已保存的密码(明文,仅供设置屏回显使用)
 *        不要在网络传输或日志中打印本函数返回值
 */
const char *wifi_get_current_password(void);

/**
 * @brief 获取当前信号强度 (dBm),失败返回 0
 */
int wifi_get_rssi(void);

/**
 * @brief 注册连接状态回调(单槽,后注册覆盖前者)
 */
void wifi_register_status_cb(wifi_status_cb_t cb, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_MANAGER_H */
