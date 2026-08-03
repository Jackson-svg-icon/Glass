/* SPDX-License-Identifier: MIT */
#include "agx_buffer_slot.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-buffer-slot: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_sticky_and_overlapping_scenes(void)
{
    struct ntasi_agx_buffer_slot_allocator allocator;
    struct ntasi_agx_buffer_slot_queue first;
    struct ntasi_agx_buffer_slot_queue second;
    uint32_t slot;
    bool rebind;

    ntasi_agx_buffer_slot_allocator_init(&allocator);
    ntasi_agx_buffer_slot_queue_init(&first);
    ntasi_agx_buffer_slot_queue_init(&second);
    check(ntasi_agx_buffer_slot_scene_begin(
              &allocator, &first, &slot, &rebind) ==
              NTASI_AGX_BUFFER_SLOT_OK && slot == 0 && rebind,
          "first scene takes initial slot and requires bind");
    check(ntasi_agx_buffer_slot_scene_begin(
              &allocator, &first, &slot, &rebind) ==
              NTASI_AGX_BUFFER_SLOT_OK && slot == 0 && !rebind &&
              first.active_scene_count == 2,
          "overlapping scene shares active Buffer slot");
    check(ntasi_agx_buffer_slot_scene_complete(&allocator, &first, 0) ==
              NTASI_AGX_BUFFER_SLOT_OK &&
              !allocator.entries[0].available,
          "first completion retains slot for overlapping scene");
    check(ntasi_agx_buffer_slot_scene_complete(&allocator, &first, 0) ==
              NTASI_AGX_BUFFER_SLOT_OK && allocator.entries[0].available,
          "last completion returns slot");
    check(ntasi_agx_buffer_slot_scene_begin(
              &allocator, &first, &slot, &rebind) ==
              NTASI_AGX_BUFFER_SLOT_OK && slot == 0 && !rebind,
          "sticky token reacquires unchanged slot");
    check(ntasi_agx_buffer_slot_scene_complete(&allocator, &first, 0) ==
              NTASI_AGX_BUFFER_SLOT_OK,
          "release sticky slot");
    check(ntasi_agx_buffer_slot_queue_invalidate(&first) ==
              NTASI_AGX_BUFFER_SLOT_OK &&
              ntasi_agx_buffer_slot_scene_begin(
                  &allocator, &first, &slot, &rebind) ==
                  NTASI_AGX_BUFFER_SLOT_OK && rebind,
          "aborted unpublished bind invalidates sticky token");
    check(ntasi_agx_buffer_slot_scene_complete(&allocator, &first, slot) ==
              NTASI_AGX_BUFFER_SLOT_OK,
          "release invalidation fixture");
    check(ntasi_agx_buffer_slot_scene_begin(
              &allocator, &second, &slot, &rebind) ==
              NTASI_AGX_BUFFER_SLOT_OK && slot == 2 && rebind,
          "LRU selects never-used slot before recently dropped slot");
    check(ntasi_agx_buffer_slot_scene_complete(&allocator, &second, 2) ==
              NTASI_AGX_BUFFER_SLOT_OK &&
              ntasi_agx_buffer_slot_queue_shutdown(&second) ==
                  NTASI_AGX_BUFFER_SLOT_OK,
          "queue releases and shuts down cleanly");
}

static void test_capacity_and_validation(void)
{
    struct ntasi_agx_buffer_slot_allocator allocator;
    struct ntasi_agx_buffer_slot_queue
        queues[NTASI_AGX_BUFFER_SLOT_COUNT + 1u];
    uint32_t slot;
    bool rebind;

    ntasi_agx_buffer_slot_allocator_init(&allocator);
    for (uint32_t i = 0; i < NTASI_AGX_BUFFER_SLOT_COUNT + 1u; i++)
        ntasi_agx_buffer_slot_queue_init(&queues[i]);
    for (uint32_t i = 0; i < NTASI_AGX_BUFFER_SLOT_COUNT; i++)
        check(ntasi_agx_buffer_slot_scene_begin(
                  &allocator, &queues[i], &slot, &rebind) ==
                      NTASI_AGX_BUFFER_SLOT_OK &&
                  slot == i && rebind,
              "fill each of 127 source-pinned slots");
    check(ntasi_agx_buffer_slot_scene_begin(
              &allocator, &queues[NTASI_AGX_BUFFER_SLOT_COUNT],
              &slot, &rebind) == NTASI_AGX_BUFFER_SLOT_ERR_BUSY,
          "128th concurrent Buffer waits for a slot");
    check(ntasi_agx_buffer_slot_queue_shutdown(&queues[0]) ==
              NTASI_AGX_BUFFER_SLOT_ERR_BUSY &&
              ntasi_agx_buffer_slot_scene_complete(
                  &allocator, &queues[0], 1) ==
                  NTASI_AGX_BUFFER_SLOT_ERR_STATE,
          "reject active shutdown and wrong-slot completion");
    for (uint32_t i = 0; i < NTASI_AGX_BUFFER_SLOT_COUNT; i++)
        check(ntasi_agx_buffer_slot_scene_complete(
                  &allocator, &queues[i], i) == NTASI_AGX_BUFFER_SLOT_OK,
              "release capacity fixture");
}

int main(void)
{
    test_sticky_and_overlapping_scenes();
    test_capacity_and_validation();
    printf("agx-buffer-slot: sticky 127-slot BufferManager policy passed\n");
    return 0;
}
