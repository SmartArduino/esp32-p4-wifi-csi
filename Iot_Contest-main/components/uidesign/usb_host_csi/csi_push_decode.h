/*
 * CSI_PUSH (SC 0x82) 事件 payload 解码。
 *
 * payload 布局(小端, S3 csi_push_pack_event 在 S3-BaseBoard/main/csi_push.c):
 *   slot      u8
 *   frame_id  u32 LE
 *   ts_us     u64 LE
 *   rssi      i8 (signed)
 *   channel   u8
 *   csi_len   u16 LE
 *   csi_data  csi_len bytes
 *
 * 总头部 17 字节; csi_data 是已剥掉 SPI 帧头 / 帧尾 CRC32 的 114 字节裸 CSI。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CSI_PUSH_HEADER_SIZE     17
#define CSI_PUSH_MAX_CSI_BYTES   (SC_MAX_PAYLOAD - CSI_PUSH_HEADER_SIZE)

typedef struct {
    uint8_t  slot;
    uint32_t frame_id;
    uint64_t ts_us;
    int8_t   rssi;
    uint8_t  channel;
    uint16_t csi_len;
    const uint8_t *csi_data;  /* 指向 frame->payload 内部, 不可 free */
} csi_push_record_t;

/**
 * @brief 把 SC EVENT 0x82 帧解码为 csi_push_record_t。
 * @return 成功返回 true; 帧不是 CSI_PUSH 事件、payload 太短或 csi_len 越界时返回 false。
 */
bool csi_push_decode(const sc_frame_t *frame, csi_push_record_t *out);

#ifdef __cplusplus
}
#endif
