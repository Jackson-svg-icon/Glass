/* SPDX-License-Identifier: MIT */
#include "agxw_j813_resources.h"
#include "agxw_g17_boot.h"
#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int walk_refuse(struct agxw_j813_walk_report *r, uint32_t code, uint32_t index, uint32_t type)
{
    r->code = code;
    r->first_bad_index = index;
    r->first_bad_type = type;
    return -(int)code;
}

int agxw_j813_resource_walk(const uint8_t *list, size_t bytes,
    struct agxw_j813_resource memory[AGXW_J813_UNIFIED_RESOURCES], size_t *count,
    struct agxw_j813_walk_report *report)
{
    struct agxw_j813_walk_report local, *r = report != NULL ? report : &local;
    uint32_t entries;
    size_t found = 0;

    memset(r, 0, sizeof(*r));
    r->first_bad_index = UINT32_MAX;
    if (count != NULL) *count = 0;
    if (list == NULL || memory == NULL || count == NULL ||
        bytes < AGXW_J813_CM_LIST_HEADER_BYTES)
        return walk_refuse(r, AGXW_J813_WALK_ARGUMENT, UINT32_MAX, 0);
    r->full_lists = rd32(list);
    if (r->full_lists != 1u)
        return walk_refuse(r, AGXW_J813_WALK_LISTS, UINT32_MAX, 0); /* one full list */
    entries = rd32(list + 16);
    r->partials = entries;
    if (entries > AGXW_J813_CM_MAX_PARTIALS)
        return walk_refuse(r, AGXW_J813_WALK_CAP, UINT32_MAX, 0);
    if (entries > (bytes - AGXW_J813_CM_LIST_HEADER_BYTES) / AGXW_J813_CM_DESCRIPTOR_BYTES)
        return walk_refuse(r, AGXW_J813_WALK_TRUNCATED, UINT32_MAX, 0);
    memset(memory, 0, AGXW_J813_UNIFIED_RESOURCES * sizeof(*memory));
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *d = list + AGXW_J813_CM_LIST_HEADER_BYTES + (size_t)i * AGXW_J813_CM_DESCRIPTOR_BYTES;
        uint64_t start = (uint64_t)rd32(d + 4) | (uint64_t)rd32(d + 8) << 32;

        if (d[0] == AGXW_J813_CM_TYPE_DEVICE_PRIVATE) {
            r->private_entries++;
            continue;
        }
        if (d[0] != AGXW_J813_CM_TYPE_MEMORY) {
            r->other++;
            return walk_refuse(r, AGXW_J813_WALK_OTHER_TYPE, i, d[0]);
        }
        r->memory++;
        if (found >= AGXW_J813_UNIFIED_RESOURCES)
            return walk_refuse(r, AGXW_J813_WALK_TOO_MANY, i, d[0]);
        if (start == 0 || start > (uint64_t)INT64_MAX)
            return walk_refuse(r, AGXW_J813_WALK_BAD_START, i, d[0]);
        memory[found].start = start;
        memory[found].length = rd32(d + 12);
        memory[found].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;
        found++;
    }
    if (found != AGXW_J813_UNIFIED_RESOURCES)
        return walk_refuse(r, AGXW_J813_WALK_TOO_FEW, UINT32_MAX, 0);
    *count = found;
    return 0;
}

int agxw_j813_unified_resources(const struct agxw_j813_resource *memory,
    size_t count, size_t interrupt_count, agxw_j813_ram_overlap overlap,
    void *context, struct agxw_j813_inventory *out)
{
    const uint64_t bases[3] = {AGXW_G17_SGX_BASE, AGXW_G17_GFX_WRAPPER_BASE,
                               AGXW_G17_GFX1_WRAPPER_BASE};
    const uint64_t sizes[3] = {AGXW_G17_SGX_SIZE, AGXW_G17_WRAPPER_SIZE,
                               AGXW_G17_WRAPPER_SIZE};
    const uint64_t minimum[6] = {AGXW_G17_HANDOFF_MIN, AGXW_G17_TTBS_MIN,
        AGXW_G17_PAGETABLES_MIN, 0x4000u,
        AGXW_G17_DATA_SIZE_GFX, AGXW_G17_DATA_SIZE_GFX1};
    struct agxw_j813_inventory result;
    struct asi_j813_range display[ASI_J813_RESOURCE_COUNT];
    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (memory == NULL || overlap == NULL ||
        count != AGXW_J813_UNIFIED_RESOURCES || interrupt_count != 0) return -1;
    memset(&result, 0, sizeof(result));
    for (size_t i = 0; i < count; i++) {
        uint32_t flags = i >= 3 && i < 9 ? AGXW_J813_MEMORY_CACHEABLE : 0;
        if (memory[i].length == 0 || memory[i].start > UINT64_MAX - memory[i].length ||
            (memory[i].start | memory[i].length) & 0x3fffu || memory[i].flags != flags)
            return -2;
        for (size_t j = 0; j < i; j++)
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length) return -2;
        if (i < 3 && (memory[i].start != bases[i] || memory[i].length != sizes[i])) return -2;
        if (i >= 3 && i < 9) {
            size_t r = i - 3;
            if (memory[i].start < UINT64_C(0x10000000000) ||
                memory[i].start >= (UINT64_C(1) << 42) ||
                memory[i].length > (UINT64_C(1) << 42) - memory[i].start ||
                memory[i].length < minimum[r] ||
                (r >= 4 && memory[i].length != minimum[r]) ||
                (r < 4 && memory[i].length > (16u << 20)) ||
                overlap(context, memory[i].start, memory[i].length) != 0) return -3;
        }
        if (i < AGXW_J813_GPU_RESOURCES) result.gpu[i] = memory[i];
        else {
            display[i - AGXW_J813_GPU_RESOURCES].start = memory[i].start;
            display[i - AGXW_J813_GPU_RESOURCES].length = memory[i].length;
        }
    }
    if (asi_j813_resources_validate(display, ASI_J813_RESOURCE_COUNT, 0,
                                    result.display) != ASI_J813_OK) return -4;
    /* Firmware/driver order is an explicit versioned contract, even though
     * the standalone DOD parser can normalize the seven display windows. */
    if (memcmp(display, result.display, sizeof(display)) != 0) return -4;
    *out = result;
    return 0;
}
