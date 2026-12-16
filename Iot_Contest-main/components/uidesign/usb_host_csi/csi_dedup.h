/*
 * CSI 帧去重（基于 (slot, frame_id, ts_us) 元组）。
 *
 * 背景:
 *   - S3-BaseBoard 推流时, 偶发把同一帧 CSI 通过 USB CDC 重复推一次或多次
 *     (实测: slot=3 高频出现, 偶发 slot=0/1/2)。
 *   - 重复帧与原帧在 (frame_id, ts_us, rssi, channel, csi_hex) 上完全相同,
 *     紧邻出现。
 *   - 这不是数据损坏(SC v3 协议 CRC16 已经拦截), 而是 S3 推送端或 USB CDC
 *     驱动层对相同 bulk IN 包做了二次递交。
 *
 * 策略:
 *   - 为每个 slot 维护一个最近 N 条 (frame_id, ts_us) 的小环形表。
 *   - 收到新 CSI 帧时, 先查表; 命中即视为重复帧, 不打印、不计数。
 *   - 窗口大小 4 帧/槽: 足以覆盖背靠背重复, 又不会因时间过长误杀合法
 *     重传(CSI 抽样本身是一次性事件, 不会合法回放)。
 *
 * 复杂度: O(W) per insert, W=4; 内存: sizeof(per_slot_entry) * W * 4
 *
 * 线程模型: 单消费者(parser_task 调用), 不要求加锁。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 期望的 slot 数量; S3-BaseBoard 推流时通常用 4 个 slot (0..3)。
 * 表大小按此静态分配, 实际只使用实际出现过的 slot, 不增加动态分配。 */
#define CSI_DEDUP_SLOT_COUNT   4
#define CSI_DEDUP_WINDOW_SIZE  4

typedef struct {
    uint32_t frame_id;
    uint64_t ts_us;
} csi_dedup_key_t;

typedef struct {
    csi_dedup_key_t entries[CSI_DEDUP_WINDOW_SIZE];
    uint8_t        head;     /* 下一个写入位置 */
    uint8_t        count;    /* 有效条目数(<= CSI_DEDUP_WINDOW_SIZE) */
} csi_dedup_slot_t;

typedef struct {
    csi_dedup_slot_t slots[CSI_DEDUP_SLOT_COUNT];
    /* 仅做观测, 不参与决策 */
    uint64_t seen_total;
    uint64_t dropped_total;
} csi_dedup_t;

/**
 * @brief 重置所有 slot 的去重表, 同时清零计数器。
 */
void csi_dedup_reset(csi_dedup_t *d);

/**
 * @brief 报告 (slot, frame_id, ts_us) 是否已经在窗口内出现过。
 * @return true 表示该三元组已经在窗口里(视为重复, 调用方应丢弃该帧)。
 *
 * 注意: 此函数不修改窗口; 仅查询。
 */
bool csi_dedup_is_duplicate(const csi_dedup_t *d,
                            uint8_t  slot,
                            uint32_t frame_id,
                            uint64_t ts_us);

/**
 * @brief 把 (slot, frame_id, ts_us) 写入对应 slot 的环形窗口。
 *
 * 应在确认该帧非重复、并已经被成功打印/转发之后调用。
 * 写入采用覆盖最旧条目的策略(环形)。
 */
void csi_dedup_record(csi_dedup_t *d,
                      uint8_t  slot,
                      uint32_t frame_id,
                      uint64_t ts_us);

/**
 * @brief 一次完成"查重 + 记录"。
 * @return true 表示检测到重复, 调用方应丢弃该帧(并且本函数不会记录);
 *         false 表示该帧是新的, 且已经被记录到窗口里(调用方可以处理)。
 *
 * 这是上层最常用的入口, 避免先 is_duplicate 再 record 的两步竞态。
 */
bool csi_dedup_check_and_record(csi_dedup_t *d,
                                uint8_t  slot,
                                uint32_t frame_id,
                                uint64_t ts_us);

/* 计数器访问, 便于测试与日志 */
uint64_t csi_dedup_seen_total(const csi_dedup_t *d);
uint64_t csi_dedup_dropped_total(const csi_dedup_t *d);

#ifdef __cplusplus
}
#endif
