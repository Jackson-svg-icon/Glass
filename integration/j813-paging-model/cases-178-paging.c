/* SPDX-License-Identifier: MIT
 *
 * Part 8 (boot 178's list, Paging.c and the core): the cases of
 * FAILURE-MODES-178-paging.md. Included by run.py after cases.c, in the same
 * program, so every helper of cases.c is in scope; its entry is
 * cases_178_paging().
 */


/* Helpers: a frame's bytes all equal to `b`; the 16 KiB of allocation
 * `alloc`'s page group starting at `page`. */
static int p8_all(const uint8_t *f, uint8_t b)
{
    for (unsigned i = 0; i < 16384u; i++) if (f[i] != b) return 0;
    return 1;
}

/* X's frame as v_bytes left it. */
static int p8_x_intact(const uint8_t *f)
{
    for (unsigned i = 0; i < 16384u; i++) if (f[i] != (uint8_t)(i * 7u + 3u)) return 0;
    return 1;
}

/* V1 (FILL, backing live): the paging process's leaf 0 (X's page) made to
 * name Y's frame, as a stale rebuild would; a fill of X through it. Y is
 * never written; X's own pages get the pattern through X's backing; nobody
 * needs marking. */
static void p8_virtual_frame_of_another_allocation(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW leaf;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;
    int ok;

    begin("C", "p8_virtual_frame_of_another_allocation");
    ok = v_tables(x, y);
    v_bytes(x, y);
    leaf = twin_of(U_LEAF_PA, &proc);
    if (leaf != NULL) twin_set(leaf, 0, twin_get(leaf, 1));  /* leaf 0 now names Y's first frame */
    marks = process_marks(&d);
    s = v_fill(x, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);
    CHECK(ok && leaf != NULL && NT_SUCCESS(s) && v_untouched(v_frame((uintptr_t)y, 0), 0, 16384) &&
              p8_all(v_frame((uintptr_t)x, 0), 0x5au) && A.PagingVirtualNotOwned == 1 && process_marks(&d) == marks,
          "a FILL moves no byte through a leaf that is not X's now: Y is untouched, the fill is done through X's own "
          "live pages, nobody marked (tables %d, 0x%08x, not owned %ld, marks %ld->%ld)", ok, s,
          (long)A.PagingVirtualNotOwned, (long)marks, (long)process_marks(&d));
}

/* V1 (FILL, backing unmapped): W never mapped; a fill of W through leaf 0
 * (X's page). No byte anywhere: W's pages are not W's now. */
static void p8_virtual_fill_backing_unmapped(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, w = (HANDLE)0x1308;
    NTSTATUS s;
    int ok;

    begin("C", "p8_virtual_fill_backing_unmapped");
    ok = v_tables(x, y);
    v_bytes(x, y);
    model_add_allocation(w);
    memset(v_frame((uintptr_t)w, 0), 0xee, 16384u);
    s = v_fill(w, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);
    CHECK(ok && NT_SUCCESS(s) && model.frame_ops == 0u && p8_x_intact(v_frame((uintptr_t)x, 0)) &&
              p8_all(v_frame((uintptr_t)w, 0), 0xeeu) && model.gpu_off_calls == 0u,
          "a FILL not established whose backing is unmapped writes no byte anywhere (tables %d, 0x%08x, frame ops %u)",
          ok, s, model.frame_ops);
}

/* V1 (TRANSFER, destination not established): X copied onto a page Y maps.
 * X's live pages are zeroed and X's owner marked. */
static void p8_virtual_transfer_to_another_allocation(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;
    int ok;

    begin("C", "p8_virtual_transfer_to_another_allocation");
    ok = v_tables(x, y);
    v_bytes(x, y);
    marks = process_marks(&d);
    s = v_transfer(x, 0, 16384u, U_LEAF_VA, U_LEAF_VA + 16384u);
    CHECK(ok && NT_SUCCESS(s) && v_untouched(v_frame((uintptr_t)y, 0), 0, 16384) &&
              p8_all(v_frame((uintptr_t)x, 0), 0u) && A.PagingVirtualNotOwned == 1 && process_marks(&d) > marks,
          "a TRANSFER of X onto a page Y maps moves no byte through it: X's live pages are zeroed through X's backing "
          "and X's owner marked (tables %d, 0x%08x, not owned %ld, marks %ld->%ld)", ok, s,
          (long)A.PagingVirtualNotOwned, (long)marks, (long)process_marks(&d));
}

/* V1 (TRANSFER, source cannot be read): leaf 1 (Y's page) made to name
 * X's frame; a transfer of Y from it onto leaf 2 (Y's). */
static void p8_virtual_transfer_source_unreadable(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW leaf;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;
    int ok;

    begin("C", "p8_virtual_transfer_source_unreadable");
    ok = v_tables(x, y);
    v_bytes(x, y);
    leaf = twin_of(U_LEAF_PA, &proc);
    if (leaf != NULL) twin_set(leaf, 1, twin_get(leaf, 0));  /* leaf 1 now names X's frame */
    marks = process_marks(&d);
    s = v_transfer(y, 0, 16384u, U_LEAF_VA + 16384u, U_LEAF_VA + 32768u);
    CHECK(ok && leaf != NULL && NT_SUCCESS(s) && p8_x_intact(v_frame((uintptr_t)x, 0)) &&
              p8_all(v_frame((uintptr_t)y, 0), 0u) && v_untouched(v_frame((uintptr_t)y, 4), 0, 16384) &&
              process_marks(&d) > marks,
          "a TRANSFER whose source cannot be read leaves zeros in Y's live pages, through Y's backing, and Y's owner "
          "marked (tables %d, 0x%08x, marks %ld->%ld)", ok, s, (long)marks, (long)process_marks(&d));
}

/* V2 (H1): leaf 0 revoked (X's range unmapped with no invalidating UPDATE),
 * W mapped at the same offsets, a fill of W through the VA VidMm still
 * maps: done through W's own pages, never refused. */
static void p8_virtual_no_leaf_marks_owner(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302, w = (HANDLE)0x1308;
    NTSTATUS s[3];
    int ok;

    begin("C", "p8_virtual_no_leaf_marks_owner");
    ok = v_tables(x, y);
    model_add_allocation(w);
    s[0] = vidmm_unmap(&dev, x, 20000, 4);
    s[1] = vidmm_map(&dev, w, 20000, 4, 0, NULL);
    memset(v_frame((uintptr_t)w, 0), 0xee, 16384u);          /* another process's old data */
    s[2] = v_fill(w, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);
    CHECK(ok && all_success(s, 3) && p8_all(v_frame((uintptr_t)w, 0), 0x5au) && A.PagingVirtualNoLeaf == 1 &&
              A.PagingPoisoned == 0,
          "a FILL whose address lost its leaf to our own revoke is not refused: it is done through W's own live "
          "pages (tables %d, 0x%08x, no leaf %ld)", ok, s[2], (long)A.PagingVirtualNoLeaf);
}

/* V3, V8: an allocation the driver cannot resolve. A FILL writes nothing
 * and needs no mark; a TRANSFER has nobody to mark, so the adapter dies. */
static void p8_virtual_unresolved_allocation(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    NTSTATUS s[2];
    int ok;

    begin("C", "p8_virtual_unresolved_allocation");
    ok = v_tables(x, y);
    s[0] = v_fill((HANDLE)0x13ff, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);
    CHECK(ok && NT_SUCCESS(s[0]) && model.frame_ops == 0u && model.local_virtual_ops == 0u &&
              A.PagingVirtualUnresolved == 1 && model.gpu_off_calls == 0u,
          "a FILL naming an allocation the driver cannot resolve goes to no refusing path and writes nothing "
          "(tables %d, 0x%08x, local %u, unresolved %ld)", ok, s[0], model.local_virtual_ops,
          (long)A.PagingVirtualUnresolved);
    s[1] = v_transfer((HANDLE)0x13ff, 0, 16384u, U_LEAF_VA, U_LEAF_VA + 16384u);
    CHECK(NT_SUCCESS(s[1]) && model.local_virtual_ops == 0u && A.PagingVirtualUnresolved == 2 &&
              model.gpu_off_calls == 1u && A.G17GpuOff == 1,
          "a TRANSFER of it has nobody to mark: the adapter goes dead by the confirmed-off path (0x%08x, offs %u)",
          s[1], model.gpu_off_calls);
}

/* V4, V6: a fill over Y's two pages whose second chunk fails: the rest is
 * zeroed through Y's backing and Y's owner marked. */
static void p8_virtual_midway_failure(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    NTSTATUS s;
    ULONG d = 0;
    LONG marks;
    int ok;

    begin("C", "p8_virtual_midway_failure");
    ok = v_tables(x, y);
    memset(v_frame((uintptr_t)y, 4), 0xee, 16384u);
    marks = process_marks(&d);
    model.frame_fail_at = 2u;
    s = v_fill(y, 0, 32768u, 0x5a5a5a5au, U_LEAF_VA + 16384u);
    CHECK(ok && NT_SUCCESS(s) && p8_all(v_frame((uintptr_t)y, 0), 0x5au) && p8_all(v_frame((uintptr_t)y, 4), 0u) &&
              A.PagingVirtualMidwayFailures == 1 && process_marks(&d) > marks && A.PagingPoisoned == 0,
          "a failure after the first byte never reports success over old data: the rest is zeroed through Y's own "
          "pages and Y's owner marked (tables %d, 0x%08x, midway %ld, marks %ld->%ld, first 0x%02x rest 0x%02x, "
          "poisoned %ld)", ok, s, (long)A.PagingVirtualMidwayFailures, (long)marks, (long)process_marks(&d),
          v_frame((uintptr_t)y, 0)[0], v_frame((uintptr_t)y, 4)[0], (long)A.PagingPoisoned);
}

/* V7: the legacy backend keeps its old behaviour. */
static void p8_virtual_legacy_unchanged(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    NTSTATUS s[2];
    int ok;

    begin("C", "p8_virtual_legacy_unchanged");
    ok = v_tables(x, y);
    s[0] = vidmm_unmap(&dev, x, 20000, 4);                  /* leaf 0 revoked */
    model.g14 = TRUE;
    s[1] = v_fill(y, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);    /* no leaf there now */
    CHECK(ok && s[0] == 0 && !NT_SUCCESS(s[1]) && A.PagingVirtualNoLeaf == 0 && model.gpu_off_calls == 0u &&
              model.frame_ops == 0u,
          "on the legacy backend the conversion does not apply: a VIRTUAL op with no leaf is refused as before "
          "(tables %d, 0x%08x, no leaf %ld)", ok, s[1], (long)A.PagingVirtualNoLeaf);
}

/* U1: the paging process's construction shape naming its table page
 * (u_page4) by aperture offset: the page mapped allocationless at 41000. */
static void p8_initial_pte_segment_one(void)
{
    PFN_NUMBER pfns[4];
    PAGXW_PAGE_TABLE_SHADOW leaf, child;
    NTSTATUS s[2];

    begin("B", "p8_initial_pte_segment_one");
    for (unsigned i = 0; i < 4u; i++) pfns[i] = (PFN_NUMBER)((U_P4_PA >> PAGE_SHIFT) + i);
    memset(u_page4, 0, sizeof(u_page4));
    memset(u_page5, 0, sizeof(u_page5));
    model_add_cpu_page(u_page4, U_P4_PA);
    model_add_cpu_page(u_page5, U_P5_PA);
    s[0] = vidmm_map(NULL, NULL, 41000, 4, 0, pfns);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(1, (uint64_t)41000u << PAGE_SHIFT);          /* segment 1: the aperture */
    s[1] = vidmm_update(0, 0x2u, 0, 1u, U_LEAF_VA + (UINT64_C(256) << 20), NULL, NULL, u_page5, 0);
    leaf = twin_of(U_P5_PA, NULL);
    child = twin_of(U_P4_PA, NULL);
    CHECK(all_success(s, 2) && leaf != NULL && child != NULL && (twin_get(leaf, 0) & 1u) != 0u &&
              (twin_get(leaf, 0) & U_FRAME_MASK) == ((uint64_t)child->HardwarePhysicalAddress.QuadPart & U_FRAME_MASK),
          "the construction shape naming its table page by aperture offset (segment 1) is normalized and admitted "
          "(0x%08x 0x%08x, entry 0x%llx)", s[0], s[1], leaf ? (unsigned long long)twin_get(leaf, 0) : 0ull);
}

/* U2: a system-process leaf UPDATE past the VA range. */
static void p8_system_va_one_exit(void)
{
    NTSTATUS s;

    begin("C", "p8_system_va_one_exit");
    memset(u_page5, 0, sizeof(u_page5));
    model_add_cpu_page(u_page5, U_P5_PA);
    memset(u_ptes, 0, sizeof(u_ptes));
    s = vidmm_update(0, 0x0u, 0, 4u, UINT64_C(1) << 43, NULL, NULL, u_page5, 0);
    CHECK(NT_SUCCESS(s) && A.PagingNotEstablished[2] == 1 && model.gpu_off_calls == 1u && A.G17GpuOff == 1,
          "a system-process UPDATE refused VA takes the one exit: success, counted by its class, and with nobody to "
          "mark the adapter dead by the confirmed-off path (0x%08x, VA class %ld, offs %u)", s,
          (long)A.PagingNotEstablished[2], model.gpu_off_calls);
}

/* U3: a client directory entry naming page 0 (detail 186). */
static void p8_directory_refusal_one_exit(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW dir;
    NTSTATUS s;
    ULONG d = 0;
    LONG before;
    int ok;

    begin("C", "p8_directory_refusal_one_exit");
    ok = v_tables(x, y);
    dir = twin_of(U_DIR_PA, &proc);
    before = process_marks(&d);
    memset(u_ptes, 0, sizeof(u_ptes));
    u_ptes[0] = table_pte(0, 0);
    s = vidmm_update(1, 0x0u, 7u, 1u, 0, NULL, &proc, vidmm_table_page3, 0);
    CHECK(ok && dir != NULL && NT_SUCCESS(s) && twin_get(dir, 7) == 0u && page_get(vidmm_table_page3, 7) == 0u &&
              A.PagingNotEstablished[4] == 1 && process_marks(&d) > before && model.gpu_off_calls == 0u,
          "a directory-level refusal of a client takes the one exit: success, the entry invalid in the twin and in "
          "VidMm's page, counted by its class, the process marked (tables %d, 0x%08x, table class %ld, marks %ld->%ld)",
          ok, s, (long)A.PagingNotEstablished[4], (long)before, (long)process_marks(&d));
}

static void cases_178_paging(void)
{
    p8_virtual_frame_of_another_allocation();
    p8_virtual_fill_backing_unmapped();
    p8_virtual_transfer_to_another_allocation();
    p8_virtual_transfer_source_unreadable();
    p8_virtual_no_leaf_marks_owner();
    p8_virtual_unresolved_allocation();
    p8_virtual_midway_failure();
    p8_virtual_legacy_unchanged();
    p8_initial_pte_segment_one();
    p8_system_va_one_exit();
    p8_directory_refusal_one_exit();
}
