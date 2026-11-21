/* SPDX-License-Identifier: MIT
 *
 * Part 8 (boot 178's list, Paging.c and the core): the cases of
 * FAILURE-MODES-178-paging.md. Included by run.py after cases.c, in the same
 * program, so every helper of cases.c is in scope; its entry is
 * cases_178_paging().
 */


/* V1: the paging process's leaf at U_LEAF_VA (X's page) made to name Y's
 * frame, as a stale rebuild would; then a VIRTUAL_FILL of X through it. */
static void p8_virtual_frame_of_another_allocation(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    PAGXW_PAGE_TABLE_SHADOW leaf;
    NTSTATUS s;
    ULONG d = 0;
    uint8_t before;
    int ok;

    begin("C", "p8_virtual_frame_of_another_allocation");
    ok = v_tables(x, y);
    dev.KmdProcess = &proc;                                  /* X's device's process: the content's owner */
    leaf = twin_of(U_LEAF_PA, &proc);
    if (leaf != NULL) twin_set(leaf, 0, twin_get(leaf, 1));  /* leaf 0 now names Y's first frame */
    before = v_frame((uintptr_t)y, 0)[0];
    s = v_fill(x, 0, 16384u, 0x5a5a5a5au, U_LEAF_VA);
    CHECK(ok && leaf != NULL && NT_SUCCESS(s) && v_frame((uintptr_t)y, 0)[0] == before && model.frame_ops == 0u &&
              A.PagingVirtualOpsLeft == 1 && process_marks(&d) >= 1,
          "a VIRTUAL op moves no byte through a leaf that is not X's now: Y's frame is untouched, the op leaves "
          "(success, counted) and X's owner is marked (tables %d, 0x%08x, Y byte 0x%02x->0x%02x, frame ops %u, left "
          "%ld, marks %ld)", ok, s, before, v_frame((uintptr_t)y, 0)[0], model.frame_ops, (long)A.PagingVirtualOpsLeft,
          (long)process_marks(&d));
}

/* V1, the transfer: X's page copied onto a page Y maps (the destination is
 * not X's). */
static void p8_virtual_transfer_to_another_allocation(void)
{
    HANDLE x = (HANDLE)0x1301, y = (HANDLE)0x1302;
    NTSTATUS s;
    int ok;

    begin("C", "p8_virtual_transfer_to_another_allocation");
    ok = v_tables(x, y);
    dev.KmdProcess = &proc;
    v_bytes(x, y);
    s = v_transfer(x, 0, 16384u, U_LEAF_VA, U_LEAF_VA + 16384u);
    CHECK(ok && NT_SUCCESS(s) && v_untouched(v_frame((uintptr_t)y, 0), 0, 16384) && model.frame_ops == 0u &&
              A.PagingVirtualNotOwned == 1,
          "a VIRTUAL_TRANSFER of X onto a page Y maps moves no byte and leaves (tables %d, 0x%08x, frame ops %u, "
          "not owned %ld)", ok, s, model.frame_ops, (long)A.PagingVirtualNotOwned);
}

static void cases_178_paging(void)
{
    p8_virtual_frame_of_another_allocation();
    p8_virtual_transfer_to_another_allocation();
}
