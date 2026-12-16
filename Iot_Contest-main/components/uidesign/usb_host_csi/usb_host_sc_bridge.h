/*
 * USB Host SC bridge 公开 API。
 *
 * 使用方式(参考 main/usb_host/README.md):
 *   // 在 main.cpp 或其他 app 入口
 *   usb_host_sc_bridge_init();
 *   // 之后 USB Host 自动运行, CSI 帧 / RESPONSE / STATUS_PUSH / LOG 全部由本模块打印到默认串口。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 安装 USB Host + CDC-ACM 驱动, 启动 S3 CDC 设备的自动打开/重连, 启动 parser task。
 *
 *        整个调用一次性完成所有初始化; 失败时内部资源会尽量回滚。
 *
 * @return ESP_OK 成功; 其他表示 USB Host lib、CDC-ACM 驱动或 Kconfig 校验失败。
 */
esp_err_t usb_host_sc_bridge_init(void);

/**
 * @brief 关闭当前 CDC 设备, 停止 parser, 卸载 CDC-ACM 驱动和 USB Host 库。
 *        多次重复调用安全。
 */
void usb_host_sc_bridge_deinit(void);

#ifdef __cplusplus
}
#endif
