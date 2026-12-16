#include "setting_screen_events.h"
#include "gui_guider.h"
#include "lvgl.h"
#include "ui_theme.h"
#include <stdio.h>
#include <string.h>
#include "wifi_manager.h"
#include "sntp_sync.h"
#include "brightness_control.h"
#include "toast.h"
#include "screen_data.h"
#include "progress_indicator.h"
#include "confirm_dialog.h"
#include "custom.h"
#include "real_time_data.h"
#include "posture_uploader.h"
#include "nvs_flash.h"
#include "esp_system.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sedentary_reminder.h"

/* 全局键盘事件回调(在 widgets_init.c 定义) */
extern void ta_event_cb(lv_event_t *e);

/* 静态变量:用于去抖 / 时间戳记录 */
static int64_t s_last_sync_toast_ms = 0;
#define SYNC_TOAST_COOLDOWN_MS 2000

static int64_t s_last_wifi_switch_click_ms = 0;
#define WIFI_SWITCH_REFRESH_GRACE_MS 10000  /* 10s 内以用户意愿为准 */

/* 返回主屏 — pressed 态由 ui_apply_btn_style 处理(变深+缩放),无需手动改 opa */
static void setting_back_btn_handler(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
    case LV_EVENT_RELEASED:
    {
        /* 隐藏全局键盘(在 lv_layer_top 上) */
        if (guider_ui.g_kb_top_layer) {
            lv_obj_add_flag(guider_ui.g_kb_top_layer, LV_OBJ_FLAG_HIDDEN);
        }

        /* 返回主屏 → 恢复环境数据拉取(不依赖 setup_scr_handle_screen 是否被调用) */
        real_time_data_set_main_screen_active(true);

        /* 设置屏→主屏:MOVE_RIGHT(新屏从左滑入,返回感),300ms 平滑过渡
         * - auto_del=true 动画结束自动删旧屏对象,与 setting_screen_del 标志位逻辑兼容
         * - 返回主屏后下方重置 setting_screen_del=true,确保下次进入设置屏能重新 setup */
        ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, &guider_ui.setting_screen_del,
                              setup_scr_handle_screen, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 300, 200, true, false);
        /* 返回主屏后,重置 setting_screen_del 为 true,
         * 确保下次进入设置屏时能重新 setup(重建控件),
         * 同时让 custom.c 中的 !setting_screen_del 检查正确判断设置屏已退出 */
        guider_ui.setting_screen_del = true;
        break;
    }
    default:
        break;
    }
}

/* 联网进度条(英文提示) */
static void setting_wifi_sw_handler(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);

    /* 记录本次点击时间,让 setting_screen_refresh_state 在
     * WIFI_SWITCH_REFRESH_GRACE_MS 内不要把开关拨回 OFF(避免 connecting
     * 阶段 wifi 状态还没建立就被错判为"已掉线") */
    s_last_wifi_switch_click_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    if (on) {
        const char *ssid = lv_textarea_get_text(guider_ui.setting_screen_ssid_ta);
        const char *pwd = lv_textarea_get_text(guider_ui.setting_screen_pwd_ta);
        if (!ssid || ssid[0] == '\0') {
            toast_warning("Please enter SSID", 2000);
            lv_obj_clear_state(sw, LV_STATE_CHECKED);
            return;
        }
        if (!pwd || pwd[0] == '\0') {
            toast_warning("Please enter password", 2000);
            lv_obj_clear_state(sw, LV_STATE_CHECKED);
            return;
        }
        /* 切换键盘为数字模式(密码通常是字母数字) */
        if (guider_ui.g_kb_top_layer) {
            lv_keyboard_set_mode(guider_ui.g_kb_top_layer, LV_KEYBOARD_MODE_TEXT_LOWER);
        }
        lv_label_set_text(guider_ui.setting_screen_wifi_status, "Connecting...");
        lv_obj_set_style_text_color(guider_ui.setting_screen_wifi_status, lv_color_hex(UI_COLOR_WARNING), LV_PART_MAIN | LV_STATE_DEFAULT);
        /* 显示旋转进度环(spinner,无百分比),50ms 间隔流畅旋转,30s 兜底超时 */
        progress_indicator_show_async("Connecting to WiFi...", NULL, 30000, 50);
        wifi_reconfig(ssid, pwd);
        /* 原此处曾"预启动" SNTP/实时数据/姿态上报任务(双保险),
         * 但 wifi_reconfig 内部是异步连接,实际 GOT_IP 尚未到达,
         * 过早调用 on_wifi_state_change(true) 会导致业务任务在无网络状态下
         * 空转,并产生 "Skip SNTP: WiFi not connected" 等误导日志。
         * 现改为完全依赖 wifi_status_cb(由 GOT_IP 事件触发)统一点启动,
         * 确保业务只在 WiFi 真正拿到 IP 后才运行。 */
    } else {
        progress_indicator_hide_async();
        wifi_stop_connect();
        lv_label_set_text(guider_ui.setting_screen_wifi_status, "Disconnected");
        lv_obj_set_style_text_color(guider_ui.setting_screen_wifi_status, lv_color_hex(UI_COLOR_ERROR), LV_PART_MAIN | LV_STATE_DEFAULT);
        toast_info("WiFi disconnected", 1500);
        /* 主动断开时,主屏 WiFi 状态需要手动刷新(回调被抑制,避免与 setting 提示重复) */
        screen_set_wifi_status(false);
    }
}

/* 亮度滑块 */
static void setting_brightness_slider_handler(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int val = lv_slider_get_value(slider);
    brightness_control_set(val);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", val);
    lv_label_set_text(guider_ui.setting_screen_brightness_label, buf);
}

/* 时间同步按钮 — 仅响应 LV_EVENT_CLICKED,避免 LV_EVENT_ALL
 * 触发 PRESSED/RELEASED/FOCUSED 等多次回调造成 toast 刷屏;
 * 同时加 2s 冷却,防止用户连续点按造成 toast 反复弹 */
static void setting_sync_btn_handler(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;

    int64_t now_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now_ms - s_last_sync_toast_ms < SYNC_TOAST_COOLDOWN_MS) {
        return;
    }
    s_last_sync_toast_ms = now_ms;

    if (!wifi_is_connected()) {
        toast_warning("Please connect to WiFi first", 2000);
        return;
    }
    toast_info("Synchronizing time...", 1500);
    start_sntp_sync_with_dialog_feedback();
}

/* 恢复出厂:确认回调 — 擦除 NVS 并重启 */
static void factory_confirm_cb(void *user_data)
{
    (void)user_data;
    ESP_LOGI("setting", "Factory reset confirmed: erasing NVS and rebooting");
    nvs_flash_erase();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

/* 恢复出厂:取消回调 */
static void factory_cancel_cb(void *user_data)
{
    (void)user_data;
    toast_info("Factory reset canceled", 1500);
}

/* 恢复出厂按钮 */
static void setting_factory_btn_handler(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    /* 注意:中文文本 "吗"、"自"、"。" 三个字符的 glyph 必须
     * 存在于 guidr_fonts 的 12/16/24 三种字号的 .c 文件中,
     * 否则会显示为空白。已在 glyphs.txt 与字体生成流程中补全。 */
    confirm_dialog_show("恢复出厂设置",
                        "确认清除已保存的 WiFi 凭据与亮度设置吗?\n设备将自动重启。",
                        "确认恢复", "取消",
                        factory_confirm_cb, factory_cancel_cb,
                        NULL);
}

/* 久坐提醒开关 */
static void setting_sedentary_sw_handler(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    sedentary_reminder_set_enabled(on);
    if (on) {
        toast_success("久坐提醒已开启", 1500);
    } else {
        toast_info("久坐提醒已关闭", 1500);
    }
}

/* 久坐时长显示格式化(与 sedentary_reminder.c 中 format_threshold_display 一致):
 *  - < 60s:  "Xs"
 *  - 整分钟:  "X分钟"
 *  - 否则:    "X分Ys"
 */
static void format_sedentary_threshold(int seconds, char *buf, size_t buf_size)
{
    if (seconds < 60) {
        snprintf(buf, buf_size, "%ds", seconds);
    } else if (seconds % 60 == 0) {
        snprintf(buf, buf_size, "%d分钟", seconds / 60);
    } else {
        snprintf(buf, buf_size, "%d分%ds", seconds / 60, seconds % 60);
    }
}

/* 久坐提醒滑块 */
static void setting_sedentary_slider_handler(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    if (sedentary_reminder_is_enabled()) {
        toast_warning("请先关闭提醒后再设置时长", 2000);
        lv_slider_set_value(slider, sedentary_reminder_get_threshold(), LV_ANIM_OFF);
        return;
    }

    int val = lv_slider_get_value(slider);
    sedentary_reminder_set_threshold(val);  /* 内部 clamp [15, 3600] */
    char buf[16];
    format_sedentary_threshold(sedentary_reminder_get_threshold(), buf, sizeof(buf));
    lv_label_set_text(guider_ui.setting_screen_sedentary_label, buf);
}

/* 同步设置屏的 WiFi / SNTP 状态显示
 * - 可能在 LVGL 任务线程外被调用(wifi_status_cb/sntp_sync_task_internal),
 *   内部用 esp_lv_adapter_lock 保护;但函数本体是 void,无返回值
 *
 * 关键点:WiFi 开关状态必须与实际连接状态保持一致:
 *  - 开机后第一次进入设置屏:若已联网,开关要"亮起来"
 *  - 联网成功回调:即便用户没在操作,开关也要置 ON
 *  - 突然掉线(被动断开):开关要自动置 OFF
 *  - 主动断开(用户在开关上点 OFF):handler 内部已经手动置 OFF,
 *    这里再设一次是幂等的(无视觉跳动)
 *  - 用 lv_obj_add_state / clear_state 程序化改状态,不会触发
 *    LV_EVENT_VALUE_CHANGED,因此不会回灌到 setting_wifi_sw_handler
 *  - 用户刚点过开关的 10s 内,以开关当前状态为准,避免 wifi_reconfig
 *    期间 500ms 延迟 + 重新连上的几百毫秒内 refresh 把开关拨回去造成闪
 */
void setting_screen_refresh_state(lv_ui *ui)
{
    if (!ui || !ui->setting_screen) {
        return;
    }

    bool wifi_connected = wifi_is_connected();

    /* WiFi 状态文本 + 颜色 */
    if (ui->setting_screen_wifi_status) {
        if (wifi_connected) {
            lv_label_set_text(ui->setting_screen_wifi_status, "Connected");
            lv_obj_set_style_text_color(ui->setting_screen_wifi_status,
                                        lv_color_hex(UI_COLOR_SUCCESS), LV_PART_MAIN | LV_STATE_DEFAULT);
        } else {
            lv_label_set_text(ui->setting_screen_wifi_status, "Disconnected");
            lv_obj_set_style_text_color(ui->setting_screen_wifi_status,
                                        lv_color_hex(UI_COLOR_ERROR), LV_PART_MAIN | LV_STATE_DEFAULT);
        }
    }

    /* WiFi 开关 — 跟随实际连接状态(防止"开关亮着但实际已掉线"的不一致) */
    if (ui->setting_screen_wifi_sw) {
        int64_t now_ms = (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        bool sw_checked = lv_obj_has_state(ui->setting_screen_wifi_sw, LV_STATE_CHECKED);
        bool recently_clicked = (now_ms - s_last_wifi_switch_click_ms) < WIFI_SWITCH_REFRESH_GRACE_MS;

        if (recently_clicked) {
            /* 用户刚点过开关,正在 connecting:不主动拨动,
             * 等 GOT_IP / 失败回调自然把状态带回来 */
        } else if (wifi_connected && !sw_checked) {
            /* 程序化设 ON,不会触发 LV_EVENT_VALUE_CHANGED → 不会回灌到 handler */
            lv_obj_add_state(ui->setting_screen_wifi_sw, LV_STATE_CHECKED);
        } else if (!wifi_connected && sw_checked) {
            /* 突发掉线或失败:把开关置回 OFF */
            lv_obj_clear_state(ui->setting_screen_wifi_sw, LV_STATE_CHECKED);
        }
    }

    /* SNTP 时间同步状态 */
    if (ui->setting_screen_time_status) {
        if (sntp_sync_is_time_synced()) {
            lv_label_set_text(ui->setting_screen_time_status, "Synced");
            lv_obj_set_style_text_color(ui->setting_screen_time_status,
                                        lv_color_hex(UI_COLOR_SUCCESS), LV_PART_MAIN | LV_STATE_DEFAULT);
        } else {
            lv_label_set_text(ui->setting_screen_time_status, "Not synced");
            lv_obj_set_style_text_color(ui->setting_screen_time_status,
                                        lv_color_hex(UI_COLOR_ERROR), LV_PART_MAIN | LV_STATE_DEFAULT);
        }
    }

    /* 亮度滑块同步 NVS 中的值 */
    if (ui->setting_screen_brightness_slider) {
        lv_slider_set_value(ui->setting_screen_brightness_slider,
                            brightness_control_get(), LV_ANIM_OFF);
    }
    if (ui->setting_screen_brightness_label) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", brightness_control_get());
        lv_label_set_text(ui->setting_screen_brightness_label, buf);
    }

    /* 久坐提醒状态同步 */
    if (ui->setting_screen_sedentary_sw) {
        if (sedentary_reminder_is_enabled()) {
            lv_obj_add_state(ui->setting_screen_sedentary_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(ui->setting_screen_sedentary_sw, LV_STATE_CHECKED);
        }
    }
    if (ui->setting_screen_sedentary_slider) {
        lv_slider_set_value(ui->setting_screen_sedentary_slider,
                            sedentary_reminder_get_threshold(), LV_ANIM_OFF);
    }
    if (ui->setting_screen_sedentary_label) {
        char buf[16];
        format_sedentary_threshold(sedentary_reminder_get_threshold(), buf, sizeof(buf));
        lv_label_set_text(ui->setting_screen_sedentary_label, buf);
    }
}

void events_init_setting_screen(lv_ui *ui)
{
    lv_obj_add_event_cb(ui->setting_screen_back_btn, setting_back_btn_handler, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(ui->setting_screen_wifi_sw, setting_wifi_sw_handler, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(ui->setting_screen_brightness_slider, setting_brightness_slider_handler, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(ui->setting_screen_sync_btn, setting_sync_btn_handler, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(ui->setting_screen_factory_btn, setting_factory_btn_handler, LV_EVENT_ALL, NULL);
    
    lv_obj_add_event_cb(ui->setting_screen_sedentary_sw, setting_sedentary_sw_handler, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(ui->setting_screen_sedentary_slider, setting_sedentary_slider_handler, LV_EVENT_VALUE_CHANGED, NULL);

    /* 全局键盘关联:通过 ta_event_cb 把 textarea 聚焦事件和全局键盘绑定,
     * 弹出/隐藏由 widgets_init.c 的 ta_event_cb 统一处理。
     * user_data 传入键盘指针,ta_event_cb 内部用 lv_obj_get_user_data(e) 取回 */
    if (ui->g_kb_top_layer) {
        lv_obj_add_event_cb(ui->setting_screen_ssid_ta, ta_event_cb, LV_EVENT_ALL, ui->g_kb_top_layer);
        lv_obj_add_event_cb(ui->setting_screen_pwd_ta,  ta_event_cb, LV_EVENT_ALL, ui->g_kb_top_layer);
    }
}