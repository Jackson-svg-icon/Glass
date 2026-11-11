/* SPDX-License-Identifier: MIT */
#include "agxw_j813_resources.h"
#include "agxw_g17_boot.h"
#include <string.h>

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
