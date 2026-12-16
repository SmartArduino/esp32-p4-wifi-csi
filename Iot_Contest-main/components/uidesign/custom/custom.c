/*
* Copyright 2023 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/


/*********************
 *      INCLUDES
 *********************/
#include <stdio.h>
#include <time.h>
#include <string.h>
#include "lvgl.h"
#include "custom.h"
#include "wifi_manager.h"
#include "sntp_sync.h"
#include "brightness_control.h"
#include "toast.h"
#include "screen_data.h"
#include "setting_screen_events.h"
#include "progress_indicator.h"
#include "real_time_data.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "posture_uploader.h"
#include "warning_button.h"
#include "sedentary_reminder.h"
#include "alarm_buzzer.h"
#include "fall_detection_alarm.h"
/*********************
 *      DEFINES
 *********************/
static const char *TAG = "custom";

/**********************
 *  STATIC VARIABLES
 **********************/
static TaskHandle_t s_sntp_sync_task_handle = NULL;
static lv_timer_t *s_realtime_clock_timer = NULL;
static bool s_sntp_sync_show_dialog_feedback = false;

/* 开机进度条标志:区分"开机自动联网"与"设置界面手动联网"两种场景
 * - 开机场景:WiFi 连上后进度条不立即完成,而是更新文字为"Syncing time..."
 *   等 SNTP 同步完成后再 complete(覆盖 WiFi 连接 + 时间同步两个阶段)
 * - 设置场景:WiFi 连上/失败后直接 complete(绿/红反馈) */
static bool s_boot_indicator_active = false;

/* WiFi 状态机:跟踪上一次已通知的连接状态,用于在回调中区分
 *  - "首次连接成功"(s_was_wifi_connected: false -> true)
 *  - "已连接后突然断线"(s_was_wifi_connected: true -> false)
 *  - "初始连接失败"(始终 false -> false,但本次会触发)
 */
static bool s_was_wifi_connected = false;

/* WiFi 状态回调(运行在 WiFi 任务线程,需锁保护 LVGL 操作)
 *  - connected=true  → WiFi 已连接(可能为首次或重连)
 *  - connected=false → WiFi 已断开(可能为被动断线或初始失败)
 * 根据上一次状态做不同提示:
 *  - 此前已连接 + 现断开:被动掉线,warning 提示用户
 *  - 此前未连接 + 现断开:连接失败,error 提示
 *  - 现连接:success 提示
 * 同时刷新主屏状态 + 关闭进度环 + (重连成功后)触发 SNTP 同步
 */
static void wifi_status_cb(bool connected, void *user_data)
{
    lv_ui *ui = (lv_ui *)user_data;

    /* 1. 提示文案:用差异化提示 */
    if (connected) {
        toast_success_async("WiFi 已连接", 2000);
    } else if (s_was_wifi_connected) {
        /* 被动断线 */
        toast_warning_async("WiFi 已断开,请检查网络", 3000);
    } else {
        /* 初始连接失败 */
        toast_error_async("WiFi 连接失败,请检查凭据", 3000);
    }
    s_was_wifi_connected = connected;

    /* 2. 进度环视觉反馈:
     *    - 开机场景:WiFi 连上 → 更新文字等待 SNTP;WiFi 失败 → 红色 Failed
     *    - 设置场景:WiFi 连上 → 绿色 Completed;WiFi 失败 → 红色 Failed */
    if (s_boot_indicator_active) {
        if (connected) {
            progress_indicator_set_text_async("Syncing time...");
        } else {
            progress_indicator_complete_async(false);
            s_boot_indicator_active = false;
        }
    } else {
        progress_indicator_complete_async(connected);
    }

    /* 3. 刷新主屏 WiFi 状态(线程安全,内部加锁) */
    screen_set_wifi_status(connected);

    /* 4. 刷新设置屏状态(本回调运行在 wifi_connect_task / wifi_event_handler,
     *    非 LVGL 线程,需手动加锁) */
    if (ui && ui->setting_screen && !ui->setting_screen_del) {
        esp_lv_adapter_lock(100);
        setting_screen_refresh_state(ui);
        esp_lv_adapter_unlock();
    }

    /* 5. 连接成功:自动触发 SNTP 同步 */
    if (connected) {
        start_sntp_sync();
    }

    /* 6. 仅在联网成功后才启动实时数据任务,断网立即停 */
    real_time_data_on_wifi_state_change(connected);

    /* 7. 姿态状态上报:联网后启动 3s 周期 POST 任务 */
    csi_posture_uploader_on_wifi_state_change(connected);

    /* 8. 紧急按钮补传:联网后如有 pending 状态, 自动补传一次 */
    warning_button_on_wifi_state_change(connected);
}

/**
 * 初始化自定义组件
 */
void custom_init(lv_ui *ui)
{
    /* WiFi 初始化(从 NVS 读凭据) */
    esp_err_t err = wifi_init_sta();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi init failed: %d", err);
    }
    /* 注册 WiFi 状态回调:连接成功后自动同步时间 */
    wifi_register_status_cb(wifi_status_cb, ui);

    /* SNTP 初始化(仅配置,不阻塞) */
    sntp_sync_init();

    /* 亮度管理(从 NVS 恢复) */
    brightness_control_init();

    /* 实时时钟定时器(每分钟刷新主屏时间) */
    start_realtime_clock();

    /* 若 NVS 中有保存的凭据,自动连接 WiFi(开机进度条覆盖 WiFi 连接 + 时间同步) */
    if (wifi_get_current_ssid() && wifi_get_current_ssid()[0]) {
        ESP_LOGI(TAG, "Auto-connecting WiFi: %s", wifi_get_current_ssid());
        /* 开机进度条:纯旋转 spinner,不显示百分比,覆盖 WiFi 连接 + SNTP 同步
         * 45s 超时(含 SNTP 时间),50ms 旋转间隔(360°/s 流畅转动)
         * WiFi 连上后由 wifi_status_cb 更新文字为 "Syncing time..."
         * SNTP 完成后由 sntp_sync_task_internal 调 complete_async 关闭 */
        progress_indicator_create(lv_scr_act(), "Connecting to WiFi...",
                                  NULL, 45000, 50);
        s_boot_indicator_active = true;
        wifi_start_connect();
    }

    /* 主屏 WiFi 状态初始为"未连接",状态变化时由 wifi_status_cb 自动刷新 */
    screen_set_wifi_status(false);

    /* 实时数据模块:仅分配资源(互斥锁等),真正启动 3s 刷新任务
     * 由 wifi_status_cb(connected=true)触发,WiFi 断开时自动停止 */
    real_time_data_init();

    /* 姿态状态上报模块:分配互斥锁 + 初始化 POST URL buffer
     * 联网后由 wifi_status_cb 通过 csi_posture_uploader_on_wifi_state_change
     * 拉起 3s 周期 POST 任务;若不调用 init,s_url_buffer 全 0,POST 必失败 */
    csi_posture_uploader_init();

    /* 紧急按钮双态上报模块:分配互斥锁 + 默认 state=false
     * 联网后如有 pending 状态, 由 wifi_status_cb 通过
     * warning_button_on_wifi_state_change 触发补传 */
    warning_button_init();

    /* 久坐提醒模块初始化 */
    sedentary_reminder_init();

    /* 报警蜂鸣模块:仅初始化互斥锁,codec 在首次 start 时懒加载
     * (避免与 WiFi/SNTP 启动期竞争 I2C) */
    alarm_buzzer_init();

    /* 跌倒检测弹窗警报:创建 500ms lv_timer 监测姿态结果 */
    fall_detection_alarm_init();
}

void wifi_connect(const char *ssid, const char *password)
{
    wifi_reconfig(ssid, password);
}

/* SNTP 同步任务 */
static void sntp_sync_task_internal(void *pv)
{
    ESP_LOGI(TAG, "[SNTP] start sync");
    sntp_sync_start_sync();

    if (s_sntp_sync_show_dialog_feedback) {
        if (sntp_sync_is_time_synced()) {
            toast_success_async("时间同步成功", 2000);
        } else {
            toast_error_async("时间同步失败,请检查网络", 3000);
        }
        s_sntp_sync_show_dialog_feedback = false;
    }

    /* 关键:SNTP 同步完成(成功/失败)后,立即刷新主屏时间显示
     *  - 正常情况下 realtime_clock_timer 按整分钟对齐刷新,用户从设置屏
     *    点"时间同步"后,如果刚好处在分钟中间,需要等最多 60s 主屏才更新
     *  - 此处同步成功后主动触发 update_time_display(),弹窗关闭时主屏
     *    已是最新同步的时间,符合"弹窗关闭-时间刷新"联动预期
     *  - 即使同步失败也调用一次(时间可能未改变,保证 UI 状态统一) */
    update_time_display();

    /* 开机进度条:SNTP 完成后关闭(绿色=同步成功,红色=同步失败) */
    if (s_boot_indicator_active) {
        progress_indicator_complete_async(sntp_sync_is_time_synced());
        s_boot_indicator_active = false;
    }

    /* 同步完成后刷新设置屏状态
     * 本回调运行在 FreeRTOS 任务线程(sntp_sync_task_internal),
     * 非 LVGL 线程,需手动加锁避免与 LVGL 任务竞争 */
    if (guider_ui.setting_screen && !guider_ui.setting_screen_del) {
        if (esp_lv_adapter_lock(200) == ESP_OK) {
            setting_screen_refresh_state(&guider_ui);
            esp_lv_adapter_unlock();
        } else {
            ESP_LOGW(TAG, "[SNTP] skip refresh: LVGL lock not acquired");
        }
    }

    s_sntp_sync_task_handle = NULL;
    vTaskDelete(NULL);
}

void start_sntp_sync(void)
{
    if (s_sntp_sync_task_handle == NULL) {
        xTaskCreate(sntp_sync_task_internal, "sntp_sync", 4608, NULL, 5, &s_sntp_sync_task_handle);
    }
}

void start_sntp_sync_with_dialog_feedback(void)
{
    s_sntp_sync_show_dialog_feedback = true;
    start_sntp_sync();
}

void stop_sntp_sync(void)
{
    if (s_sntp_sync_task_handle != NULL) {
        vTaskDelete(s_sntp_sync_task_handle);
        s_sntp_sync_task_handle = NULL;
        ESP_LOGI(TAG, "[SNTP] stopped");
    }
}

/**
 * 刷新主屏时间显示
 */
void update_time_display(void)
{
    char time_buf[32];
    sntp_sync_get_time_string(time_buf, sizeof(time_buf));
    /* 前缀 "时间 " */
    char display[40];
    snprintf(display, sizeof(display), "时间 %s", time_buf);
    screen_set_time(display);
}

/**
 * 实时时钟定时器回调:每分钟对齐刷新
 */
static void realtime_clock_timer_cb(lv_timer_t *timer)
{
    update_time_display();

    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    /* 下次刷新对齐到整分钟边界 */
    uint32_t delay_ms = (60 - timeinfo.tm_sec) * 1000;
    lv_timer_set_period(timer, delay_ms);
}

void start_realtime_clock(void)
{
    if (s_realtime_clock_timer == NULL) {
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);

        uint32_t delay_ms = (60 - timeinfo.tm_sec) * 1000;
        s_realtime_clock_timer = lv_timer_create(realtime_clock_timer_cb, delay_ms, NULL);
        ESP_LOGI(TAG, "[Clock] realtime timer started, first update in %ums", delay_ms);

        /* 立即刷新一次 */
        update_time_display();
    }
}

void stop_realtime_clock(void)
{
    if (s_realtime_clock_timer != NULL) {
        lv_timer_del(s_realtime_clock_timer);
        s_realtime_clock_timer = NULL;
        ESP_LOGI(TAG, "[Clock] realtime timer stopped");
    }
}
