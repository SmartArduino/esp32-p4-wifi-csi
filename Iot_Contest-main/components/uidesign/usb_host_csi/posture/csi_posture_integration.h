/**
 * @file csi_posture_integration.h
 * @brief 在 USB Host 例程里桥接 csi_posture_detect 组件的胶水层。
 *
 * 设计要点:
 *  - 与 csi_posture_detect 组件解耦:本模块只做"协议 → 板级帧 → 推理调用 → 日志"，
 *    推理本身的窗口管理 / 模型加载都委托给组件;
 *  - 与 csi_push_record_t 对齐:组件接受 int8 板级帧, USB bridge 解码得到的是
 *    uint8 字节流, 本模块负责类型转换;
 *  - 提供轻量级 result 回调, 让上层 (本例程的 scb_handle_event_csi) 直接
 *    把 4 类结果打到串口, 不再依赖外部状态查询。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_posture_detect.h"
#include "csi_push_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化集成层:加载 csi_posture_detect 模型 + 分配状态。
 *
 * 多次调用幂等。返回 ESP_OK 表示 csi_posture_detect 也已就绪。
 */
esp_err_t csi_posture_integration_init(void);

/**
 * @brief 反初始化集成层。
 */
void csi_posture_integration_deinit(void);

/**
 * @brief 是否就绪(模型已加载 + 状态已分配)。
 */
bool csi_posture_integration_is_ready(void);

/**
 * @brief 喂入 1 个来自 USB 的 CSI 帧。
 *
 * 内部做 4 板齐一次的状态跟踪;当一帧 4 板齐了,自动触发一次推理,
 * 并把结果格式化输出到默认串口。同一 slot 短时间内重复递交不会重置 mask。
 *
 * @return
 *      - ESP_OK: 帧已接受
 *      - ESP_ERR_INVALID_STATE: 组件未就绪
 *      - ESP_ERR_INVALID_ARG: csi_data 空 / csi_len 越界
 */
esp_err_t csi_posture_integration_submit(const csi_push_record_t *rec);

/**
 * @brief 拉取最近一次推理结果。
 *
 * 即使本次没有新推理, 也会返回上次的结果, 但 has_new 标志会指出是否新结果。
 */
bool csi_posture_integration_get_last(csi_posture_result_t *out_result,
                                      bool *has_new);

/**
 * @brief 强制把内部结果清空(用于"恢复 empty"等场景)。
 *
 * 调用后下一次 csi_posture_integration_get_last 返回的 has_new 为 true,
 * 内部 last_result 恢复为 label=-1 / "unknown" / probs 全 0。
 */
void csi_posture_integration_reset_result(void);

/**
 * @brief 直接设置最近一次结果(供 uploader 在上报前手动塞入默认状态)。
 */
void csi_posture_integration_set_last(const csi_posture_result_t *result);

#ifdef __cplusplus
}
#endif
