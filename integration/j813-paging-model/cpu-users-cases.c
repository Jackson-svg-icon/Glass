/* SPDX-License-Identifier: MIT
 *
 * Part 3, step 4 (detail 217's condition b): every kernel CPU user the unmap
 * can see (the writers of PrimaryCpuWriteActive, which
 * AgxwStandardBackingCpuUserLocked reads: AgxwStandardCddLocked, and
 * AgxwPrimaryCpuBeginLocked to AgxwPrimaryCpuEndLocked) leaves on the
 * revoked mark: it starts nothing on a revoked backing, and one the mark meets
 * between rows writes no further row and clears its flag. The REAL code of
 * km/AppleAgxWddmMemory.c, copied by run.py. Same output format as the paging
 * cases ("PASS|FAIL C <case>: ...", "CPU-USERS END" last).
 */
static AGXW_ADAPTER UA;
static AGXW_ALLOCATION P, S, N;
static AGXW_ALLOCATION_FALLBACK_RECORD records[4];
static uint8_t backing[4][16384];
static uint64_t backing_pa[4];
static unsigned ufails;
static const char *ucase;

#define UCHECK(cond, ...) do {                                                  \
        printf("%s C %s: ", (cond) ? "PASS" : "FAIL", ucase);                   \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ufails++;                                                  \
    } while (0)

/* A standard primary P (64 x 64 BGRA, four 16 KiB fallback pages), its
 * standard shadow S, and an ordinary allocation N. */
static void ubegin(const char *name)
{
    ucase = name;
    memset(&um, 0, sizeof(um));
    memset(&UA, 0, sizeof(UA));
    memset(&P, 0, sizeof(P));
    memset(&S, 0, sizeof(S));
    memset(&N, 0, sizeof(N));
    memset(records, 0, sizeof(records));
    memset(backing, 0x5a, sizeof(backing));
    UA.G17PrimaryWriteContract = TRUE;
    P.Magic = S.Magic = N.Magic = AGXW_ALLOCATION_MAGIC;
    P.Adapter = S.Adapter = N.Adapter = &UA;
    P.Plan.flags = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE;
    P.Plan.primary = P.Plan.shareable = P.Plan.cpu_visible = 1u;
    P.Width = S.Width = 64u;
    P.Height = S.Height = 64u;
    P.Format = S.Format = D3DDDIFMT_A8R8G8B8;
    P.ShadowPageCount = 4u;
    P.Plan.allocation_size = 4u * 16384u;
    P.FallbackRecords = records;
    for (unsigned i = 0; i < 4u; i++) {
        backing_pa[i] = UINT64_C(0x80000000) + (uint64_t)i * 16384u;
        records[i].State = 2u;
        records[i].Allocation = &P;
        records[i].PageIndex = i;
        records[i].Page.bound = 1u;
        records[i].Backing.CpuAddress = backing[i];
        records[i].Backing.PhysicalPages = &backing_pa[i];
        records[i].Backing.Mdl = (PMDL)&records[i];
        records[i].Backing.PageCount = 1u;
        records[i].Backing.Size = 16384u;
        records[i].Backing.CacheType = MmNonCached;
        records[i].Lookup.Allocation = &P;
        records[i].Lookup.PageIndex = i;
        records[i].Lookup.Record = &records[i];
        records[i].Lookup.Generation = 1u;
        records[i].Lookup.PhysicalAddress = backing_pa[i];
    }
    S.Plan.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK;
    S.Plan.cpu_visible = 1u;
    S.Plan.allocation_size = P.Plan.allocation_size;
    N.Plan.allocation_size = 16384u;
}

static int backing_untouched(void)
{
    for (unsigned i = 0; i < 4u; i++)
        for (unsigned b = 0; b < 16384u; b++)
            if (backing[i][b] != 0x5a) return 0;
    return 1;
}

static void u_cdd_present(void)
{
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    const RECT full = {0, 0, 64, 64};
    const RECT part = {0, 0, 32, 8};          /* 8 rows of half the width: the row path */
    NTSTATUS s;

    ubegin("c11_cdd_present_leaves_on_mark");
    P.BackingRevoked = 1;                     /* an unmap of P's pages revoked its CPU users */
    memset(&view, 0, sizeof(view));
    s = AgxwStandardCddLocked(&UA, &S, &P, &full, 1u, &full, &full, 0u, FALSE, &view);
    UCHECK(s == STATUS_CANCELLED && um.rows == 0u && !P.PrimaryCpuWriteActive &&
           !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
           "a CDD present onto a revoked primary starts nothing: no row written, no CPU user for the unmap to see "
           "(0x%08x, rows %u, active %u)", s, um.rows, P.PrimaryCpuWriteActive);
    P.BackingRevoked = 0;
    um.revoke_after = 1u;                     /* the mark set after the first row */
    um.revoke_target = &P;
    memset(&view, 0, sizeof(view));
    s = AgxwStandardCddLocked(&UA, &S, &P, &part, 1u, &part, &part, 0u, FALSE, &view);
    UCHECK(s == STATUS_CANCELLED && um.rows == 1u && !P.PrimaryCpuWriteActive && P.PrimaryCpuWriteFailed &&
           um.references == 0u,
           "a CDD present the mark meets between rows writes no further row, clears its flag and takes no display "
           "reference (0x%08x, rows %u, active %u, failed %u)", s, um.rows, P.PrimaryCpuWriteActive,
           P.PrimaryCpuWriteFailed);
}

static void u_primary_cpu_write(void)
{
    uint64_t failure_va = 0;
    NTSTATUS s;

    ubegin("c11b_primary_cpu_write_leaves_on_mark");
    P.BackingRevoked = 1;
    s = AgxwPrimaryCpuBeginLocked(&UA, &P);
    UCHECK(!NT_SUCCESS(s) && !P.PrimaryCpuWriteActive && !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
           "a primary CPU write onto a revoked primary does not begin (0x%08x, active %u)", s,
           P.PrimaryCpuWriteActive);
    P.BackingRevoked = 0;
    s = AgxwPrimaryCpuBeginLocked(&UA, &P);
    {
        BOOLEAN began = NT_SUCCESS(s) && P.PrimaryCpuWriteActive;
        AgxwStandardBackingRevokeCpuUsersLocked(&UA, (HANDLE)&P);   /* the unmap's revoke between rows */
        s = AgxwPrimaryCpuRowLocked(&P, 0u, 64u * 4u, TRUE, 0xffffffffu, NULL, 0u, &failure_va);
        AgxwPrimaryCpuEndLocked(&P, s);
        UCHECK(began && s == STATUS_CANCELLED && backing_untouched() && !P.PrimaryCpuWriteActive &&
               P.PrimaryCpuWriteFailed && !AgxwStandardBackingCpuUserLocked(&UA, (HANDLE)&P),
               "a primary CPU write the mark meets writes no byte of its row, ends, and leaves no CPU user "
               "(began %u, 0x%08x, untouched %d, active %u)", began, s, backing_untouched(), P.PrimaryCpuWriteActive);
    }
}

static void u_mark(void)
{
    ubegin("c11c_revoked_mark_on_every_allocation");
    AgxwStandardBackingRevokeCpuUsersLocked(&UA, (HANDLE)&N);
    {
        BOOLEAN set = AgxwAllocationBackingRevokedLocked(&UA, (HANDLE)&N);
        AgxwStandardBackingClearRevokedLocked(&UA, (HANDLE)&N);
        UCHECK(set && !AgxwAllocationBackingRevokedLocked(&UA, (HANDLE)&N),
               "the revoked mark is kept on an ordinary allocation too (the aperture VIRTUAL_TRANSFER and "
               "VIRTUAL_FILL look at it), and cleared by its next map (set %u)", set);
    }
}


static void u_old_binding(void)
{
    AGXW_LEAF_TRANSACTION_PAGE plan;
    NTSTATUS busy, waived;

    ubegin("c11d_old_binding_writer_waived");
    memset(&plan, 0, sizeof(plan));
    N.ShadowPageCount = 1u;
    plan.Allocation = &N;
    plan.PageIndex = 0u;
    plan.WasBound = TRUE;
    plan.OldRecord = &records[0];
    records[0].Alias.Mdl = (PMDL)&records[0];
    um_shadow_owner = &N;
    um_shadow_page = 0u;
    N.SubmissionReferenceCount = 1;           /* GPU work references the allocation */
    busy = AgxwLeafTransactionValidateOldBindingLocked(&UA, &plan);
    {
        LONG detail = UA.PagingFailureDetail;
        UA.PagingShadowWriterWaived = 1;      /* the forced UPDATE past the gate's bound */
        UA.PagingFailureDetail = 0;
        waived = AgxwLeafTransactionValidateOldBindingLocked(&UA, &plan);
        UA.PagingShadowWriterWaived = 0;
        UCHECK(busy == STATUS_DEVICE_BUSY && detail == 185 && waived == STATUS_SUCCESS,
               "the old binding's writer check refuses while GPU work references the allocation (185), and only "
               "the forced update's waiver lets it through (0x%08x detail %ld, waived 0x%08x)", busy, (long)detail,
               waived);
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    u_cdd_present();
    u_primary_cpu_write();
    u_mark();
    u_old_binding();
    printf("CPU-USERS END failures=%u\n", ufails);
    return 0;
}
