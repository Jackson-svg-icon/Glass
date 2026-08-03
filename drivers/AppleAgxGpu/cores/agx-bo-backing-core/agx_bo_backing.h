/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BO_BACKING_H
#define NTASI_AGX_BO_BACKING_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_BO_UAT_PAGE_SHIFT 14u
#define NTASI_AGX_BO_UAT_PAGE_SIZE  (1ull << NTASI_AGX_BO_UAT_PAGE_SHIFT)

enum ntasi_agx_bo_backing_status {
    NTASI_AGX_BO_BACKING_OK = 0,
    NTASI_AGX_BO_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_BO_BACKING_ERR_LAYOUT = -2,
    NTASI_AGX_BO_BACKING_ERR_RANGE = -3,
};

/* Convert an MDL-style PFN vector into one physical base per 16-KiB UAT
 * page. The output is transactional: it is left untouched unless every
 * group is aligned, internally contiguous, and representable by PaBits.
 *
 * HostPageShift is the Windows PAGE_SHIFT used to form the PFNs. PaBits is
 * the address width accepted by the hardware PTE encoding (1..64).
 */
int ntasi_agx_bo_pfns_to_uat_pages(const uint64_t *Pfns, size_t PfnCount,
                                   uint32_t HostPageShift, uint32_t PaBits,
                                   uint64_t *UatPages,
                                   size_t UatPageCapacity,
                                   size_t *OutUatPageCount);

#endif
