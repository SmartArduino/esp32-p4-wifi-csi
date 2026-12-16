/* Host-side test of the same SC v3 parser and CSI decoder used by the P4.
 * The four CSI payloads are synthetic. No hardware or ESP-IDF is required. */
#include <stdio.h>
#include <string.h>

#include "csi_push_decode.h"

enum { SLOTS = 4, CSI_BYTES = 114, MAC_BYTES = 6,
       PAYLOAD = CSI_PUSH_HEADER_SIZE + CSI_BYTES + MAC_BYTES,
       WIRE = SC_HEADER_SIZE + PAYLOAD + SC_CRC_SIZE };

static int test_chunks(size_t chunk, size_t capacity)
{
    sc_parser_t parser;
    sc_frame_t frames[SLOTS];
    uint8_t data[SLOTS * WIRE];
    sc_parser_init(&parser);

    for (unsigned i = 0; i < SLOTS; ++i) {
        uint8_t payload[PAYLOAD] = {0};
        payload[0] = (uint8_t)i;
        payload[1] = (uint8_t)(100 + i);
        payload[5] = (uint8_t)(10 + i);
        payload[13] = (uint8_t)-45;
        payload[14] = 36;
        payload[15] = CSI_BYTES;
        memset(payload + CSI_PUSH_HEADER_SIZE, 20 + (int)i, CSI_BYTES);
        if (sc_encode_frame(SC_MSG_TYPE_EVENT, SC_EVENT_CSI_PUSH, 0, (uint16_t)i,
                            payload, sizeof(payload), data + i * WIRE, WIRE) != WIRE)
            return 1;
    }

    unsigned seen = 0;
    for (size_t offset = 0; offset < sizeof(data); ) {
        size_t n = sizeof(data) - offset;
        if (n > chunk) n = chunk;
        size_t count = sc_parser_feed(&parser, data + offset, n, frames, capacity);
        offset += n;
        while (count) {
            for (size_t i = 0; i < count; ++i) {
                csi_push_record_t rec;
                if (!csi_push_decode(&frames[i], &rec) || rec.csi_len != CSI_BYTES)
                    return 1;
                if (frames[i].sequence != seen || rec.slot != seen ||
                    rec.frame_id != 100 + seen || rec.ts_us != 10 + seen ||
                    rec.rssi != -45 || rec.channel != 36) {
                    fprintf(stderr, "chunk=%zu capacity=%zu expected slot %u, got slot %u\n",
                            chunk, capacity, seen, (unsigned)rec.slot);
                    return 1;
                }
                for (size_t j = 0; j < rec.csi_len; ++j)
                    if (rec.csi_data[j] != 20 + seen) return 1;
                ++seen;
            }
            count = sc_parser_feed(&parser, NULL, 0, frames, capacity);
        }
    }
    return seen != SLOTS;
}

int main(void)
{
    const size_t chunks[] = {1, WIRE, 256, SLOTS * WIRE};
    int failures = 0;
    for (size_t i = 0; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        failures += test_chunks(chunks[i], SLOTS);
        failures += test_chunks(chunks[i], 1);
    }
    printf("SC v3 stream: %d/8 cases passed\n", 8 - failures);
    return failures ? 1 : 0;
}
