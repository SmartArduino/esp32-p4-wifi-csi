#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/**
 * @file csi_spi_protocol.h
 * @brief C5 <-> S3 CSI SPI 协议公共定义。
 *
 * 本头文件仅定义“线协议”相关内容：
 * - 命令/状态码
 * - 请求与响应头
 * - CSI 数据帧头
 * - CRC 与初始化/校验辅助函数
 *
 * 设计目标是让 C5 端（Slave）和 S3 端（Master）共享同一份协议定义，
 * 避免字段语义漂移。所有结构体均使用 packed，确保线上传输布局一致。
 */

/** @brief 当前协议版本号。两端不一致时应拒绝处理。 */
#define CSI_SPI_PROTOCOL_VERSION         4U
/** @brief 请求头magic number，用于快速识别请求包。 */
#define CSI_SPI_REQ_MAGIC                0xA55AU
/** @brief 响应头magic number，用于快速识别响应包。 */
#define CSI_SPI_RESP_MAGIC               0x5AA5U
/** @brief CSI 帧头magic number，用于识别 READ_FRAME 返回的数据帧。 */
#define CSI_SPI_FRAME_MAGIC              0x4353U

/**
 * @brief 单次 SPI 事务传输容量（字节）。
 *
 * 该容量需覆盖请求/响应头及必要负载，READ_FRAME 时需确保能承载
 * “帧头 + CSI 数据 + 帧 CRC32”。
 */
#define CSI_SPI_TRANSFER_CAPACITY        1024U
/** @brief 单帧 CSI 负载允许的最大字节数。 */
#define CSI_SPI_MAX_CSI_DATA_LEN         512U
/**
 * @brief 历史兼容保留的默认队列深度常量。
 *
 * 当前设备实际队列深度已改为由各工程自行配置，例如 `C5-Receiver`
 * 使用 `C5_FRAME_STORE_QUEUE_DEPTH`。该宏保留仅为兼容旧代码与文档，
 * 不再代表所有设备的真实运行时缓冲深度。
 */
#define CSI_SPI_QUEUE_DEPTH              8U
/** @brief 帧尾 CRC32 字节数。 */
#define CSI_SPI_FRAME_CRC_SIZE           4U

/** @brief 数据来源为真实 Wi-Fi CSI。 */
#define CSI_SPI_SOURCE_MODE_WIFI         0U
/** @brief 数据来源为假数据生成器。 */
#define CSI_SPI_SOURCE_MODE_FAKE         1U

/** @brief 特性位：读取帧后需要主机显式 ACK。 */
#define CSI_SPI_FEATURE_ACK_REQUIRED     (1UL << 0)
/** @brief 特性位：当前设备支持假数据源模式。 */
#define CSI_SPI_FEATURE_FAKE_SOURCE      (1UL << 1)
/** @brief 特性位：当前设备支持主机显式启动/停止采集。 */
#define CSI_SPI_FEATURE_CAPTURE_CONTROL  (1UL << 2)
/** @brief 特性位：当前设备支持由主机下发 Receiver 运行期配置。 */
#define CSI_SPI_FEATURE_RECEIVER_CONFIG  (1UL << 3)
/** @brief 特性位：当前设备支持批量读取与连续区间 ACK。 */
#define CSI_SPI_FEATURE_BURST_READ       (1UL << 4)

/** @brief 帧标志位：首个 CSI 复数点无效。 */
#define CSI_SPI_FRAME_FLAG_FIRST_WORD_INVALID  (1U << 0)
/** @brief 帧标志位：tx_seq 字段有效。 */
#define CSI_SPI_FRAME_FLAG_SEQ_VALID           (1U << 1)
/** @brief 帧标志位：增益为锁定模式。 */
#define CSI_SPI_FRAME_FLAG_GAIN_LOCKED         (1U << 2)
/** @brief 帧标志位：接收状态机非零（存在异常/特殊状态）。 */
#define CSI_SPI_FRAME_FLAG_RX_STATE_NONZERO    (1U << 3)
/** @brief 帧标志位：本帧为假数据。 */
#define CSI_SPI_FRAME_FLAG_FAKE_DATA           (1U << 4)

/**
 * @brief 主机下发给从机的命令定义。
 *
 * 典型流程：
 * 1) GET_INFO: 获取设备能力
 * 2) GET_STATUS: 轮询队列状态
 * 3) READ_FRAME: 按 frame_id 读取完整帧
 * 4) ACK_FRAME: 确认已消费该帧
 * 5) START_CAPTURE: 开始向帧缓冲发布采样
 * 6) STOP_CAPTURE: 停止向帧缓冲发布采样
 * 7) RESET_STATS: 清空统计计数
 * 8) SET_RECEIVER_CONFIG: 写入待应用的 Receiver 配置
 * 9) APPLY_RECEIVER_CONFIG: 应用待配置，重建 Wi-Fi/CSI 接收链路
 * 10) GET_RECEIVER_CONFIG: 读取当前生效或待应用的 Receiver 配置
 * 11) READ_FRAMES_BURST: 从指定 frame_id 开始批量读取连续帧
 * 12) ACK_FRAME_RANGE: 确认一段连续 frame_id 已被主机消费
 */
typedef enum {
    CSI_SPI_CMD_GET_INFO = 1,
    CSI_SPI_CMD_GET_STATUS = 2,
    CSI_SPI_CMD_READ_FRAME = 3,
    CSI_SPI_CMD_ACK_FRAME = 4,
    CSI_SPI_CMD_START_CAPTURE = 5,
    CSI_SPI_CMD_STOP_CAPTURE = 6,
    CSI_SPI_CMD_RESET_STATS = 7,
    CSI_SPI_CMD_SET_RECEIVER_CONFIG = 8,
    CSI_SPI_CMD_APPLY_RECEIVER_CONFIG = 9,
    CSI_SPI_CMD_GET_RECEIVER_CONFIG = 10,
    CSI_SPI_CMD_READ_FRAMES_BURST = 11,
    CSI_SPI_CMD_ACK_FRAME_RANGE = 12,
} csi_spi_cmd_t;

/** @brief 从机响应状态码。 */
typedef enum {
    /** 命令执行成功。 */
    CSI_SPI_STATUS_OK = 0,
    /** 队列为空或无可读帧。 */
    CSI_SPI_STATUS_EMPTY = 1,
    /** 不支持的命令。 */
    CSI_SPI_STATUS_BAD_CMD = 2,
    /** 参数非法（如 frame_id 不存在）。 */
    CSI_SPI_STATUS_BAD_ARG = 3,
    /** CRC 校验失败。 */
    CSI_SPI_STATUS_CRC_ERR = 4,
    /** 设备暂不可用（初始化中/资源未就绪）。 */
    CSI_SPI_STATUS_NOT_READY = 5,
    /** 设备内部错误。 */
    CSI_SPI_STATUS_INTERNAL_ERR = 6,
    /** 当前状态不允许执行该命令。 */
    CSI_SPI_STATUS_BAD_STATE = 7,
} csi_spi_status_t;

/** @brief Receiver 尚未收到可用配置。 */
#define CSI_SPI_RECEIVER_STATE_WAIT_CONFIG       0U
/** @brief Receiver 已完成配置，当前未发布采样。 */
#define CSI_SPI_RECEIVER_STATE_CONFIGURED_IDLE   1U
/** @brief Receiver 正在发布 CSI 采样。 */
#define CSI_SPI_RECEIVER_STATE_CAPTURING         2U
/** @brief Receiver 正在重建 Wi-Fi/CSI 链路。 */
#define CSI_SPI_RECEIVER_STATE_RECONFIGURING     3U
/** @brief Receiver 配置或重配置失败。 */
#define CSI_SPI_RECEIVER_STATE_ERROR             4U

#define CSI_SPI_WIFI_BAND_2G                     0U
#define CSI_SPI_WIFI_BAND_5G                     1U
#define CSI_SPI_WIFI_BANDWIDTH_HT20              20U
#define CSI_SPI_WIFI_BANDWIDTH_HT40              40U
#define CSI_SPI_WIFI_SECOND_CHAN_NONE            0U
#define CSI_SPI_WIFI_SECOND_CHAN_BELOW           1U
#define CSI_SPI_WIFI_SECOND_CHAN_ABOVE           2U
#define CSI_SPI_WIFI_PROTOCOL_11N                (1U << 0)
#define CSI_SPI_WIFI_PROTOCOL_11AX               (1U << 1)
#define CSI_SPI_ESPNOW_PHY_HT20                  0U  /**< ESP-NOW 物理层：HT20。 */
#define CSI_SPI_ESPNOW_PHY_HT40                  1U  /**< ESP-NOW 物理层：HT40。 */
#define CSI_SPI_ESPNOW_PHY_HE20                  2U  /**< ESP-NOW 物理层：HE20。 */
#define CSI_SPI_ESPNOW_RATE_MCS0_LGI             0U  /**< ESP-NOW 速率：MCS0 长保护间隔。 */


/** @brief APPLY_RECEIVER_CONFIG：应用后立即开始采集。 */
#define CSI_SPI_APPLY_RECEIVER_CONFIG_FLAG_START_AFTER_APPLY  (1UL << 0)

/**
 * @brief 请求头（Master -> Slave）。
 *
 * 约定：
 * - 常规轮询/读帧命令 payload_len 为 0（命令参数通过 arg0/arg1 传递）。
 * - 配置类命令可携带 payload，payload 长度由 payload_len 指定。
 * - crc16 覆盖从头到 crc16 之前的所有字节。
 */
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t version;
    uint8_t cmd;
    uint16_t payload_len;
    uint16_t seq;
    uint32_t arg0;
    uint32_t arg1;
    uint16_t crc16;
    uint16_t reserved;
} csi_spi_req_hdr_t;

/**
 * @brief 响应头（Slave -> Master）。
 *
 * `device_id` 字段当前仅作为兼容旧日志/旧工具的轻量提示值保留；
 * 对于多 C5 汇聚场景，主机应以“当前片选槽位 + GET_INFO.board_uid”
 * 做真实设备识别。`session_id` 用于主机侧会话隔离，`echoed_seq`
 * 用于请求-响应匹配。
 */
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t version;
    uint8_t status;
    uint16_t payload_len;
    uint8_t device_id;
    uint8_t flags;
    uint16_t echoed_seq;
    uint32_t session_id;
    uint16_t crc16;
    uint16_t reserved;
} csi_spi_resp_hdr_t;

/** @brief GET_INFO 命令的负载结构。 */
typedef struct __attribute__((packed)) {
    /** 当前物理板的稳定唯一标识（由 C5 实际 Wi-Fi STA MAC 派生）。 */
    uint64_t board_uid;
    /** 数据源模式（WIFI/FAKE）。 */
    uint8_t source_mode;
    /** 预留字节，便于后续扩展。 */
    uint8_t reserved0;
    /** 设备侧帧队列深度。 */
    uint16_t queue_depth;
    /** 设备可提供的最大单帧大小。 */
    uint16_t max_frame_size;
    /** 单次 SPI 事务容量。 */
    uint16_t transfer_capacity;
    /** 特性位集合，见 CSI_SPI_FEATURE_*。 */
    uint32_t features;
} csi_spi_info_payload_t;

/** @brief GET_STATUS 命令的负载结构。 */
typedef struct __attribute__((packed)) {
    /** 设备运行时长（毫秒）。 */
    uint32_t uptime_ms;
    /**
     * @brief 当前保留窗口内仍占用存储资源的帧数。
     *
     * 该计数反映的是 C5 端 retention window 的实际占用，用于观察
     * 缓冲压力。顺序消费场景下它通常等价于“待读帧数”；若未来引入
     * 乱序读取/ACK，则其中可能包含“已 ACK 但尚未形成可回收前缀”的帧。
     */
    uint32_t retained_frames;
    /** 当前保留窗口占用的总字节数。 */
    uint32_t retained_bytes;
    /** 累计丢弃的未确认帧计数。 */
    uint32_t dropped_frames;
    /** 当前最老保留帧号，也是顺序消费者的优先读取目标。 */
    uint32_t oldest_retained_frame_id;
    /** 当前最新保留帧号，用于观察窗口尾部推进情况。 */
    uint32_t newest_retained_frame_id;
    /** 当前最老保留帧长度。 */
    uint16_t oldest_retained_frame_len;
    /** 当前最新保留帧长度。 */
    uint16_t newest_retained_frame_len;
    /** 当前最老保留帧的本地时间戳（微秒）。 */
    uint32_t oldest_local_timestamp_us;
    /** 当前最老保留帧的业务序号。 */
    uint32_t oldest_tx_seq;
    /** Receiver 当前状态，见 `CSI_SPI_RECEIVER_STATE_*`。 */
    uint8_t receiver_state;
    /** 当前 Receiver 是否已经应用过有效配置。 */
    uint8_t receiver_configured;
    uint16_t reserved0;
    /** 当前生效的 Receiver 配置版本。 */
    uint32_t active_config_version;
} csi_spi_status_payload_t;

/**
 * @brief Receiver 运行期配置。
 *
 * 该结构用于 S3 通过 SPI 向 C5 下发“接收端 Wi-Fi/CSI 配置”。配置不在
 * C5 侧持久化；S3 是配置权威，C5 上电后默认等待 S3 下发。
 *
 * `payload_crc32` 覆盖本结构从起始到 `payload_crc32` 前的全部字段。
 */
typedef struct __attribute__((packed)) {
    uint16_t struct_size;
    uint16_t reserved0;
    uint32_t config_version;
    uint8_t source_mode;
    uint8_t wifi_band;
    uint8_t channel;
    uint8_t bandwidth;
    uint8_t second_channel;
    uint8_t protocol_flags;
    uint8_t esp_now_phymode;
    uint8_t esp_now_rate;
    uint8_t force_lltf;
    uint8_t acquire_ht20;
    uint8_t acquire_ht40;
    uint8_t acquire_vht;
    uint8_t acquire_he_su;
    uint8_t acquire_he_mu;
    uint8_t dump_ack;
    uint8_t gain_control_enabled;
    uint16_t gain_lock_after_frames;
    uint8_t source_mac[6];
    uint8_t reserved1[6];
    uint32_t payload_crc32;
} csi_spi_receiver_config_payload_t;

/** @brief Receiver 配置命令返回的状态快照。 */
typedef struct __attribute__((packed)) {
    uint8_t receiver_state;
    uint8_t configured;
    uint16_t reserved0;
    uint32_t active_config_version;
    uint32_t pending_config_version;
} csi_spi_receiver_config_status_payload_t;

/**
 * @brief READ_FRAMES_BURST 响应负载头。
 *
 * 响应负载布局为：
 * [csi_spi_burst_payload_hdr_t]
 * [csi_spi_burst_frame_desc_t][完整 CSI frame bytes]
 * [csi_spi_burst_frame_desc_t][完整 CSI frame bytes]...
 *
 * `next_frame_id` 是本次成功返回的最后一帧之后的连续候选帧号；
 * `remaining_frames` 是 C5 在组包时估算的后续剩余保留帧数量，用于 S3
 * 判断是否应该在同一轮继续发起下一次 burst。
 */
typedef struct __attribute__((packed)) {
    uint16_t frame_count;
    uint16_t payload_bytes;
    uint32_t first_frame_id;
    uint32_t last_frame_id;
    uint32_t next_frame_id;
    uint16_t remaining_frames;
    uint16_t reserved0;
} csi_spi_burst_payload_hdr_t;

/** @brief READ_FRAMES_BURST 中单帧条目的描述头。 */
typedef struct __attribute__((packed)) {
    uint32_t frame_id;
    uint16_t frame_len;
    uint16_t reserved0;
} csi_spi_burst_frame_desc_t;

/**
 * @brief READ_FRAME 返回的数据帧头。
 *
 * 帧布局：
 * [csi_spi_frame_hdr_t][csi_data_len 字节 CSI 数据][4 字节 CRC32]
 *
 * 注意：
 * - total_len 是“整帧字节数”，包含头、CSI 数据、CRC32。
 * - header_crc16 仅保护帧头字段，不覆盖 CSI 负载。
 * - 帧尾 CRC32 保护“帧头 + CSI 负载”。
 */
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t version;
    uint8_t header_len;
    uint16_t total_len;
    /** 兼容旧字段保留的轻量提示值，不应用于主机侧真实设备识别。 */
    uint8_t device_id;
    uint8_t flags;
    uint32_t session_id;
    uint32_t frame_id;
    uint32_t tx_seq;
    uint32_t local_timestamp_us;
    uint8_t source_mac[6];
    int8_t rssi;
    int8_t noise_floor;
    uint8_t rate;
    uint8_t channel;
    uint16_t sig_len;
    uint8_t rx_state;
    uint8_t fft_gain;
    uint8_t agc_gain;
    /**
     * @brief CSI 格式预留字段。
     *
     * 当前实现固定填 0，尚不编码 bandwidth、secondary channel、
     * PHY format、STBC 或 CSI 有效位。离线解析必须结合 Receiver
     * 配置和 `csi_data_len` 推断子载波语义。
     */
    uint8_t csi_format;
    uint16_t csi_data_len;
    uint8_t reserved0;
    uint16_t header_crc16;
} csi_spi_frame_hdr_t;

/** @brief 帧固定开销（帧头 + 帧尾 CRC32）。 */
#define CSI_SPI_FRAME_OVERHEAD_BYTES     (sizeof(csi_spi_frame_hdr_t) + CSI_SPI_FRAME_CRC_SIZE)
/** @brief 协议允许的最大整帧大小。 */
#define CSI_SPI_MAX_FRAME_SIZE           (CSI_SPI_FRAME_OVERHEAD_BYTES + CSI_SPI_MAX_CSI_DATA_LEN)

/**
 * @brief 将字节数向上对齐到 4 字节边界。
 *
 * @param[in] value 原始字节数。
 * @return 对齐后的字节数。
 */
static inline size_t csi_spi_align4(size_t value)
{
    return (value + 3U) & ~((size_t)3U);
}

/**
 * @brief 计算 CRC16-CCITT（poly=0x1021, init=0xFFFF）。
 *
 * 用于请求头、响应头和帧头的快速校验。
 *
 * @param[in] data 输入数据指针。
 * @param[in] len  输入长度（字节）。
 * @return CRC16 校验值。
 */
static inline uint16_t csi_spi_crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;

    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            if (crc & 0x8000U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc <<= 1;
            }
        }
    }

    return crc;
}

/**
 * @brief 计算 CRC32（IEEE 802.3, poly=0xEDB88320）。
 *
 * 用于整帧（帧头 + CSI 数据）完整性校验。
 *
 * @param[in] data 输入数据指针。
 * @param[in] len  输入长度（字节）。
 * @return CRC32 校验值。
 */
static inline uint32_t csi_spi_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;

    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            if (crc & 1UL) {
                crc = (crc >> 1) ^ 0xEDB88320UL;
            } else {
                crc >>= 1;
            }
        }
    }

    return crc ^ 0xFFFFFFFFUL;
}

/**
 * @brief 初始化请求头并自动填写头部 CRC16。
 *
 * @param[out] req 请求头对象。
 * @param[in]  cmd 命令码，见 @ref csi_spi_cmd_t 。
 * @param[in]  seq 请求序号，由主机维护递增。
 * @param[in]  arg0 命令参数 0。
 * @param[in]  arg1 命令参数 1。
 */
static inline void csi_spi_init_request(csi_spi_req_hdr_t *req, uint8_t cmd, uint16_t seq, uint32_t arg0, uint32_t arg1)
{
    memset(req, 0, sizeof(*req));
    req->magic = CSI_SPI_REQ_MAGIC;
    req->version = CSI_SPI_PROTOCOL_VERSION;
    req->cmd = cmd;
    req->seq = seq;
    req->arg0 = arg0;
    req->arg1 = arg1;
    req->crc16 = csi_spi_crc16_ccitt((const uint8_t *)req, offsetof(csi_spi_req_hdr_t, crc16));
}

/**
 * @brief 初始化带 payload 的请求头并自动填写头部 CRC16。
 *
 * @param[out] req 请求头对象。
 * @param[in]  cmd 命令码，见 @ref csi_spi_cmd_t 。
 * @param[in]  seq 请求序号，由主机维护递增。
 * @param[in]  arg0 命令参数 0。
 * @param[in]  arg1 命令参数 1。
 * @param[in]  payload_len 请求 payload 长度。
 */
static inline void csi_spi_init_request_with_payload(csi_spi_req_hdr_t *req, uint8_t cmd, uint16_t seq,
                                                     uint32_t arg0, uint32_t arg1, uint16_t payload_len)
{
    csi_spi_init_request(req, cmd, seq, arg0, arg1);
    req->payload_len = payload_len;
    req->crc16 = csi_spi_crc16_ccitt((const uint8_t *)req, offsetof(csi_spi_req_hdr_t, crc16));
}

/**
 * @brief 填写 Receiver 配置 payload 的结构长度和 CRC32。
 *
 * @param[in,out] payload Receiver 配置 payload。
 */
static inline void csi_spi_finalize_receiver_config_payload(csi_spi_receiver_config_payload_t *payload)
{
    payload->struct_size = sizeof(*payload);
    payload->payload_crc32 = csi_spi_crc32((const uint8_t *)payload,
                                           offsetof(csi_spi_receiver_config_payload_t, payload_crc32));
}

/**
 * @brief 校验 Receiver 配置 payload 的结构长度和 CRC32。
 *
 * @param[in] payload Receiver 配置 payload。
 * @return `true` 表示 payload 合法。
 */
static inline bool csi_spi_validate_receiver_config_payload(const csi_spi_receiver_config_payload_t *payload)
{
    if (payload == NULL || payload->struct_size != sizeof(*payload)) {
        return false;
    }

    uint32_t expected_crc = csi_spi_crc32((const uint8_t *)payload,
                                          offsetof(csi_spi_receiver_config_payload_t, payload_crc32));
    return expected_crc == payload->payload_crc32;
}

/**
 * @brief 校验请求头合法性。
 *
 * 校验项：
 * - 指针和最小长度
 * - magic / version / payload_len
 * - 头部 CRC16
 *
 * @param[in] req          请求头指针。
 * @param[in] received_len 实际收到的字节数。
 * @return `true` 表示请求头有效，`false` 表示无效。
 */
static inline bool csi_spi_validate_request(const csi_spi_req_hdr_t *req, size_t received_len)
{
    if (req == NULL || received_len < sizeof(csi_spi_req_hdr_t)) {
        return false;
    }

    if (req->magic != CSI_SPI_REQ_MAGIC || req->version != CSI_SPI_PROTOCOL_VERSION) {
        return false;
    }

    if (received_len < sizeof(*req) + req->payload_len) {
        return false;
    }

    uint16_t expected_crc = csi_spi_crc16_ccitt((const uint8_t *)req, offsetof(csi_spi_req_hdr_t, crc16));
    return expected_crc == req->crc16;
}

/**
 * @brief 在响应发送前补齐固定字段并计算头部 CRC16。
 *
 * 调用方应先填好 status/payload_len/device_id/flags/echoed_seq/session_id。
 *
 * @param[in,out] resp 响应头对象。
 */
static inline void csi_spi_finalize_response(csi_spi_resp_hdr_t *resp)
{
    resp->magic = CSI_SPI_RESP_MAGIC;
    resp->version = CSI_SPI_PROTOCOL_VERSION;
    resp->crc16 = csi_spi_crc16_ccitt((const uint8_t *)resp, offsetof(csi_spi_resp_hdr_t, crc16));
}

/**
 * @brief 校验响应头合法性。
 *
 * @param[in] resp         响应头指针。
 * @param[in] received_len 实际收到的字节数。
 * @return `true` 表示响应头有效，`false` 表示无效。
 */
static inline bool csi_spi_validate_response(const csi_spi_resp_hdr_t *resp, size_t received_len)
{
    if (resp == NULL || received_len < sizeof(csi_spi_resp_hdr_t)) {
        return false;
    }

    if (resp->magic != CSI_SPI_RESP_MAGIC || resp->version != CSI_SPI_PROTOCOL_VERSION) {
        return false;
    }

    uint16_t expected_crc = csi_spi_crc16_ccitt((const uint8_t *)resp, offsetof(csi_spi_resp_hdr_t, crc16));
    return expected_crc == resp->crc16;
}
