/* SPDX-License-Identifier: MIT */
#ifndef AGXW_J813_SNAPSHOT_COPY_H
#define AGXW_J813_SNAPSHOT_COPY_H
/*
 * Fix (b) visibility (SNAPSHOT-FLIP-FAILURES.md SF17): the per-present
 * snapshot refill's cost, so a slow present rate can be split into "waiting
 * for DeviceLock" and "copying". Registry value AgxwJ813SnapshotCopyV1
 * (REG_BINARY, device driver key), written by the flip worker at most once
 * a second while presents happen. Decoder:
 * integration/j813-unified-display/decode-snapshot-copy-v1.py. Counts and
 * microseconds only. WDK-free.
 */
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_J813_SNAPSHOT_COPY_MAGIC UINT32_C(0x5333314a) /* 'J13S' */
#define AGXW_J813_SNAPSHOT_COPY_VERSION 1u
#define AGXW_J813_SNAPSHOT_COPY_FLUSH_100NS UINT64_C(10000000) /* 1 s */

struct agxw_j813_snapshot_copy_v1 {
    uint32_t magic;
    uint32_t version;
    uint32_t bytes;
    uint32_t flushes;            /* registry writes, this one included */
    uint64_t copies;             /* refills copied in full (then presented) */
    uint64_t copy_total_us;      /* DeviceLock held: CPU-ready checks, span maps, copy */
    uint64_t lock_waits;         /* refills that took DeviceLock */
    uint64_t lock_wait_total_us; /* waiting to acquire DeviceLock */
    uint32_t copy_max_us;
    uint32_t copy_last_us;
    uint32_t lock_wait_max_us;
    uint32_t failures;           /* refills refused or failed under the lock */
    uint32_t held;               /* presents held: both slots busy, nothing copied */
    uint32_t copy_bytes;         /* bytes per copy (stride x height) */
    uint32_t reserved[2];
};

static inline uint32_t agxw_j813_snapshot_copy_clamp(uint64_t v)
{
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

/* One refill attempt. held: both slots busy (nothing else counted). */
static inline void agxw_j813_snapshot_copy_add(struct agxw_j813_snapshot_copy_v1 *r, int held,
                                               int copied, uint64_t lock_wait_us,
                                               uint64_t copy_us, uint64_t bytes)
{
    if (r->magic == 0u) {
        r->magic = AGXW_J813_SNAPSHOT_COPY_MAGIC;
        r->version = AGXW_J813_SNAPSHOT_COPY_VERSION;
        r->bytes = (uint32_t)sizeof(*r);
    }
    if (held) {
        r->held++;
        return;
    }
    r->lock_waits++;
    r->lock_wait_total_us += lock_wait_us;
    if (agxw_j813_snapshot_copy_clamp(lock_wait_us) > r->lock_wait_max_us)
        r->lock_wait_max_us = agxw_j813_snapshot_copy_clamp(lock_wait_us);
    if (!copied) {
        r->failures++;
        return;
    }
    r->copies++;
    r->copy_total_us += copy_us;
    r->copy_last_us = agxw_j813_snapshot_copy_clamp(copy_us);
    if (r->copy_last_us > r->copy_max_us)
        r->copy_max_us = r->copy_last_us;
    r->copy_bytes = agxw_j813_snapshot_copy_clamp(bytes);
}

#if defined(__cplusplus)
}
#endif
#endif
