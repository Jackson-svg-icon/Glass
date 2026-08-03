/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_T6020_PARAMS_H
#define AGXKMD_T6020_PARAMS_H

#include <stdbool.h>
#include <stdint.h>

#include "../../cores/kmd-uapi-core/kmd_uapi.h"

enum agxkmd_t6020_identity_result {
    AGXKMD_T6020_ID_OK = 0,
    AGXKMD_T6020_ID_ERR_ARGUMENT = -1,
    AGXKMD_T6020_ID_ERR_VERSION = -2,
    AGXKMD_T6020_ID_ERR_TOPOLOGY = -3,
    AGXKMD_T6020_ID_ERR_CORE_MASK = -4,
    AGXKMD_T6020_ID_ERR_FREQUENCY = -5,
};

struct agxkmd_t6020_id_registers {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_counts_2;
    uint32_t core_masks_g14x[3];
};

struct agxkmd_t6020_identity {
    uint32_t gpu_revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t num_gps;
    uint32_t total_active_cores;
    uint64_t core_masks[2];
};

/*
 * Fill only the architecture-level T6020/G14X values that are invariant in
 * the pinned Asahi G14X/V13_5 contract. Per-device fused, binned, and runtime
 * fields deliberately remain zero until firmware discovery succeeds.
 *
 * This is a pre-firmware diagnostic response, not a measured hardware
 * response. The KMD must stop using it once FirmwareBooted becomes true.
 */
void agxkmd_t6020_params_provisional(struct ntasi_kmd_uapi_params_global *out);

/* Decode current Linux Asahi's G14X ID_VERSION/COUNTS/core-mask contract.
 * This accepts only the T6020 shape used by this driver: hardware generation
 * code 6, S variant, one die, one or two clusters, at most ten logical cores
 * per cluster, and no leftover packed mask bits. */
int agxkmd_t6020_identity_decode(
    const struct agxkmd_t6020_id_registers *registers,
    struct agxkmd_t6020_identity *out);

/* Build the UAPI response only from decoded live identity plus an ADT-derived
 * maximum frequency. No fused/runtime field is left at a provisional zero. */
int agxkmd_t6020_params_measured(
    const struct agxkmd_t6020_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out);

#endif /* AGXKMD_T6020_PARAMS_H */
