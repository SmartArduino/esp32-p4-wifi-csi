#include "c5_frame_store.h"

#include <inttypes.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "board_config.h"
#include "c5_board_identity.h"

typedef struct {
    bool valid;
    bool acked;
    uint32_t frame_id;
    size_t frame_len;
    uint32_t tx_seq;
    uint32_t local_timestamp_us;
    uint8_t bytes[CSI_SPI_MAX_FRAME_SIZE];
} c5_frame_slot_t;

typedef struct {
    uint8_t source_mode;
    uint32_t session_id;
    uint32_t next_frame_id;
    uint32_t next_fake_seq;
    uint32_t dropped_frames;
    uint32_t total_retained_bytes;
    uint8_t head_index;
    uint8_t frame_count;
    bool published_frame_valid;
    bool slots_storage_in_psram;
    uint32_t published_frame_id;
    size_t published_frame_len;
    uint8_t published_frame_bytes[CSI_SPI_MAX_FRAME_SIZE];
    c5_frame_slot_t *slots;
    StaticSemaphore_t lock_storage;
    SemaphoreHandle_t lock;
} c5_frame_store_ctx_t;

static const char *TAG = "c5_frame_store";
static c5_frame_store_ctx_t s_frame_store = {0};

/**
 * @brief 释放运行期申请的帧槽缓存。
 *
 * 帧保留窗口使用一整块动态数组保存。这里集中释放，便于支持重复
 * 初始化，以及在初始化中途失败时回滚到干净状态。
 */
static void c5_frame_store_release_dynamic_storage(void)
{
    if (s_frame_store.slots != NULL) {
        heap_caps_free(s_frame_store.slots);
        s_frame_store.slots = NULL;
    }

    s_frame_store.slots_storage_in_psram = false;
}

/**
 * @brief 申请一段“优先 PSRAM、失败再回退内部 RAM”的零初始化缓存。
 *
 * 帧保留窗口属于大容量、CPU 侧访问的数据仓库，不直接承担 SPI DMA
 * staging 角色，因此优先放入 PSRAM 可以显著降低内部 RAM 压力。
 *
 * @param[in] label 当前申请对象的调试名称
 * @param[in] count 元素个数
 * @param[in] elem_size 单个元素字节数
 * @param[out] allocated_in_psram 记录本次是否成功放入 PSRAM
 *
 * @return
 *      - 非空: 申请成功
 *      - NULL: PSRAM 与内部 RAM 均申请失败
 */
static void *c5_frame_store_alloc_zeroed_prefer_psram(const char *label, size_t count,
                                                       size_t elem_size, bool *allocated_in_psram)
{
    void *buffer = NULL;
    size_t total_bytes = count * elem_size;

    if (allocated_in_psram != NULL) {
        *allocated_in_psram = false;
    }

    buffer = heap_caps_calloc(count, elem_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer != NULL) {
        if (allocated_in_psram != NULL) {
            *allocated_in_psram = true;
        }
        return buffer;
    }

    ESP_LOGW(TAG, "%s alloc in PSRAM failed, fallback to internal RAM: bytes=%zu",
             label, total_bytes);

    buffer = heap_caps_calloc(count, elem_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        ESP_LOGE(TAG, "%s alloc failed in both PSRAM and internal RAM: bytes=%zu",
                 label, total_bytes);
    }

    return buffer;
}

/**
 * @brief 初始化帧保留窗口所需的大块缓存。
 *
 * 仅“被保留的完整 SPI 帧”放在这里，底层 `spi_link` 事务缓冲仍由
 * 链路层自己在内部 RAM 中管理，避免 DMA 可达性被破坏。
 *
 * @return
 *      - ESP_OK: 申请成功
 *      - ESP_ERR_NO_MEM: 所需缓存无法申请
 */
static esp_err_t c5_frame_store_alloc_dynamic_storage(void)
{
    size_t queue_bytes = sizeof(c5_frame_slot_t) * C5_FRAME_STORE_QUEUE_DEPTH;

    s_frame_store.slots = c5_frame_store_alloc_zeroed_prefer_psram("frame retention window",
                                                                   C5_FRAME_STORE_QUEUE_DEPTH,
                                                                   sizeof(c5_frame_slot_t),
                                                                   &s_frame_store.slots_storage_in_psram);
    if (s_frame_store.slots == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG,
             "frame store ready: depth=%u slot_bytes=%u queue_bytes=%zu slots=%s",
             (unsigned)C5_FRAME_STORE_QUEUE_DEPTH,
             (unsigned)sizeof(c5_frame_slot_t),
             queue_bytes,
             s_frame_store.slots_storage_in_psram ? "psram" : "internal");
    return ESP_OK;
}

static esp_err_t c5_frame_store_build_frame(const c5_frame_input_t *input, uint32_t frame_id,
                                            uint32_t session_id, uint8_t device_id,
                                            uint8_t *out_buffer, size_t capacity, size_t *out_len)
{
    if (input == NULL || out_buffer == NULL || out_len == NULL || input->csi_data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (input->csi_data_len > CSI_SPI_MAX_CSI_DATA_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t total_len = sizeof(csi_spi_frame_hdr_t) + input->csi_data_len + CSI_SPI_FRAME_CRC_SIZE;
    if (total_len > capacity) {
        return ESP_ERR_INVALID_SIZE;
    }

    csi_spi_frame_hdr_t header = {
        .magic = CSI_SPI_FRAME_MAGIC,
        .version = CSI_SPI_PROTOCOL_VERSION,
        .header_len = sizeof(csi_spi_frame_hdr_t),
        .total_len = (uint16_t)total_len,
        .device_id = device_id,
        .flags = 0,
        .session_id = session_id,
        .frame_id = frame_id,
        .tx_seq = input->tx_seq,
        .local_timestamp_us = input->local_timestamp_us,
        .rssi = input->rssi,
        .noise_floor = input->noise_floor,
        .rate = input->rate,
        .channel = input->channel,
        .sig_len = input->sig_len,
        .rx_state = input->rx_state,
        .fft_gain = input->fft_gain,
        .agc_gain = input->agc_gain,
        .csi_format = 0,
        .csi_data_len = input->csi_data_len,
        .reserved0 = 0,
        .header_crc16 = 0,
    };

    memcpy(header.source_mac, input->source_mac, sizeof(header.source_mac));

    if (input->first_word_invalid) {
        header.flags |= CSI_SPI_FRAME_FLAG_FIRST_WORD_INVALID;
    }
    if (input->seq_valid) {
        header.flags |= CSI_SPI_FRAME_FLAG_SEQ_VALID;
    }
    if (input->gain_locked) {
        header.flags |= CSI_SPI_FRAME_FLAG_GAIN_LOCKED;
    }
    if (input->rx_state != 0) {
        header.flags |= CSI_SPI_FRAME_FLAG_RX_STATE_NONZERO;
    }
    if (input->fake_data) {
        header.flags |= CSI_SPI_FRAME_FLAG_FAKE_DATA;
    }

    header.header_crc16 = csi_spi_crc16_ccitt((const uint8_t *)&header,
                                              offsetof(csi_spi_frame_hdr_t, header_crc16));

    memcpy(out_buffer, &header, sizeof(header));
    memcpy(out_buffer + sizeof(header), input->csi_data, input->csi_data_len);

    uint32_t payload_crc = csi_spi_crc32(out_buffer, sizeof(header) + input->csi_data_len);
    memcpy(out_buffer + sizeof(header) + input->csi_data_len, &payload_crc, sizeof(payload_crc));

    *out_len = total_len;
    return ESP_OK;
}

/**
 * @brief 清空最近一次通过 `GET_STATUS` 对外公布的最老帧快照。
 *
 * retention window 负责长期保留一段 `frame_id` 连续窗口，但在窗口长期
 * 满载时，“刚公布的最老帧”可能会在主机下一条 `READ_FRAME` 抵达前就被
 * 新帧覆盖。这里额外保留一份最近公布快照，用于稳定 `GET_STATUS ->
 * READ_FRAME` 这一跳的读取目标。
 */
static void c5_frame_store_clear_published_frame_locked(void)
{
    s_frame_store.published_frame_valid = false;
    s_frame_store.published_frame_id = 0;
    s_frame_store.published_frame_len = 0;
}

/**
 * @brief 缓存当前对外公布的最老保留帧。
 *
 * 该快照只服务于“主机刚拿到状态就立即读取”的短时间窗口，不改变
 * retention window 自身的保留/回收语义。
 *
 * @param[in] slot 当前最老保留槽位
 */
static void c5_frame_store_cache_published_frame_locked(const c5_frame_slot_t *slot)
{
    if (slot == NULL || !slot->valid || slot->frame_len > sizeof(s_frame_store.published_frame_bytes)) {
        c5_frame_store_clear_published_frame_locked();
        return;
    }

    memcpy(s_frame_store.published_frame_bytes, slot->bytes, slot->frame_len);
    s_frame_store.published_frame_valid = true;
    s_frame_store.published_frame_id = slot->frame_id;
    s_frame_store.published_frame_len = slot->frame_len;
}

/**
 * @brief 根据相对偏移读取当前保留窗口中的槽位。
 *
 * 这里的 `offset=0` 始终表示最老保留帧，`offset=frame_count-1` 表示
 * 最新保留帧。环形数组的线性化访问统一经由这个助手完成，避免各处
 * 重复手写取模逻辑。
 *
 * @param[in] offset 相对当前窗口头部的偏移
 *
 * @return
 *      - 非空: 对应槽位
 *      - NULL: 偏移越界或窗口未初始化
 */
static c5_frame_slot_t *c5_frame_store_get_slot_by_offset_locked(uint8_t offset)
{
    uint8_t index;

    if (s_frame_store.slots == NULL || offset >= s_frame_store.frame_count) {
        return NULL;
    }

    index = (uint8_t)((s_frame_store.head_index + offset) % C5_FRAME_STORE_QUEUE_DEPTH);
    return &s_frame_store.slots[index];
}

/**
 * @brief 清理单个槽位的元信息。
 *
 * 保留 `bytes` 内容不额外清零，是为了避免在高频回收路径上产生不必要
 * 的大块内存写入；是否有效完全由 `valid` 与 `frame_len` 控制。
 *
 * @param[in,out] slot 目标槽位
 */
static void c5_frame_store_reset_slot_locked(c5_frame_slot_t *slot)
{
    if (slot == NULL) {
        return;
    }

    slot->valid = false;
    slot->acked = false;
    slot->frame_id = 0;
    slot->frame_len = 0;
    slot->tx_seq = 0;
    slot->local_timestamp_us = 0;
}

/**
 * @brief 释放当前最老保留槽位。
 *
 * 该函数既用于“覆盖写入时淘汰最老未确认帧”，也用于“连续 ACK 前缀
 * 成熟后回收已确认帧”。只有在确实淘汰未确认旧帧时才累计 `dropped_frames`。
 *
 * @param[in] count_as_drop 是否将本次释放计为丢弃未确认帧
 */
static void c5_frame_store_release_oldest_locked(bool count_as_drop)
{
    c5_frame_slot_t *oldest = NULL;

    if (s_frame_store.frame_count == 0 || s_frame_store.slots == NULL) {
        return;
    }

    oldest = &s_frame_store.slots[s_frame_store.head_index];
    if (oldest->valid) {
        if (s_frame_store.total_retained_bytes >= oldest->frame_len) {
            s_frame_store.total_retained_bytes -= (uint32_t)oldest->frame_len;
        } else {
            s_frame_store.total_retained_bytes = 0;
        }

        if (count_as_drop && !oldest->acked) {
            s_frame_store.dropped_frames++;
        }
    } else {
        ESP_LOGW(TAG, "release oldest found invalid slot: head=%u count=%u",
                 s_frame_store.head_index, s_frame_store.frame_count);
    }

    c5_frame_store_reset_slot_locked(oldest);
    s_frame_store.head_index = (uint8_t)((s_frame_store.head_index + 1U) % C5_FRAME_STORE_QUEUE_DEPTH);
    s_frame_store.frame_count--;
}

/**
 * @brief 回收当前窗口头部连续已 ACK 的槽位。
 *
 * 该策略是“保留窗口 + ACK 回收”模型的关键：
 * - 任意帧都可以先被标记 ACK
 * - 只有当 ACK 形成从窗口头部开始的连续前缀时，存储空间才真正释放
 *
 * 这样既支持当前的顺序消费，也为后续可能的乱序读取/ACK 保留扩展空间。
 */
static void c5_frame_store_reclaim_acked_prefix_locked(void)
{
    while (s_frame_store.frame_count > 0) {
        c5_frame_slot_t *oldest = &s_frame_store.slots[s_frame_store.head_index];

        if (!oldest->valid) {
            ESP_LOGW(TAG, "reclaim acked prefix found invalid slot: head=%u count=%u",
                     s_frame_store.head_index, s_frame_store.frame_count);
            c5_frame_store_release_oldest_locked(false);
            continue;
        }

        if (!oldest->acked) {
            break;
        }

        c5_frame_store_release_oldest_locked(false);
    }
}

/**
 * @brief 在当前保留窗口中查找指定 `frame_id` 对应的槽位。
 *
 * @param[in] frame_id 目标帧号
 *
 * @return
 *      - 非空: 找到的帧槽位
 *      - NULL: 当前窗口中不存在该帧
 */
static c5_frame_slot_t *c5_frame_store_find_slot_locked(uint32_t frame_id)
{
    for (uint8_t offset = 0; offset < s_frame_store.frame_count; ++offset) {
        c5_frame_slot_t *slot = c5_frame_store_get_slot_by_offset_locked(offset);

        if (slot != NULL && slot->valid && slot->frame_id == frame_id) {
            return slot;
        }
    }

    return NULL;
}

/**
 * @brief 查找指定帧号在当前保留窗口中的相对偏移。
 *
 * 批量读取需要从命中的槽位继续向后顺序组包，因此这里返回 offset 而
 * 不只是槽位指针。offset 仍以当前 `head_index` 为 0 起点。
 */
static bool c5_frame_store_find_slot_offset_locked(uint32_t frame_id, uint8_t *out_offset)
{
    for (uint8_t offset = 0; offset < s_frame_store.frame_count; ++offset) {
        c5_frame_slot_t *slot = c5_frame_store_get_slot_by_offset_locked(offset);

        if (slot != NULL && slot->valid && slot->frame_id == frame_id) {
            if (out_offset != NULL) {
                *out_offset = offset;
            }
            return true;
        }
    }

    return false;
}

/**
 * @brief 在窗口已满时淘汰当前最老未确认帧。
 *
 * 到达该路径说明 SPI 主机的排空速度仍赶不上 C5 的产帧速度。这里记录
 * 一条带 `frame_id` 的告警，便于联调时确认到底是偶发波峰还是稳定过载。
 */
static void c5_frame_store_drop_oldest_retained_locked(void)
{
    c5_frame_slot_t *oldest = NULL;

    if (s_frame_store.frame_count == 0 || s_frame_store.slots == NULL) {
        return;
    }

    oldest = &s_frame_store.slots[s_frame_store.head_index];
    if (oldest->valid) {
        ESP_LOGW(TAG,
                 "drop oldest retained frame: frame=%" PRIu32 " len=%u acked=%d retained=%u retained_bytes=%" PRIu32,
                 oldest->frame_id,
                 (unsigned)oldest->frame_len,
                 oldest->acked,
                 s_frame_store.frame_count,
                 s_frame_store.total_retained_bytes);
    }

    c5_frame_store_release_oldest_locked(true);
}

static esp_err_t c5_frame_store_push_locked(const c5_frame_input_t *input)
{
    uint8_t tail_index;
    c5_frame_slot_t *slot = NULL;
    size_t frame_len = 0;
    uint32_t frame_id = s_frame_store.next_frame_id++;

    if (s_frame_store.slots == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    c5_frame_store_reclaim_acked_prefix_locked();

    if (s_frame_store.frame_count >= C5_FRAME_STORE_QUEUE_DEPTH) {
        c5_frame_store_drop_oldest_retained_locked();
    }

    tail_index = (uint8_t)((s_frame_store.head_index + s_frame_store.frame_count) % C5_FRAME_STORE_QUEUE_DEPTH);
    slot = &s_frame_store.slots[tail_index];

    ESP_RETURN_ON_ERROR(c5_frame_store_build_frame(input,
                                                   frame_id,
                                                   s_frame_store.session_id,
                                                   c5_board_identity_get_compat_device_id(),
                                                   slot->bytes, sizeof(slot->bytes), &frame_len),
                        TAG, "build frame failed");

    slot->valid = true;
    slot->acked = false;
    slot->frame_id = frame_id;
    slot->frame_len = frame_len;
    slot->tx_seq = input->tx_seq;
    slot->local_timestamp_us = input->local_timestamp_us;

    s_frame_store.total_retained_bytes += (uint32_t)frame_len;
    s_frame_store.frame_count++;
    return ESP_OK;
}

esp_err_t c5_frame_store_init(uint8_t source_mode)
{
    c5_frame_store_release_dynamic_storage();
    memset(&s_frame_store, 0, sizeof(s_frame_store));
    s_frame_store.lock = xSemaphoreCreateMutexStatic(&s_frame_store.lock_storage);
    if (s_frame_store.lock == NULL) {
        return ESP_FAIL;
    }

    s_frame_store.source_mode = source_mode;
    s_frame_store.session_id = esp_random();
    s_frame_store.next_frame_id = 1;
    s_frame_store.next_fake_seq = 1;
    ESP_RETURN_ON_ERROR(c5_frame_store_alloc_dynamic_storage(), TAG, "alloc frame store failed");
    return ESP_OK;
}

esp_err_t c5_frame_store_push_sample(const c5_frame_input_t *input)
{
    esp_err_t ret;

    if (input == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    ret = c5_frame_store_push_locked(input);
    xSemaphoreGive(s_frame_store.lock);
    return ret;
}

/**
 * @brief 填充一段用于 SPI 联调的假 CSI 原始字节流。
 *
 * 假数据模式的目标不是模拟真实信道，而是稳定验证：
 * - 读到的是新帧而不是重复帧
 * - 原始字节在主从两端传输后没有被截断或全部归零
 * - 后续若要接入 CSI 解析，已有一段结构稳定的样本序列可供联调
 *
 * @param[out] buffer 输出缓冲区
 * @param[in] len 缓冲区长度
 * @param[in] frame_seq 当前假帧序号
 */
static void c5_frame_store_fill_fake_csi_payload(uint8_t *buffer, size_t len, uint32_t frame_seq)
{
    uint8_t phase_offset = (uint8_t)(frame_seq & 0x0FU);
    int16_t base_value = (int16_t)(int8_t)C5_FAKE_CSI_FILL_VALUE;

    if (buffer == NULL || len == 0) {
        return;
    }

    for (size_t i = 0; i < len; ++i) {
        int16_t sample = (int16_t)(((int)(i % 32U) - 16) * 4);

        if ((i & 1U) == 0U) {
            sample = (int16_t)(sample + (int16_t)(int8_t)phase_offset);
        } else {
            sample = (int16_t)(-sample + (int16_t)(frame_seq & 0x07U));
        }

        sample += base_value;

        if (sample > 127) {
            sample = 127;
        } else if (sample < -128) {
            sample = -128;
        }

        buffer[i] = (uint8_t)(int8_t)sample;
    }
}

esp_err_t c5_frame_store_push_fake_frame(void)
{
    static uint8_t fake_csi_data[C5_FAKE_CSI_DATA_LEN];
    c5_frame_input_t input = {
        .rssi = -42,
        .noise_floor = -96,
        .rate = 0,
        .channel = 11,
        .sig_len = C5_FAKE_CSI_DATA_LEN,
        .rx_state = 0,
        .fft_gain = 0,
        .agc_gain = 0,
        .first_word_invalid = false,
        .seq_valid = true,
        .gain_locked = false,
        .fake_data = true,
        .csi_data = fake_csi_data,
        .csi_data_len = C5_FAKE_CSI_DATA_LEN,
    };
    esp_err_t ret;

    c5_board_identity_get_fake_source_mac(input.source_mac);

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    input.tx_seq = s_frame_store.next_fake_seq++;
    input.local_timestamp_us = (uint32_t)esp_timer_get_time();
    input.rssi = (int8_t)(-42 - (int8_t)(input.tx_seq % 6U));
    input.noise_floor = (int8_t)(-96 + (int8_t)(input.tx_seq % 3U));
    input.rate = (uint8_t)(input.tx_seq & 0x07U);
    input.fft_gain = (uint8_t)(16U + (input.tx_seq & 0x0FU));
    input.agc_gain = (uint8_t)(24U + (input.tx_seq & 0x1FU));
    input.gain_locked = ((input.tx_seq % 8U) == 0U);
    c5_frame_store_fill_fake_csi_payload(fake_csi_data, sizeof(fake_csi_data), input.tx_seq);

    ret = c5_frame_store_push_locked(&input);
    xSemaphoreGive(s_frame_store.lock);

#if C5_FAKE_CSI_LOG_ENABLE
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "fake csi frame seq=%" PRIu32 " len=%u rssi=%d noise=%d rate=%u fft=%u agc=%u",
                 input.tx_seq,
                 (unsigned)input.csi_data_len,
                 input.rssi,
                 input.noise_floor,
                 input.rate,
                 input.fft_gain,
                 input.agc_gain);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, fake_csi_data, input.csi_data_len, ESP_LOG_INFO);
    }
#endif

    return ret;
}

void c5_frame_store_clear_frames(void)
{
    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    if (s_frame_store.slots != NULL) {
        for (uint8_t index = 0; index < C5_FRAME_STORE_QUEUE_DEPTH; ++index) {
            c5_frame_store_reset_slot_locked(&s_frame_store.slots[index]);
        }
    }

    s_frame_store.total_retained_bytes = 0;
    s_frame_store.head_index = 0;
    s_frame_store.frame_count = 0;
    c5_frame_store_clear_published_frame_locked();

    xSemaphoreGive(s_frame_store.lock);
}

void c5_frame_store_reset_session(uint8_t source_mode)
{
    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    if (s_frame_store.slots != NULL) {
        for (uint8_t index = 0; index < C5_FRAME_STORE_QUEUE_DEPTH; ++index) {
            c5_frame_store_reset_slot_locked(&s_frame_store.slots[index]);
        }
    }

    s_frame_store.source_mode = source_mode;
    s_frame_store.session_id = esp_random();
    s_frame_store.next_frame_id = 1;
    s_frame_store.next_fake_seq = 1;
    s_frame_store.dropped_frames = 0;
    s_frame_store.total_retained_bytes = 0;
    s_frame_store.head_index = 0;
    s_frame_store.frame_count = 0;
    c5_frame_store_clear_published_frame_locked();

    xSemaphoreGive(s_frame_store.lock);
}

esp_err_t c5_frame_store_read_frame(uint32_t frame_id, uint8_t *buffer, size_t capacity,
                                    size_t *frame_len, uint32_t *actual_frame_id)
{
    c5_frame_slot_t *slot = NULL;

    if (buffer == NULL || frame_len == NULL || actual_frame_id == NULL || frame_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (s_frame_store.frame_count == 0) {
        if (s_frame_store.published_frame_valid && s_frame_store.published_frame_id == frame_id) {
            if (s_frame_store.published_frame_len > capacity) {
                xSemaphoreGive(s_frame_store.lock);
                return ESP_ERR_INVALID_SIZE;
            }

            memcpy(buffer, s_frame_store.published_frame_bytes, s_frame_store.published_frame_len);
            *frame_len = s_frame_store.published_frame_len;
            *actual_frame_id = s_frame_store.published_frame_id;
            xSemaphoreGive(s_frame_store.lock);
            return ESP_OK;
        }

        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_NOT_FOUND;
    }

    if (s_frame_store.published_frame_valid && s_frame_store.published_frame_id == frame_id) {
        if (s_frame_store.published_frame_len > capacity) {
            xSemaphoreGive(s_frame_store.lock);
            return ESP_ERR_INVALID_SIZE;
        }

        memcpy(buffer, s_frame_store.published_frame_bytes, s_frame_store.published_frame_len);
        *frame_len = s_frame_store.published_frame_len;
        *actual_frame_id = s_frame_store.published_frame_id;
        xSemaphoreGive(s_frame_store.lock);
        return ESP_OK;
    }

    slot = c5_frame_store_find_slot_locked(frame_id);
    if (slot == NULL || slot->acked) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_ARG;
    }

    if (!slot->valid) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (slot->frame_len > capacity) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(buffer, slot->bytes, slot->frame_len);
    *frame_len = slot->frame_len;
    *actual_frame_id = slot->frame_id;

    xSemaphoreGive(s_frame_store.lock);
    return ESP_OK;
}

/**
 * @brief 将当前保留窗口中的连续未 ACK 帧打包为 burst 响应负载。
 *
 * 该实现只在持锁期间复制固定窗口内的数据，不移动 `head_index`，只有 S3
 * 后续通过 `ACK_FRAME_RANGE` 明确确认后才会释放窗口。这样可以保证主机
 * 校验或链路失败时，下一轮仍能从同一个 `frame_id` 重新读取。
 */
esp_err_t c5_frame_store_read_burst(uint32_t start_frame_id, uint32_t max_frames,
                                    uint8_t *buffer, size_t capacity,
                                    c5_frame_store_burst_result_t *result)
{
    csi_spi_burst_payload_hdr_t *burst_header = (csi_spi_burst_payload_hdr_t *)buffer;
    uint8_t start_offset = 0;
    uint8_t offset = 0;
    size_t cursor = sizeof(csi_spi_burst_payload_hdr_t);
    uint16_t frame_count = 0;

    if (buffer == NULL || result == NULL || max_frames == 0 || capacity < sizeof(*burst_header)) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(result, 0, sizeof(*result));
    memset(buffer, 0, capacity);

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    c5_frame_store_reclaim_acked_prefix_locked();

    if (s_frame_store.frame_count == 0) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_NOT_FOUND;
    }

    if (start_frame_id == 0) {
        start_offset = 0;
    } else if (!c5_frame_store_find_slot_offset_locked(start_frame_id, &start_offset)) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_ARG;
    }

    for (offset = start_offset; offset < s_frame_store.frame_count && frame_count < max_frames; ++offset) {
        c5_frame_slot_t *slot = c5_frame_store_get_slot_by_offset_locked(offset);
        csi_spi_burst_frame_desc_t descriptor = {0};
        size_t required_bytes;

        if (slot == NULL || !slot->valid) {
            break;
        }

        if (slot->acked) {
            if (frame_count == 0) {
                xSemaphoreGive(s_frame_store.lock);
                return ESP_ERR_INVALID_ARG;
            }
            break;
        }

        required_bytes = sizeof(descriptor) + slot->frame_len;
        if (cursor + required_bytes > capacity) {
            if (frame_count == 0) {
                xSemaphoreGive(s_frame_store.lock);
                return ESP_ERR_INVALID_SIZE;
            }
            break;
        }

        descriptor.frame_id = slot->frame_id;
        descriptor.frame_len = (uint16_t)slot->frame_len;
        memcpy(buffer + cursor, &descriptor, sizeof(descriptor));
        cursor += sizeof(descriptor);
        memcpy(buffer + cursor, slot->bytes, slot->frame_len);
        cursor += slot->frame_len;

        if (frame_count == 0) {
            result->first_frame_id = slot->frame_id;
        }
        result->last_frame_id = slot->frame_id;
        result->next_frame_id = slot->frame_id + 1U;
        frame_count++;
    }

    if (frame_count == 0) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_SIZE;
    }

    result->frame_count = frame_count;
    result->payload_len = cursor;
    if ((uint32_t)start_offset + frame_count < s_frame_store.frame_count) {
        result->remaining_frames = (uint16_t)(s_frame_store.frame_count - start_offset - frame_count);
    }

    burst_header->frame_count = result->frame_count;
    burst_header->payload_bytes = (uint16_t)(cursor - sizeof(*burst_header));
    burst_header->first_frame_id = result->first_frame_id;
    burst_header->last_frame_id = result->last_frame_id;
    burst_header->next_frame_id = result->next_frame_id;
    burst_header->remaining_frames = result->remaining_frames;

    xSemaphoreGive(s_frame_store.lock);
    return ESP_OK;
}

esp_err_t c5_frame_store_ack_frame(uint32_t frame_id)
{
    c5_frame_slot_t *slot = NULL;

    if (frame_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (s_frame_store.frame_count == 0) {
        if (s_frame_store.published_frame_valid && s_frame_store.published_frame_id == frame_id) {
            c5_frame_store_clear_published_frame_locked();
            xSemaphoreGive(s_frame_store.lock);
            return ESP_OK;
        }

        xSemaphoreGive(s_frame_store.lock);
        return (frame_id < s_frame_store.next_frame_id) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }

    slot = c5_frame_store_find_slot_locked(frame_id);
    if (slot != NULL) {
        if (!slot->acked) {
            slot->acked = true;
        }

        if (s_frame_store.published_frame_valid && s_frame_store.published_frame_id == frame_id) {
            c5_frame_store_clear_published_frame_locked();
        }

        c5_frame_store_reclaim_acked_prefix_locked();
        xSemaphoreGive(s_frame_store.lock);
        return ESP_OK;
    }

    if (s_frame_store.published_frame_valid && s_frame_store.published_frame_id == frame_id) {
        c5_frame_store_clear_published_frame_locked();
        xSemaphoreGive(s_frame_store.lock);
        return ESP_OK;
    }

    xSemaphoreGive(s_frame_store.lock);
    return (frame_id < s_frame_store.next_frame_id) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

/**
 * @brief 标记一段连续帧已被 S3 消费并回收窗口前缀。
 *
 * 区间内已经被淘汰的旧帧按幂等成功处理；但如果区间包含尚未生成的未来
 * frame_id，则返回参数错误，避免主机因为乱序响应误删后续数据。
 */
esp_err_t c5_frame_store_ack_frame_range(uint32_t first_frame_id, uint32_t last_frame_id)
{
    if (first_frame_id == 0 || last_frame_id == 0 || first_frame_id > last_frame_id) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (last_frame_id >= s_frame_store.next_frame_id) {
        xSemaphoreGive(s_frame_store.lock);
        return ESP_ERR_INVALID_ARG;
    }

    for (uint8_t offset = 0; offset < s_frame_store.frame_count; ++offset) {
        c5_frame_slot_t *slot = c5_frame_store_get_slot_by_offset_locked(offset);

        if (slot == NULL || !slot->valid) {
            continue;
        }

        if (slot->frame_id < first_frame_id || slot->frame_id > last_frame_id) {
            continue;
        }

        slot->acked = true;
    }

    if (s_frame_store.published_frame_valid
            && s_frame_store.published_frame_id >= first_frame_id
            && s_frame_store.published_frame_id <= last_frame_id) {
        c5_frame_store_clear_published_frame_locked();
    }

    c5_frame_store_reclaim_acked_prefix_locked();
    xSemaphoreGive(s_frame_store.lock);
    return ESP_OK;
}

void c5_frame_store_reset_stats(void)
{
    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_frame_store.dropped_frames = 0;
    xSemaphoreGive(s_frame_store.lock);
}

void c5_frame_store_get_status(c5_frame_store_status_t *status)
{
    c5_frame_slot_t *oldest = NULL;
    c5_frame_slot_t *newest = NULL;

    if (status == NULL) {
        return;
    }

    memset(status, 0, sizeof(*status));

    if (xSemaphoreTake(s_frame_store.lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    c5_frame_store_reclaim_acked_prefix_locked();

    status->source_mode = s_frame_store.source_mode;
    status->session_id = s_frame_store.session_id;
    status->dropped_frames = s_frame_store.dropped_frames;
    status->retained_frames = s_frame_store.frame_count;
    status->retained_bytes = s_frame_store.total_retained_bytes;

    if (s_frame_store.frame_count > 0) {
        oldest = c5_frame_store_get_slot_by_offset_locked(0);
        newest = c5_frame_store_get_slot_by_offset_locked((uint8_t)(s_frame_store.frame_count - 1U));

        if (oldest != NULL && oldest->valid) {
            status->oldest_retained_frame_id = oldest->frame_id;
            status->oldest_retained_frame_len = (uint16_t)oldest->frame_len;
            status->oldest_local_timestamp_us = oldest->local_timestamp_us;
            status->oldest_tx_seq = oldest->tx_seq;
            c5_frame_store_cache_published_frame_locked(oldest);
        }

        if (newest != NULL && newest->valid) {
            status->newest_retained_frame_id = newest->frame_id;
            status->newest_retained_frame_len = (uint16_t)newest->frame_len;
        }
    } else {
        c5_frame_store_clear_published_frame_locked();
    }

    xSemaphoreGive(s_frame_store.lock);
}

uint32_t c5_frame_store_get_session_id(void)
{
    return s_frame_store.session_id;
}
