/* SPDX-License-Identifier: MIT */
#include "agx_bo_backing.h"

#include <stdio.h>
#include <stdlib.h>

static void
check(int Condition, const char *Message)
{
    if (!Condition) {
        fprintf(stderr, "FAIL: %s\n", Message);
        exit(1);
    }
}

int
main(void)
{
    const uint64_t valid[] = {4, 5, 6, 7, 12, 13, 14, 15};
    const uint64_t misaligned[] = {5, 6, 7, 8};
    const uint64_t scattered[] = {4, 5, 9, 7};
    const uint64_t range[] = {1ull << 36, (1ull << 36) + 1,
                              (1ull << 36) + 2, (1ull << 36) + 3};
    const uint64_t overflow[] = {UINT64_MAX, 0, 1, 2};
    uint64_t output[2] = {0xaaaaaaaaaaaaaaaaull, 0xbbbbbbbbbbbbbbbbull};
    size_t count = 99;

    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 8, 12, 48, output, 2,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK,
          "two aligned 16-KiB groups");
    check(count == 2 && output[0] == 0x4000 && output[1] == 0xc000,
          "exact UAT physical bases");

    output[0] = 0xaaaaaaaaaaaaaaaaull;
    count = 99;
    check(ntasi_agx_bo_pfns_to_uat_pages(misaligned, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "misaligned group rejected");
    check(output[0] == 0xaaaaaaaaaaaaaaaaull && count == 99,
          "alignment failure is transactional");

    check(ntasi_agx_bo_pfns_to_uat_pages(scattered, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "scattered group rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(range, 4, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "physical address above PTE width rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 4, 12, 14, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "whole UAT page must fit physical width");
    check(ntasi_agx_bo_pfns_to_uat_pages(overflow, 4, 12, 64, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_RANGE,
          "PFN shift overflow rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 7, 12, 48, output, 2,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_LAYOUT,
          "partial UAT group rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 8, 12, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_ERR_ARGUMENT,
          "short output vector rejected");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 2, 13, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK &&
              output[0] == 0x8000,
          "8-KiB host pages supported");
    check(ntasi_agx_bo_pfns_to_uat_pages(valid, 1, 14, 48, output, 1,
                                          &count) ==
              NTASI_AGX_BO_BACKING_OK &&
              output[0] == 0x10000,
          "16-KiB host pages supported");

    puts("agx_bo_backing: all tests passed");
    return 0;
}
