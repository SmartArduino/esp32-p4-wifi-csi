#pragma once

#include <stdint.h>

#include "driver/gpio.h"
#include "driver/spi_common.h"

/**
 * @brief 历史兼容保留的数据来源开关。
 *
 * 当前 C5 上电后统一进入 `WAIT_CONFIG`，由 S3 下发 Receiver 运行期配置
 * 后再启动 Wi-Fi/CSI；该宏不再作为启动路径选择依据。后续若重新接入
 * 假数据源，也应通过 S3 下发配置统一控制。
 */
#define C5_RECEIVER_USE_FAKE_CSI_DATA    0

/**
 * @brief Receiver 配置下发前的默认来源过滤 MAC。
 *
 * 运行期正式使用的来源过滤 MAC 由 S3 的 `receiver_config.source_mac`
 * 下发并覆盖该默认值。
 */
#define C5_RECEIVER_SOURCE_FILTER_MAC    {0x1a, 0x00, 0x00, 0x00, 0x00, 0x00}

/**
 * @brief C5 侧 Wi-Fi STA 本机 MAC 的来源模式。
 *
 * - `C5_RECEIVER_SELF_MAC_MODE_UNIQUE`: 使用芯片默认唯一 MAC，不手动覆写
 * - `C5_RECEIVER_SELF_MAC_MODE_CONFIGURED`: 使用下方板级配置的固定 MAC
 *
 * 推荐默认使用 `UNIQUE`，这样每块板都能天然获得唯一身份；只有在
 * 需要固定成特定地址参与联调时，才切到 `CONFIGURED`。
 */
#define C5_RECEIVER_SELF_MAC_MODE_UNIQUE     0U
#define C5_RECEIVER_SELF_MAC_MODE_CONFIGURED 1U
#define C5_RECEIVER_SELF_MAC_MODE            C5_RECEIVER_SELF_MAC_MODE_UNIQUE

/**
 * @brief 当 `C5_RECEIVER_SELF_MAC_MODE` 选择 `CONFIGURED` 时使用的固定 MAC。
 *
 * 若同时部署多块 C5，使用该模式时需要保证每块板的该地址不同。
 */
#define C5_RECEIVER_CONFIGURED_SELF_MAC      {0x1a, 0x00, 0x00, 0x00, 0x10, 0x01}

#if (C5_RECEIVER_SELF_MAC_MODE != C5_RECEIVER_SELF_MAC_MODE_UNIQUE) \
        && (C5_RECEIVER_SELF_MAC_MODE != C5_RECEIVER_SELF_MAC_MODE_CONFIGURED)
#error "C5_RECEIVER_SELF_MAC_MODE must be UNIQUE or CONFIGURED"
#endif

#define C5_SPI_HOST                      SPI2_HOST
#define C5_SPI_MISO_IO                   GPIO_NUM_2
#define C5_SPI_HD_IO                     GPIO_NUM_4
#define C5_SPI_WP_IO                     GPIO_NUM_5
#define C5_SPI_SCLK_IO                   GPIO_NUM_6
#define C5_SPI_MOSI_IO                   GPIO_NUM_7
#define C5_SPI_CS_IO                     GPIO_NUM_10
#define C5_SPI_SLAVE_TASK_PRIORITY       10U

/**
 * @brief Receiver 后台重配置的启动保护时间。
 *
 * `APPLY_RECEIVER_CONFIG` 的 SPI 响应需要先经由第二阶段 dummy 事务被 S3
 * 取走。后台任务收到通知后短暂等待，可以让 `spi_link` 从机任务完成
 * 响应相位并重新挂起下一笔命令事务，降低 Wi-Fi 重建期间 S3 读到全 0
 * 占位响应的概率。
 */
#define C5_RECEIVER_APPLY_START_DELAY_MS 20U

/**
 * @brief C5 端 SPI 帧队列深度。
 *
 * 该队列用于吸收 Wi-Fi/CSI 产生速率与 S3 轮询速率之间的短时抖动。
 * 队列槽位会在初始化阶段优先放入 PSRAM；若外部 RAM 申请失败，
 * 代码会记录告警并退回内部 RAM，避免启动阶段直接失效。
 */
#define C5_FRAME_STORE_QUEUE_DEPTH       64U

#if (C5_FRAME_STORE_QUEUE_DEPTH == 0U) || (C5_FRAME_STORE_QUEUE_DEPTH > UINT8_MAX)
#error "C5_FRAME_STORE_QUEUE_DEPTH must be in range 1..255"
#endif

#define C5_STATUS_LED_IO                 GPIO_NUM_25
#define C5_STATUS_LED_ON_LEVEL           0
#define C5_STATUS_LED_BLINK_HZ           5U
#define C5_STATUS_LED_TASK_PERIOD_MS     (1000U / (C5_STATUS_LED_BLINK_HZ * 2U))

#define C5_FAKE_CSI_PERIOD_MS            50U
#define C5_FAKE_CSI_DATA_LEN             128U
#define C5_FAKE_CSI_FILL_VALUE           0
#define C5_FAKE_CSI_LOG_ENABLE           0

/**
 * @brief 是否打印每一帧真实 CSI 的详细日志。
 *
 * 在 S3/C5 联调阶段，逐帧 `ESP_LOGI` 会显著增加 Wi-Fi 回调路径开销，
 * 容易放大 SPI slave 响应准备的调度抖动。默认关闭，必要时再临时打开。
 */
#define C5_REAL_CSI_LOG_ENABLE           0
