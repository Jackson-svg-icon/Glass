/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BUFFER_BACKING_H
#define NTASI_AGX_BUFFER_BACKING_H

/* Exact T6020/G14X firmware-13.5 persistent TVB Buffer initializer. */

#include "agx_queue_backing.h"
#include "agx_queue_memory.h"

#include <stdint.h>

#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST 0x20u
#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST_SIZE 0x28u
#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT 0x2cu
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_BLOCKS 0x30u
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT 0x34u
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_LIST 0x3cu
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_CONTROL 0x44u
#define NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE 0x4cu
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_SIZE 0x5cu
#define NTASI_AGX_G14X_BUFFER_INFO_COUNTER 0x68u
#define NTASI_AGX_G14X_BUFFER_INFO_UNK_80 0x80u
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES 0x84u
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES_NOMEMLESS 0x88u

enum ntasi_agx_buffer_backing_status {
    NTASI_AGX_BUFFER_BACKING_OK = 0,
    NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_BUFFER_BACKING_ERR_RANGE = -2,
    NTASI_AGX_BUFFER_BACKING_ERR_OVERLAP = -3,
};

struct ntasi_agx_g14x_buffer_backing_config {
    uint64_t page_list;
    uint64_t block_list;
    uint64_t block_control;
    uint64_t counter;
    uint64_t tvb_blocks[NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS];
};

struct ntasi_agx_g14x_buffer_backing_buffers {
    struct ntasi_agx_g14x_blob info;
    struct ntasi_agx_g14x_blob page_list;
    struct ntasi_agx_g14x_blob block_list;
    struct ntasi_agx_g14x_blob block_control;
    struct ntasi_agx_g14x_blob counter;
    struct ntasi_agx_g14x_blob kernel_buffer;
    struct ntasi_agx_g14x_blob stats;
};

int ntasi_agx_g14x_buffer_backing_init(
    const struct ntasi_agx_g14x_buffer_backing_config *config,
    const struct ntasi_agx_g14x_buffer_backing_buffers *buffers);

#endif /* NTASI_AGX_BUFFER_BACKING_H */
