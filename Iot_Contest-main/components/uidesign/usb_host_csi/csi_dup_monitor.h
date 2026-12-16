/*
 * CSI 连续重复帧实时监控(csi_dup_monitor)
 *
 * 目标:
 *   在 parser_task 收到每一帧 CSI 时, 检测"连续重复"现象并实时打印,
 *   帮助定位 S3 推流层 / USB CDC 驱动层的二次递交问题。
 *
 * 与 csi_dedup 的关系:
 *   - csi_dedup 已经做了去重(基于 slot+frame_id+ts_us 三元组的环形窗口),
 *     命中即丢弃, 不打印。
 *   - csi_dup_monitor 看到的是"去重之前"的所有帧(由调用方在
 *     csi_dedup_check_and_record 之前调用 feed), 因此能完整观测到
 *     "同一帧连续出现 N 次"的现象, 弥补 csi_dedup 只统计总数、
 *     不输出事件细节的不足。
 *
 * 检测策略:
 *   - 为每个 slot 维护"上一帧" (frame_id, ts_us, rssi, channel, csi_len,
 *     recv_us)。
 *   - 新帧与上一帧 (frame_id, ts_us) 完全相同 ⇒ 视为一次连续重复。
 *   - 触发重复时, 用 ESP_LOGW 实时打印; 重复过程中用指数退避
 *     (1, 2, 4, 8, 16, 32, 64, 128, ...) 输出 RUN 行, 防止日志爆炸。
 *   - 重复结束时 (新帧与上一帧不同), 打印 END 摘要, 含总重复数与
 *     持续时间。
 *
 * 上下文信息:
 *   - 触发 START 时, 同时输出"前一非重复帧"的 (frame_id, ts_us, gap_us)
 *     以及"另一 slot 最近一帧"作为参考, 便于推断重复来源。
 *   - END 行输出"下一帧"的 (frame_id, ts_us), 便于核对是否跳号。
 *
 * 线程模型:
 *   - 单消费者(parser_task 调用 feed), 内部不加锁。
 *   - get_stats() 可在其它任务读取, 用 portENTER_CRITICAL 保护
 *     stats 字段的读改写。
 *
 * 复杂度: O(1) per feed; 内存: O(slot_count) 静态分配, 无动态分配。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csi_push_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 期望的 slot 数量, 与 csi_dedup 保持一致。 */
#define CSI_DUP_MONITOR_SLOT_COUNT   4

/* 环形事件缓冲深度; 超出后覆盖最旧事件。
 * 8 条足够保留最近 N 次重复现象, 便于现场调试后回看。 */
#define CSI_DUP_MONITOR_EVENT_HISTORY  8

/* 单次连续重复的最大告警阈值。
 * - threshold=2: 连续 2 次相同帧(1 次重复)即告警
 * - threshold=N: 连续 N 次相同帧(N-1 次重复)才告警
 * 通过 Kconfig USB_SC_BRIDGE_DUP_MONITOR_THRESHOLD 覆盖。 */
#ifndef CSI_DUP_MONITOR_DEFAULT_THRESHOLD
#define CSI_DUP_MONITOR_DEFAULT_THRESHOLD  2
#endif

/* 单条事件上下文快照:记录一次完整"连续重复"现象的关键信息。 */
typedef struct {
    uint8_t  slot;
    /* 重复帧的标识(同一连续重复事件中所有帧都相同)。 */
    uint32_t frame_id;
    uint64_t ts_us;
    /* 重复帧本身的物理属性。 */
    int8_t   rssi;
    uint8_t  channel;
    uint16_t csi_len;
    /* 时间维度。 */
    int64_t  first_recv_us;   /* 第 1 次出现时的本机接收时间 */
    int64_t  last_recv_us;    /* 最后 1 次出现时的本机接收时间 */
    uint32_t repeat_count;    /* 总出现次数(含首次) */
    /* 上下文: 触发重复前, 该 slot 上一非重复帧。 */
    uint32_t prev_frame_id;
    uint64_t prev_ts_us;
    int64_t  prev_recv_us;
    int32_t  gap_us;          /* prev → first 的接收间隔 */
    /* 上下文: 触发重复时, 另一 slot 的最近帧(取 slot 索引最小的非空)。 */
    uint8_t  ctx_other_slot;
    uint32_t ctx_other_frame_id;
    uint64_t ctx_other_ts_us;
    /* 上下文: 重复结束后, 下一帧的标识(若已观察到)。 */
    bool     has_next;
    uint32_t next_frame_id;
    uint64_t next_ts_us;
} csi_dup_monitor_event_t;

/* 累计统计快照。 */
typedef struct {
    uint64_t total_frames;        /* 喂入监控器的总帧数 */
    uint64_t total_dup_events;    /* 完整的连续重复事件数 */
    uint64_t total_dup_frames;    /* 重复帧累计数(不含首次) */
    uint32_t max_run;             /* 单次事件最大重复长度(含首次) */
    uint32_t cur_run[CSI_DUP_MONITOR_SLOT_COUNT]; /* 当前每 slot 的连续重复计数 */
    uint64_t per_slot_events[CSI_DUP_MONITOR_SLOT_COUNT]; /* 每 slot 的事件数 */
} csi_dup_monitor_stats_t;

/**
 * @brief 初始化/重置监控器(清空所有状态与统计)。
 *
 * 应在 USB bridge 启动时调用一次; 也可在运行中调用来重置统计。
 */
void csi_dup_monitor_reset(void);

/**
 * @brief 喂入一帧已解码的 CSI(在 dedup 之前调用, 监控所有帧)。
 *
 * 内部完成"连续重复"检测与实时日志输出。
 *
 * @param rec  已解码的 CSI 记录(slot/frame_id/ts_us/rssi/channel/csi_len/csi_data)
 *             rec->csi_data 仅用于校验长度, 不拷贝内容。
 */
void csi_dup_monitor_feed(const csi_push_record_t *rec);

/**
 * @brief 拉取累计统计快照(线程安全)。
 */
void csi_dup_monitor_get_stats(csi_dup_monitor_stats_t *out);

/**
 * @brief 拉取最近 N 次事件详情(N <= CSI_DUP_MONITOR_EVENT_HISTORY)。
 *
 * @param out_buf   输出缓冲
 * @param buf_count 缓冲容量(条数)
 * @return 实际写入条数(0..min(buf_count, history 深度))
 */
size_t csi_dup_monitor_get_events(csi_dup_monitor_event_t *out_buf, size_t buf_count);

/**
 * @brief 当前是否处于"连续重复"状态(任一 slot run > 0)。
 *
 * 用于外部 health-check / UI 状态展示。
 */
bool csi_dup_monitor_is_in_dup_run(void);

#ifdef __cplusplus
}
#endif
