/* SPDX-License-Identifier: MIT
 *
 * Boot 2's paging items: the cases of FAILURE-MODES-boot2-paging.md.
 * Included by run.py after cases.c and cases-178-*.c, in the same program,
 * so every helper of those files is in scope; its entry is
 * cases_boot2_paging().
 */

/* ---- 1. A rebuilt leaf is the allocation's, at its address (a16, C2) ---- */

/* B's leaf table at U_LEAF_VA on VidMm's page (vidmm_table_page), X's four
 * pages at aperture 20000 mapped at leaf 0, then VidMm's move of the table:
 * its page restored into u_page8 and a non-initial UPDATE of leaf 2 there.
 * Before the move the case runs `between`. Returns the new twin. */
static PAGXW_PAGE_TABLE_SHADOW b2_move(HANDLE x, PAGXW_PROCESS process, NTSTATUS *s, PAGXW_PAGE_TABLE_SHADOW *old,
                                       void (*between)(HANDLE x), uint64_t *pre)
{
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, process, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, process, vidmm_table_page, 0);
    *old = twin_of(U_LEAF_PA, process);
    if (between != NULL) between(x);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));               /* VidMm's restore */
    model_add_cpu_page(u_page8, U_P8_PA);
    *pre = page_get(u_page8, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, process, u_page8, 0);
    return twin_of(U_P8_PA, process);
}

static void b2_world(void)
{
    A.ProcessList = &proc;
    proc.NumPasid = 1u;
}

/* A18: X destroyed with its MAP held and freed (P1: the entry stays live,
 * its stamp names no allocation). No unmap, so nothing revoked our twin. */
static void b2_destroy_and_free(HANDLE x) { p8_dead(x); }

static void b2_rebuild_dead_allocation_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;
    ULONG d = 0;

    begin("A", "b2_rebuild_dead_allocation_frame");
    b2_world();
    model_add_allocation(x);
    nt = b2_move(x, &proc, s, &old, b2_destroy_and_free, &pre);
    CHECK(all_success(s, 4) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)x, 0) &&
              leaf_names(pre, (uintptr_t)x, 0) && nt != NULL && twin_get(nt, 0) == 0u && page_get(u_page8, 0) == 0u &&
              A.PagingRebuildInvalidatedEntries == 1 && process_marks(&d) >= 1 && d == AGXW_RULE_A_DETAIL_REBUILD,
          "a rebuilt leaf never names a destroyed allocation's frame, though its entry is still live and our old "
          "twin still holds the leaf: invalid in the new twin and in VidMm's page, counted, B marked (rebuilt "
          "0x%llx, VidMm's 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (unsigned long long)page_get(u_page8, 0), (long)A.PagingRebuildInvalidatedEntries);
}

/* A19: X's destroy deferred (DestroyPending); it stays in the live list. */
static void b2_destroy_deferred(HANDLE x) { p8_destroy_deferred(x); }

static void b2_rebuild_destroy_pending_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;

    begin("A", "b2_rebuild_destroy_pending_frame");
    b2_world();
    model_add_allocation(x);
    nt = b2_move(x, &proc, s, &old, b2_destroy_deferred, &pre);
    CHECK(all_success(s, 4) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)x, 0) &&
              leaf_names(pre, (uintptr_t)x, 0) && nt != NULL &&
              twin_get(nt, 0) == 0u && A.PagingRebuildInvalidatedEntries == 1,
          "a rebuilt leaf never names the frame of an allocation Windows destroyed whose destroy we deferred "
          "(rebuilt 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (long)A.PagingRebuildInvalidatedEntries);
}

/* A20: X (8 pages, frames F0 and F1) unmapped and mapped again at another
 * range with its frames swapped: F0 is now X's offsets 4-7. */
static void b2_remap_swapped(HANDLE x)
{
    PFN_NUMBER pfns[8];
    NTSTATUS u, m;

    u = vidmm_unmap(&dev, x, 20000, 8);
    for (unsigned i = 0; i < 4u; i++) {
        pfns[i] = backing_pfn((uintptr_t)x, 4u + i);
        pfns[4u + i] = backing_pfn((uintptr_t)x, i);
    }
    m = vidmm_map(&dev, x, 20400, 8, 0, pfns);
    if (u != 0 || m != 0) printf("NOTE A b2_rebuild_same_allocation_other_offset: remap 0x%08x 0x%08x\n", u, m);
}

static void b2_rebuild_same_allocation_other_offset(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[5];

    begin("A", "b2_rebuild_same_allocation_other_offset");
    b2_world();
    model_add_allocation(x);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 8, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    b2_remap_swapped(x);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));
    model_add_cpu_page(u_page8, U_P8_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    s[4] = STATUS_SUCCESS;
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 5) && old != NULL && twin_get(old, 0) == 0u &&
              leaf_names(page_get(vidmm_table_page, 0), (uintptr_t)x, 0) && nt != NULL && twin_get(nt, 0) == 0u,
          "a rebuilt leaf whose frame its allocation now maps at another offset is invalid: the address's leaf "
          "was revoked (rebuilt 0x%llx)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
}

/* A21: the paging process (hProcess NULL): X's range unmapped with no
 * invalidating UPDATE, its pages reused for W, the table moved. */
static void b2_unmap_reuse(HANDLE x)
{
    HANDLE w = (HANDLE)0x1308;
    PFN_NUMBER pfns[4];
    NTSTATUS u, m;

    model_add_allocation(w);
    u = vidmm_unmap(&dev, x, 20000, 4);
    for (unsigned i = 0; i < 4u; i++) pfns[i] = backing_pfn((uintptr_t)x, i);
    m = vidmm_map(&dev, w, 20400, 4, 0, pfns);
    if (u != 0 || m != 0) printf("NOTE A b2_unmap_reuse: 0x%08x 0x%08x\n", u, m);
}

static void b2_rebuild_paging_process_reused_frame(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre = 0;

    begin("A", "b2_rebuild_paging_process_reused_frame");
    model_add_allocation(x);
    nt = b2_move(x, NULL, s, &old, b2_unmap_reuse, &pre);
    CHECK(all_success(s, 4) && old != NULL && twin_get(old, 0) == 0u && leaf_names(pre, (uintptr_t)x, 0) &&
              nt != NULL &&
              nt->OwnerProcess == NULL && !leaf_names(twin_get(nt, 0), (uintptr_t)x, 0),
          "the paging process's rebuilt leaf never names the pages the system reused for another allocation "
          "(rebuilt 0x%llx)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull);
}

/* A22: W is A's allocation, mapped by A's device, and B maps it too (a
 * shared surface): B's leaf of W survives a move of B's table. */
static void b2_rebuild_shared_allocation_kept(void)
{
    HANDLE w = (HANDLE)0x1308;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[5];

    begin("A", "b2_rebuild_shared_allocation_kept");
    b2_world();
    two_processes();
    devA.Magic = AGXW_DEVICE_MAGIC;
    devA.Adapter = &A;
    devA.KmdProcess = &procA;
    model_add_allocation(w);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&devA, w, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, w, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));
    model_add_cpu_page(u_page8, U_P8_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    s[4] = STATUS_SUCCESS;
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 5) && old != NULL && leaf_names(twin_get(old, 0), (uintptr_t)w, 0) && nt != NULL &&
              leaf_names(twin_get(nt, 0), (uintptr_t)w, 0) && A.PagingRebuildInvalidatedEntries == 0,
          "a leaf of another process's allocation that B maps (a shared surface) survives a move of B's table "
          "(rebuilt 0x%llx, counted %ld)", nt ? (unsigned long long)twin_get(nt, 0) : 0ull,
          (long)A.PagingRebuildInvalidatedEntries);
}

/* A23: VidMm reuses the table's old page for another leaf table (an
 * InitialUpdate there, at another VA) before it restores the old table
 * elsewhere: no twin of ours was ever written at the restored table's
 * address any more. Its leaves are written invalid, counted, B marked. */
static void b2_old_page_reused(HANDLE x)
{
    NTSTATUS s;

    memcpy(u_page8, vidmm_table_page, sizeof(u_page8));               /* VidMm saves the table */
    memset(u_ptes, 0, sizeof(u_ptes));
    s = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA + (UINT64_C(64) << 20), NULL, &proc, vidmm_table_page, 0);
    if (s != 0) printf("NOTE A b2_rebuild_no_twin_at_address: initial 0x%08x\n", s);
    (void)x;
}

static void b2_rebuild_no_twin_at_address(void)
{
    HANDLE x = (HANDLE)0x1301;
    PAGXW_PAGE_TABLE_SHADOW old, nt;
    NTSTATUS s[4];
    uint64_t pre;
    ULONG d = 0;

    begin("A", "b2_rebuild_no_twin_at_address");
    b2_world();
    model_add_allocation(x);
    memset(vidmm_table_page, 0x5a, sizeof(vidmm_table_page));
    model_add_cpu_page(vidmm_table_page, U_LEAF_PA);
    s[0] = vidmm_map(&dev, x, 20000, 4, 0, NULL);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[1] = vidmm_update(0, 0x3u, 0, 8192u, U_LEAF_VA, NULL, &proc, vidmm_table_page, 0);
    u_ptes_aperture(20000);
    s[2] = vidmm_update(0, 0x0u, 0, 4u, U_LEAF_VA, x, &proc, vidmm_table_page, 0);
    old = twin_of(U_LEAF_PA, &proc);
    b2_old_page_reused(x);
    model_add_cpu_page(u_page8, U_P8_PA);
    pre = page_get(u_page8, 0);
    memset(u_ptes, 0, sizeof(u_ptes));
    s[3] = vidmm_update(0, 0x0u, 8u, 4u, U_LEAF_VA + 2u * 16384u, NULL, &proc, u_page8, 0);
    nt = twin_of(U_P8_PA, &proc);
    CHECK(all_success(s, 4) && old != NULL && twin_get(old, 0) == 0u && leaf_names(pre, (uintptr_t)x, 0) &&
              nt != NULL && twin_get(nt, 0) == 0u &&
              page_get(u_page8, 0) == 0u && A.PagingRebuildInvalidatedEntries == 1 && process_marks(&d) >= 1 &&
              d == AGXW_RULE_A_DETAIL_REBUILD,
          "a leaf no twin of ours ever established at its address is not kept: invalid in the new twin and in "
          "VidMm's page, counted, B marked (rebuilt 0x%llx, VidMm's 0x%llx, counted %ld)",
          nt ? (unsigned long long)twin_get(nt, 0) : 0ull, (unsigned long long)page_get(u_page8, 0),
          (long)A.PagingRebuildInvalidatedEntries);
}

static void cases_boot2_paging(void)
{
    b2_rebuild_dead_allocation_frame();
    b2_rebuild_destroy_pending_frame();
    b2_rebuild_same_allocation_other_offset();
    b2_rebuild_paging_process_reused_frame();
    b2_rebuild_shared_allocation_kept();
    b2_rebuild_no_twin_at_address();
}
