/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G15_JOB_H
#define AGXW_G15_JOB_H
/*
 * J516c (T6031, M3 Max, G15C, macOS 27.2 / 26B123 / RTKit-3514.41.1)
 * render & compute job engine, WDK-free and polled.
 *
 * Dispatched from core/agxw_agx3_job.c when boot->config.is_g15c != 0.
 * Implements the exact 26B123 single-ASC HAL200 work/microsequence/QueueInfo/
 * PB/UMA ABI verified against live J516c gfx-text.elf and T6031 G15C 4-cluster
 * hardware register sets (0x10061/0x10069/0x10071 USC_EXEC_BASE = 0x100_0000_0000).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_job.h"

#if defined(__cplusplus)
extern "C" {
#endif

int agxw_g15_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes);

int agxw_g15_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes);

int agxw_g15_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes);

int agxw_g15_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal);

int agxw_g15_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes);

int agxw_g15_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes);

int agxw_g15_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes);

int agxw_g15_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect);

int agxw_g15_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag);

int agxw_g15_job_service(struct agxw_g17_job *job, uint64_t *tag);

int agxw_g15_job_retirement_proven(struct agxw_g17_job *job);
int agxw_g15_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g15_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g15_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes);
int agxw_g15_job_can_pipeline_compute(const struct agxw_g17_job *job);
int agxw_g15_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g15_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end);
int agxw_g15_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out);
int agxw_g15_job_handoff_ready(struct agxw_g17_job *job);

uint32_t agxw_g15_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity);

int agxw_g15_job_scrub(struct agxw_g17_job *job);

int agxw_g15_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags);

int agxw_g15_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);

int agxw_g15_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head);

void agxw_g15_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G15_JOB_H */
