#ifndef REAL_TIME_DATA_H
#define REAL_TIME_DATA_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

/* 实时数据键名(对应云端 device shadow attributes 的 keys 参数) */
typedef enum {
    RT_DATA_TEMPERATURE = 0,
    RT_DATA_HUMIDITY,
    RT_DATA_WATER_LEVEL,
    RT_DATA_MQ2_PPM,
    RT_DATA_TYPE_MAX
} rt_data_type_t;

/* 单项数据快照 */
typedef struct {
    float    temperature;   /* 温度(℃) */
    float    humidity;      /* 湿度(%) */
    /* 水位/烟雾改为 float 以保留小数点后精度(云端返回 18.2 / 6.77 等) */
    float    water_level;   /* 水位(cm,保留 2 位小数) */
    float    mq2_ppm;       /* 烟雾浓度(MQ2,ppm,保留 2 位小数) */
    uint32_t last_update_ms;/* 最近一次任一字段成功刷新时刻 */
    bool     has_temperature;
    bool     has_humidity;
    bool     has_water_level;
    bool     has_mq2_ppm;
} rt_data_snapshot_t;

/* 初始化(创建互斥锁、HTTP 客户端等资源)
 *  - 通常在 app_main 启动后、WiFi 连接前调用
 *  - 重复调用安全,内部幂等
 * @return ESP_OK 成功
 */
esp_err_t real_time_data_init(void);

/* 启动 3 秒定时刷新任务
 *  - 内部检测 WiFi 状态:未连接时静默等待
 *  - 数据更新通过 screen_data 接口安全地写入 UI
 *  - 错误通过 toast 提示,且做了 10s 内的去抖动
 * @return ESP_OK 任务创建成功
 */
esp_err_t real_time_data_start(void);

/* 停止定时刷新任务 */
void real_time_data_stop(void);

/* 反初始化(停止任务并释放 HTTP 客户端等资源) */
void real_time_data_deinit(void);

/* 通知模块"主屏是否处于活动状态"
 *  - true:  主屏可见,继续按 RT_REFRESH_INTERVAL_MS 节拍拉取
 *  - false: 设置屏或其他界面可见,跳过本轮拉取(任务仍运行,不释放 HTTP)
 *  - 默认值 true(未显式调用前认为可见,确保冷启动首屏能拉到数据)
 *  - 由 setup_scr_handle_screen / setup_scr_setting_screen 在加载时调用
 */
void real_time_data_set_main_screen_active(bool active);

/* WiFi 状态变化钩子(由 wifi_status_cb 调用,实现"仅联网时获取")
 *  - connected=true:  若任务未运行,启动 3s 定时刷新
 *  - connected=false: 停止任务,释放 CPU
 *  - 幂等:多次同状态调用安全
 */
void real_time_data_on_wifi_state_change(bool connected);

/* 同步获取指定类型数据(阻塞)
 *  - 用于初始化时立刻拉一次,或外部主动触发
 *  - 成功后自动调用 screen_data_* 刷新 UI
 * @param type 数据类型
 * @return true 成功,false 失败
 */
bool real_time_data_fetch_one(rt_data_type_t type);

/* 获取当前快照(线程安全) */
const rt_data_snapshot_t *real_time_data_get_snapshot(void);

#ifdef __cplusplus
}
#endif

#endif /* REAL_TIME_DATA_H */
