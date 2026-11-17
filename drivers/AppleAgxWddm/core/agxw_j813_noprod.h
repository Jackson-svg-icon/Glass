/* SPDX-License-Identifier: MIT */
/* Stage E, section C: the no-GPU-producer gate's own export (the kind
 * classifier is declared in agxw_j813_admission.h). */
#ifndef AGXW_J813_NOPROD_H
#define AGXW_J813_NOPROD_H
#include <stdint.h>
#if defined(__cplusplus)
extern "C" {
#endif
/* 'NP01'. The admission records it; a build without core/agxw_j813_noprod.c
 * fails to link, so the state cannot be set without the gate. */
#define AGXW_J813_NP_GATE_VERSION 0x4e503031u
uint32_t agxw_j813_np_gate_version(void);
/* NO_PRODUCER journal entries: where bit set when the admission had recorded
 * J813NoGpuProducer (the gate refuses for the unified owner either way). */
#define AGXW_J813_NP_WHERE_STATE_SET 0x200u
#if defined(__cplusplus)
}
#endif
#endif
