/*
 * USB Host SC bridge 编排实现。
 *
 * 数据流:
 *   S3-BaseBoard(USB CDC device)
 *        -- bulk IN --> cdc_acm_host driver
 *        -- data_cb --> ring_buffer_write() (短路径, 不能 printf/lock)
 *   parser_task
 *        -- ring_buffer_read() --> sc_parser_feed()
 *        -- 每条 SC 帧 --> 串口打印 / 调用 csi_push_decode
 *
 * 收到 CDC_ACM_HOST_DEVICE_DISCONNECTED 后关闭 handle, sleep 1s, 重新走 new_dev_cb 等待。
 *
 * P0 优化 (源自 S31_Csi 验证方案):
 *   - parser_task 不再同步 printf: 解析 + dup monitor + dedup 后立即把 rec
 *     拷贝到 csi_event_queue, 然后回到 ring_buffer_read 循环, 不被打印阻塞。
 *   - 新增 scb_dispatcher_task: 从事件队列取事件, 串行做打印/推理。
 *   - 上述解耦切断"printf 阻塞 → ring 溢出 → USB reset+resubmit → 同帧重复"链路。
 *   - 配套: ring 8192 / parser 优先级 8 / CDC in_buffer_size 1024, 降低 USB 层
 *     重复递交概率。
 */

#include "usb_host_sc_bridge.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bsp/esp-bsp.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"

#include "csi_dedup.h"
#include "csi_dup_monitor.h"
#include "csi_event_queue.h"
#include "csi_push_decode.h"
#include "ring_buffer.h"
#include "sc_protocol.h"

#if CONFIG_USB_SC_BRIDGE_ENABLE_POSTURE_DETECT
#include "csi_posture_integration.h"
#endif

#ifndef CONFIG_USB_SC_BRIDGE_AUTO_HELLO
#define CONFIG_USB_SC_BRIDGE_AUTO_HELLO  0
#endif

/* Kconfig 兜底: 若 sdkconfig 关闭了相关选项, 给一个安全默认值。
 * - DEDUP_ENABLE 默认 1(开启, 与既有行为一致)
 * - PRINT_CSI_RAW 默认 0(关闭, 避免与 [POSTURE] 行交错刷屏) */
#ifndef CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE
#define CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE  0
#endif
#ifndef CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW
#define CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW  0
#endif

static const char *TAG = "sc_bridge";

/* ------------------------------------------------------------------ 配置 */

/* S3-BaseBoard 固件默认使用 Espressif VID + 单 CDC 接口, PID 由
 * `0x4000 | (CFG_TUD_CDC << 0) = 0x4001` 计算得出(见
 * S3-BaseBoard/managed_components/espressif__esp_tinyusb/usb_descriptors.c:19)。 */
#if CONFIG_USB_SC_BRIDGE_MATCH_ANY
#define SCB_TARGET_VID  CDC_HOST_ANY_VID
#define SCB_TARGET_PID  CDC_HOST_ANY_PID
#else
#define SCB_TARGET_VID  CONFIG_USB_SC_BRIDGE_VID
#define SCB_TARGET_PID  CONFIG_USB_SC_BRIDGE_PID
#endif
#define SCB_INTERFACE_IDX  CONFIG_USB_SC_BRIDGE_INTERFACE_IDX
#define SCB_AUTO_HELLO     CONFIG_USB_SC_BRIDGE_AUTO_HELLO

/* P0 优化: ring 容量从 4096 提升到 8192, 应对 USB 突发 + CDC 大 in_buffer
 * 一次递交多帧的场景, 避免 ring 满导致 s_rx_drop_count 上涨。 */
#define SCB_RX_RING_CAPACITY  8192  /* 2 的幂 */
#define SCB_PARSER_TASK_STACK 4096
/* P0 优化: parser 优先级从 4 提升到 8, 确保及时处理 SC 帧, 避免被 USB Host
 * 库任务或 CDC 任务抢断造成 ring 堆积。 */
#define SCB_PARSER_TASK_PRIO  8
#define SCB_TX_TIMEOUT_MS     1000
#define SCB_RECONNECT_DELAY_MS 1000
#define SCB_HELLO_AFTER_FRAMES  3

/* ------------------------------------------------------------------ 状态 */

static ring_buffer_t s_rx_ring;
static uint8_t       s_rx_storage[SCB_RX_RING_CAPACITY];

static volatile bool   s_driver_installed = false;
static volatile bool   s_cdc_open         = false;
static cdc_acm_dev_hdl_t s_cdc_hdl        = NULL;

static sc_parser_t   s_parser;
static TaskHandle_t  s_parser_task_handle = NULL;
static SemaphoreHandle_t s_op_done_sem    = NULL;

static volatile uint32_t s_csi_frame_count = 0;     /* 已成功解码的 CSI 帧 */
static volatile uint32_t s_rx_byte_count   = 0;     /* data_cb 接收字节累计 */
static volatile uint32_t s_rx_drop_count   = 0;     /* ring buffer 满导致的丢字节数 */
static volatile uint32_t s_dup_drop_count  = 0;     /* 去重命中的丢帧数 */
static volatile uint32_t s_dup_log_frames  = 0;     /* 距上次统计打印, 又处理了多少 CSI 帧 */

static csi_dedup_t    s_csi_dedup;                  /* CSI 重复帧去重表 */

static volatile bool   s_bridge_running = false;

#if CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW
static void scb_format_csi_hex(const uint8_t *data, size_t len, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789abcdef";
    size_t pos = 0;
    if (out_cap == 0) {
        return;
    }
    for (size_t i = 0; i < len && pos + 3 < out_cap; ++i) {
        out[pos++] = hex[(data[i] >> 4) & 0xF];
        out[pos++] = hex[data[i] & 0xF];
        out[pos++] = (i + 1 < len) ? ' ' : '\0';
    }
    if (pos < out_cap) {
        out[pos] = '\0';
    } else {
        out[out_cap - 1] = '\0';
    }
}

/* ------------------------------------------------------------------ 全量打印堆缓冲
 *
 * 背景:
 *   - DEDUP_ENABLE=n + PRINT_CSI_RAW=y 时, 每一帧都要打印完整 payload
 *     (最大 4KB), 对应 hex 字符串 ~12KB。
 *   - parser_task 栈只有 4KB(SCB_PARSER_TASK_STACK), 栈上分配 12KB 字符串
 *     会直接栈溢出。
 *   - 因此全量打印走"按需扩容的持久化堆缓冲": 首次调用按最大可能 payload
 *     一次分配, 之后不再 realloc, 避免每帧 malloc/free 抖动。
 *
 * 线程模型:
 *   - dispatcher_task 单消费者独占访问, 不需要锁。
 *   - deinit 阶段 free, 此后任何调用都返回 NULL 并降级为只打头部。
 */
static char  *s_scb_print_buf      = NULL;
static size_t s_scb_print_buf_size = 0;

static char *scb_acquire_print_buf(size_t needed_size)
{
    if (needed_size <= s_scb_print_buf_size && s_scb_print_buf != NULL) {
        return s_scb_print_buf;
    }
    if (s_scb_print_buf != NULL) {
        free(s_scb_print_buf);
        s_scb_print_buf      = NULL;
        s_scb_print_buf_size = 0;
    }
    /* 256 字节向上对齐, 避免每次打印都扩容。 */
    size_t alloc_size = (needed_size + 255U) & ~((size_t)255U);
    s_scb_print_buf = heap_caps_malloc(alloc_size, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (s_scb_print_buf != NULL) {
        s_scb_print_buf_size = alloc_size;
    } else {
        ESP_LOGE(TAG, "scb_acquire_print_buf: heap_caps_malloc(%u) failed",
                 (unsigned)alloc_size);
    }
    return s_scb_print_buf;
}

static void scb_release_print_buf(void)
{
    if (s_scb_print_buf != NULL) {
        free(s_scb_print_buf);
        s_scb_print_buf      = NULL;
        s_scb_print_buf_size = 0;
    }
}

/* 短预览: 仅打印前 32 字节, 栈上小缓冲, 适用于 DEDUP_ENABLE=y 的常规调试。 */
static void scb_print_csi_record_short(const csi_event_t *ev)
{
    char hex[64 * 3 + 4];
    size_t hex_bytes = ev->csi_len > 32 ? 32 : ev->csi_len;
    scb_format_csi_hex(ev->csi_data, hex_bytes, hex, sizeof(hex));

    ESP_LOGI(TAG, "slot=%u frame_id=%" PRIu32 " ts_us=%" PRIu64
                 " rssi=%d channel=%u csi_len=%u csi_hex=%s%s",
             ev->slot,
             ev->frame_id,
             ev->ts_us,
             ev->rssi,
             ev->channel,
             ev->csi_len,
             hex,
             (ev->csi_len > 32) ? " ..." : "");
}

/* 全量打印: 走 printf + fflush 直接落到默认 UART, 不带 ESP_LOG 前缀,
 * 便于上位机脚本 / grep / awk 直接解析; payload 走堆分配, 不会栈溢出。
 * 仅在 DEDUP_ENABLE=n + PRINT_CSI_RAW=y 时使用, 行为与 csi_test 例程
 * 的 [POSTURE] 行保持一致风格。 */
static void scb_print_csi_record_full(const csi_event_t *ev)
{
    /* 每个字节 3 字符 (2 hex + 1 space) + 头/尾保留; +1 留给 '\0'。 */
    size_t needed = (ev->csi_len * 3U) + 64U;
    char  *hex    = scb_acquire_print_buf(needed);
    if (hex == NULL) {
        /* 堆分配失败: 退化为只打头部, 仍能让上位机看到该帧存在。 */
        printf("[CSI] slot=%u frame_id=%" PRIu32 " ts_us=%" PRIu64
               " rssi=%d channel=%u csi_len=%u (heap alloc %u B failed, "
               "hex omitted)\n",
               ev->slot, ev->frame_id, ev->ts_us,
               (int)ev->rssi, (unsigned)ev->channel,
               (unsigned)ev->csi_len, (unsigned)needed);
        fflush(stdout);
        return;
    }
    scb_format_csi_hex(ev->csi_data, ev->csi_len, hex, needed);
    printf("[CSI] slot=%u frame_id=%" PRIu32 " ts_us=%" PRIu64
           " rssi=%d channel=%u csi_len=%u payload_hex=%s\n",
           ev->slot, ev->frame_id, ev->ts_us,
           (int)ev->rssi, (unsigned)ev->channel,
           (unsigned)ev->csi_len, hex);
    fflush(stdout);
}
#endif /* CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW */

static void scb_handle_event_csi(const sc_frame_t *frame)
{
    csi_push_record_t rec;
    if (!csi_push_decode(frame, &rec)) {
        ESP_LOGW(TAG, "drop csi_push frame: bad payload (len=%u)", (unsigned)frame->payload_len);
        return;
    }

    /* 连续重复帧实时监控: 在 dedup 之前喂入, 监控器看到所有帧(含被去重丢弃的)。
     * 内部 O(1) 检测 + 指数退避打印, 不影响主路径性能。
     * 详细设计见 csi_dup_monitor.h。
     *
     * 注意: 即使 DEDUP_ENABLE=n(去重关闭), dup monitor 仍然运行, 用于
     * 现场观察"原本有多少重复 / 连续多长", 不会因为去重关闭而失去
     * 重复告警能力。 */
    csi_dup_monitor_feed(&rec);

#if CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE
    /* 去重: 同样的 (slot, frame_id, ts_us) 在窗口内已被记录, 则视为 S3/USB
     * 推流层重复递交, 直接丢弃, 不打印。命中失败会被记录, 不递增 csi_frame_count。 */
    if (csi_dedup_check_and_record(&s_csi_dedup, rec.slot, rec.frame_id, rec.ts_us)) {
        uint32_t dropped = ++s_dup_drop_count;
        /* 偶发打印一次被丢的重复, 便于现场观察; 用 ESP_LOGD 减少日志噪声 */
        if ((dropped & 0xFFU) == 1U) {
            ESP_LOGD(TAG, "drop duplicate CSI slot=%u frame_id=%" PRIu32
                         " ts_us=%" PRIu64 " (total_dup=%u)",
                     rec.slot, rec.frame_id, rec.ts_us, (unsigned)dropped);
        }
        return;
    }
#endif /* CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE */
    /* 去重关闭(DEDUP_ENABLE=n): 透传所有帧到下游, 包括重复帧。
     * 此分支不调用 csi_dedup_check_and_record, 避免无谓的窗口写入;
     * seen_total / dropped_total 保持 0, 但 dup monitor 仍提供 per-slot 计数。 */

    s_csi_frame_count++;

    /* === 关键改造: 队列化输出 ===
     *
     * 旧实现: parser_task 同步 printf + fflush, 阻塞 0.5-2ms/帧。
     *   问题: 阻塞期间 ring buffer 持续写入, 突发时 4096 字节 ring 容易溢出。
     *   这会导致部分 USB 数据被丢弃 (s_rx_drop_count 增加), 进而看到 slot 序列
     *   不连续 (例如缺少 slot=2), 同时 USB 驱动的 reset+resubmit 也会偶发把
     *   同一帧重投, 形成重复帧。
     *
     * 新实现: parser_task 立即把 rec 复制到堆, 然后非阻塞入队 (xQueueSend 0 tick)
     *   之后立刻返回 ring_buffer_read 循环, 不再有 printf/fflush 阻塞。
     *   真正的打印/识别由独立的 scb_dispatcher_task 串行执行, 慢一点也无所谓
     *   (它消费速度与旧版相同, 但不再回头阻塞 parser_task)。
     *
     * 入队失败 (队列满) 时 csi_event_queue_send() 内部已 free, 此处不再处理。
     */
    csi_event_t *ev = (csi_event_t *)malloc(sizeof(csi_event_t));
    if (ev == NULL) {
        ESP_LOGW(TAG, "csi_event_queue: malloc(sizeof) failed, frame dropped");
        return;
    }
    ev->slot     = rec.slot;
    ev->frame_id = rec.frame_id;
    ev->ts_us    = rec.ts_us;
    ev->rssi     = rec.rssi;
    ev->channel  = rec.channel;
    ev->csi_len  = rec.csi_len;
    ev->csi_data = (uint8_t *)malloc(rec.csi_len);
    if (ev->csi_data == NULL) {
        ESP_LOGW(TAG, "csi_event_queue: malloc(csi_len=%u) failed, frame dropped",
                 (unsigned)rec.csi_len);
        free(ev);
        return;
    }
    memcpy(ev->csi_data, rec.csi_data, rec.csi_len);

    /* 失败时函数内部会 free(ev) 和 ev->csi_data */
    (void)csi_event_queue_send(ev);
}

static void scb_handle_event_status_push(const sc_frame_t *frame)
{
    /* STATUS_PUSH payload 是 JSON 字符串, 直接打印。 */
    if (frame->payload_len == 0 || frame->payload == NULL) {
        ESP_LOGI(TAG, "<empty>");
        return;
    }
    ESP_LOGI(TAG, "%.*s", (int)frame->payload_len, (const char *)frame->payload);
}

static void scb_handle_event_log(const sc_frame_t *frame)
{
    if (frame->payload_len == 0 || frame->payload == NULL) {
        return;
    }
    ESP_LOGI(TAG, "[LOG] %.*s", (int)frame->payload_len, (const char *)frame->payload);
}

static void scb_handle_response(const sc_frame_t *frame)
{
#if CONFIG_USB_SC_BRIDGE_DEBUG_VERBOSE
    ESP_LOGI(TAG,
             "[RESP] code=0x%02X status=%u seq=%u payload_len=%u",
             frame->code,
             frame->status,
             frame->sequence,
             (unsigned)frame->payload_len);
#else
    (void)frame;
#endif
}

/* ------------------------------------------------------------------ CDC 回调 */

static bool scb_cdc_data_cb(const uint8_t *data, size_t data_len, void *user_arg)
{
    (void)user_arg;
    if (data == NULL || data_len == 0) {
        return true;
    }
    s_rx_byte_count += (uint32_t)data_len;
    size_t written = ring_buffer_write(&s_rx_ring, data, data_len);
    if (written < data_len) {
        s_rx_drop_count += (uint32_t)(data_len - written);
    }
    /* 永远返回 true, 让驱动立即 flush 内部缓冲, 避免大量数据堆积占内存 */
    return true;
}

static void scb_cdc_event_cb(const cdc_acm_host_dev_event_data_t *event, void *user_arg)
{
    (void)user_arg;
    if (event == NULL) {
        return;
    }
    switch (event->type) {
    case CDC_ACM_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "CDC device disconnected");
        s_cdc_open = false;
        if (s_cdc_hdl != NULL) {
            cdc_acm_host_close(s_cdc_hdl);
            s_cdc_hdl = NULL;
        }
        break;
    case CDC_ACM_HOST_ERROR:
        ESP_LOGE(TAG, "CDC device error: %d", event->data.error);
        break;
    default:
        break;
    }
}

static void scb_cdc_new_dev_cb(usb_device_handle_t usb_dev)
{
    (void)usb_dev;
    /* new_dev_cb 跑在 USB Host lib 上下文, 不能直接打开(只能打日志/记录信号),
     * 把打开动作交给 open_task。 */
    ESP_LOGI(TAG, "new USB device attached (will try to open CDC)");
}

/* ------------------------------------------------------------------ Dispatcher 任务
 *
 * 单一消费者: 从 csi_event_queue 取出事件, 执行"打印 + (可选) 推理"。
 * 与 parser_task 分离后, 任何耗时的 printf/fflush/推理都不会回头阻塞
 * USB 数据消费。
 *
 * 取事件: 100ms 周期性超时 (非 portMAX_DELAY), 让 s_bridge_running 标志
 *   的轮询频率 ≤ 100ms, deinit 时能及时退出。
 */
static void scb_dispatcher_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "dispatcher_task start");

    while (s_bridge_running) {
        csi_event_t ev;
        if (!csi_event_queue_receive(&ev, 100U /*ms*/)) {
            continue;
        }

#if CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW
#if !CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE
        /* 去重关闭 + 原始打印: 打印完整 payload */
        scb_print_csi_record_full(&ev);
#else
        /* 去重开启 + 原始打印: 短预览 */
        scb_print_csi_record_short(&ev);
#endif
#else
        /* 关闭原始打印时, 每 256 帧输出一行进度 */
        if ((s_csi_frame_count & 0xFFU) == 0U) {
            ESP_LOGI(TAG, "csi_progress: %u frames processed (raw print disabled)",
                     (unsigned)s_csi_frame_count);
        }
#endif

#if CONFIG_USB_SC_BRIDGE_ENABLE_POSTURE_DETECT
        /* 推理集成层: 把去重后的 CSI 帧喂给推理, 内部 4 板齐一次触发推理。
         * 注意: 这里我们重建一个临时 rec 给 integration_submit, 因为该函数签名
         * 接收 csi_push_record_t*。在 csi_push_record_t 中, csi_data 是固定
         * 数组指针, 我们需要 csi_push_record_t 中的 csi_data 是借用 ev->csi_data,
         * 走完 inference 后立即归还 (本函数末尾的 csi_event_queue_release_data)。 */
        csi_push_record_t rec = {
            .slot     = ev.slot,
            .frame_id = ev.frame_id,
            .ts_us    = ev.ts_us,
            .rssi     = ev.rssi,
            .channel  = ev.channel,
            .csi_len  = ev.csi_len,
            .csi_data = ev.csi_data,
        };
        esp_err_t perr = csi_posture_integration_submit(&rec);
        if (perr != ESP_OK && perr != ESP_ERR_INVALID_STATE) {
            if ((s_csi_frame_count & 0x3FU) == 0U) {
                ESP_LOGW(TAG, "posture submit failed: %s", esp_err_to_name(perr));
            }
        }
#endif

        /* 释放 csi_data 堆内存。ev 是栈变量, **不能** free(&ev),
         * 否则会触发 tlsf 断言 (see csi_event_queue.h 所有权协议)。 */
        csi_event_queue_release_data(&ev);

        /* 每 1000 帧打印一次统计(去重比 + 串口接收字节 / 丢字节 + 连续重复监控), 不阻塞主路径。 */
        uint32_t n = ++s_dup_log_frames;
        if ((n % 1000U) == 0U) {
            uint64_t seen    = csi_dedup_seen_total(&s_csi_dedup);
            uint64_t dropped = csi_dedup_dropped_total(&s_csi_dedup);
            double dr = (seen == 0) ? 0.0 : (double)dropped * 100.0 / (double)seen;

            csi_dup_monitor_stats_t ms;
            csi_dup_monitor_get_stats(&ms);

            uint32_t qsent = 0, qdrop = 0, qcons = 0;
            csi_event_queue_stats(&qsent, &qdrop, &qcons);
            uint32_t qdepth = csi_event_queue_depth();

            ESP_LOGI(TAG,
                     "stats: csi=%u rx=%uB drop=%uB dup=%u/%" PRIu64 " (%.2f%%)"
                     " | dupmon: events=%" PRIu64 " dup_frames=%" PRIu64
                     " max_run=%" PRIu32 " per_slot=[%u,%u,%u,%u]"
                     " | evq: depth=%u sent=%u drop=%u cons=%u",
                     (unsigned)s_csi_frame_count,
                     (unsigned)s_rx_byte_count,
                     (unsigned)s_rx_drop_count,
                     (unsigned)s_dup_drop_count,
                     seen,
                     dr,
                     ms.total_dup_events,
                     ms.total_dup_frames,
                     ms.max_run,
                     (unsigned)ms.per_slot_events[0],
                     (unsigned)ms.per_slot_events[1],
                     (unsigned)ms.per_slot_events[2],
                     (unsigned)ms.per_slot_events[3],
                     (unsigned)qdepth,
                     (unsigned)qsent,
                     (unsigned)qdrop,
                     (unsigned)qcons);
        }
    }

    ESP_LOGI(TAG, "dispatcher_task exit");
    if (s_op_done_sem != NULL) {
        xSemaphoreGive(s_op_done_sem);
    }
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ 任务 */

static void scb_open_task(void *arg)
{
    (void)arg;

    while (s_bridge_running) {
        if (!s_cdc_open) {
            const cdc_acm_host_device_config_t dev_cfg = {
                .connection_timeout_ms = 1000,
                .out_buffer_size       = 64,
                /* P0 优化: in_buffer_size 提到 1024 (≈8 帧)。
                 * 单帧 126 字节, 1024 一次可缓存 ~8 帧。增大 IN 缓冲可降低
                 * 同一 microframe 内 cdc_acm_host 的 reset+resubmit 频率, 从
                 * 而抑制 USB Bulk IN 重复投递。配合 P4 端 parser_task 队列化
                 * 输出 (scb_dispatcher_task), 即使缓存 8 帧也不会因打印阻塞
                 * 造成 ring buffer 溢出。 */
                .in_buffer_size        = 1024,
                .event_cb              = scb_cdc_event_cb,
                .data_cb               = scb_cdc_data_cb,
                .user_arg              = NULL,
            };

            cdc_acm_dev_hdl_t hdl = NULL;
            esp_err_t err = cdc_acm_host_open(SCB_TARGET_VID,
                                              SCB_TARGET_PID,
                                              SCB_INTERFACE_IDX,
                                              &dev_cfg,
                                              &hdl);
            if (err == ESP_OK && hdl != NULL) {
                s_cdc_hdl = hdl;
                s_cdc_open = true;
                ESP_LOGI(TAG,
                         "CDC device opened VID=0x%04X PID=0x%04X if=%d",
                         (unsigned)SCB_TARGET_VID,
                         (unsigned)SCB_TARGET_PID,
                         SCB_INTERFACE_IDX);
            } else {
                if (err != ESP_ERR_NOT_FOUND) {
                    ESP_LOGW(TAG, "cdc_acm_host_open failed: %s", esp_err_to_name(err));
                }
                vTaskDelay(pdMS_TO_TICKS(SCB_RECONNECT_DELAY_MS));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }

    if (s_cdc_hdl != NULL) {
        cdc_acm_host_close(s_cdc_hdl);
        s_cdc_hdl = NULL;
    }
    s_cdc_open = false;

    if (s_op_done_sem != NULL) {
        xSemaphoreGive(s_op_done_sem);
    }
    vTaskDelete(NULL);
}

/* scb_hello_task 仅在 SCB_AUTO_HELLO=y 时被 xTaskCreate 引用。
 * 用同样的 #if 包裹函数定义, 避免 AUTO_HELLO=n 时被 -Wunused-function 警告。 */
#if SCB_AUTO_HELLO
static void scb_hello_task(void *arg)
{
    (void)arg;
    /* 等待至少收到 1 帧 CSI 帧或 5s 超时, 再发 HELLO + GET_CONFIG */
    uint32_t last_count = s_csi_frame_count;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
    while (s_bridge_running) {
        if (s_csi_frame_count != last_count) {
            break;
        }
        if ((int32_t)(xTaskGetTickCount() - deadline) > 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!s_bridge_running || !s_cdc_open || s_cdc_hdl == NULL) {
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[64];
    /* HELLO 0x01 */
    size_t n = sc_encode_frame(SC_MSG_TYPE_REQUEST, SC_CMD_HELLO, 0, 1, NULL, 0, buf, sizeof(buf));
    if (n > 0) {
        cdc_acm_host_data_tx_blocking(s_cdc_hdl, buf, n, SCB_TX_TIMEOUT_MS);
    }
    /* GET_CONFIG 0x04 */
    n = sc_encode_frame(SC_MSG_TYPE_REQUEST, SC_CMD_GET_CONFIG, 0, 2, NULL, 0, buf, sizeof(buf));
    if (n > 0) {
        cdc_acm_host_data_tx_blocking(s_cdc_hdl, buf, n, SCB_TX_TIMEOUT_MS);
    }
    ESP_LOGI(TAG, "sent HELLO + GET_CONFIG (round-trip demo)");
    vTaskDelete(NULL);
}
#endif /* SCB_AUTO_HELLO */

static void scb_parser_task(void *arg)
{
    (void)arg;
    sc_parser_init(&s_parser);

    uint8_t  chunk[256];
    sc_frame_t frames[8];

    while (s_bridge_running) {
        size_t n = ring_buffer_read(&s_rx_ring, chunk, sizeof(chunk));
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }

        size_t produced = sc_parser_feed(&s_parser,
                                         chunk,
                                         n,
                                         frames,
                                         sizeof(frames) / sizeof(frames[0]));

        for (size_t i = 0; i < produced; ++i) {
            const sc_frame_t *fr = &frames[i];
            if (fr->msg_type == SC_MSG_TYPE_EVENT) {
                if (fr->code == SC_EVENT_CSI_PUSH) {
                    scb_handle_event_csi(fr);
                } else if (fr->code == SC_EVENT_STATUS_PUSH) {
                    scb_handle_event_status_push(fr);
                } else if (fr->code == SC_EVENT_LOG) {
                    scb_handle_event_log(fr);
                } else {
                    ESP_LOGI(TAG, "[EVENT] code=0x%02X len=%u", fr->code, (unsigned)fr->payload_len);
                }
            } else if (fr->msg_type == SC_MSG_TYPE_RESPONSE) {
                scb_handle_response(fr);
            } else if (fr->msg_type == SC_MSG_TYPE_REQUEST) {
                ESP_LOGI(TAG, "[REQ ] code=0x%02X seq=%u", fr->code, fr->sequence);
            }
        }
    }

    if (s_op_done_sem != NULL) {
        xSemaphoreGive(s_op_done_sem);
    }
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ 公开 API */

esp_err_t usb_host_sc_bridge_init(void)
{
    if (s_bridge_running) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(ring_buffer_init(&s_rx_ring, s_rx_storage, SCB_RX_RING_CAPACITY),
                        TAG, "ring buffer init failed");

    /* 去重表每次启动都重置, 避免上一轮会话残留的窗口记录影响本轮。 */
    csi_dedup_reset(&s_csi_dedup);
    /* 连续重复监控器同步重置, 清空上一会话的统计与事件历史。 */
    csi_dup_monitor_reset();
    s_dup_drop_count = 0;
    s_dup_log_frames = 0;

    s_op_done_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_op_done_sem != NULL, ESP_ERR_NO_MEM, TAG, "create op_done_sem failed");

    s_bridge_running = true;

#if CONFIG_USB_SC_BRIDGE_ENABLE_POSTURE_DETECT
    /* 在 USB Host 启动前初始化姿态识别: 加载 .espdl 较慢, 与 USB 安装并行。 */
    esp_err_t perr = csi_posture_integration_init();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "csi_posture_integration_init failed: %s, "
                      "falling back to raw-CSI-only mode",
                 esp_err_to_name(perr));
        /* 不直接失败, 让 USB 桥继续运行, 仅在 submit 时返回错误。 */
    } else {
        ESP_LOGI(TAG, "posture detection enabled (4-class)");
    }
#endif

    /* 1) USB Host lib — 复用 BSP 提供的接口(已内部启动 usb_lib_task) */
    ESP_LOGI(TAG, "Installing USB Host");
    ESP_RETURN_ON_ERROR(bsp_usb_host_start(BSP_USB_HOST_POWER_MODE_USB_DEV, false),
                        TAG,
                        "bsp_usb_host_start failed");

    /* 2) CDC-ACM 驱动 */
    const cdc_acm_host_driver_config_t driver_cfg = {
        .driver_task_stack_size = 4096,
        .driver_task_priority   = 10,
        .xCoreID                = 0,
        .new_dev_cb             = scb_cdc_new_dev_cb,
    };
    ESP_LOGI(TAG, "Installing CDC-ACM driver");
    esp_err_t err = cdc_acm_host_install(&driver_cfg);
    if (err != ESP_OK) {
        bsp_usb_host_stop();
        vSemaphoreDelete(s_op_done_sem);
        s_op_done_sem = NULL;
        s_bridge_running = false;
        ESP_LOGE(TAG, "cdc_acm_host_install failed: %s", esp_err_to_name(err));
        return err;
    }
    s_driver_installed = true;

    /* 3) parser task */
    BaseType_t ok = xTaskCreate(scb_parser_task,
                                "scb_parser",
                                SCB_PARSER_TASK_STACK,
                                NULL,
                                SCB_PARSER_TASK_PRIO,
                                &s_parser_task_handle);
    if (ok != pdPASS) {
        s_driver_installed = false;
        cdc_acm_host_uninstall();
        bsp_usb_host_stop();
        vSemaphoreDelete(s_op_done_sem);
        s_op_done_sem = NULL;
        s_bridge_running = false;
        return ESP_ERR_NO_MEM;
    }

    /* 3.5) 初始化 CSI 事件队列 (producer=parser, consumer=dispatcher) */
    csi_event_queue_init();

    /* 3.6) dispatcher task: 串行做打印/推理, 慢也不阻塞 parser
     *
     * 栈大小: 8192 bytes。
     * 原因: 该任务内会调用 csi_posture_integration_submit() → csi_posture_detect_push_frame() → model->run()。
     * 模型为 CNN(input=[1,57,20,8], 多层 Conv/GlobalAveragePool/Gemm/Sigmoid), 推理
     * 期间 esp-dl 层会在调用栈上分配卷积/池化中间变量。实测 3072 bytes 在第 N 次推理
     * 时栈底 canary 被写穿, 触发 Stack protection fault (Guru Meditation, task=scb_dispatch)。
     * 调到 8192 后留有充足余量, 同时不抢占 parser 栈区。 */
    BaseType_t dok = xTaskCreate(scb_dispatcher_task,
                                 "scb_dispatch",
                                 8192,
                                 NULL,
                                 3,  /* 比 parser 低, 不抢 parser CPU */
                                 NULL);
    if (dok != pdPASS) {
        s_bridge_running = false;
        if (s_parser_task_handle != NULL) {
            xSemaphoreTake(s_op_done_sem, pdMS_TO_TICKS(1000));
        }
        s_driver_installed = false;
        cdc_acm_host_uninstall();
        bsp_usb_host_stop();
        vSemaphoreDelete(s_op_done_sem);
        s_op_done_sem = NULL;
        csi_event_queue_deinit();
        return ESP_ERR_NO_MEM;
    }

    /* 4) open task */
    ok = xTaskCreate(scb_open_task, "scb_open", 4096, NULL, 5, NULL);
    if (ok != pdPASS) {
        s_bridge_running = false;
        if (s_parser_task_handle != NULL) {
            xSemaphoreTake(s_op_done_sem, pdMS_TO_TICKS(1000));
        }
        s_driver_installed = false;
        cdc_acm_host_uninstall();
        bsp_usb_host_stop();
        vSemaphoreDelete(s_op_done_sem);
        s_op_done_sem = NULL;
        return ESP_ERR_NO_MEM;
    }

#if SCB_AUTO_HELLO
    /* 5) HELLO 任务(只跑一次) */
    xTaskCreate(scb_hello_task, "scb_hello", 4096, NULL, 3, NULL);
#endif

    ESP_LOGI(TAG,
             "sc_bridge running. target VID=0x%04X PID=0x%04X if=%d auto_hello=%d"
             " dedup=%d raw_print=%d",
             (unsigned)SCB_TARGET_VID,
             (unsigned)SCB_TARGET_PID,
             SCB_INTERFACE_IDX,
             (int)SCB_AUTO_HELLO,
             (int)CONFIG_USB_SC_BRIDGE_DEDUP_ENABLE,
             (int)CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW);
    return ESP_OK;
}

void usb_host_sc_bridge_deinit(void)
{
    if (!s_bridge_running) {
        return;
    }
    s_bridge_running = false;

    if (s_op_done_sem != NULL) {
        xSemaphoreTake(s_op_done_sem, pdMS_TO_TICKS(2000));
        vSemaphoreDelete(s_op_done_sem);
        s_op_done_sem = NULL;
    }

    /* 事件队列反初始化: 释放所有未消费的事件 */
    csi_event_queue_deinit();

    if (s_driver_installed) {
        cdc_acm_host_uninstall();
        s_driver_installed = false;
    }

    bsp_usb_host_stop();

#if CONFIG_USB_SC_BRIDGE_ENABLE_POSTURE_DETECT
    csi_posture_integration_deinit();
#endif

#if CONFIG_USB_SC_BRIDGE_PRINT_CSI_RAW
    /* 释放全量打印用的堆缓冲, 避免 USB bridge 反复 init/deinit 时泄漏。 */
    scb_release_print_buf();
#endif

    ESP_LOGI(TAG, "sc_bridge stopped (rx=%u bytes, csi=%u, drop=%u)",
             (unsigned)s_rx_byte_count,
             (unsigned)s_csi_frame_count,
             (unsigned)s_rx_drop_count);
}
