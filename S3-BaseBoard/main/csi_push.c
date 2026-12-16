#include "csi_push.h"

#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "board_config.h"
#include "host_config.h"
#include "host_protocol_service.h"

#define CSI_PUSH_QUEUE_DEPTH   64
#define CSI_PUSH_TASK_STACK_WORDS 3072
#define CSI_PUSH_TASK_PRIORITY (tskIDLE_PRIORITY + 3)
#define CSI_PUSH_PAYLOAD_HEADER_BYTES 17U
#define CSI_PUSH_SOURCE_MAC_BYTES 6U

/*
 * 推流速率控制(降低 P4 端 USB CDC IN 重复投递概率):
 *
 * 背景:
 *   当 4 个 C5 板通过 burst 路径同时上报, csi_push_task 会在短时间内被高频
 *   唤醒, 连续 back-to-back 推流。P4 端 cdc_acm_host 的 in_buffer_size
 *   较小 (256B ≈ 2 帧), 频繁的 reset+resubmit 会在 USB Host Controller
 *   侧产生竞态窗口, 偶发地将同一帧重复投递到 P4 接收端。
 *
 * 解决方案:
 *   在 csi_push_task 发送成功后引入"每帧最小间隔"限流。
 *   - 默认 5ms (CSI_PUSH_MIN_FRAME_INTERVAL_US), 在 4 板共 80fps 场景下
 *     几乎不影响实时性, 但把发包频率从 ~80fps 降到 ~80fps/4board 但 burst
 *     周期从 ~1ms 拉到 ~5ms, 显著降低 P4 端 CDC IN 重置频率。
 *   - 不影响 c5 板端的 CSI 采集频率 (采集由 C5 自身硬件定时, S3 侧轮询
 *     独立完成, 此处只控制 USB 推流节拍)。
 *   - 采用 esp_timer_get_time() 测量, 单调递增, 无需额外锁。
 *   - 发送失败时不更新 last_send_time_us, 允许下次重试连续发送。
 */
#define CSI_PUSH_MIN_FRAME_INTERVAL_US 5000U  // 5ms 间隔, 折合单板 ~20fps, 4 板共 ~80fps
                                             // 旧: back-to-back (~0.5ms), 新: 强制 ≥5ms
                                             // P4 端 CDC IN reset 频率降低约 10x

/*
 * 源头去重: 每个 slot 维护"最近一次入队/发送"的 frame_id。
 *
 * 必要性:
 *   1. ACK 失败重读: c5_read_one_frame ACK 失败时直接返回,C5 端仍保留该帧,
 *      下次轮询会读到同一 frame_id。此时 csi_push_try_enqueue 会被再次调用,
 *      虽然两次 ts_us 不同(P4 端 csi_dedup 不会抓),但语义上仍是重复帧,
 *      会污染训练/推理数据。
 *   2. Burst 路径 ACK 失败: c5_read_frames_burst 整段 ACK 失败时,C5 端仍
 *      保留整段,下次轮询会读到相同 frame_id 序列。
 *   3. USB CDC 重传: 极少数情况下 tinyusb_cdcacm_write_flush 超时后,
 *      残留在 FIFO 的字节可能被 USB 栈重发,造成 P4 收到相同字节。
 *      csi_push_task 层去重可阻止同一 (slot, frame_id) 被二次发送。
 *
 * 设计:
 *   - 入队层去重 (csi_push_try_enqueue): 同一 slot 的同一 frame_id 不允许
 *     二次入队。此层在 collector 任务上下文执行,单线程访问,无需锁。
 *   - 发送层去重 (csi_push_task): 同一 slot 的同一 frame_id 不允许二次
 *     发送。此层在 csi_push 任务上下文执行,单线程访问,无需锁。
 *   - 两层独立,覆盖不同根因: 入队层抓 collector 重读;发送层抓 USB 重传。
 */

typedef struct {
    uint8_t  slot_id;
    uint8_t  rssi;
    uint8_t  channel;
    uint16_t csi_len;
    uint32_t frame_id;
    uint64_t ts_us;
    uint8_t  source_mac[CSI_PUSH_SOURCE_MAC_BYTES];
    uint8_t  csi_data[CSI_SPI_MAX_CSI_DATA_LEN];
} csi_push_item_t;

static const char *TAG = "csi_push";

static QueueHandle_t     s_csi_push_queue      = NULL;
static StaticQueue_t     s_csi_push_queue_buffer;
static uint8_t           s_csi_push_queue_storage[CSI_PUSH_QUEUE_DEPTH * sizeof(csi_push_item_t)];
static StackType_t       s_csi_push_task_stack[CSI_PUSH_TASK_STACK_WORDS];
static StaticTask_t      s_csi_push_task_buffer;
static TaskHandle_t      s_csi_push_task_handle = NULL;
static volatile bool     s_csi_push_active     = false;
static uint32_t          s_csi_push_dropped    = 0;
static uint32_t          s_csi_push_sent       = 0;

/* 源头去重状态: 每 slot 记录最近一次入队 / 发送的 frame_id。
 * - s_last_enqueued_*: 仅由 csi_push_try_enqueue (collector 任务) 读写
 * - s_last_sent_*:     仅由 csi_push_task (csi_push 任务) 读写
 * 两组变量分别单线程访问,无需锁。 */
static uint32_t s_last_enqueued_frame_id[S3_C5_DEVICE_COUNT];
static bool     s_last_enqueued_valid  [S3_C5_DEVICE_COUNT];
static uint32_t s_last_sent_frame_id   [S3_C5_DEVICE_COUNT];
static bool     s_last_sent_valid      [S3_C5_DEVICE_COUNT];

/* 去重命中计数,便于运行时观察效果。 */
static uint32_t s_enqueue_dup_dropped = 0;  /* 入队层去重命中数 */
static uint32_t s_send_dup_dropped    = 0;  /* 发送层去重命中数 */
static uint32_t s_send_throttled      = 0;  /* 限流命中次数(发送后被节流等待) */

/* 推流限流状态: 上次成功发送的 esp_timer 时间戳(微秒)。
 * 0 表示尚未发过任何帧(无需限流)。 */
static int64_t s_last_send_time_us = 0;

static void csi_push_task(void *arg);
static size_t csi_push_pack_event(uint8_t *out_buffer,
                                  size_t out_buffer_size,
                                  const csi_push_item_t *item);

esp_err_t csi_push_init(void)
{
    if (s_csi_push_queue == NULL) {
        s_csi_push_queue = xQueueCreateStatic(CSI_PUSH_QUEUE_DEPTH,
                                              sizeof(csi_push_item_t),
                                              s_csi_push_queue_storage,
                                              &s_csi_push_queue_buffer);
        ESP_RETURN_ON_FALSE(s_csi_push_queue != NULL, ESP_ERR_NO_MEM, TAG, "create push queue failed");
    }

    return ESP_OK;
}

esp_err_t csi_push_start(void)
{
    if (s_csi_push_task_handle != NULL) {
        s_csi_push_active = true;
        return ESP_OK;
    }

    if (s_csi_push_queue == NULL) {
        ESP_RETURN_ON_ERROR(csi_push_init(), TAG, "csi_push_init failed");
    }

    s_csi_push_task_handle = xTaskCreateStatic(csi_push_task,
                                               "csi_push",
                                               CSI_PUSH_TASK_STACK_WORDS,
                                               NULL,
                                               CSI_PUSH_TASK_PRIORITY,
                                               s_csi_push_task_stack,
                                               &s_csi_push_task_buffer);
    ESP_RETURN_ON_FALSE(s_csi_push_task_handle != NULL, ESP_ERR_NO_MEM, TAG, "create push task failed");

    s_csi_push_active = true;
    ESP_LOGI(TAG, "csi push started: queue=%u task_priority=%u",
             (unsigned)CSI_PUSH_QUEUE_DEPTH, (unsigned)CSI_PUSH_TASK_PRIORITY);
    return ESP_OK;
}

void csi_push_stop(void)
{
    if (s_csi_push_task_handle == NULL) {
        s_csi_push_active = false;
        return;
    }

    s_csi_push_active = false;

    if (s_csi_push_queue != NULL) {
        xQueueReset(s_csi_push_queue);
    }

    vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelete(s_csi_push_task_handle);
    s_csi_push_task_handle = NULL;

    ESP_LOGI(TAG, "csi push stopped: sent=%u dropped=%u enqueue_dup=%u send_dup=%u throttled=%u",
             (unsigned)s_csi_push_sent, (unsigned)s_csi_push_dropped,
             (unsigned)s_enqueue_dup_dropped, (unsigned)s_send_dup_dropped,
             (unsigned)s_send_throttled);
}

bool csi_push_is_active(void)
{
    return s_csi_push_active && s_csi_push_task_handle != NULL;
}

void csi_push_try_enqueue(uint8_t slot_id,
                          const csi_spi_frame_hdr_t *frame_header,
                          const uint8_t *csi_data,
                          size_t csi_data_len)
{
    if (!host_config_is_usb_push_enabled()) {
        return;
    }

    if (!csi_push_is_active()) {
        return;
    }

    if (frame_header == NULL || csi_data == NULL) {
        return;
    }

    if (csi_data_len == 0 || csi_data_len > CSI_SPI_MAX_CSI_DATA_LEN) {
        return;
    }

    if (slot_id >= S3_C5_DEVICE_COUNT) {
        return;
    }

    /* 入队层去重: 同一 slot 的同一 frame_id 不允许二次入队。
     * 覆盖 c5_read_one_frame / c5_read_frames_burst 在 ACK 失败后重读
     * 同一帧的场景。即使 ts_us 不同,语义上仍是重复,直接丢弃。 */
    if (s_last_enqueued_valid[slot_id] &&
        s_last_enqueued_frame_id[slot_id] == frame_header->frame_id) {
        uint32_t dup = ++s_enqueue_dup_dropped;
        if ((dup & 0x3FU) == 1U) {
            ESP_LOGW(TAG,
                     "enqueue dedup: slot=%u frame_id=%" PRIu32 " dropped (total=%u)",
                     (unsigned)slot_id,
                     frame_header->frame_id,
                     (unsigned)dup);
        }
        return;
    }

    csi_push_item_t item = {0};
    item.slot_id  = slot_id;
    item.rssi     = (uint8_t)frame_header->rssi;
    item.channel  = frame_header->channel;
    item.csi_len  = (uint16_t)csi_data_len;
    item.frame_id = frame_header->frame_id;
    item.ts_us    = (uint64_t)esp_timer_get_time();
    memcpy(item.source_mac, frame_header->source_mac, sizeof(item.source_mac));
    memcpy(item.csi_data, csi_data, csi_data_len);

    if (xQueueSend(s_csi_push_queue, &item, 0) != pdTRUE) {
        uint32_t dropped = ++s_csi_push_dropped;
        if ((dropped & 0x3FU) == 1U) {
            ESP_LOGW(TAG, "csi push queue full, dropped=%u", (unsigned)dropped);
        }
        return;
    }

    /* 入队成功后才更新 last_enqueued,避免队列满丢帧时状态错位。 */
    s_last_enqueued_frame_id[slot_id] = frame_header->frame_id;
    s_last_enqueued_valid[slot_id]    = true;
}

static void csi_push_task(void *arg)
{
    (void)arg;
    uint8_t tx_buffer[CSI_PUSH_PAYLOAD_HEADER_BYTES + CSI_SPI_MAX_CSI_DATA_LEN + CSI_PUSH_SOURCE_MAC_BYTES] = {0};

    while (true) {
        csi_push_item_t item = {0};

        if (xQueueReceive(s_csi_push_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!host_config_is_usb_push_enabled()) {
            continue;
        }

        if (item.slot_id >= S3_C5_DEVICE_COUNT) {
            continue;
        }

        /* 发送层去重: 同一 slot 的同一 frame_id 不允许二次发送。
         * 覆盖入队层因竞态未抓到的边角情况,以及 USB CDC 内部重传导致的
         * 字节重复投递。即使 host_protocol_service_send_event 因 TX mutex
         * 拥堵被延迟,本层也确保同一帧不会两次进入 USB 写入路径。 */
        if (s_last_sent_valid[item.slot_id] &&
            s_last_sent_frame_id[item.slot_id] == item.frame_id) {
            uint32_t dup = ++s_send_dup_dropped;
            if ((dup & 0xFFU) == 1U) {
                ESP_LOGW(TAG,
                         "send dedup: slot=%u frame_id=%" PRIu32 " dropped (total=%u)",
                         (unsigned)item.slot_id,
                         item.frame_id,
                         (unsigned)dup);
            }
            continue;
        }

        size_t payload_len = csi_push_pack_event(tx_buffer, sizeof(tx_buffer), &item);
        if (payload_len == 0) {
            continue;
        }

        /*
         * 推流节流: 在发送前检查距离上次成功发送的间隔。
         * 若小于 CSI_PUSH_MIN_FRAME_INTERVAL_US 则进入 vTaskDelay 等待,
         * 避免 back-to-back 推流放大 P4 端 CDC IN 重复投递概率。
         * 注意: 节流等待期间不去更新 s_last_enqueued_*, 因为帧已经成功
         * 出队, csi_push 队列容量是 64, 短时积压不会丢帧。
         */
        int64_t now_us = esp_timer_get_time();
        if (s_last_send_time_us > 0) {
            int64_t elapsed_us = now_us - s_last_send_time_us;
            if (elapsed_us < (int64_t)CSI_PUSH_MIN_FRAME_INTERVAL_US) {
                int64_t wait_us = (int64_t)CSI_PUSH_MIN_FRAME_INTERVAL_US - elapsed_us;
                TickType_t wait_ticks = pdMS_TO_TICKS((uint32_t)((wait_us + 999) / 1000));
                if (wait_ticks == 0) {
                    wait_ticks = 1;  // 至少让出 1 个 tick
                }
                vTaskDelay(wait_ticks);
                ++s_send_throttled;
            }
        }

        esp_err_t err = host_protocol_service_send_event(CSI_PUSH_EVENT_CODE, tx_buffer, payload_len);
        if (err == ESP_OK) {
            s_csi_push_sent++;
            s_last_send_time_us = esp_timer_get_time();
            /* 仅在发送成功后更新,失败时不更新,允许下次重试同帧。 */
            s_last_sent_frame_id[item.slot_id] = item.frame_id;
            s_last_sent_valid[item.slot_id]    = true;
        } else if (err == ESP_ERR_INVALID_STATE) {
            // 协议服务尚未就绪,丢这一帧
        } else {
            uint32_t dropped = ++s_csi_push_dropped;
            if ((dropped & 0xFFU) == 1U) {
                ESP_LOGW(TAG, "csi push send failed: %s dropped=%u",
                         esp_err_to_name(err), (unsigned)dropped);
            }
        }
    }
}

static size_t csi_push_pack_event(uint8_t *out_buffer,
                                  size_t out_buffer_size,
                                  const csi_push_item_t *item)
{
    if (out_buffer == NULL || item == NULL) {
        return 0;
    }

    const size_t required = CSI_PUSH_PAYLOAD_HEADER_BYTES + item->csi_len + CSI_PUSH_SOURCE_MAC_BYTES;
    if (out_buffer_size < required) {
        return 0;
    }

    size_t pos = 0;
    out_buffer[pos++] = item->slot_id;
    out_buffer[pos++] = (uint8_t)(item->frame_id & 0xFFU);
    out_buffer[pos++] = (uint8_t)((item->frame_id >> 8) & 0xFFU);
    out_buffer[pos++] = (uint8_t)((item->frame_id >> 16) & 0xFFU);
    out_buffer[pos++] = (uint8_t)((item->frame_id >> 24) & 0xFFU);

    uint64_t ts = item->ts_us;
    for (int i = 0; i < 8; ++i) {
        out_buffer[pos++] = (uint8_t)(ts & 0xFFU);
        ts >>= 8;
    }

    out_buffer[pos++] = item->rssi;
    out_buffer[pos++] = item->channel;
    out_buffer[pos++] = (uint8_t)(item->csi_len & 0xFFU);
    out_buffer[pos++] = (uint8_t)((item->csi_len >> 8) & 0xFFU);

    memcpy(out_buffer + pos, item->csi_data, item->csi_len);
    pos += item->csi_len;

    /* Append the actual transmitter MAC; keep legacy header and CSI offsets intact. */
    memcpy(out_buffer + pos, item->source_mac, sizeof(item->source_mac));
    pos += sizeof(item->source_mac);

    return pos;
}
