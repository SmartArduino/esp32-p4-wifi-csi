#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_spi_protocol.h"

#define CSI_PUSH_EVENT_CODE 0x82U

/* Event payload: legacy 17-byte header + csi_len CSI bytes + 6 source_mac bytes.
 * source_mac comes from this frame's SPI header, never from host configuration. */

/**
 * @brief 初始化 USB 推流子系统。
 *
 * 负责创建推流队列与推流任务占位资源,但不启动任务。必须在协议服务
 * `host_protocol_service_start` 之前调用,否则推流任务无法发送事件。
 */
esp_err_t csi_push_init(void);

/**
 * @brief 启动推流任务。
 *
 * 重复调用幂等。任务启动后会从推流队列消费 CSI 帧并以二进制事件形式
 * 通过当前控制面链路推送给上位机。
 */
esp_err_t csi_push_start(void);

/**
 * @brief 停止推流任务。
 *
 * 重复调用幂等。停止后队列中尚未发出的帧会被丢弃,确保协议服务能
 * 继续处理其它请求。
 */
void csi_push_stop(void);

/**
 * @brief 查询推流任务是否处于运行态。
 */
bool csi_push_is_active(void);

/**
 * @brief 把一帧 CSI 数据按当前开关状态决定是否入队推流。
 *
 * 无论 USB 推流开关是否开启,该接口都不会阻塞;开关关闭时直接丢弃,
 * 避免对采集主路径产生任何影响。开关开启但队列满时会按节流告警一次
 * 后丢弃。
 *
 * @param[in] slot_id C5 槽位号
 * @param[in] frame_header 解析后的 CSI 帧头
 * @param[in] csi_data 帧体 CSI 数据
 * @param[in] csi_data_len CSI 字节数
 */
void csi_push_try_enqueue(uint8_t slot_id,
                          const csi_spi_frame_hdr_t *frame_header,
                          const uint8_t *csi_data,
                          size_t csi_data_len);
