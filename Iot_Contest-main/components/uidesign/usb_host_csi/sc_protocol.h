/*
 * SPDX-FileCopyrightText: 2026
 *
 * SC v3 协议定义 —— 与 S3-BaseBoard 固件和 test_tool 共用同一份字节级约定。
 *
 * 参考:
 *   S3-BaseBoard/main/host_protocol_service.c:14-49
 *   test_tool/sc_protocol.py
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_MAGIC_0           'S'
#define SC_MAGIC_1           'C'
#define SC_PROTOCOL_VERSION  3
#define SC_HEADER_SIZE       10   /* magic(2) + version(1) + msg_type(1) + code(1) + status(1) + seq(2) + payload_len(2) */
#define SC_CRC_SIZE          2
#define SC_MIN_FRAME_SIZE    (SC_HEADER_SIZE + SC_CRC_SIZE)
#define SC_MAX_PAYLOAD       4096
#define SC_MAX_FRAME         (SC_HEADER_SIZE + SC_MAX_PAYLOAD + SC_CRC_SIZE)

typedef enum {
    SC_MSG_TYPE_REQUEST  = 1,
    SC_MSG_TYPE_RESPONSE = 2,
    SC_MSG_TYPE_EVENT    = 3,
} sc_msg_type_t;

typedef enum {
    SC_CMD_HELLO                  = 0x01,
    SC_CMD_GET_DEVICE_INFO        = 0x02,
    SC_CMD_GET_RUNTIME_STATUS     = 0x03,
    SC_CMD_GET_CONFIG             = 0x04,
    SC_CMD_SET_CONFIG             = 0x05,
    SC_CMD_START_CAPTURE          = 0x06,
    SC_CMD_STOP_CAPTURE           = 0x07,
    SC_CMD_SAVE_CONFIG            = 0x08,
    SC_CMD_REBOOT                 = 0x09,
    SC_CMD_HEARTBEAT              = 0x0A,
    SC_CMD_APPLY_RECEIVER_CONFIG  = 0x0B,
    SC_CMD_GET_CAPTURE_STATUS     = 0x0C,
    SC_CMD_LIST_CAPTURE_FILES     = 0x0D,
    SC_CMD_READ_CAPTURE_FILE_CHUNK= 0x0E,
    SC_CMD_DELETE_CAPTURE_FILES   = 0x0F,
} sc_command_t;

typedef enum {
    SC_EVENT_LOG         = 0x80,
    SC_EVENT_STATUS_PUSH = 0x81,
    SC_EVENT_CSI_PUSH    = 0x82,
} sc_event_t;

typedef enum {
    SC_STATUS_OK             = 0,
    SC_STATUS_BAD_REQUEST    = 1,
    SC_STATUS_NOT_SUPPORTED  = 2,
    SC_STATUS_BUSY           = 3,
    SC_STATUS_INTERNAL_ERROR = 4,
} sc_status_t;

/**
 * @brief 解码后的 SC 帧(payload 内存由 parser 内部管理, 不可在外部 free)。
 */
typedef struct {
    uint8_t  msg_type;
    uint8_t  code;
    uint8_t  status;
    uint16_t sequence;     /* 小端解析后的 16-bit sequence */
    uint16_t payload_len;  /* 0..SC_MAX_PAYLOAD */
    const uint8_t *payload;
} sc_frame_t;

/**
 * @brief 增量解析器(单实例非线程安全, 建议每个消费者任务独占一个)。
 */
typedef struct {
    uint8_t  buf[SC_MAX_FRAME * 2];
    size_t   used;
    size_t   consumed;  /* 下一次 feed 才移除已解析的数据，保留本批 payload。 */
} sc_parser_t;

void sc_parser_init(sc_parser_t *parser);

/**
 * @brief 把一段新字节喂给解析器, 把完整帧按顺序写入 out_frames。
 * 返回的 payload 指向 parser 内部缓冲区，在下一次 feed 或 init 前有效。
 * 传入 NULL 和长度 0 可以继续提取未返回的完整帧。
 * @return 解析得到的帧数(>=0); 坏 CRC / 长度越界 / 版本不匹配的字节会被丢弃, 与 PC 端 SCParser 行为一致。
 */
size_t sc_parser_feed(sc_parser_t *parser,
                      const uint8_t *data,
                      size_t data_len,
                      sc_frame_t *out_frames,
                      size_t out_frames_capacity);

/**
 * @brief 计算 CRC-16/CCITT-FALSE(init=0xFFFF, poly=0x1021), S3 固件和 test_tool 共用。
 */
uint16_t sc_crc16_ccitt(const uint8_t *data, size_t len);

/**
 * @brief 按 SC v3 协议编码一帧, 返回写入 out_buffer 的字节数; 0 表示参数非法。
 *        sequence 取低 16 位后写入(SC 协议规范)。
 */
size_t sc_encode_frame(uint8_t  msg_type,
                       uint8_t  code,
                       uint8_t  status,
                       uint16_t sequence,
                       const uint8_t *payload,
                       size_t   payload_len,
                       uint8_t *out_buffer,
                       size_t   out_buffer_capacity);

#ifdef __cplusplus
}
#endif
