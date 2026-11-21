/* SPDX-License-Identifier: MIT
 *
 * The cases: sequences Windows' video memory manager (VidMm) can legally
 * issue, against the REAL paging code (copied into this translation unit
 * before this file). VidMm's own view of the aperture is kept here (win_*),
 * and the driver's ledger and PFN snapshot are compared with it.
 *
 * Output: one line per check, "PASS|FAIL <rule> <case>: <what>", rule A, B
 * or C of FAILURE-MODES.md; "NOTE ..." lines are recorded facts, not
 * verdicts; "PAGING-MODEL END" last.
 */

#define AP_PAGES ((SIZE_T)(AGXW_APERTURE_SEGMENT_SIZE / PAGE_SIZE))
#define SHADOWS 16u
#define DUMMY_PAGE 0x7f000000ll

static AGXW_ADAPTER A;
static AGXW_APERTURE_MAPPING ledger[AGXW_APERTURE_MAPPING_CAPACITY];
static PFN_NUMBER pfns[262144];
static AGXW_PAGE_TABLE_SHADOW shadows[SHADOWS];
static AGXW_PAGE_TABLE_TRANSACTION txstore;
static AGXW_DEVICE dev;
static AGXW_PROCESS proc;
static uint8_t twin_mem[SHADOWS][16384] __attribute__((aligned(16384)));
static uint8_t dma[4096] __attribute__((aligned(4096)));
static PFN_NUMBER win_pfn[262144];     /* VidMm's view: 0 = not mapped */
static unsigned fails;
static const char *rule_now, *case_now;

_Static_assert(sizeof(pfns) / sizeof(pfns[0]) == AGXW_APERTURE_SEGMENT_SIZE / PAGE_SIZE, "aperture pages");

#define CHECK(cond, ...) do {                                                   \
        printf("%s %s %s: ", (cond) ? "PASS" : "FAIL", rule_now, case_now);     \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) fails++;                                                   \
    } while (0)

static void adapter_reset(void)
{
    model_reset();
    memset(&A, 0, sizeof(A));
    memset(ledger, 0, sizeof(ledger));
    memset(shadows, 0, sizeof(shadows));
    memset(&txstore, 0, sizeof(txstore));
    memset(twin_mem, 0, sizeof(twin_mem));
    memset(win_pfn, 0, sizeof(win_pfn));
    for (SIZE_T i = 0; i < AP_PAGES; i++)
        pfns[i] = AGXW_APERTURE_INVALID_PFN;
    A.Started = TRUE;
    A.HardwarePrepared = TRUE;
    A.Uat = &A;
    A.ApertureSegmentSize = (SIZE_T)AGXW_APERTURE_SEGMENT_SIZE;
    A.AperturePageCount = AP_PAGES;
    A.AperturePagePfns = pfns;
    A.ApertureMappings = ledger;
    A.ApertureMappingCapacity = AGXW_APERTURE_MAPPING_CAPACITY;
    A.PageTableShadows = shadows;
    A.PageTableShadowCapacity = SHADOWS;
    A.PageTableTransactionStorage = &txstore;
    A.PageTableTransactionStorageSize = sizeof(txstore);
    dev.Magic = AGXW_DEVICE_MAGIC;
    dev.Adapter = &A;
    proc.Magic = AGXW_PROCESS_MAGIC;
    proc.Adapter = &A;
}

static void begin(const char *rule, const char *name)
{
    rule_now = rule;
    case_now = name;
    adapter_reset();
}

/* A page's PFN in VidMm's backing for allocation `alloc`: distinct per page. */
static PFN_NUMBER backing_pfn(uintptr_t alloc, SIZE_T page)
{
    return (PFN_NUMBER)(0x100000u + (alloc & 0xffffu) * 0x1000u + page);
}

static NTSTATUS paging(DXGKARG_BUILDPAGINGBUFFER *a)
{
    memset(dma, 0, sizeof(dma));
    a->pDmaBuffer = dma;
    a->DmaSize = sizeof(dma);
    a->hSystemContext = (HANDLE)0x5000;
    NTSTATUS s = AgxwBuildPagingBuffer((HANDLE)&A, a);
    if (model_lock_depth != 0) {
        printf("FAIL %s %s: the device lock is held after BuildPagingBuffer (%d)\n", rule_now, case_now,
               model_lock_depth);
        fails++;
        model_lock_depth = 0;
    }
    return s;
}

/* Windows' legal answers are exactly these two (Paging.c:4872-4880). */
static int legal_answer(NTSTATUS s)
{
    return s == STATUS_SUCCESS || s == STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
}

static NTSTATUS vidmm_map(HANDLE device, HANDLE alloc, SIZE_T off, SIZE_T pages, SIZE_T first_page,
                          const PFN_NUMBER *explicit_pfns)
{
    static MDL mdl;
    DXGKARG_BUILDPAGINGBUFFER a;
    NTSTATUS s;

    if (pages > MODEL_MDL_PAGES) return STATUS_INVALID_PARAMETER; /* the harness's own limit */
    memset(&mdl, 0, sizeof(mdl));
    mdl.StartVa = (PVOID)(uintptr_t)0x10000000u;
    mdl.ByteCount = (ULONG)(pages * PAGE_SIZE);
    for (SIZE_T i = 0; i < pages; i++)
        mdl.Pfn[i] = explicit_pfns ? explicit_pfns[i] : backing_pfn((uintptr_t)alloc, first_page + i);
    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_MAP_APERTURE_SEGMENT;
    a.MapApertureSegment.hDevice = device;
    a.MapApertureSegment.hAllocation = alloc;
    a.MapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
    a.MapApertureSegment.OffsetInPages = off;
    a.MapApertureSegment.NumberOfPages = pages;
    a.MapApertureSegment.pMdl = &mdl;
    a.MapApertureSegment.MdlOffset = 0;
    s = paging(&a);
    if (NT_SUCCESS(s))
        for (SIZE_T i = 0; i < pages; i++)
            win_pfn[off + i] = mdl.Pfn[i];
    return s;
}

static NTSTATUS vidmm_unmap(HANDLE device, HANDLE alloc, SIZE_T off, SIZE_T pages)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    NTSTATUS s;

    memset(&a, 0, sizeof(a));
    a.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    a.UnmapApertureSegment.hDevice = device;
    a.UnmapApertureSegment.hAllocation = alloc;
    a.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
    a.UnmapApertureSegment.OffsetInPages = off;
    a.UnmapApertureSegment.NumberOfPages = pages;
    a.UnmapApertureSegment.DummyPage.QuadPart = DUMMY_PAGE;
    s = paging(&a);
    if (NT_SUCCESS(s))
        for (SIZE_T i = 0; i < pages; i++)
            win_pfn[off + i] = 0;
    return s;
}

/* The driver's PFN snapshot equals VidMm's view, page for page. */
static int views_agree(SIZE_T *first_bad)
{
    for (SIZE_T p = 0; p < AP_PAGES; p++) {
        PFN_NUMBER want = win_pfn[p] ? win_pfn[p] : AGXW_APERTURE_INVALID_PFN;
        if (pfns[p] != want) { if (first_bad) *first_bad = p; return 0; }
    }
    return 1;
}

static uint64_t rng = 0x813u;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

/* ---- rule C: no legal paging request is refused ------------------------ */

static void c_map_after_unmaps(void)
{
    /* Boot 166 (operation 5, 0xC0000184): maps into ranges earlier unmaps
     * turned into dummies, across their edges and into never-mapped pages. */
    HANDLE x = (HANDLE)0x1001, y = (HANDLE)0x1002, z = (HANDLE)0x1003, w = (HANDLE)0x1004;
    NTSTATUS s1, s2, s3, s4, s5, s6;
    SIZE_T bad = 0;

    begin("C", "c1_map_after_unmaps");
    model_add_allocation(x); model_add_allocation(y); model_add_allocation(z); model_add_allocation(w);
    s1 = vidmm_map(&dev, x, 0, 16, 0, NULL);
    s2 = vidmm_map(&dev, y, 16, 16, 0, NULL);
    s3 = vidmm_unmap(&dev, x, 0, 16);
    s4 = vidmm_map(&dev, z, 4, 8, 0, NULL);          /* inside the dummy */
    s5 = vidmm_unmap(&dev, y, 16, 16);
    s6 = vidmm_map(&dev, w, 12, 24, 0, NULL);        /* across a dummy edge, a live neighbour's end, into new pages */
    CHECK(s1 == 0 && s2 == 0 && s3 == 0 && s4 == 0 && s5 == 0,
          "map, map, unmap, map inside the dummy, unmap: all succeed (0x%08x 0x%08x 0x%08x 0x%08x 0x%08x)",
          s1, s2, s3, s4, s5);
    CHECK(s6 == STATUS_SUCCESS || NT_SUCCESS(s6),
          "a map that starts in a dummy and runs into never-mapped pages succeeds (0x%08x; detail %ld)",
          s6, (long)A.PagingFailureDetail);
    CHECK(views_agree(&bad), "the driver's PFN snapshot equals Windows' view (first difference at page %zu)", bad);
}

static void c_random_legal_walk(void)
{
    /* 3000 legal steps: maps only into pages no live mapping holds (VidMm
     * never maps over a live range), unmaps of live ranges, exact replays. */
    enum { STEPS = 3000, SPAN = 4096, ALLOCS = 48 };
    struct { SIZE_T off, pages; int live; } al[ALLOCS];
    unsigned refused = 0, replays = 0;
    NTSTATUS first = 0;
    SIZE_T bad = 0;
    int agree = 1;

    begin("C", "c2_random_legal_walk");
    memset(al, 0, sizeof(al));
    for (int i = 0; i < ALLOCS; i++) model_add_allocation((HANDLE)(uintptr_t)(0x2000 + i));
    for (int step = 0; step < STEPS; step++) {
        int i = (int)(next() % ALLOCS);
        HANDLE h = (HANDLE)(uintptr_t)(0x2000 + i);
        NTSTATUS s = 0;
        if (al[i].live && next() % 8 == 0) {
            s = vidmm_map(&dev, h, al[i].off, al[i].pages, 0, NULL);  /* exact replay */
            replays++;
        } else if (al[i].live) {
            s = vidmm_unmap(&dev, h, al[i].off, al[i].pages);
            if (NT_SUCCESS(s)) al[i].live = 0;
        } else {
            SIZE_T pages = 1 + next() % 64, off = next() % (SPAN - pages);
            int clash = 0;
            for (int j = 0; j < ALLOCS; j++)
                if (al[j].live && off < al[j].off + al[j].pages && al[j].off < off + pages) clash = 1;
            if (clash) continue;
            s = vidmm_map(&dev, h, off, pages, 0, NULL);
            if (NT_SUCCESS(s)) { al[i].off = off; al[i].pages = pages; al[i].live = 1; }
        }
        if (!legal_answer(s)) { if (!refused) first = s; refused++; }
        if (agree && !views_agree(&bad)) { agree = 0; printf("NOTE C c2_random_legal_walk: views differ at step %d page %zu\n", step, bad); }
    }
    CHECK(refused == 0, "3000 legal map/unmap/replay steps (%u replays): none refused (%u refused, first 0x%08x)",
          replays, refused, first);
    CHECK(agree, "the driver's PFN snapshot equals Windows' view after every step");
}

static void c_map_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1101;
    NTSTATUS s;

    begin("C", "c3_map_owner_busy");
    model_add_allocation(x);
    model_set_busy(x, TRUE);           /* our bookkeeping: GPU/CPU/display work holds it */
    s = vidmm_map(&dev, x, 0, 4, 0, NULL);
    CHECK(legal_answer(s), "a map of an allocation our bookkeeping calls busy is not refused (0x%08x, detail %ld)",
          s, (long)A.PagingFailureDetail);
}

static void c_replay_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1102;
    NTSTATUS s1, s2;

    begin("C", "c4_replay_owner_busy");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 32, 8, 0, NULL);
    model_set_busy(x, TRUE);
    s2 = vidmm_map(&dev, x, 32, 8, 0, NULL);  /* VidMm rebuilding a paging buffer */
    CHECK(s1 == 0 && legal_answer(s2), "an exact replay of a live map whose owner is busy is not refused "
          "(0x%08x then 0x%08x, detail %ld)", s1, s2, (long)A.PagingFailureDetail);
}

static void c_ledger_full(void)
{
    /* 4096 ledger entries for 262144 aperture pages: one-page allocations
     * with one free page between them, the way a fragmented segment looks. */
    NTSTATUS s = 0;
    ULONG mapped = 0;

    begin("C", "c5_ledger_full");
    for (ULONG i = 0; i < AGXW_APERTURE_MAPPING_CAPACITY + 8u; i++) {
        HANDLE h = (HANDLE)(uintptr_t)(0x100000u + i);
        model_add_allocation(h);
        s = vidmm_map(&dev, h, (SIZE_T)i * 2u, 1, 0, NULL);
        if (!legal_answer(s)) break;
        mapped++;
    }
    CHECK(mapped == AGXW_APERTURE_MAPPING_CAPACITY + 8u,
          "more live mappings than the ledger has entries (%u of %u wanted) are not refused (0x%08x, detail %ld)",
          mapped, AGXW_APERTURE_MAPPING_CAPACITY + 8u, s, (long)A.PagingFailureDetail);
}

static void c_unmap_owner_busy(void)
{
    HANDLE x = (HANDLE)0x1201;
    NTSTATUS s1, s2;

    begin("C", "c6_unmap_owner_busy");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 64, 16, 0, NULL);
    model_set_busy(x, TRUE);
    s2 = vidmm_unmap(&dev, x, 64, 16);
    CHECK(s1 == 0 && legal_answer(s2), "an unmap of a live range whose owner is busy is not refused "
          "(0x%08x, detail %ld)", s2, (long)A.PagingFailureDetail);
}

static void c_unmap_display_holding(void)
{
    HANDLE x = (HANDLE)0x1202;
    NTSTATUS s1, s2;

    begin("C", "c7_unmap_display_holding");
    model_add_allocation(x);
    s1 = vidmm_map(&dev, x, 128, 16, 0, NULL);
    for (ULONG i = 0; i < A.ApertureMappingCapacity; i++)
        if (ledger[i].InUse && !ledger[i].Dummy && ledger[i].Allocation == x)
            ledger[i].DisplayReferenceCount = 1;   /* the display holds it (scan-out, snapshot) */
    s2 = vidmm_unmap(&dev, x, 128, 16);
    CHECK(s1 == 0 && legal_answer(s2), "an unmap while the display holds the range is not refused "
          "(0x%08x, detail %ld)", s2, (long)A.PagingFailureDetail);
}

/* A table twin bound to the allocationless (system page-table) mapping at
 * aperture pages [first, first + 4). */
static PAGXW_PAGE_TABLE_SHADOW bind_twin(unsigned slot, SIZE_T first, PFN_NUMBER pfn0, NTSTATUS *map_status)
{
    PFN_NUMBER table[4] = {pfn0, pfn0 + 1, pfn0 + 2, pfn0 + 3};
    PAGXW_PAGE_TABLE_SHADOW sh = &shadows[slot];

    sh->InUse = TRUE;
    sh->CanonicalPhysicalAddress = (uint64_t)pfn0 << PAGE_SHIFT;
    sh->HardwareCpuAddress = twin_mem[slot];
    sh->HardwarePhysicalAddress.QuadPart = 0x40000000ll + (LONGLONG)slot * 0x4000ll;
    sh->OwnerProcess = &proc;
    A.PageTableShadowCount++;
    *map_status = vidmm_map(NULL, NULL, first, 4, 0, table);
    return sh;
}

static void c_unmap_cuts_table_page(void)
{
    NTSTATUS sm, su;
    PAGXW_PAGE_TABLE_SHADOW sh;

    begin("C", "c8_unmap_cuts_table_page");
    sh = bind_twin(0, 512, 0x200000u, &sm);
    su = vidmm_unmap(NULL, NULL, 514, 4);   /* half of the table page, and two pages beyond */
    CHECK(sm == 0 && sh->BackingBound, "setup: the table page is mapped and its twin bound (0x%08x)", sm);
    CHECK(legal_answer(su), "an unmap that cuts a 16 KiB table page is not refused (0x%08x, detail %ld)",
          su, (long)A.PagingFailureDetail);
}

static void c_operations_recorded(void)
{
    /* What the dispatcher answers to every operation code (NOTE lines). Which
     * of them Windows may send to this driver depends on its caps: the
     * refusal list (drivers/AppleAgxWddm/REFUSALS-FATAL.md) settles that. */
    static const int ops[] = {0, 1, 2, 3, 4, 7, 8, 9, 10, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22};
    begin("C", "c9_operation_codes");
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        DXGKARG_BUILDPAGINGBUFFER a;
        NTSTATUS s;
        memset(&a, 0, sizeof(a));
        a.Operation = (DXGK_BUILDPAGINGBUFFER_OPERATION)ops[i];
        model.paging_process = &proc;
        s = paging(&a);
        printf("NOTE C c9_operation_codes: operation %2d answers 0x%08x%s\n", ops[i], s,
               legal_answer(s) ? "" : " (Windows bugchecks on this answer)");
    }
}

/* ---- rule B: no resolver path hands the GPU a raw page as a table page -- */

static void b_resolver(void)
{
    D3DGPU_PHYSICAL_ADDRESS ad;
    uint64_t pa = 0;
    BOOLEAN ok;
    NTSTATUS sm, su;
    PAGXW_PAGE_TABLE_SHADOW sh;

    begin("B", "b1_system_table_without_twin");
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = 0;
    ad.SegmentOffset = 0x30000000ull;     /* a table page VidMm placed in system memory, no twin made */
    ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
    CHECK(!ok || pa != ad.SegmentOffset,
          "a 16 KiB system-segment table page with no twin is refused, not returned raw (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);

    begin("B", "b2_aperture_table_bound_twin");
    sh = bind_twin(1, 1024, 0x300000u, &sm);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)1024 * PAGE_SIZE;
    ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
    CHECK(sm == 0 && ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart,
          "a mapped table page with a bound twin resolves to the twin (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);

    begin("B", "b3_aperture_table_no_twin");
    {
        PFN_NUMBER table[4] = {0x400000u, 0x400001u, 0x400002u, 0x400003u};   /* contiguous */
        sm = vidmm_map(NULL, NULL, 2048, 4, 0, table);
        memset(&ad, 0, sizeof(ad));
        ad.SegmentId = AGXW_SEGMENT_APERTURE;
        ad.SegmentOffset = (UINT64)2048 * PAGE_SIZE;
        ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
        CHECK(sm == 0 && (!ok || pa != ((uint64_t)table[0] << PAGE_SHIFT)),
              "a mapped table page with no twin is refused, not returned raw (ok=%u pa=0x%llx, journalled %u)",
              ok, (unsigned long long)pa, model.raw_table_journal);
    }

    begin("B", "b4_dummy_as_table");
    sh = bind_twin(2, 4096, 0x500000u, &sm);
    su = vidmm_unmap(NULL, NULL, 4096, 4);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)4096 * PAGE_SIZE;
    ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
    CHECK(sm == 0 && su == 0 && !ok, "after the unmap, the dummy page is not handed out as a 16 KiB table (ok=%u)", ok);
}

/* ---- rule A: after an unmap no GPU entry keeps the old page ------------- */

static void a_unmap(void)
{
    NTSTATUS sm, su, sd, sx;
    PAGXW_PAGE_TABLE_SHADOW sh;
    HANDLE x = (HANDLE)0x1301;
    D3DGPU_PHYSICAL_ADDRESS ad;
    uint64_t pa = 0, leaf;
    BOOLEAN ok;

    begin("A", "a2_unmap_keeps_twin");
    sh = bind_twin(3, 8192, 0x600000u, &sm);
    su = vidmm_unmap(NULL, NULL, 8192, 4);
    CHECK(sm == 0 && su == 0 && sh->InUse && !sh->BackingBound,
          "a whole unmap of a table page keeps its twin (in use, unbound): no root or parent is left "
          "pointing at freed memory (in_use=%u bound=%u)", sh->InUse, sh->BackingBound);
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = 0;
    ad.SegmentOffset = sh->CanonicalPhysicalAddress;
    ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
    CHECK(ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart,
          "the kept twin is still what its canonical address resolves to (ok=%u)", ok);

    begin("A", "a1_unmap_leaves_old_page");
    model_add_allocation(x);
    sh = bind_twin(4, 16384, 0x700000u, &sm);
    sd = vidmm_map(&dev, x, 20000, 4, 0, NULL);     /* a data allocation in the aperture */
    leaf = ((uint64_t)backing_pfn((uintptr_t)x, 0) << PAGE_SHIFT) | 0x3u;
    memcpy(twin_mem[4], &leaf, sizeof(leaf));        /* the leaf an UPDATE wrote while it was mapped */
    sx = vidmm_unmap(&dev, x, 20000, 4);             /* no invalidating UPDATE first */
    memcpy(&leaf, twin_mem[4], sizeof(leaf));
    CHECK(sm == 0 && sd == 0 && sx == 0 && (leaf >> PAGE_SHIFT) != backing_pfn((uintptr_t)x, 0),
          "after an unmap with no invalidating UPDATE first, no table entry still names the old page "
          "(the entry holds pfn 0x%llx; today this relies on Windows invalidating first)",
          (unsigned long long)(leaf >> PAGE_SHIFT));

    begin("A", "a7_remap_new_pages_same_offset");
    sh = bind_twin(5, 30000, 0x800000u, &sm);
    su = vidmm_unmap(NULL, NULL, 30000, 4);
    {
        PFN_NUMBER table[4] = {0x900000u, 0x900001u, 0x900002u, 0x900003u};
        sx = vidmm_map(NULL, NULL, 30000, 4, 0, table);
    }
    memset(&ad, 0, sizeof(ad));
    ad.SegmentId = AGXW_SEGMENT_APERTURE;
    ad.SegmentOffset = (UINT64)30000 * PAGE_SIZE;
    ok = AgxwResolveGpuPhysicalAddressLocked(&A, &ad, (SIZE_T)AGXW_PAGE_SIZE, &proc, &pa);
    CHECK(sm == 0 && su == 0 && sx == 0 && !(ok && pa == (uint64_t)sh->HardwarePhysicalAddress.QuadPart),
          "a new table page mapped at a reused offset never resolves to the old page's twin (ok=%u pa=0x%llx)",
          ok, (unsigned long long)pa);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    c_map_after_unmaps();
    c_random_legal_walk();
    c_map_owner_busy();
    c_replay_owner_busy();
    c_ledger_full();
    c_unmap_owner_busy();
    c_unmap_display_holding();
    c_unmap_cuts_table_page();
    c_operations_recorded();
    b_resolver();
    a_unmap();
    printf("PAGING-MODEL END failures=%u\n", fails);
    return 0;
}
