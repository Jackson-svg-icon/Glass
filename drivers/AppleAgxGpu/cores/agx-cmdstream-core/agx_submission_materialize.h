/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_MATERIALIZE_H
#define NTASI_AGX_SUBMISSION_MATERIALIZE_H

/*
 * Atomic preflight + byte-exact T6020/G14X/V13.5 submission materializer.
 * It consumes an already validated allocation binding set and queue/event
 * reservation. It does not publish a heap, write a live ring, arm a sync,
 * send a channel message, or ring a doorbell.
 */

#include "agx_event_backing.h"
#include "agx_queue.h"
#include "agx_submission_bindings.h"

#define NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES \
    (NTASI_AGX_SUBMIT_MAX_HW_COMMANDS * 4u)

enum ntasi_agx_submission_materialize_status {
    NTASI_AGX_SUBMISSION_MATERIALIZE_OK = 0,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN = -2,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_BINDING = -3,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION = -4,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE = -5,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER = -6,
};

struct ntasi_agx_submission_queue_resources {
    uint32_t queue_id;
    uint32_t vm_slot;
    uint64_t counter_base;
    uint64_t notifier_dva;
    uint64_t queue_info_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t stats_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t buffer_info_dva;
    uint64_t buffer_kernel_dva;
    uint64_t buffer_stats_dva;
    uint64_t usc_exec_base;
    uint32_t tvb_block_count;
    struct ntasi_agx_event_backing_config events;
};

struct ntasi_agx_submission_user_timestamps {
    uint64_t vertex_start_dva;
    uint64_t vertex_end_dva;
    uint64_t fragment_start_dva;
    uint64_t fragment_end_dva;
    uint64_t compute_start_dva;
    uint64_t compute_end_dva;
};

struct ntasi_agx_submission_command_result {
    uint64_t work_dva[2]; /* render: vertex, fragment; compute: [0] */
    uint32_t stamp[2];
    uint64_t event_seq[2];
    uint32_t scene_slot;
};

struct ntasi_agx_submission_materialized {
    uint32_t ring_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t ring_dva[NTASI_AGX_QUEUE_PIPE_COUNT]
                     [NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES];
    uint64_t counter_end;
    struct ntasi_agx_submission_command_result
        commands[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
};

/* Every render command needs a source-pinned BufferManager slot. Non-render
 * entries in scene_slot must be UINT32_MAX. User timestamp DVAs are resolved
 * by the platform object manager before this call. Failure before the write
 * pass leaves every bound allocation and out unchanged. */
int ntasi_agx_submission_materialize(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps
        user_timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct ntasi_agx_submission_materialized *out);

#endif /* NTASI_AGX_SUBMISSION_MATERIALIZE_H */
