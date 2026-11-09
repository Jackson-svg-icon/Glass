/* SPDX-License-Identifier: MIT */
/*
 * The C side of the J813 client VA differential (run.py, FAILURE-MODEL.md).
 *
 *   replay --checks OUT     structural checks; first line: the published VA
 *                           params; last line: RESULT PASS|FAIL n/m.
 *   replay CASES OUT        one verdict line per case, for run.py to compare
 *                           with reference.rs (Linux e50ba38).
 *
 * Every verdict comes from production code: the params builder, the J813
 * profile (agxw_profile.c: read ranges in v3/v5 submit records, the DMA
 * buffer range, the USC window), the contract core the winsys compiles
 * (agxw_contract.c: bind and read-range validators over the layout the
 * published params describe), the paging guard (agxw_paging.c), and the job's
 * command-pointer admission (translate_covers, extracted from agxw_g17_job.c
 * by run.py into job_covers.inc with covers() stubbed to "mapped").
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_contract.h"
#include "agxw_g17_params.h"
#include "agxw_g17_translate.h"
#include "agxw_paging.h"
#include "agxw_profile.h"

struct agxw_g17_job;
/* The job's page-table walk; the differential asks about addresses only. */
static int covers(struct agxw_g17_job *j, uint64_t va, uint64_t size, int write)
{
    (void)j, (void)va, (void)size, (void)write;
    return 1;
}
#include "job_covers.inc"

/* agxw_g17_job.c's constants are the contract's and the profile's. */
_Static_assert(KERNEL_START == AGXW_J813_DRIVER_START, "job KERNEL_START is the driver range");
_Static_assert(KERNEL_END == AGXW_J813_DRIVER_END, "job KERNEL_END is the driver range");

#define P UINT64_C(0x4000)
#define LEAF_SPAN (UINT64_C(2048) * P)

static const struct agxw_g17_params_identity m5 = {0x0b011000u, 0x0001010au, {0x3ffu, 0u, 0u}};
static const struct agxw_hardware_profile *j813;
static struct agxw_g17_params_global params;
static struct agxw_va_layout layout; /* what the winsys derives from params */

static unsigned checks, failures;
static FILE *report;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok)
        failures++;
    fprintf(report, "%s %s\n", ok ? "PASS" : "FAIL", what);
}

static int setup(void)
{
    j813 = agxw_profile_lookup(AGXW_PROFILE_J813);
    if (agxw_g17_params_build(&m5, j813, &params) != 0)
        return -1;
    return agxw_va_layout_from_params(params.gpu_generation, params.vm_start, params.vm_end,
                                      params.vm_kernel_min_size, &layout);
}

/* ---- Verdicts ------------------------------------------------------------------------- */

static int read_v3(uint64_t va, uint64_t length, int profile)
{
    struct {
        struct agxw_submit_private_v3 h;
        struct agxw_submit_read_range r[1];
    } s;
    memset(&s, 0, sizeof(s));
    s.h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
    s.h.base.struct_size = (uint32_t)sizeof(s.h);
    s.h.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    s.h.read_range_count = 1;
    s.r[0].gpu_va = va;
    s.r[0].length = length;
    return (profile ? agxw_profile_submit_private_validate(j813, &s.h.base, sizeof(s))
                    : agxw_submit_private_validate_layout(&s.h.base, sizeof(s), &layout)) == 0;
}

/* v5: the range as the read set and again as the clean set. */
static int read_v5(uint64_t va, uint64_t length)
{
    struct {
        struct agxw_submit_private_v5 h;
        struct agxw_submit_read_range r[2];
    } s;
    memset(&s, 0, sizeof(s));
    s.h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    s.h.base.struct_size = (uint32_t)sizeof(s.h);
    s.h.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_CLEAN_SET_COMPLETE;
    s.h.read_range_count = 1;
    s.h.clean_range_count = 1;
    s.r[0].gpu_va = s.r[1].gpu_va = va;
    s.r[0].length = s.r[1].length = length;
    return agxw_profile_submit_private_validate(j813, &s.h.base, sizeof(s)) == 0;
}

static int usc_ok(uint64_t base, int profile)
{
    struct agxw_context_private c;
    memset(&c, 0, sizeof(c));
    c.version = AGXW_CONTEXT_PRIVATE_VERSION;
    c.struct_size = (uint32_t)sizeof(c);
    c.priority = AGXW_PRIORITY_MEDIUM;
    c.usc_exec_base = base;
    return (profile ? agxw_profile_context_private_validate(j813, &c, sizeof(c))
                    : agxw_context_private_validate_layout(&c, sizeof(c), 0, 0, &layout)) == 0;
}

/* The paging guard over a bind's leaf writes, one UPDATE_PAGE_TABLE per leaf
 * as VidMm issues them, in 4 KiB (and, when aligned, 64 KiB) logical pages.
 * Returns the entries the guard keeps from the hardware twin, or -1 when it
 * placed a skip span other than exactly the leaf's overlap with the range. */
static int64_t guard_skipped(uint64_t va, uint64_t size, uint64_t logical)
{
    const uint64_t lo = j813->private_start, hi = j813->private_end;
    int64_t total = 0;
    for (uint64_t first = va; first < va + size;)
    {
        const uint64_t leaf = first & ~(LEAF_SPAN - 1u);
        const uint64_t end = va + size < leaf + LEAF_SPAN ? va + size : leaf + LEAF_SPAN;
        uint32_t sf = 0, sc = 0;
        uint64_t ov_lo = first > lo ? first : lo, ov_hi = end < hi ? end : hi;
        uint64_t want_first = 0, want_count = 0;
        if (agxw_leaf_update_driver_span(first, (uint32_t)((first - leaf) / logical), logical,
                                         (uint32_t)((first - leaf) / P),
                                         (uint32_t)((end - first) / P), lo, hi, &sf, &sc) != 0)
            return -1;
        if (ov_lo < ov_hi)
            want_first = (ov_lo - first) / P, want_count = (ov_hi - ov_lo) / P;
        if (sc != want_count || (sc != 0u && sf != want_first))
            return -1;
        total += sc;
        first = end;
    }
    return total;
}

static uint64_t hex(const char *s)
{
    return strtoull(s, NULL, 16);
}

static int run_cases(const char *in_path, const char *out_path)
{
    FILE *in = fopen(in_path, "r"), *out = fopen(out_path, "w");
    char id[64], kind[16], a[32], s[32];
    if (in == NULL || out == NULL)
        return 2;
    while (fscanf(in, "%63s %15s %31s %31s", id, kind, a, s) == 4)
    {
        const uint64_t va = hex(a), size = hex(s);
        if (strcmp(kind, "bind") == 0)
        {
            /* The winsys refuses a bind its layout does not admit; VidMm only
             * writes what the winsys mapped, and the guard keeps the driver
             * range's entries from the hardware twin whatever VidMm writes. */
            int winsys = agxw_va_layout_range_is_user(&layout, va, size);
            int64_t g4 = -2, g64 = -2;
            if (size != 0u && ((va | size) & (P - 1u)) == 0u && size <= (UINT64_C(1) << 36) &&
                va < (UINT64_C(1) << 42) && size <= (UINT64_C(1) << 42) - va)
            {
                g4 = guard_skipped(va, size, 0x1000u);
                if (((va | size) & UINT64_C(0xffff)) == 0u)
                    g64 = guard_skipped(va, size, 0x10000u);
            }
            fprintf(out, "%s winsys=%d guard4=%" PRId64 " guard64=%" PRId64 "\n", id, winsys, g4,
                    g64);
        }
        else if (strcmp(kind, "pages") == 0)
            fprintf(out, "%s read3=%d read5=%d winsys_read=%d dma=%d\n", id, read_v3(va, size, 1),
                    read_v5(va, size), read_v3(va, size, 0),
                    agxw_profile_user_range(j813, va, size));
        else if (strcmp(kind, "cmd") == 0)
            fprintf(out, "%s cmd=%d\n", id,
                    translate_covers(NULL, va, size, AGXW_G17_GPU_READ) &&
                        translate_covers(NULL, va, size, AGXW_G17_GPU_WRITE));
        else if (strcmp(kind, "usc") == 0)
            fprintf(out, "%s usc=%d winsys_usc=%d\n", id, usc_ok(va, 1), usc_ok(va, 0));
        else
            fprintf(out, "%s na\n", id);
    }
    fclose(in);
    fclose(out);
    return 0;
}

/* ---- Structural checks ------------------------------------------------------------------- */

static int run_checks(const char *path)
{
    struct agxw_va_layout earlier;
    uint64_t base = 0, size = 0;

    report = fopen(path, "w");
    if (report == NULL)
        return 2;
    fprintf(report, "params vm_start=%" PRIx64 " vm_end=%" PRIx64 " vm_kernel_min_size=%" PRIx64
                    " private_start=%" PRIx64 " private_end=%" PRIx64 " driver_base=%" PRIx64 "\n",
            params.vm_start, params.vm_end, params.vm_kernel_min_size, j813->private_start,
            j813->private_end, j813->driver_base);
    check(layout.user_start == params.vm_start && layout.user_end == params.vm_end &&
              layout.internal_start == j813->private_start &&
              layout.internal_end == j813->private_end,
          "F5: the winsys layout from the published params is the KMD's window and driver range");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000000000), params.vm_end,
                                     j813->private_end - j813->private_start, &earlier) == 0 &&
              earlier.internal_start == layout.internal_start &&
              earlier.internal_end == layout.internal_end,
          "F5: the earlier KMD's reply names the same driver range");
    check(j813->user_start == params.vm_start && j813->user_end == params.vm_end &&
              USER_END == j813->user_end && DRIVER_BASE == j813->driver_base &&
              USER_START == j813->user_start,
          "F1: profile, params and the job core agree on USER_START, USER_END, DRIVER_BASE");
    /* F9: the per-process reservation plus the guarded head is the driver range
     * (AppleAgxWddmProcess.c: VidMm's leaf covers 2^13 logical 4 KiB entries). */
    check(agxw_profile_driver_reservation(j813, LEAF_SPAN, &base, &size) == 0 &&
              base > j813->private_start && base - j813->private_start < LEAF_SPAN &&
              base + size == j813->private_end && (base & (LEAF_SPAN - 1u)) == 0u,
          "F9: reservation [base, private_end) is leaf aligned; the head below it is < one leaf");
    check(!(UINT64_C(0x100000000) < base + size && base < UINT64_C(0x100020000)),
          "F9: the reservation leaves the zero/scratch pages at 4 GiB to the client");
    /* F2: Honeykrisp's device-open binds. */
    check(agxw_va_layout_range_is_user(&layout, UINT64_C(0x100000000), UINT64_C(0x10000)) &&
              agxw_va_layout_range_is_user(&layout, UINT64_C(0x100010000), UINT64_C(0x10000)) &&
              read_v3(UINT64_C(0x100000000), UINT64_C(0x20000), 1) &&
              read_v3(UINT64_C(0x100000000), UINT64_C(0x20000), 0) &&
              guard_skipped(UINT64_C(0x100000000), UINT64_C(0x20000), 0x1000u) == 0,
          "F2: the zero and scratch pages at 4 GiB bind, read and reach the hardware twin");
    fprintf(report, "RESULT %s %u/%u\n", failures ? "FAIL" : "PASS", checks - failures, checks);
    fclose(report);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (setup() != 0)
    {
        fprintf(stderr, "setup: params or layout refused\n");
        return 2;
    }
    if (argc == 3 && strcmp(argv[1], "--checks") == 0)
        return run_checks(argv[2]);
    if (argc == 3)
        return run_cases(argv[1], argv[2]);
    fprintf(stderr, "usage: replay --checks OUT | replay CASES OUT\n");
    return 2;
}
