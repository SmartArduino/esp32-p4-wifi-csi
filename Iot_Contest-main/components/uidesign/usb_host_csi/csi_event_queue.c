/*
 * CSI 事件队列实现 - 见 csi_event_queue.h。
 *
 * 关键设计: 双重所有权
 * - 队列存储的是 csi_event_t 指针 (sizeof(csi_event_t *) = 4 字节)
 * - producer 负责 malloc csi_event_t + malloc csi_data
 * - send: 把 producer 拥有的所有权转交给队列
 * - receive: 从队列中拿到指针, 把内容浅拷贝到 ev_out, **release 包装结构体**,
 *           但 **csi_data 指针的所有权转交给调用方** (caller 必须 release_data)
 * - release_data: 调用方处理完后释放 csi_data
 *
 * 注意: receive 后**绝不能**对 ev_out 调用 free 整个结构 (ev_out 是栈上的);
 *       同样**绝不能**对 producer 传来的指针调用 free (已经在 receive 中释放)。
 *
 * 调用方协议:
 *   csi_event_t ev;
 *   if (csi_event_queue_receive(&ev, timeout)) {
 *       process(&ev);
 *       csi_event_queue_release_data(&ev);  // 只释放 csi_data
 *   }
 */

#include "csi_event_queue.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_log.h"

static const char *TAG = "csi_evq";

static QueueHandle_t s_queue = NULL;
static volatile uint32_t s_total_sent      = 0;
static volatile uint32_t s_total_dropped   = 0;  /* 入队失败 (队列满) */
static volatile uint32_t s_total_consumed  = 0;

void csi_event_queue_init(void)
{
    if (s_queue != NULL) {
        return;
    }
    s_queue = xQueueCreate(CSI_EVENT_QUEUE_LEN, sizeof(csi_event_t *));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "xQueueCreate(%u) failed", (unsigned)CSI_EVENT_QUEUE_LEN);
        return;
    }
    s_total_sent     = 0;
    s_total_dropped  = 0;
    s_total_consumed = 0;
    ESP_LOGI(TAG, "csi_event_queue init ok, depth=%u", (unsigned)CSI_EVENT_QUEUE_LEN);
}

void csi_event_queue_deinit(void)
{
    if (s_queue == NULL) {
        return;
    }
    /* 排空队列, 释放残留事件。
     * 这里的 csi_event_t * 是 producer 分配的堆指针, 可以安全 free 整个结构。 */
    csi_event_t *ev = NULL;
    while (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        if (ev == NULL) {
            continue;
        }
        if (ev->csi_data != NULL) {
            free(ev->csi_data);
        }
        free(ev);
    }
    vQueueDelete(s_queue);
    s_queue = NULL;
    ESP_LOGI(TAG, "csi_event_queue deinit");
}

bool csi_event_queue_send(csi_event_t *ev)
{
    if (ev == NULL) {
        return false;
    }
    if (s_queue == NULL) {
        if (ev->csi_data != NULL) {
            free(ev->csi_data);
        }
        free(ev);
        s_total_dropped++;
        return false;
    }
    /* send 成功: 队列接管 ev 与 ev->csi_data 所有权。
     * 失败 (队列满): 自己释放。 */
    BaseType_t ok = xQueueSend(s_queue, &ev, 0);  /* 队列满时立即失败, 不阻塞 producer */
    if (ok != pdTRUE) {
        if (ev->csi_data != NULL) {
            free(ev->csi_data);
        }
        free(ev);
        s_total_dropped++;
        return false;
    }
    s_total_sent++;
    return true;
}

bool csi_event_queue_receive(csi_event_t *ev_out, uint32_t timeout_ms)
{
    if (s_queue == NULL || ev_out == NULL) {
        return false;
    }
    csi_event_t *ev = NULL;
    TickType_t t = (timeout_ms == 0U) ? 0U : pdMS_TO_TICKS(timeout_ms);
    BaseType_t ok = xQueueReceive(s_queue, &ev, t);
    if (ok != pdTRUE || ev == NULL) {
        return false;
    }
    /* 把 ev 浅拷贝到栈上的 ev_out (此时 csi_data 指针被复制) */
    *ev_out = *ev;
    /* 释放 producer 分配的包装结构 (csi_data 所有权由 ev_out 接管) */
    free(ev);
    s_total_consumed++;
    return true;
}

void csi_event_queue_release_data(csi_event_t *ev)
{
    if (ev == NULL) {
        return;
    }
    if (ev->csi_data != NULL) {
        free(ev->csi_data);
        ev->csi_data = NULL;
    }
    /* 注意: 不 free(ev) 本身, ev 必须是栈变量或由调用方控制生命周期的对象 */
}

uint32_t csi_event_queue_depth(void)
{
    if (s_queue == NULL) {
        return 0U;
    }
    return (uint32_t)uxQueueMessagesWaiting(s_queue);
}

void csi_event_queue_stats(uint32_t *sent, uint32_t *dropped, uint32_t *consumed)
{
    if (sent)     *sent     = s_total_sent;
    if (dropped)  *dropped  = s_total_dropped;
    if (consumed) *consumed = s_total_consumed;
}
