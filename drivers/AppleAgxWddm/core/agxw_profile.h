/* SPDX-License-Identifier: MIT */
#ifndef AGXW_PROFILE_H
#define AGXW_PROFILE_H
#include "agx_uat.h"

/* Requested software geometry, not proof of connected hardware identity.
 * Public source: Linux e50ba38b, asahi/{pgtable.rs,m5/drm.rs,m5/vm_layout.rs};
 * Mesa 3d7e4883, src/asahi/lib/agx_m5_va.h. See integration/agx-wddm-profile. */
enum agxw_profile_id
{
    AGXW_PROFILE_G14 = 0,
    AGXW_PROFILE_J813 = 1
};
struct agxw_hardware_profile
{
    uint32_t id;
    struct ntasi_agx_uat_params uat;
    uint64_t user_start, user_end;
    uint64_t private_start, private_end;
    uint64_t compact_end, data_start;
};
const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id);
int agxw_profile_valid(const struct agxw_hardware_profile *profile);
int agxw_profile_user_range(const struct agxw_hardware_profile *profile,
                            uint64_t address, uint64_t size);
/* Root (level 2) index bits for this profile's IAS: 3 for G14, 6 for J813;
 * 0 for an invalid profile. */
uint32_t agxw_profile_root_index_bits(const struct agxw_hardware_profile *profile);
/* G17 render path. agxw_context_private_validate with the profile's VA
 * limits: the whole 4 GiB USC window starting at usc_exec_base must be user
 * address space. Returns 0 or -1. */
struct agxw_context_private;
struct agxw_submit_private;
int agxw_profile_context_private_validate(const struct agxw_hardware_profile *profile,
                                          const struct agxw_context_private *ctx,
                                          uint32_t blob_size);
/* G17 render path: submit private data v1 (flags 0) or v5 (read/clean ranges
 * sorted, non-overlapping, clean within read, inside the profile's user VA),
 * no syncs, no result allocation. Returns 0 or -1. */
int agxw_profile_submit_private_validate(const struct agxw_hardware_profile *profile,
                                         const struct agxw_submit_private *submit,
                                         uint32_t blob_size);
#endif
