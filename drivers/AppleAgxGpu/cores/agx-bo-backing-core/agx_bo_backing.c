/* SPDX-License-Identifier: MIT */
#include "agx_bo_backing.h"

#include <limits.h>

static int
validate_group(const uint64_t *Pfns, size_t First, size_t PagesPerUat,
               uint32_t HostPageShift, uint32_t PaBits, uint64_t *OutPa)
{
    uint64_t firstPfn = Pfns[First];
    uint64_t firstPa;
    uint64_t lastPa;

    if (firstPfn > (UINT64_MAX >> HostPageShift))
        return NTASI_AGX_BO_BACKING_ERR_RANGE;
    firstPa = firstPfn << HostPageShift;
    if ((firstPa & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0)
        return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    if (firstPa > UINT64_MAX - (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u))
        return NTASI_AGX_BO_BACKING_ERR_RANGE;
    lastPa = firstPa + (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    if (PaBits < 64u && (lastPa >> PaBits) != 0)
        return NTASI_AGX_BO_BACKING_ERR_RANGE;

    for (size_t page = 1; page < PagesPerUat; page++) {
        if (firstPfn > UINT64_MAX - page ||
            Pfns[First + page] != firstPfn + page)
            return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    }
    *OutPa = firstPa;
    return NTASI_AGX_BO_BACKING_OK;
}

int
ntasi_agx_bo_pfns_to_uat_pages(const uint64_t *Pfns, size_t PfnCount,
                               uint32_t HostPageShift, uint32_t PaBits,
                               uint64_t *UatPages, size_t UatPageCapacity,
                               size_t *OutUatPageCount)
{
    size_t pagesPerUat;
    size_t uatPageCount;
    uint64_t ignored;

    if (Pfns == NULL || UatPages == NULL || OutUatPageCount == NULL ||
        HostPageShift >= 64u || HostPageShift > NTASI_AGX_BO_UAT_PAGE_SHIFT ||
        PaBits == 0 || PaBits > 64u)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;
    pagesPerUat = (size_t)1u <<
                  (NTASI_AGX_BO_UAT_PAGE_SHIFT - HostPageShift);
    if (PfnCount == 0 || (PfnCount % pagesPerUat) != 0)
        return NTASI_AGX_BO_BACKING_ERR_LAYOUT;
    uatPageCount = PfnCount / pagesPerUat;
    if (uatPageCount > UatPageCapacity)
        return NTASI_AGX_BO_BACKING_ERR_ARGUMENT;

    /* Validate the entire vector before exposing any partial output. */
    for (size_t page = 0; page < uatPageCount; page++) {
        int rc = validate_group(Pfns, page * pagesPerUat, pagesPerUat,
                                HostPageShift, PaBits, &ignored);
        if (rc != NTASI_AGX_BO_BACKING_OK)
            return rc;
    }
    for (size_t page = 0; page < uatPageCount; page++) {
        (void)validate_group(Pfns, page * pagesPerUat, pagesPerUat,
                             HostPageShift, PaBits, &UatPages[page]);
    }
    *OutUatPageCount = uatPageCount;
    return NTASI_AGX_BO_BACKING_OK;
}
