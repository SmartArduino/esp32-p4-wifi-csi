/*
 * CSI_PUSH 解码实现。
 */

#include "csi_push_decode.h"

#include <string.h>

bool csi_push_decode(const sc_frame_t *frame, csi_push_record_t *out)
{
    if (frame == NULL || out == NULL) {
        return false;
    }
    if (frame->msg_type != SC_MSG_TYPE_EVENT || frame->code != SC_EVENT_CSI_PUSH) {
        return false;
    }
    if (frame->payload_len < CSI_PUSH_HEADER_SIZE) {
        return false;
    }
    if (frame->payload == NULL) {
        return false;
    }

    const uint8_t *p = frame->payload;

    out->slot     = p[0];
    out->frame_id = (uint32_t)p[1]        |
                    ((uint32_t)p[2] << 8)|
                    ((uint32_t)p[3] << 16)|
                    ((uint32_t)p[4] << 24);
    /* ts_us 是 8 字节小端, 第 5..12 字节 */
    uint64_t ts = 0;
    for (int i = 0; i < 8; ++i) {
        ts |= ((uint64_t)p[5 + i]) << (8 * i);
    }
    out->ts_us   = ts;
    out->rssi    = (int8_t)p[13];
    out->channel = p[14];
    out->csi_len = (uint16_t)p[15] | ((uint16_t)p[16] << 8);

    if (out->csi_len > CSI_PUSH_MAX_CSI_BYTES) {
        return false;
    }
    if (frame->payload_len < CSI_PUSH_HEADER_SIZE + out->csi_len) {
        return false;
    }
    out->csi_data = (out->csi_len > 0) ? &p[CSI_PUSH_HEADER_SIZE] : NULL;
    return true;
}
