/* SPDX-License-Identifier: MIT */
#ifndef AGXW_J813_RESOURCES_H
#define AGXW_J813_RESOURCES_H
#include <stddef.h>
#include <stdint.h>
#include "AppleDisplayJ813Core.h"
#define AGXW_J813_GPU_RESOURCES 9u
#define AGXW_J813_UNIFIED_RESOURCES (AGXW_J813_GPU_RESOURCES + ASI_J813_RESOURCE_COUNT)
#define AGXW_J813_MEMORY_CACHEABLE 0x20u
struct agxw_j813_resource {
    uint64_t start, length;
    uint32_t flags;
};
struct agxw_j813_inventory {
    struct agxw_j813_resource gpu[AGXW_J813_GPU_RESOURCES];
    struct asi_j813_range display[ASI_J813_RESOURCE_COUNT];
};
/* Return 0 only when the complete range is known not to overlap OS RAM.
 * Unknown/error is negative and refuses admission. No MMIO is touched. */
typedef int (*agxw_j813_ram_overlap)(void *, uint64_t, uint64_t);
int agxw_j813_unified_resources(const struct agxw_j813_resource *memory,
    size_t count, size_t interrupt_count, agxw_j813_ram_overlap overlap,
    void *context, struct agxw_j813_inventory *out);
#endif
