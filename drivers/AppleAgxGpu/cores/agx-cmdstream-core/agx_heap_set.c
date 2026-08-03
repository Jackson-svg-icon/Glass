/* SPDX-License-Identifier: MIT */
#include "agx_heap_set.h"

#include <string.h>

static const struct ntasi_agx_heap_class_info class_info[] = {
    {NTASI_AGX_HEAP_PRIVATE_BASE, NTASI_AGX_HEAP_PRIVATE_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_FW_PRIVATE_RW, true, true},
    {NTASI_AGX_HEAP_GPU_RO_BASE, NTASI_AGX_HEAP_GPU_RO_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW, true,
     true},
    {NTASI_AGX_HEAP_SHARED_BASE, NTASI_AGX_HEAP_SHARED_END,
     UINT64_C(0x100000), NTASI_AGX_HEAP_ACCESS_FW_SHARED_RW, false, false},
    {NTASI_AGX_HEAP_SHARED_RO_BASE, NTASI_AGX_HEAP_SHARED_RO_END,
     UINT64_C(0x10000), NTASI_AGX_HEAP_ACCESS_FW_SHARED_RO, false, false},
    {NTASI_AGX_HEAP_GPU_SHARED_BASE, NTASI_AGX_HEAP_GPU_SHARED_END,
     UINT64_C(0x10000), NTASI_AGX_HEAP_ACCESS_GPU_FW_SHARED_RW, false, false},
};

static bool class_valid(enum ntasi_agx_heap_class heap_class)
{
    return heap_class >= NTASI_AGX_HEAP_PRIVATE &&
           heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
}

int ntasi_agx_heap_class_query(enum ntasi_agx_heap_class heap_class,
                               struct ntasi_agx_heap_class_info *out)
{
    if (!class_valid(heap_class) || out == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    *out = class_info[(uint32_t)heap_class];
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_set_init(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_runtime_starts *starts)
{
    struct ntasi_agx_heap_set result;
    uint32_t i;

    if (set == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    memset(&result, 0, sizeof(result));
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        struct ntasi_agx_heap_config config;
        uint64_t start = starts == NULL ? 0 : starts->dva[i];

        memset(&config, 0, sizeof(config));
        config.base = start == 0 ? class_info[i].range_base : start;
        config.end = class_info[i].range_end;
        config.page_size = NTASI_AGX_HEAP_PAGE_SIZE;
        config.min_alignment = 0x80;
        config.block_size = class_info[i].block_size;
        config.cpu_mapped = true;
        config.keep_garbage = class_info[i].keep_garbage;
        if (config.base < class_info[i].range_base ||
            config.base >= config.end ||
            (config.base & (NTASI_AGX_HEAP_PAGE_SIZE - 1u)) != 0 ||
            ntasi_agx_heap_init(&result.heaps[i], &config) !=
                NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    }
    *set = result;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_begin(
    const struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    struct ntasi_agx_heap_transaction result;
    uint32_t i;

    if (set == NULL || transaction == NULL)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    memset(&result, 0, sizeof(result));
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_checkpoint(&set->heaps[i],
                                      &result.checkpoints[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    result.state = NTASI_AGX_HEAP_TX_OPEN;
    *transaction = result;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_reserve(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction,
    enum ntasi_agx_heap_class heap_class,
    uint16_t role,
    uint64_t size,
    uint64_t alignment,
    struct ntasi_agx_heap_transaction_allocation *out)
{
    struct ntasi_agx_heap_transaction_allocation record;
    struct ntasi_agx_heap_allocation allocation;
    uint32_t class_index;
    uint32_t token_index;

    if (set == NULL || transaction == NULL || out == NULL ||
        !class_valid(heap_class) ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    class_index = (uint32_t)heap_class;
    token_index = transaction->token_count[class_index];
    if (transaction->allocation_count >= NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        token_index >= NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_SET_ERR_CAPACITY;
    if (ntasi_agx_heap_reserve(&set->heaps[class_index], size, alignment,
                               &allocation) != NTASI_AGX_HEAP_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;

    memset(&record, 0, sizeof(record));
    record.allocation = allocation;
    record.role = role;
    record.heap_class = (uint8_t)heap_class;
    transaction->tokens[class_index][token_index] = allocation.token;
    transaction->token_count[class_index]++;
    transaction->allocations[transaction->allocation_count++] = record;
    *out = record;
    return NTASI_AGX_HEAP_SET_OK;
}

uint32_t ntasi_agx_heap_transaction_new_backing_count(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t count = 0;
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return 0;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (set->heaps[i].block_count < transaction->checkpoints[i].block_count)
            return 0;
        count += set->heaps[i].block_count -
                 transaction->checkpoints[i].block_count;
    }
    return count;
}

int ntasi_agx_heap_transaction_new_backing(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction,
    uint32_t index,
    struct ntasi_agx_heap_backing_request *out)
{
    uint32_t i;

    if (set == NULL || transaction == NULL || out == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        uint32_t first = transaction->checkpoints[i].block_count;
        uint32_t count;

        if (set->heaps[i].block_count < first)
            return NTASI_AGX_HEAP_SET_ERR_STATE;
        count = set->heaps[i].block_count - first;
        if (index < count) {
            const struct ntasi_agx_heap_block *block =
                &set->heaps[i].blocks[first + index];
            struct ntasi_agx_heap_backing_request request;

            memset(&request, 0, sizeof(request));
            request.dva = block->dva;
            request.size = block->size;
            request.block_index = (uint16_t)(first + index);
            request.heap_class = (uint8_t)i;
            request.access = (uint8_t)class_info[i].access;
            request.cached = class_info[i].cached;
            *out = request;
            return NTASI_AGX_HEAP_SET_OK;
        }
        index -= count;
    }
    return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
}

static int validate_state(const struct ntasi_agx_heap_set *set,
                          const struct ntasi_agx_heap_transaction *transaction,
                          enum ntasi_agx_heap_node_state state)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_tokens(
                &set->heaps[i], transaction->tokens[i],
                transaction->token_count[i], state) != NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_publish(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_publish_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_PUBLISHED;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_rollback(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (ntasi_agx_heap_validate_rollback(
                &set->heaps[i], &transaction->checkpoints[i],
                transaction->tokens[i], transaction->token_count[i]) !=
            NTASI_AGX_HEAP_OK)
            return NTASI_AGX_HEAP_SET_ERR_HEAP;
    }
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_rollback_to_checkpoint(
            &set->heaps[i], &transaction->checkpoints[i],
            transaction->tokens[i], transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_abort(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_RESERVED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        (void)ntasi_agx_heap_abort_many(
            &set->heaps[i], transaction->tokens[i],
            transaction->token_count[i]);
    }
    transaction->state = NTASI_AGX_HEAP_TX_ROLLED_BACK;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_transaction_retire(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction)
{
    uint32_t i;
    uint32_t j;

    if (set == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_HEAP_TX_PUBLISHED)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (validate_state(set, transaction, NTASI_AGX_HEAP_NODE_PUBLISHED) !=
        NTASI_AGX_HEAP_SET_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    for (i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        for (j = 0; j < transaction->token_count[i]; j++) {
            (void)ntasi_agx_heap_retire(&set->heaps[i],
                                        transaction->tokens[i][j]);
        }
    }
    transaction->state = NTASI_AGX_HEAP_TX_RETIRED;
    return NTASI_AGX_HEAP_SET_OK;
}

int ntasi_agx_heap_allocation_retire(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction_allocation *allocation)
{
    struct ntasi_agx_heap_allocation actual;
    enum ntasi_agx_heap_node_state state;
    uint32_t class_index;

    if (set == NULL || allocation == NULL || allocation->reserved != 0 ||
        !class_valid((enum ntasi_agx_heap_class)allocation->heap_class))
        return NTASI_AGX_HEAP_SET_ERR_ARGUMENT;
    class_index = allocation->heap_class;
    if (ntasi_agx_heap_lookup(&set->heaps[class_index],
                              allocation->allocation.token, &actual,
                              &state) != NTASI_AGX_HEAP_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    if (state != NTASI_AGX_HEAP_NODE_PUBLISHED ||
        actual.dva != allocation->allocation.dva ||
        actual.size != allocation->allocation.size ||
        actual.real_size != allocation->allocation.real_size ||
        actual.block != allocation->allocation.block)
        return NTASI_AGX_HEAP_SET_ERR_STATE;
    if (ntasi_agx_heap_retire(&set->heaps[class_index],
                              allocation->allocation.token) !=
        NTASI_AGX_HEAP_OK)
        return NTASI_AGX_HEAP_SET_ERR_HEAP;
    return NTASI_AGX_HEAP_SET_OK;
}
