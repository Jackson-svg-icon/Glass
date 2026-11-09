/* SPDX-License-Identifier: MIT */
/*
 * Offline replay of the WDK-free pieces the G17 render start adds
 * (FAILURE-MODEL.md):
 * - the root-index setter (S3);
 * - the J813 private range and the profile validators (M4, and items 1-2 of
 *   the test client's list);
 * - the TTBAT context picker (P1);
 * - the aperture-only plan (M2/S6);
 * - the boot core's replace/clear primitive under the handoff lock
 *   (P2/P3/P5/P6);
 * - the DDI journal ring (D1/D2).
 * It writes journal.bin for decode-ddi-journal.py.
 *
 * The km glue (AppleAgxWddmG17Render.c and the DDI hooks) is only verified
 * by the WDK build; nothing here runs it.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_contract.h"
#include "agxw_g17_boot.h"
#include "agxw_memory.h"
#include "agxw_paging.h"
#include "agxw_profile.h"
#include "agxw_vm.h"

static int checks, failures;
#define check(cond, ...)                                                                 \
    do                                                                                   \
    {                                                                                    \
        int ok_ = (cond) ? 1 : 0; /* evaluated once: conditions have side effects */    \
        checks++;                                                                        \
        printf(ok_ ? "ok   " : "FAIL ");                                                 \
        if (!ok_)                                                                        \
            failures++;                                                                  \
        printf(__VA_ARGS__);                                                             \
        printf("\n");                                                                    \
    } while (0)

/* ---- A fake boot session: only what the TTBAT primitives touch ---- */
static uint8_t handoff[0x4000], ttbs[0x4000];
static unsigned tlbis, barriers;
static void fake_barrier(void *c)
{
    (void)c;
    barriers++;
}
static void fake_tlbi(void *c)
{
    (void)c;
    tlbis++;
}
static uint64_t ld(const uint8_t *p, size_t off)
{
    uint64_t v;
    memcpy(&v, p + off, 8);
    return v;
}
static struct agxw_g17_boot boot; /* large: static */

static void boot_reset(void)
{
    memset(&boot, 0, sizeof(boot));
    memset(handoff, 0, sizeof(handoff));
    memset(ttbs, 0, sizeof(ttbs));
    boot.ops.barrier = fake_barrier;
    boot.ops.tlbi_all = fake_tlbi;
    boot.config.regions[AGXW_G17_REGION_HANDOFF].cpu = handoff;
    boot.config.regions[AGXW_G17_REGION_HANDOFF].size = sizeof(handoff);
    boot.config.regions[AGXW_G17_REGION_TTBS].cpu = ttbs;
    boot.config.regions[AGXW_G17_REGION_TTBS].size = sizeof(ttbs);
    boot.running = 1;
    tlbis = barriers = 0;
}

static uint64_t ttb(uint64_t root, uint32_t ctx)
{
    return root | 1u | ((uint64_t)ctx << 48);
}

static void test_root_bits(void)
{
    const struct agxw_hardware_profile *g14 = agxw_profile_lookup(AGXW_PROFILE_G14);
    const struct agxw_hardware_profile *j813 = agxw_profile_lookup(AGXW_PROFILE_J813);
    uint32_t dst = 0, out = 0;

    check(agxw_paging_root_index_bits() == 3 && agxw_page_table_entry_count(2) == 8,
          "S3: the default root decodes 8 entries (G14 unchanged)");
    check(agxw_profile_root_index_bits(g14) == 3 && agxw_profile_root_index_bits(j813) == 6 &&
              agxw_profile_root_index_bits(NULL) == 0,
          "S3: profile root bits G14=3, J813=6 (AgxwProfileLevelDesc's l0_bit-36); invalid=0");
    check(agxw_update_page_table_span(2, 0, 64, AGXW_PTE_GROUP_NATIVE_16K, 0, &dst, &out) != 0,
          "S3: a 64-entry root update is refused at the G14 default");
    check(agxw_paging_set_root_index_bits(agxw_profile_root_index_bits(j813)) == 0 &&
              agxw_page_table_entry_count(2) == 64,
          "S3: the J813 setter makes the root 64 entries");
    check(agxw_update_page_table_span(2, 0, 64, AGXW_PTE_GROUP_NATIVE_16K, 0, &dst, &out) == 0 &&
              dst == 0 && out == 64,
          "S3: a full 64-entry root update spans 64 hardware entries");
    check(agxw_update_page_table_span(2, 1, 64, AGXW_PTE_GROUP_NATIVE_16K, 0, &dst, &out) != 0,
          "S3: an update past entry 63 is refused");
    check(agxw_page_table_entry_count(0) == 2048 && agxw_page_table_entry_count(1) == 2048,
          "S3: the setter leaves the two lower levels alone");
    check(agxw_paging_set_root_index_bits(0) != 0 && agxw_paging_set_root_index_bits(12) != 0 &&
              agxw_page_table_entry_count(2) == 64,
          "S3: out-of-range root bits refused, value unchanged");
    check(agxw_paging_set_root_index_bits(3) == 0 && agxw_page_table_entry_count(2) == 8,
          "S3: restoring the default restores 8 entries");
}

static int vm_calls;
static int32_t vm_backend(void *c, uint32_t id, const struct agxw_vm_description *d)
{
    (void)c;
    (void)id;
    (void)d;
    vm_calls++;
    return 0;
}

static void test_profile(void)
{
    const struct agxw_hardware_profile *g14 = agxw_profile_lookup(AGXW_PROFILE_G14);
    const struct agxw_hardware_profile *j = agxw_profile_lookup(AGXW_PROFILE_J813);
    struct agxw_vm_description d;
    struct agxw_vm_table table;
    struct agxw_vm_backend backend = {(void *)1, vm_backend, vm_backend};
    uint32_t id = 0;
    int32_t bs = 0;
    const uint64_t page = 0x4000;

    check(j->private_start == UINT64_C(0x1000400000) && j->private_end == UINT64_C(0x1800000000),
          "M4: the J813 driver range is [0x10_0040_0000, 0x18_0000_0000)");
    check(agxw_profile_user_range(j, UINT64_C(0x1000018000), page),
          "M4: the M5 VDM page 0x10_0001_8000 is user address space");
    check(agxw_profile_user_range(j, UINT64_C(0x1000400000) - page, page),
          "M4: the last page below the driver range is user");
    check(!agxw_profile_user_range(j, UINT64_C(0x1000400000), page) &&
              !agxw_profile_user_range(j, UINT64_C(0x1000400000) - page, 2 * page) &&
              !agxw_profile_user_range(j, UINT64_C(0x17ffffc000), page),
          "M4: the driver range, and anything straddling it, is refused");
    check(agxw_profile_user_range(j, UINT64_C(0x1800000000), page) &&
              agxw_profile_user_range(j, UINT64_C(0x10000000000), UINT64_C(1) << 32),
          "M4: above the driver range, and the whole USC window, is user");
    check(!agxw_profile_user_range(j, UINT64_C(0xffc000), page) &&
              !agxw_profile_user_range(j, (UINT64_C(1) << 42) - 0x8000, page),
          "M4: below user_start, and the final reserved pages, are refused");
    check(agxw_profile_user_range(g14, 0x4000, page) &&
              !agxw_profile_user_range(g14, AGXW_VM_KERNEL_CARVEOUT_BASE, page) &&
              !agxw_profile_user_range(g14, UINT64_C(0x10000000000), page),
          "G14 user admission unchanged (carveout and >39-bit refused)");
    check(agxw_vm_description_init_profile(&d, j) == 0 &&
              d.kernel_start == UINT64_C(0x1000400000) && d.kernel_end == UINT64_C(0x1800000000),
          "M4: the VM description follows the profile");
    agxw_vm_table_init(&table);
    vm_calls = 0;
    check(agxw_vm_create_profile(j, &table, &backend, &d, &id, &bs) == 0 && id == 1 &&
              vm_calls == 1,
          "M4: CreateDevice's J813 VM is admitted with the new range");
    d.kernel_start = UINT64_C(0x1000000000);
    vm_calls = 0;
    check(agxw_vm_create_profile(j, &table, &backend, &d, &id, &bs) != 0 && vm_calls == 0,
          "M4: the old range is refused before the backend");
}

static void test_context_private(void)
{
    const struct agxw_hardware_profile *g14 = agxw_profile_lookup(AGXW_PROFILE_G14);
    const struct agxw_hardware_profile *j = agxw_profile_lookup(AGXW_PROFILE_J813);
    struct agxw_context_private c;

    memset(&c, 0, sizeof(c));
    c.version = AGXW_CONTEXT_PRIVATE_VERSION;
    c.struct_size = sizeof(c);
    c.priority = AGXW_PRIORITY_MEDIUM;
    c.usc_exec_base = UINT64_C(0x10000000000);
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) == 0,
          "client 1: the client's context private data (MEDIUM, USC 0x100_0000_0000) passes on J813");
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) != 0 &&
              agxw_profile_context_private_validate(g14, &c, sizeof(c)) != 0,
          "client 1: the same base is refused by the 39-bit validator and the G14 profile");
    c.usc_exec_base = UINT64_C(0x1000400000);
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) != 0,
          "client 1: a USC window starting in the driver range is refused");
    c.usc_exec_base = (UINT64_C(1) << 42) - (UINT64_C(1) << 32);
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) != 0,
          "client 1: a USC window running into the reserved top pages is refused");
    c.usc_exec_base = UINT64_C(0x10000000000) + 0x1000;
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) != 0,
          "client 1: an unaligned USC base is refused");
    c.usc_exec_base = UINT64_C(0x10000000000);
    c.priority = AGXW_PRIORITY_REALTIME + 1;
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) != 0,
          "client 1: a priority above REALTIME is refused");
    c.priority = AGXW_PRIORITY_MEDIUM;
    c.version = 2;
    check(agxw_profile_context_private_validate(j, &c, sizeof(c)) != 0 &&
              agxw_profile_context_private_validate(j, &c, sizeof(c) - 1) != 0,
          "client 1: a wrong version or a short blob is refused");
}

static uint8_t blob[8192];
static void test_submit_private(void)
{
    const struct agxw_hardware_profile *j = agxw_profile_lookup(AGXW_PROFILE_J813);
    struct agxw_submit_private v1;
    struct agxw_submit_private_v5 v5;
    struct agxw_submit_read_range r[17];
    uint32_t bytes;

    memset(&v1, 0, sizeof(v1));
    v1.version = AGXW_SUBMIT_PRIVATE_VERSION_V1;
    v1.struct_size = sizeof(v1);
    check(agxw_profile_submit_private_validate(j, &v1, sizeof(v1)) == 0,
          "client 2: v1 private data with no syncs passes");
    v1.out_sync_count = 1;
    check(agxw_profile_submit_private_validate(j, &v1, sizeof(v1)) != 0,
          "client 2: an out sync is refused (the G17 path signals only the fence)");
    v1.out_sync_count = 0;
    v1.result_allocation = 7;
    check(agxw_profile_submit_private_validate(j, &v1, sizeof(v1)) != 0,
          "client 2: a result allocation is refused");
    v1.result_allocation = 0;
    v1.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    check(agxw_profile_submit_private_validate(j, &v1, sizeof(v1)) != 0,
          "client 2: flags on v1 are refused");

    /* The triangle's shape: one run at 0x10_0001_8000 and 16 in the USC window. */
    r[0].gpu_va = UINT64_C(0x1000018000), r[0].length = 0x10000;
    for (int i = 1; i < 17; i++)
        r[i].gpu_va = UINT64_C(0x10000000000) + (uint64_t)i * 0x100000, r[i].length = 0x8000;
    memset(&v5, 0, sizeof(v5));
    v5.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    v5.base.struct_size = sizeof(v5);
    v5.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_CLEAN_SET_COMPLETE |
                    AGXW_SUBMIT_HOST_WRITES_RELEASED;
    v5.read_range_count = 17;
    v5.clean_range_count = 17;
    memcpy(blob, &v5, sizeof(v5));
    memcpy(blob + sizeof(v5), r, sizeof(r));
    memcpy(blob + sizeof(v5) + sizeof(r), r, sizeof(r));
    bytes = (uint32_t)(sizeof(v5) + 2 * sizeof(r));
    check(agxw_submit_private_validate((const struct agxw_submit_private *)blob, bytes) != 0,
          "client 2: the G14 validator refuses the 17 USC-window ranges");
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes) == 0,
          "client 2: the J813 profile admits the same v5 private data");
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes - 1) != 0,
          "client 2: a truncated range vector is refused");
    r[5].gpu_va = r[4].gpu_va + 0x4000; /* overlaps r[4] */
    memcpy(blob + sizeof(v5), r, sizeof(r));
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes) != 0,
          "client 2: overlapping read ranges are refused");
    r[5].gpu_va = UINT64_C(0x10000000000) + 5 * 0x100000;
    r[3].gpu_va = UINT64_C(0x1000400000); /* driver range, unsorted too */
    memcpy(blob + sizeof(v5), r, sizeof(r));
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes) != 0,
          "client 2: a range in the driver range is refused");
    r[3].gpu_va = UINT64_C(0x10000000000) + 3 * 0x100000;
    memcpy(blob + sizeof(v5), r, sizeof(r));
    r[16].length = 0x10000; /* clean larger than read */
    memcpy(blob + sizeof(v5) + sizeof(r), r, sizeof(r));
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes) != 0,
          "client 2: a clean range outside the read set is refused");
    ((struct agxw_submit_private *)blob)->version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
    check(agxw_profile_submit_private_validate(j, (const struct agxw_submit_private *)blob,
                                               bytes) != 0,
          "client 2: v3/v4 (fence dependencies) are refused on G17");
}

static void test_pick_context(void)
{
    uint64_t busy = 0;

    check(agxw_vm_g17_pick_context(0) == 5, "P1: the first VM gets TTBAT slot 5");
    check(agxw_vm_g17_pick_context(UINT64_C(0x1f)) == 5,
          "P1: slots 0..4 are never handed out, busy or not");
    busy = (UINT64_C(1) << 5) | (UINT64_C(1) << 6);
    check(agxw_vm_g17_pick_context(busy) == 7, "P1: a retained slot 5/6 is skipped");
    for (uint32_t c = 5; c <= 62; c++)
        busy |= UINT64_C(1) << c;
    check(agxw_vm_g17_pick_context(busy) == 0,
          "P1: with 5..62 busy there is no slot (CreateDevice refused), 63 is never used");
    busy &= ~(UINT64_C(1) << 62);
    check(agxw_vm_g17_pick_context(busy) == 62, "P1: slot 62 is the last one");
}

static void test_plan(void)
{
    struct agxw_alloc_private a;
    struct agxw_allocation_plan plan, before;

    /* The client's allocation private data: v1, flags 0, align_log2 16, 64 KiB multiple. */
    memset(&a, 0, sizeof(a));
    a.version = AGXW_ALLOC_PRIVATE_VERSION;
    a.struct_size = sizeof(a);
    a.size = 0x30000;
    a.align_log2 = 16;
    check(agxw_create_allocation_plan(NULL, 0, 0, 1, &a, sizeof(a), &plan) == AGXW_MEMORY_OK &&
              plan.preferred_segment == AGXW_SEGMENT_APERTURE && plan.sparse_shadow == 0,
          "client 5: the client's allocation plans as an eager aperture BO on G14");
    check(agxw_allocation_plan_restrict_aperture(&plan) == AGXW_MEMORY_OK &&
              plan.preferred_segment == AGXW_SEGMENT_APERTURE &&
              plan.supported_segment_set == AGXW_APERTURE_SEGMENT_SET && plan.native_local == 0 &&
              plan.sparse_shadow == 1 && plan.allocation_size == 0x30000,
          "M2: G17 restricts it to the aperture with lazily leased records");
    a.flags = AGXW_ALLOC_VM_PRIVATE;
    check(agxw_create_allocation_plan(NULL, 0, 0, 1, &a, sizeof(a), &plan) == AGXW_MEMORY_OK &&
              plan.native_local == 1 && plan.preferred_segment == AGXW_SEGMENT_LOCAL,
          "G14: a VM-private WC BO still prefers the local segment");
    check(agxw_allocation_plan_restrict_aperture(&plan) == AGXW_MEMORY_OK &&
              plan.native_local == 0 && plan.supported_segment_set == AGXW_APERTURE_SEGMENT_SET,
          "M2: G17 removes the local segment from it");
    a.flags = AGXW_ALLOC_SHAREABLE;
    check(agxw_create_allocation_plan(NULL, 0, 0, 1, &a, sizeof(a), &plan) != AGXW_MEMORY_OK,
          "a shareable BO outside a resource is refused before the G17 step");
    memset(&plan, 0, sizeof(plan));
    plan.primary = 1;
    plan.preferred_segment = AGXW_SEGMENT_LOCAL;
    before = plan;
    check(agxw_allocation_plan_restrict_aperture(&plan) == AGXW_MEMORY_UNSUPPORTED &&
              !memcmp(&plan, &before, sizeof(plan)),
          "S6: a primary is refused on the render-only adapter, plan untouched");
    plan.primary = 0, plan.shareable = 1, before = plan;
    check(agxw_allocation_plan_restrict_aperture(&plan) == AGXW_MEMORY_UNSUPPORTED &&
              !memcmp(&plan, &before, sizeof(plan)),
          "S6: a shareable allocation is refused, plan untouched");
    check(agxw_allocation_plan_restrict_aperture(NULL) == AGXW_MEMORY_INVALID,
          "a NULL plan is invalid");
}

static void test_ttbat(void)
{
    uint64_t slot[2];
    const uint64_t root = UINT64_C(0x8000cc000), empty = UINT64_C(0x8000d0000);
    const uint64_t root2 = UINT64_C(0x8000d4000);

    boot_reset();
    check(agxw_g17_boot_publish_context(&boot, 5, ttb(root, 5), ttb(empty, 5)) == 0 &&
              ld(ttbs, 5 * 16) == ttb(root, 5) && ld(ttbs, 5 * 16 + 8) == ttb(empty, 5) &&
              tlbis == 1,
          "P4: the first publication writes TTBAT[5] and invalidates");
    check(agxw_g17_boot_read_context(&boot, 5, slot) == 0 && slot[0] == ttb(root, 5) &&
              slot[1] == ttb(empty, 5),
          "P4: the read-back the SET_ROOT journal entry uses sees the published pair");
    check(handoff[0x10] == 0 && ld(handoff, 0x14) == 1,
          "P3: the handoff lock is released (AP flag clear, turn handed to the firmware)");
    check(agxw_g17_boot_publish_context(&boot, 5, ttb(root2, 5), ttb(empty, 5)) ==
                  AGXW_G17_BOOT_ERR_BUSY &&
              ld(ttbs, 5 * 16) == ttb(root, 5) && tlbis == 1,
          "P2: a second publication to the same slot is refused, nothing written");
    check(agxw_g17_boot_replace_context(&boot, 5, ttb(root2, 5), ttb(empty, 5)) == 0 &&
              ld(ttbs, 5 * 16) == ttb(root2, 5) && tlbis == 2,
          "P5: this VM's root move replaces the slot and invalidates");
    check(agxw_g17_boot_replace_context(&boot, 5, ttb(root2, 6), ttb(empty, 5)) ==
                  AGXW_G17_BOOT_ERR_ARGUMENT &&
              agxw_g17_boot_replace_context(&boot, 5, root2, ttb(empty, 5)) ==
                  AGXW_G17_BOOT_ERR_ARGUMENT &&
              agxw_g17_boot_replace_context(&boot, 5, ttb(root2, 5), 0) ==
                  AGXW_G17_BOOT_ERR_ARGUMENT &&
              ld(ttbs, 5 * 16) == ttb(root2, 5) && tlbis == 2,
          "P4: a wrong context tag, a missing valid bit or a half-clear is refused untouched");
    check(agxw_g17_boot_replace_context(&boot, 4, 0, 0) == AGXW_G17_BOOT_ERR_ARGUMENT &&
              agxw_g17_boot_replace_context(&boot, 63, 0, 0) == AGXW_G17_BOOT_ERR_ARGUMENT,
          "P1: slots 4 and 63 are refused");
    boot.job_contexts = UINT64_C(1) << 5;
    check(agxw_g17_boot_replace_context(&boot, 5, 0, 0) == AGXW_G17_BOOT_ERR_BUSY &&
              ld(ttbs, 5 * 16) == ttb(root2, 5),
          "M7: a slot owned by a job session is never cleared");
    check(agxw_g17_boot_replace_context(&boot, 5, ttb(root, 5), ttb(empty, 5)) == 0 &&
              ld(ttbs, 5 * 16) == ttb(root, 5),
          "P5: a job-owned slot still follows VidMm's root (the job goes stale in km)");
    boot.job_contexts = 0;
    check(agxw_g17_boot_replace_context(&boot, 5, 0, 0) == 0 && ld(ttbs, 5 * 16) == 0 &&
              ld(ttbs, 5 * 16 + 8) == 0,
          "P2: DestroyDevice clears a slot no job owns");
    check(agxw_g17_boot_publish_context(&boot, 5, ttb(root, 5), ttb(empty, 5)) == 0,
          "P2: a cleared slot can be published again by the next device");
    /* P3: the firmware holds the lock and never yields. */
    handoff[0x11] = 1;
    {
        unsigned before = tlbis;
        int r = agxw_g17_boot_replace_context(&boot, 5, ttb(root2, 5), ttb(empty, 5));
        check(r == AGXW_G17_BOOT_ERR_UAT && ld(ttbs, 5 * 16) == ttb(root, 5) && tlbis == before &&
                  handoff[0x10] == 0 &&
                  (boot.trace.detail == 0x10CCu || boot.trace.detail == 0x10CDu),
              "P3: a handoff-lock timeout writes nothing, leaves no AP claim, records 0x10CC/D");
    }
    handoff[0x11] = 0;
    boot.faulted = 1;
    check(agxw_g17_boot_replace_context(&boot, 5, 0, 0) == AGXW_G17_BOOT_ERR_ARGUMENT &&
              agxw_g17_boot_publish_context(&boot, 6, ttb(root, 6), ttb(empty, 6)) ==
                  AGXW_G17_BOOT_ERR_ARGUMENT,
          "C3: a faulted session refuses every TTBAT change");
    check(agxw_g17_boot_read_context(&boot, 5, slot) == 0 && slot[0] == ttb(root, 5) &&
              agxw_g17_boot_read_context(&boot, 64, slot) == AGXW_G17_BOOT_ERR_ARGUMENT,
          "the read-back still works after a fault; slot 64 does not exist");
}

static struct agxw_g17_ddi_journal journal;
static void test_journal(const char *dir)
{
    char path[1024];
    FILE *f;

    agxw_g17_ddi_journal_init(&journal);
    check(journal.magic == AGXW_G17_DDI_JOURNAL_MAGIC && journal.size == sizeof(journal) &&
              journal.size == 80 + 64 * 24 && journal.capacity == 64 &&
              journal.sync_first == AGXW_G17_DDI_STATUS_NONE,
          "D1: the journal header is fixed-size, little-endian, pointer-free (1616 bytes)");
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_START, AGXW_G17_REASON_OK, 0, 0,
                                6u | (16u << 16) | ((uint64_t)1000 << 32));
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_QUERY_SEGMENT, AGXW_G17_REASON_OK, 0, 0,
                                1u | ((uint64_t)0x40000000 << 8));
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_OK, 0,
                                1u | (5u << 8), 0);
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_OK, 0,
                                1u | (5u << 8), UINT64_C(0x50008000cc001));
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_SHADOW_PRESENT,
                                (int32_t)0xC00000BBu, 1u | (5u << 8) | (1u << 16), 2);
    check(journal.total == 5 && journal.entries[4].seq == 4 &&
              journal.entries[4].reason == AGXW_G17_REASON_SHADOW_PRESENT &&
              journal.entries[4].where == (1u | (5u << 8) | (1u << 16)),
          "D1: entries keep ddi, reason, status, where and detail in order");
    for (uint32_t i = 0; i < 70; i++)
        agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_OK, 0, 1,
                                    0x100u + i);
    check(journal.total == 75 && journal.entries[75 % 64].seq != 75 &&
              journal.entries[74 % 64].seq == 74 && journal.entries[74 % 64].detail == 0x100u + 69 &&
              journal.entries[11 % 64].seq == 75 - 64,
          "D2: the ring keeps the last 64 of 75 entries; total counts all of them");
    /* A representative header for the decoder. */
    journal.lost = 1;
    journal.sync_first = 0;
    journal.sync_last = (int32_t)0xC0000184u;
    journal.sync_ok = 3;
    journal.sync_fail = 1;
    journal.dpc_true = 3;
    journal.notified = 3;
    journal.root_bits = 6;
    journal.persisted = 9;
    agxw_g17_ddi_journal_record(&journal, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, -9,
                                1u | (5u << 8), ((uint64_t)18 << 32) | 0x77u);
    snprintf(path, sizeof(path), "%s/journal.bin", dir);
    f = fopen(path, "wb");
    check(f != NULL && fwrite(&journal, sizeof(journal), 1, f) == 1, "journal.bin written");
    if (f)
        fclose(f);
    agxw_g17_ddi_journal_record(NULL, 1, 0, 0, 0, 0);
    journal.magic = 0;
    agxw_g17_ddi_journal_record(&journal, 1, 0, 0, 0, 0);
    check(journal.total == 76, "D1: recording into a NULL or uninitialised journal does nothing");
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    test_root_bits();
    test_profile();
    test_context_private();
    test_submit_private();
    test_pick_context();
    test_plan();
    test_ttbat();
    test_journal(argv[1]);
    printf("RESULT %s %d\n", failures ? "FAIL" : "PASS", checks);
    return failures ? 1 : 0;
}
