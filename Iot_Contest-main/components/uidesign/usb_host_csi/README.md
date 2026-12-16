# S3 → P4 USB bridge

Connect S3 native USB CDC to the P4 USB host. The default target is `303A:4001`, interface 0. The [P4 defaults](../../../sdkconfig.defaults) disable automatic HELLO and duplicate filtering. The P4 listens for events. Configure capture and USB streaming on the [S3 first](../../../../docs/bring-up.md#configure-the-s3-once).

## SC v3 framing

All multi-byte fields are little-endian. The 10-byte header is followed by the payload and a 16-bit CRC-16/CCITT-FALSE over header and payload (polynomial `0x1021`, initial `0xFFFF`). The maximum payload is 4096 bytes.

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 2 | ASCII `SC` |
| 2 | 1 | Version 3 |
| 3 | 1 | Request 1, response 2, event 3 |
| 4 | 1 | Command or event code |
| 5 | 1 | Status, 0 for success |
| 6 | 2 | Sequence |
| 8 | 2 | Payload size in bytes |

The [setup tool](../../../../tools/configure_s3.py) uses `GET_CONFIG` (0x04), `SET_CONFIG` (0x05) and `SAVE_CONFIG` (0x08). Control JSON travels inside SC frames. Match responses by type, command and sequence, since events may arrive between responses.

## CSI_PUSH event (0x82)

The first 17 bytes of its payload are equivalent to Python's `struct.Struct("<BIQbBH")`. They contain slot (0–3), frame ID, S3 enqueue timestamp in microseconds, signed RSSI, Wi-Fi channel and CSI byte count. The [sender](../../../../S3-BaseBoard/main/csi_push.c) appends CSI bytes followed by the six-byte source MAC. The [decoder](csi_push_decode.c) reads the CSI length and ignores the trailing MAC.

[Preprocessing](posture/csi_posture_integration.c) reads signed byte pairs in imaginary, real order. It uses up to 57 complex positions, zeroes DC and removes a linear phase trend. The [classifier](../../csi_posture_detect/csi_posture_detect.cpp) assembles four slots into a sliding window. The enqueue timestamp describes the S3 queue, so it cannot establish phase synchronization between radios.
