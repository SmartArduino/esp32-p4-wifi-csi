/*
 * CSI 事件队列（生产者-消费者模型）。
 *
 * 背景:
 *   - parser_task 跑在 USB Host lib 任务上下文, 它的首要职责是"快速把
 *     ring buffer 的数据消费掉", 避免 USB 接收端缓冲堆积。
 *   - 旧版本 parser_task 直接 printf + fflush, 一次完整 CSI payload 打印
 *     约 500+ 字符, fflush 阻塞会拉低 parser_task 消费速度, 进而导致
 *     ring buffer 溢出 (s_rx_drop_count 上涨)。
 *   - 改造: parser_task 只做"解析 + 写入 csi_event_queue" (拷贝 payload,
 *     几乎不阻塞), 真正耗时的打印/识别/转发由独立 dispatcher_task 负责。
 *
 * 队列设计:
 *   - FreeRTOS xQueue, 长度 32, 队列元素是 csi_event_t * (producer 分配的指针)。
 *   - 深度选 32: 4 板 * 5-6 帧 burst ≈ 24 帧, 32 帧足够承载一次突发而不
 *     触发阻塞, 又不浪费内存。
 *   - payload 单独 malloc: 114 字节 CSI 数据若放进结构体, 队列会占
 *     32*128 ≈ 4KB 栈空间; 改用堆分配后队列本身只占 32*指针 ≈ 256B。
 *
 * 所有权协议 (极其重要, 错误使用会触发 tlsf_free 断言 / 内存泄漏):
 *   producer:
 *     csi_event_t *ev = malloc(sizeof(csi_event_t));
 *     ev->csi_data = malloc(csi_len);
 *     memcpy(ev->csi_data, ...);
 *     csi_event_queue_send(ev);    // send 之后**绝不再访问 ev**
 *
 *   consumer (栈上 csi_event_t ev):
 *     if (csi_event_queue_receive(&ev, timeout)) {
 *         process(&ev);                          // ev.csi_data 有效
 *         csi_event_queue_release_data(&ev);    // 只释放 csi_data
 *     }
 *     // 注意: 不要 free(&ev)! ev 是栈变量!
 *
 * 线程模型:
 *   - 生产者: parser_task (单线程)
 *   - 消费者: dispatcher_task (单线程)
 *   - 不要求互斥, xQueue 本身是线程安全队列。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csi_push_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 队列深度: 见上面注释。32 帧 = 4 板 * 8 帧 burst。 */
#define CSI_EVENT_QUEUE_LEN  32

/**
 * @brief CSI 事件（队列元素）。
 *
 * payload 通过堆分配, 本结构仅持有指针; 释放走 csi_event_queue_release_data()。
 */
typedef struct {
    uint8_t  slot;
    uint32_t frame_id;
    uint64_t ts_us;
    int8_t   rssi;
    uint8_t  channel;
    uint16_t csi_len;
    uint8_t *csi_data;     /* 堆分配, 大小 = csi_len */
} csi_event_t;

/**
 * @brief 初始化队列。
 *
 * 必须在任何 csi_event_queue_send() 调用前执行一次。
 */
void csi_event_queue_init(void);

/**
 * @brief 反初始化: 释放所有未消费的队列元素和队列句柄。
 */
void csi_event_queue_deinit(void);

/**
 * @brief 把 csi_event 投递到队列尾部。
 *
 * 语义: send 接管 ev 全部资源 (ev 本身 + ev->csi_data) 的所有权;
 *       成功 send 之后, 调用方**不应**再访问 ev 或 ev->csi_data。
 *       send 失败 (队列满) 时本函数会就地释放。
 *
 * @return true  入队成功
 *         false 入队失败, ev 已被释放
 */
bool csi_event_queue_send(csi_event_t *ev);

/**
 * @brief 阻塞地从队列头部取一个事件。
 *
 * @param ev_out  out 参数, 必须是**栈上**或调用方控制生命周期的 csi_event_t
 * @param timeout_ms 0 表示立即返回, portMAX_DELAY 表示永久等待
 * @return true  成功取到一个事件
 *         false 超时
 */
bool csi_event_queue_receive(csi_event_t *ev_out, uint32_t timeout_ms);

/**
 * @brief 释放事件中的 csi_data 堆内存。
 *
 * 消费者取到事件、处理完成后必须调用。
 * **不要**对 ev 调用 free(), ev 必须是栈变量或调用方控制生命周期的对象。
 */
void csi_event_queue_release_data(csi_event_t *ev);

/**
 * @brief 队列当前深度 (用于诊断/日志)。
 */
uint32_t csi_event_queue_depth(void);

/**
 * @brief 累计入队成功 / 失败 / 消费的次数。
 */
void csi_event_queue_stats(uint32_t *sent, uint32_t *dropped, uint32_t *consumed);

#ifdef __cplusplus
}
#endif
