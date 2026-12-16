/*
 * csi_dup_monitor.h 实现 —— 单消费者, O(1) per feed, 无动态分配。
 *
 * 设计要点:
 *   - 仅用整数比较(frame_id + ts_us), 不做 CSI payload 哈希;
 *     因为 csi_dedup 的实践已经证明 S3 端重复递交时 (frame_id, ts_us,
 *     rssi, channel, csi_hex) 完全相同, 元组比较足够可靠。
 *   - 实时打印走 ESP_LOGW, 即使默认日志级别 INFO 也能看到。
 *   - 指数退避: run==2/4/8/16/32/64/128... 时各打一行, 避免日志爆炸。
 *   - 事件结束时把完整摘要写入环形 history, 供 get_events() 回看。
 */

#include "csi_dup_monitor.h"

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "csi_dup_mon";

/* 由 Kconfig 注入; 若未定义则用默认值。 */
#ifndef CONFIG_USB_SC_BRIDGE_DUP_MONITOR_THRESHOLD
#define CONFIG_USB_SC_BRIDGE_DUP_MONITOR_THRESHOLD  CSI_DUP_MONITOR_DEFAULT_THRESHOLD
#endif

/* 是否启用监控(默认启用, 仅在显式关闭时跳过 feed 逻辑)。 */
#ifndef CONFIG_USB_SC_BRIDGE_DUP_MONITOR_ENABLE
#define CONFIG_USB_SC_BRIDGE_DUP_MONITOR_ENABLE  1
#endif

/* ------------------------------------------------------------------ 内部状态 */

typedef struct {
    /* 当前 slot 上一帧的标识(用于和下一帧比较)。 */
    bool     has_last;
    uint32_t last_frame_id;
    uint64_t last_ts_us;
    int8_t   last_rssi;
    uint8_t  last_channel;
    uint16_t last_csi_len;
    int64_t  last_recv_us;

    /* 当前连续重复计数(>=1 表示已观察到至少 1 次重复)。 */
    uint32_t cur_run;
    /* 当前重复事件起始时的上下文(用于 START/END 打印)。 */
    int64_t  run_first_recv_us;
    uint32_t prev_frame_id;       /* 触发重复前的那一非重复帧 */
    uint64_t prev_ts_us;
    int64_t  prev_recv_us;
    int32_t  gap_us;              /* prev → first 的接收间隔(us) */
    /* 重复过程中"另一 slot"的最近帧上下文。 */
    uint8_t  ctx_other_slot;
    uint32_t ctx_other_frame_id;
    uint64_t ctx_other_ts_us;
    bool     ctx_other_valid;
    /* 上一次 RUN 打印时的 run 值, 用于指数退避。 */
    uint32_t last_logged_run;
} slot_state_t;

typedef struct {
    slot_state_t slots[CSI_DUP_MONITOR_SLOT_COUNT];

    /* 累计统计。 */
    uint64_t total_frames;
    uint64_t total_dup_events;
    uint64_t total_dup_frames;
    uint32_t max_run;
    uint64_t per_slot_events[CSI_DUP_MONITOR_SLOT_COUNT];

    /* 环形事件历史。 */
    csi_dup_monitor_event_t events[CSI_DUP_MONITOR_EVENT_HISTORY];
    uint8_t events_head;
    uint8_t events_count;
} monitor_state_t;

static monitor_state_t s_state;

/* 用于 get_stats / get_events 的多任务读访问保护。
 * feed() 在 parser_task 单消费者上下文调用, 写操作不需要锁;
 * 但 get_stats / get_events 可能在其它任务调用, 用 critical section 短时锁定。 */
static portMUX_TYPE s_spinlock = portMUX_INITIALIZER_UNLOCKED;

/* ------------------------------------------------------------------ 工具 */

static inline bool is_same_frame(const slot_state_t *s,
                                 uint32_t frame_id, uint64_t ts_us)
{
    return s->has_last && s->last_frame_id == frame_id && s->last_ts_us == ts_us;
}

/* 把另一 slot 的最近帧填入上下文(取最近 recv_us 最新的非空 slot)。 */
static void fill_other_slot_context(uint8_t self_slot,
                                    uint8_t *out_slot,
                                    uint32_t *out_frame_id,
                                    uint64_t *out_ts_us,
                                    bool *out_valid)
{
    int64_t best_recv = 0;
    bool found = false;
    uint8_t best_slot = 0;
    uint32_t best_fid = 0;
    uint64_t best_ts = 0;
    for (uint8_t i = 0; i < CSI_DUP_MONITOR_SLOT_COUNT; ++i) {
        if (i == self_slot) continue;
        const slot_state_t *s = &s_state.slots[i];
        if (!s->has_last) continue;
        if (!found || s->last_recv_us > best_recv) {
            best_recv = s->last_recv_us;
            best_slot = i;
            best_fid  = s->last_frame_id;
            best_ts   = s->last_ts_us;
            found = true;
        }
    }
    *out_slot = best_slot;
    *out_frame_id = best_fid;
    *out_ts_us = best_ts;
    *out_valid = found;
}

/* 判断是否应该打印 RUN 行(指数退避: 2/4/8/16/32/64/128...)。 */
static bool should_log_run(uint32_t cur_run, uint32_t last_logged_run)
{
    if (cur_run <= 1) return false;
    /* 第一次重复(run==2)必打印。 */
    if (last_logged_run < 2) return cur_run >= 2;
    /* 后续按 2 倍递增: 已打过 N, 下次到达 2N 时再打。 */
    return cur_run >= (last_logged_run * 2U);
}

/* 把当前重复事件落盘到环形 history。 */
static void record_event_to_history(uint8_t slot,
                                    const slot_state_t *s,
                                    bool has_next,
                                    uint32_t next_frame_id,
                                    uint64_t next_ts_us)
{
    csi_dup_monitor_event_t *e = &s_state.events[s_state.events_head];
    e->slot              = slot;
    e->frame_id          = s->last_frame_id;
    e->ts_us             = s->last_ts_us;
    e->rssi              = s->last_rssi;
    e->channel           = s->last_channel;
    e->csi_len           = s->last_csi_len;
    e->first_recv_us     = s->run_first_recv_us;
    e->last_recv_us      = s->last_recv_us;
    e->repeat_count      = s->cur_run;
    e->prev_frame_id     = s->prev_frame_id;
    e->prev_ts_us        = s->prev_ts_us;
    e->prev_recv_us      = s->prev_recv_us;
    e->gap_us            = s->gap_us;
    e->ctx_other_slot    = s->ctx_other_slot;
    e->ctx_other_frame_id = s->ctx_other_frame_id;
    e->ctx_other_ts_us   = s->ctx_other_ts_us;
    e->has_next          = has_next;
    e->next_frame_id     = next_frame_id;
    e->next_ts_us        = next_ts_us;

    s_state.events_head = (uint8_t)((s_state.events_head + 1U) % CSI_DUP_MONITOR_EVENT_HISTORY);
    if (s_state.events_count < CSI_DUP_MONITOR_EVENT_HISTORY) {
        s_state.events_count++;
    }
}

/* ------------------------------------------------------------------ 公开 API */

void csi_dup_monitor_reset(void)
{
    portENTER_CRITICAL(&s_spinlock);
    memset(&s_state, 0, sizeof(s_state));
    portEXIT_CRITICAL(&s_spinlock);
    ESP_LOGI(TAG, "reset (threshold=%d, slots=%d, history=%d)",
             (int)CONFIG_USB_SC_BRIDGE_DUP_MONITOR_THRESHOLD,
             (int)CSI_DUP_MONITOR_SLOT_COUNT,
             (int)CSI_DUP_MONITOR_EVENT_HISTORY);
}

void csi_dup_monitor_feed(const csi_push_record_t *rec)
{
#if CONFIG_USB_SC_BRIDGE_DUP_MONITOR_ENABLE
    if (rec == NULL || rec->slot >= CSI_DUP_MONITOR_SLOT_COUNT) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    const uint8_t slot = rec->slot;
    slot_state_t *s = &s_state.slots[slot];

    s_state.total_frames++;

    if (is_same_frame(s, rec->frame_id, rec->ts_us)) {
        /* ---- 连续重复 ---- */
        /* 第一次重复(cur_run 0→1): 记录帧首次到达的接收时间,
         * 此时 s->last_recv_us 仍是上一帧(=本重复帧首次)的接收时间,
         * 还没被下面的 now_us 覆盖。 */
        if (s->cur_run == 0) {
            s->run_first_recv_us = s->last_recv_us;
        }
        s->cur_run++;
        s->last_recv_us = now_us;   /* 更新最近一次接收时间 */
        s->last_rssi    = rec->rssi;
        s->last_channel = rec->channel;
        s->last_csi_len = rec->csi_len;
        s_state.total_dup_frames++;

        const uint32_t threshold = (uint32_t)CONFIG_USB_SC_BRIDGE_DUP_MONITOR_THRESHOLD;
        /* 首次达到阈值: 打印 START */
        if (s->cur_run == threshold) {
            fill_other_slot_context(slot,
                                    &s->ctx_other_slot,
                                    &s->ctx_other_frame_id,
                                    &s->ctx_other_ts_us,
                                    &s->ctx_other_valid);
            if (s->ctx_other_valid) {
                ESP_LOGW(TAG,
                         "START slot=%u fid=%" PRIu32 " ts=%" PRIu64
                         " rssi=%d ch=%u len=%u gap=%" PRId32 "us"
                         " ctx_other=[slot=%u fid=%" PRIu32 " ts=%" PRIu64 "]",
                         slot, rec->frame_id, rec->ts_us,
                         (int)rec->rssi, (unsigned)rec->channel, (unsigned)rec->csi_len,
                         s->gap_us,
                         (unsigned)s->ctx_other_slot, s->ctx_other_frame_id, s->ctx_other_ts_us);
            } else {
                ESP_LOGW(TAG,
                         "START slot=%u fid=%" PRIu32 " ts=%" PRIu64
                         " rssi=%d ch=%u len=%u gap=%" PRId32 "us"
                         " ctx_other=<none>",
                         slot, rec->frame_id, rec->ts_us,
                         (int)rec->rssi, (unsigned)rec->channel, (unsigned)rec->csi_len,
                         s->gap_us);
            }
            s->last_logged_run = s->cur_run;
        } else if (should_log_run(s->cur_run, s->last_logged_run)) {
            /* 后续按指数退避打印 RUN */
            int64_t delta = now_us - s->run_first_recv_us;
            ESP_LOGW(TAG,
                     "RUN   slot=%u fid=%" PRIu32 " ts=%" PRIu64
                     " run=%" PRIu32 " total_recv_delta=%" PRId64 "us",
                     slot, rec->frame_id, rec->ts_us,
                     s->cur_run, delta);
            s->last_logged_run = s->cur_run;
        }
        return;
    }

    /* ---- 新帧 ---- */
    const bool was_in_run = (s->cur_run > 0);
    if (was_in_run) {
        /* 重复事件结束: 打印 END + 落盘 */
        int64_t total_dur = s->last_recv_us - s->run_first_recv_us;
        ESP_LOGW(TAG,
                 "END   slot=%u fid=%" PRIu32 " ts=%" PRIu64
                 " run=%" PRIu32 " total_dur=%" PRId64 "us"
                 " next=[fid=%" PRIu32 " ts=%" PRIu64 "]",
                 slot, s->last_frame_id, s->last_ts_us,
                 s->cur_run, total_dur,
                 rec->frame_id, rec->ts_us);
        record_event_to_history(slot, s,
                                /*has_next=*/true,
                                rec->frame_id, rec->ts_us);
        s_state.total_dup_events++;
        s_state.per_slot_events[slot]++;
        if (s->cur_run > s_state.max_run) {
            s_state.max_run = s->cur_run;
        }
        s->cur_run = 0;
        s->last_logged_run = 0;
    }

    /* 更新"上一帧"为新帧, 并记录 gap(prev → this)。 */
    s->prev_frame_id = s->last_frame_id;
    s->prev_ts_us    = s->last_ts_us;
    s->prev_recv_us  = s->last_recv_us;
    if (s->has_last) {
        s->gap_us = (int32_t)(now_us - s->last_recv_us);
    } else {
        s->gap_us = 0;
    }
    s->has_last       = true;
    s->last_frame_id  = rec->frame_id;
    s->last_ts_us     = rec->ts_us;
    s->last_rssi      = rec->rssi;
    s->last_channel   = rec->channel;
    s->last_csi_len   = rec->csi_len;
    s->last_recv_us   = now_us;
#else
    (void)rec;
#endif
}

void csi_dup_monitor_get_stats(csi_dup_monitor_stats_t *out)
{
    if (out == NULL) return;
    portENTER_CRITICAL(&s_spinlock);
    out->total_frames       = s_state.total_frames;
    out->total_dup_events   = s_state.total_dup_events;
    out->total_dup_frames   = s_state.total_dup_frames;
    out->max_run            = s_state.max_run;
    for (uint8_t i = 0; i < CSI_DUP_MONITOR_SLOT_COUNT; ++i) {
        out->cur_run[i]          = s_state.slots[i].cur_run;
        out->per_slot_events[i]  = s_state.per_slot_events[i];
    }
    portEXIT_CRITICAL(&s_spinlock);
}

size_t csi_dup_monitor_get_events(csi_dup_monitor_event_t *out_buf, size_t buf_count)
{
    if (out_buf == NULL || buf_count == 0) return 0;
    portENTER_CRITICAL(&s_spinlock);
    const uint8_t n = s_state.events_count;
    const uint8_t head = s_state.events_head;
    size_t out_n = (buf_count < n) ? buf_count : n;
    /* 按时间从旧到新输出: 最新写入的位置是 (head-1) % HIST, 倒着往前是更旧的。 */
    for (size_t i = 0; i < out_n; ++i) {
        /* 第 i 条(从最新开始往前): index = (head - 1 - i + HIST) % HIST */
        uint8_t idx = (uint8_t)((head + CSI_DUP_MONITOR_EVENT_HISTORY - 1U - i)
                                % CSI_DUP_MONITOR_EVENT_HISTORY);
        out_buf[i] = s_state.events[idx];
    }
    portEXIT_CRITICAL(&s_spinlock);
    return out_n;
}

bool csi_dup_monitor_is_in_dup_run(void)
{
    bool in_run = false;
    portENTER_CRITICAL(&s_spinlock);
    for (uint8_t i = 0; i < CSI_DUP_MONITOR_SLOT_COUNT; ++i) {
        if (s_state.slots[i].cur_run > 0) {
            in_run = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_spinlock);
    return in_run;
}
