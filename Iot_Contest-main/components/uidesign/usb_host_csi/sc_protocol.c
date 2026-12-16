/*
 * SC v3 协议编解码 + 增量解析器实现。
 *
 * 与 S3-BaseBoard/main/host_protocol_service.c 和 test_tool/sc_protocol.py 行为一致。
 */

#include "sc_protocol.h"

#include <string.h>

uint16_t sc_crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;

    if (data == NULL || len == 0) {
        return crc;
    }

    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0; b < 8; ++b) {
            if (crc & 0x8000U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

size_t sc_encode_frame(uint8_t  msg_type,
                       uint8_t  code,
                       uint8_t  status,
                       uint16_t sequence,
                       const uint8_t *payload,
                       size_t   payload_len,
                       uint8_t *out_buffer,
                       size_t   out_buffer_capacity)
{
    if (out_buffer == NULL || payload_len > SC_MAX_PAYLOAD) {
        return 0;
    }
    if (payload_len > 0 && payload == NULL) {
        return 0;
    }

    const size_t frame_len = SC_HEADER_SIZE + payload_len + SC_CRC_SIZE;
    if (out_buffer_capacity < frame_len) {
        return 0;
    }

    out_buffer[0] = (uint8_t)SC_MAGIC_0;
    out_buffer[1] = (uint8_t)SC_MAGIC_1;
    out_buffer[2] = SC_PROTOCOL_VERSION;
    out_buffer[3] = msg_type;
    out_buffer[4] = code;
    out_buffer[5] = status;
    out_buffer[6] = (uint8_t)(sequence & 0xFFU);
    out_buffer[7] = (uint8_t)((sequence >> 8) & 0xFFU);
    out_buffer[8] = (uint8_t)(payload_len & 0xFFU);
    out_buffer[9] = (uint8_t)((payload_len >> 8) & 0xFFU);

    if (payload_len > 0) {
        memcpy(out_buffer + SC_HEADER_SIZE, payload, payload_len);
    }

    const uint16_t crc = sc_crc16_ccitt(out_buffer, SC_HEADER_SIZE + payload_len);
    out_buffer[SC_HEADER_SIZE + payload_len + 0] = (uint8_t)(crc & 0xFFU);
    out_buffer[SC_HEADER_SIZE + payload_len + 1] = (uint8_t)((crc >> 8) & 0xFFU);

    return frame_len;
}

void sc_parser_init(sc_parser_t *parser)
{
    if (parser == NULL) {
        return;
    }
    parser->used = 0;
}

/**
 * @brief 在 buf 中寻找 "SC" magic; 找不到返回 SIZE_MAX。
 */
static size_t sc_parser_find_magic(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i + 1 < len; ++i) {
        if (buf[i] == SC_MAGIC_0 && buf[i + 1] == SC_MAGIC_1) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool sc_parser_take_frame(sc_parser_t *parser, sc_frame_t *out_frame)
{
    uint8_t *buf = parser->buf;

    if (parser->used < SC_HEADER_SIZE) {
        return false;
    }

    uint8_t  msg_type   = buf[3];
    uint8_t  code       = buf[4];
    uint8_t  status     = buf[5];
    uint16_t sequence   = (uint16_t)buf[6] | ((uint16_t)buf[7] << 8);
    uint16_t payload_len= (uint16_t)buf[8] | ((uint16_t)buf[9] << 8);

    if (buf[2] != SC_PROTOCOL_VERSION) {
        /* 版本不匹配: 与 test_tool 一律向前滑一字节重同步 */
        memmove(buf, buf + 1, parser->used - 1);
        parser->used -= 1;
        return false;
    }
    if (msg_type < SC_MSG_TYPE_REQUEST || msg_type > SC_MSG_TYPE_EVENT) {
        memmove(buf, buf + 1, parser->used - 1);
        parser->used -= 1;
        return false;
    }
    if (payload_len > SC_MAX_PAYLOAD) {
        memmove(buf, buf + 1, parser->used - 1);
        parser->used -= 1;
        return false;
    }

    const size_t total_len = SC_HEADER_SIZE + payload_len + SC_CRC_SIZE;
    if (parser->used < total_len) {
        return false; /* 数据尚未收齐, 等下次 feed */
    }

    const uint16_t expected_crc = sc_crc16_ccitt(buf, SC_HEADER_SIZE + payload_len);
    const uint16_t actual_crc =
        (uint16_t)buf[SC_HEADER_SIZE + payload_len] |
        ((uint16_t)buf[SC_HEADER_SIZE + payload_len + 1] << 8);

    if (expected_crc != actual_crc) {
        /* CRC 错: 滑一字节, 让下一轮找下一个 magic */
        memmove(buf, buf + 1, parser->used - 1);
        parser->used -= 1;
        return false;
    }

    out_frame->msg_type   = msg_type;
    out_frame->code       = code;
    out_frame->status     = status;
    out_frame->sequence   = sequence;
    out_frame->payload_len= payload_len;
    out_frame->payload    = (payload_len > 0) ? &buf[SC_HEADER_SIZE] : NULL;

    /* 弹出本帧 */
    memmove(buf, buf + total_len, parser->used - total_len);
    parser->used -= total_len;
    return true;
}

size_t sc_parser_feed(sc_parser_t *parser,
                      const uint8_t *data,
                      size_t data_len,
                      sc_frame_t *out_frames,
                      size_t out_frames_capacity)
{
    if (parser == NULL || (data_len > 0 && data == NULL)) {
        return 0;
    }
    const size_t cap = sizeof(parser->buf);
    if (data_len > 0) {
        if (parser->used + data_len > cap) {
            /* 缓冲将溢出: 丢弃最早字节, 留出空间放新数据。
             * 旧实现在 used <= cap/2 时不丢弃, 会越界 memcpy, 必须修正。 */
            if (data_len >= cap) {
                /* 单次 data_len >= cap: 无法整体放入, 仅保留最后一字节,
                 * 它可能是下一个 magic "S" 的首字节。 */
                parser->buf[0] = data[data_len - 1];
                parser->used = 1;
                return 0;
            }
            /* data_len < cap: 计算要保留的旧字节数, 使得 used + data_len <= cap */
            size_t keep_old = (cap > data_len) ? (cap - data_len) : 0U;
            if (parser->used > keep_old) {
                size_t drop = parser->used - keep_old;
                memmove(parser->buf, parser->buf + drop, parser->used - drop);
                parser->used -= drop;
            }
        }
        memcpy(parser->buf + parser->used, data, data_len);
        parser->used += data_len;
    }

    /* 先按 magic 重定位到帧起点 */
    size_t magic_idx = sc_parser_find_magic(parser->buf, parser->used);
    if (magic_idx == SIZE_MAX) {
        /* 整段没 magic, 只保留最后一个字节防止 magic 跨界 */
        if (parser->used > 0) {
            parser->buf[0] = parser->buf[parser->used - 1];
            parser->used = 1;
        }
        return 0;
    }
    if (magic_idx > 0) {
        memmove(parser->buf, parser->buf + magic_idx, parser->used - magic_idx);
        parser->used -= magic_idx;
    }

    size_t produced = 0;
    while (produced < out_frames_capacity) {
        if (!sc_parser_take_frame(parser, &out_frames[produced])) {
            break;
        }
        produced++;
    }
    return produced;
}
