#pragma once

#include <stdint.h>

/**
 * @brief 发送端 Wi-Fi 频段配置。
 *
 * 当前工程主要支持 ESP32-C5 单频工作，因此这里只允许在 2.4 GHz
 * 与 5 GHz 之间二选一，避免运行时再处理双频自动切换带来的不确定性。
 */
#define CSI_SEND_WIFI_BAND_2G               0
#define CSI_SEND_WIFI_BAND_5G               1

/**
 * @brief 发送端 Wi-Fi 带宽配置。
 *
 * 若开启 11AX，ESP-IDF 仅允许使用 HT20，因此 `CSI_SEND_WIFI_BANDWIDTH`
 * 设为 `CSI_SEND_WIFI_BANDWIDTH_HT40` 时，必须同时关闭 11AX。
 */
#define CSI_SEND_WIFI_BANDWIDTH_HT20        20
#define CSI_SEND_WIFI_BANDWIDTH_HT40        40

/**
 * @brief 发送端静态配置区。
 *
 * 修改这里的宏后重新编译即可切换工作参数，无需进入 menuconfig。
 * 为了降低 CSI 对比时的变量数量，默认仍保持固定信道、固定速率与固定 MAC。
 *
 * `CSI_SEND_WIFI_CHANNEL` 需要与频段对应：
 * - 2.4 GHz: 常用范围为 1-14
 * - 5 GHz: 常用范围通常从 36 开始
 */
#define CSI_SEND_WIFI_CHANNEL               36
#define CSI_SEND_WIFI_BAND                  CSI_SEND_WIFI_BAND_5G
#define CSI_SEND_WIFI_ENABLE_11AX           0
#define CSI_SEND_WIFI_BANDWIDTH             CSI_SEND_WIFI_BANDWIDTH_HT20

#define CSI_SEND_FREQUENCY_HZ               10

static const uint8_t CSI_SEND_DEVICE_MAC[6] = {0x1a, 0x00, 0x00, 0x00, 0x00, 0x00};
