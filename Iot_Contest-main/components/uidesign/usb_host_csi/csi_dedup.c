/*
 * csi_dedup.h 实现 —— 纯查表, 无动态分配, 无锁(单消费者)。
 */

#include "csi_dedup.h"

#include <string.h>

void csi_dedup_reset(csi_dedup_t *d)
{
    if (d == NULL) {
        return;
    }
    memset(d, 0, sizeof(*d));
}

static inline csi_dedup_slot_t *csi_dedup_get_slot(csi_dedup_t *d, uint8_t slot)
{
    if (d == NULL || slot >= CSI_DEDUP_SLOT_COUNT) {
        return NULL;
    }
    return &d->slots[slot];
}

bool csi_dedup_is_duplicate(const csi_dedup_t *d,
                            uint8_t  slot,
                            uint32_t frame_id,
                            uint64_t ts_us)
{
    const csi_dedup_slot_t *s = csi_dedup_get_slot((csi_dedup_t *)d, slot);
    if (s == NULL) {
        return false; /* 越界 slot 不去重, 透传 */
    }
    for (uint8_t i = 0; i < s->count; ++i) {
        if (s->entries[i].frame_id == frame_id && s->entries[i].ts_us == ts_us) {
            return true;
        }
    }
    return false;
}

void csi_dedup_record(csi_dedup_t *d,
                      uint8_t  slot,
                      uint32_t frame_id,
                      uint64_t ts_us)
{
    csi_dedup_slot_t *s = csi_dedup_get_slot(d, slot);
    if (s == NULL) {
        return;
    }
    s->entries[s->head].frame_id = frame_id;
    s->entries[s->head].ts_us   = ts_us;
    s->head = (uint8_t)((s->head + 1U) % CSI_DEDUP_WINDOW_SIZE);
    if (s->count < CSI_DEDUP_WINDOW_SIZE) {
        s->count++;
    }
}

bool csi_dedup_check_and_record(csi_dedup_t *d,
                                uint8_t  slot,
                                uint32_t frame_id,
                                uint64_t ts_us)
{
    if (d == NULL) {
        return false;
    }
    d->seen_total++;
    if (csi_dedup_is_duplicate(d, slot, frame_id, ts_us)) {
        d->dropped_total++;
        return true;
    }
    csi_dedup_record(d, slot, frame_id, ts_us);
    return false;
}

uint64_t csi_dedup_seen_total(const csi_dedup_t *d)
{
    return (d == NULL) ? 0U : d->seen_total;
}

uint64_t csi_dedup_dropped_total(const csi_dedup_t *d)
{
    return (d == NULL) ? 0U : d->dropped_total;
}
