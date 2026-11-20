/* 0.20.3.0 U1b cases (design r2 A5: cases 10-15 and 29) on standard-shim.h's Mm-level model. The real
 * AgxwStandardSnapshotSlotPages, AgxwStandardSnapshotFillLocked (the per-present refill),
 * AgxwStandardSnapshotAcquireLocked, AgxwStandardSnapshotCopyLocked and the real source mappers run; only
 * Windows' MmMapLockedPagesSpecifyCache / MmUnmapLockedPages are modelled (a copy-in of each PFN's bytes).
 * One case per process (argv[1]). Checks never exit: each prints "PASS <case>: <check>" or
 * "FAIL <case>: <check>", then "CASE PASS|FAIL <case> | checks=N".
 * Written before U1b's code (workspace rule: cases first, seen red on the code before the change).
 * Failure modes (A5): F-1b-1 a refused whole map (cases 14, 15), F-1b-2 an invalid PFN (13), F-1b-3 pieces
 * at every 16 KiB slot page and a slot starting mid-chunk (10, 11, 12, 29), F-1b-4 map/unmap balance on every
 * path (all), F-1b-5 the source attribute (15); F-1b-6 (DeviceLock) is a source property of both callers. */
#include "actual.h"
static const char *cname;
static unsigned cchecks;
static int cfailed;
#define CHECK(c, s) do { cchecks++; if (c) printf("PASS %s: %s\n", cname, s); \
    else { printf("FAIL %s: %s\n", cname, s); cfailed = 1; } } while (0)

#define SLOT_PAGE 16384u
#define FRAME_BYTES 17039360u /* 2560x1664, stride 10240: 1040 slot pages, 4160 4 KiB pages */
#define BIG_BYTES 33554432u   /* a whole 2048-page slot: 8192 4 KiB pages, more than one MDL describes */
#define CANARY 0xFFu
static AGXW_G17_PRIMARY_POOL *P;
static ALLOC A, B;

/* Never CANARY, never 0: a stale or unwritten slot byte always differs from the source. */
static unsigned char pattern(SIZE_T i, unsigned salt)
{
    return (unsigned char)(1u + (unsigned)((i * 131u + (i >> 14) * 7u + salt) % 254u));
}

static ALLOC primary(unsigned id, uint64_t extra, SIZE_T size, UINT width, UINT height)
{
    ALLOC a = {0};
    a.Adapter = &adapter; a.Width = width; a.Height = height; a.Format = D3DDDIFMT_A8R8G8B8;
    a.Plan.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY;
    a.Plan.cpu_visible = a.Plan.shareable = 1; a.Plan.primary = 1; a.Plan.cached = 0;
    a.Plan.allocation_size = size;
    a.source_base = 0x80000000ull + (uint64_t)id * 0x4000000 + extra;
    a.mapped = true;
    a.source_bytes = malloc(size); assert(a.source_bytes);
    for (SIZE_T i = 0; i < size; i++) a.source_bytes[i] = pattern(i, id);
    model_register(a.source_base, size, a.source_bytes);
    return a;
}

static void setup(void)
{
    adapter.G17PrimaryWriteContract = true; cpu_boot.running = true; cpu_state.Boot = &cpu_boot;
    if (AgxwG17InitializePrimaryPool(&adapter) != 0) {
        printf("FAIL %s: setup: the bounded pool initializes\n", cname); exit(2);
    }
    P = adapter.G17PrimaryPool;
}

/* The display's hand-off: reserve both slots for Length and mark slot Slot display-mapped. */
static uint64_t slot_pa[2][2048]; /* the PAs each slot hand-off gave the display (the DART's list) */
static SIZE_T slot_pa_count[2];
static NTSTATUS display_slot(SIZE_T length, ULONG slot)
{
    return AgxwStandardSnapshotSlotPages(&adapter, length, slot, slot_pa[slot], 2048, &slot_pa_count[slot]);
}

static void canary(const AGXW_STANDARD_SNAPSHOT *s)
{
    for (ULONG i = 0; i < s->Pages; i++) memset(P->Cpu[s->First + i], CANARY, SLOT_PAGE);
}

static bool slot_equals(const AGXW_STANDARD_SNAPSHOT *s, const unsigned char *src, SIZE_T length)
{
    for (SIZE_T at = 0; at < length; at += SLOT_PAGE) {
        SIZE_T n = length - at < SLOT_PAGE ? length - at : SLOT_PAGE;
        if (memcmp(P->Cpu[s->First + at / SLOT_PAGE], src + at, n) != 0) return false;
    }
    return true;
}

static bool slot_untouched(const AGXW_STANDARD_SNAPSHOT *s, SIZE_T from)
{
    for (SIZE_T at = from; at < (SIZE_T)s->Pages * SLOT_PAGE; at++)
        if (((unsigned char *)P->Cpu[s->First + at / SLOT_PAGE])[at % SLOT_PAGE] != CANARY) return false;
    return true;
}

static void mm_reset(void)
{
    mm_maps = mm_unmaps = mm_refused = 0; mm_max_pages = 0; mm_last_cache = mm_last_mode = -1;
    mm_last_bug = ~0u; mm_last_prio = 0;
}

static bool balanced(void) { return mm_unmaps == mm_maps && mm_live == 0; }

static NTSTATUS refill(ALLOC *a, SIZE_T length, ULONG slot)
{
    NTSTATUS st;
    locked = 1; /* DeviceLock, as both callers of the copy hold it */
    st = AgxwStandardSnapshotFillLocked(&adapter, a, length, slot);
    locked = 0;
    return st;
}

/* Every logged copy piece lies inside one slot page of s. */
static bool pieces_in_slot_pages(const AGXW_STANDARD_SNAPSHOT *s)
{
    if (piece_count == 0 || piece_count >= PIECE_LOG) return false;
    for (size_t k = 0; k < piece_count; k++) {
        unsigned char *d = pieces[k].d;
        bool inside = false;
        for (ULONG i = 0; i < s->Pages && !inside; i++) {
            unsigned char *page = P->Cpu[s->First + i];
            inside = d >= page && d < page + SLOT_PAGE && pieces[k].n <= (size_t)(page + SLOT_PAGE - d);
        }
        if (!inside) return false;
    }
    return true;
}

static bool pfns_discontiguous(const ALLOC *a, SIZE_T length)
{
    SIZE_T first = (SIZE_T)(a->source_base / PAGE_SIZE), n = (length + PAGE_SIZE - 1) / PAGE_SIZE, breaks = 0;
    for (SIZE_T k = first; k + 1 < first + n; k++)
        if (adapter.AperturePagePfns[k + 1] != adapter.AperturePagePfns[k] + 1) breaks++;
    return breaks > n / 2;
}

/* 10 */
static void c1b_full_frame(void)
{
    setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && P->Snapshots[0].Pages == 1040,
          "slot 0 handed to the display for a 2560x1664 frame (1040 slot pages)");
    CHECK(pfns_discontiguous(&A, FRAME_BYTES), "the frame's source PFNs are discontiguous (the model's permutation)");
    AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[0];
    uint64_t g = s->Generation;
    canary(s); mm_reset();
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS, "the refill of 17,039,360 bytes returns STATUS_SUCCESS");
    CHECK(slot_equals(s, A.source_bytes, FRAME_BYTES), "the slot equals the source byte for byte");
    CHECK(s->Generation == g + 1, "the slot's generation advances once");
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
}

/* 11 */
static void c1b_unaligned_offset(void)
{
    setup(); A = primary(1, 0x3000, FRAME_BYTES, 2560, 1664); B = primary(2, 0x3040, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0, "slot 0 handed to the display for a 2560x1664 frame");
    AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[0];
    canary(s); mm_reset();
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS && slot_equals(s, A.source_bytes, FRAME_BYTES),
          "aperture offset 0x84003000 (page aligned, not 64 KiB aligned): the slot equals the source byte for byte");
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
    canary(s); mm_reset();
    CHECK(refill(&B, FRAME_BYTES, 0) == STATUS_SUCCESS && slot_equals(s, B.source_bytes, FRAME_BYTES),
          "aperture offset 0x88003040 (not page aligned): the slot equals the source byte for byte");
    CHECK(balanced(), "map and unmap balance after the second refill: unmaps == maps, none live");
}

/* 12 */
static void c1b_odd_length(void)
{
    const SIZE_T length = 5464u * 768u; /* 1366x768, pitch 1366 * 4: 256 slot pages + 2,048 bytes */
    setup(); A = primary(1, 0, 4259840u, 1366, 768);
    CHECK(display_slot(length, 0) == 0 && P->Snapshots[0].Pages == 260,
          "slot 0 handed to the display for 1366x768 (260 slot pages, 64 KiB granules)");
    AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[0];
    canary(s); mm_reset();
    CHECK(refill(&A, length, 0) == STATUS_SUCCESS, "the refill of 4,196,352 bytes returns STATUS_SUCCESS");
    CHECK(slot_equals(s, A.source_bytes, length), "the slot equals the source byte for byte up to 4,196,352");
    CHECK(slot_untouched(s, length), "no slot byte past 4,196,352 is written (the last slot page's tail)");
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
}

/* 13 */
static void c1b_bad_pfn(void)
{
    setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0, "slot 0 handed to the display, slot 1 left for an acquire");
    AGXW_STANDARD_SNAPSHOT *s0 = &P->Snapshots[0], *s1 = &P->Snapshots[1];
    adapter.AperturePagePfns[A.source_base / PAGE_SIZE + 100u] = AGXW_APERTURE_INVALID_PFN;
    uint64_t g0 = s0->Generation, g1 = s1->Generation, serial = P->SnapshotSerial;
    canary(s0); canary(s1); mm_reset();
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_INVALID_ADDRESS,
          "refill: an invalid PFN at frame page 100 returns STATUS_INVALID_ADDRESS");
    CHECK(slot_untouched(s0, 0), "refill: no byte of the slot written");
    CHECK(s0->Generation == g0 && P->SnapshotSerial == serial, "refill: the generation unchanged");
    CHECK(balanced(), "refill: map and unmap balance: unmaps == maps, none live");
    AGXW_DISPLAY_PHYSICAL_REFERENCE *refs = calloc(1040, sizeof(*refs));
    SIZE_T n = 0;
    assert(refs);
    mm_reset(); locked = 1;
    NTSTATUS st = AgxwStandardSnapshotAcquireLocked(&adapter, &A, FRAME_BYTES, refs, 1040, &n);
    locked = 0;
    CHECK(st == STATUS_INVALID_ADDRESS, "acquire: the same invalid PFN returns STATUS_INVALID_ADDRESS");
    CHECK(slot_untouched(s1, 0), "acquire: no byte of the slot written");
    CHECK(s1->Owner == NULL && s1->References == 0 && s1->Generation == g1 && A.DisplayReferenceCount == 0 &&
          P->SnapshotSerial == serial, "acquire: the slot stays unnamed (no owner, no references, no generation)");
    CHECK(balanced(), "acquire: map and unmap balance: unmaps == maps, none live");
    free(refs);
}

/* 14 */
static void c1b_map_refused(void)
{
    setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664); B = primary(2, 0, BIG_BYTES, 4096, 2048);
    CHECK(display_slot(BIG_BYTES, 0) == 0 && P->Snapshots[0].Pages == 2048,
          "slot 0 handed to the display at its largest (2048 slot pages)");
    AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[0];
    canary(s); mm_reset(); mm_refuse_above = 16; /* system PTEs short: only a 64 KiB span maps */
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS, "the refill succeeds through the span fallback (STATUS_SUCCESS)");
    CHECK(slot_equals(s, A.source_bytes, FRAME_BYTES), "the span fallback copies the same bytes");
    CHECK(mm_refused == 1, "the whole-frame map was asked for once and refused (one map over 16 pages, NULL)");
    CHECK(mm_maps == 260 && mm_max_pages <= 16, "the fallback maps 64 KiB spans: 260 span maps");
#ifdef AGXW_U1B_WHOLE_MAP_FALLBACKS
    CHECK(P->WholeMapFallbacks == 1, "the pool's fallback counter is 1");
#else
    CHECK(0, "the pool's fallback counter is 1");
#endif
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
    canary(s); mm_reset(); mm_refuse_above = 0;
    CHECK(refill(&B, BIG_BYTES, 0) == STATUS_SUCCESS && slot_equals(s, B.source_bytes, BIG_BYTES),
          "a 33,554,432-byte frame (8192 4 KiB pages, more than one MDL describes) is copied byte for byte");
    CHECK(mm_refused == 0 && mm_max_pages <= 16, "that frame is copied by spans: no map over 16 pages is asked for");
#ifdef AGXW_U1B_WHOLE_MAP_FALLBACKS
    CHECK(P->WholeMapFallbacks == 2, "the pool's fallback counter counts that frame too: 2");
#else
    CHECK(0, "the pool's fallback counter counts that frame too: 2");
#endif
    CHECK(balanced(), "map and unmap balance after the large frame: unmaps == maps, none live");
}

/* 15 */
static void c1b_one_map(void)
{
    setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0, "slot 0 handed to the display for a 2560x1664 frame");
    mm_reset();
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS, "the refill returns STATUS_SUCCESS");
    CHECK(mm_maps == 1, "one refill maps the source once: maps == 1");
    CHECK(mm_max_pages == 4160, "the one map covers the whole frame: 4,160 pages");
    CHECK(mm_last_mode == KernelMode && mm_last_cache == MmWriteCombined,
          "the map is KernelMode and MmWriteCombined (the plan's uncached source rule)");
    CHECK(mm_last_bug == FALSE, "the map passes BugCheckOnFailure FALSE");
    CHECK(mm_last_prio == (NormalPagePriority | MdlMappingNoExecute),
          "the map's priority is NormalPagePriority | MdlMappingNoExecute");
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS && mm_maps == 2 && mm_unmaps == 2,
          "a second refill maps once more: maps == 2, unmaps == 2");
}

/* 29 */
static void c1b_mode0_mid_chunk(void)
{
    setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 1) == 0, "slot 1 handed to the display for a 2560x1664 frame");
    AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[1];
    CHECK(s->First % AGXW_G17_PRIMARY_CHUNK_PAGES != 0 &&
          s->First / AGXW_G17_PRIMARY_CHUNK_PAGES != (s->First + s->Pages - 1) / AGXW_G17_PRIMARY_CHUNK_PAGES,
          "mode 0: the slot's First is not a multiple of 256 (mid-chunk) and the slot crosses a chunk edge");
    canary(s); mm_reset(); piece_count = 0; piece_watch = 1;
    NTSTATUS st = refill(&A, FRAME_BYTES, 1);
    piece_watch = 0;
    CHECK(st == STATUS_SUCCESS, "the refill returns STATUS_SUCCESS");
    CHECK(slot_equals(s, A.source_bytes, FRAME_BYTES), "the slot equals the source byte for byte across chunk edges");
    CHECK(pieces_in_slot_pages(s), "each copy piece ends at a 16 KiB slot page (no piece crosses one)");
    CHECK(balanced(), "map and unmap balance: unmaps == maps, none live after the refill");
}

/* ---- U1a (design r2 A6 and B: cases 16-22, 30, 31). Failure modes F-1a-1 a mismatched alias (19), F-1a-2 WC
 * stores still buffered (20), F-1a-3 a refused WC allocation (22), F-1a-4 the parameter read late, twice or as on when
 * absent (16, 18), F-1a-5 alignment (31), F-1a-6 lifetime (22: only the failure path frees), F-1a-7 nothing allocated
 * at a reservation (17), F-1a-8 a reservation larger than the own chunks (30). The record is read from the captured
 * AgxwJ813SnapshotSlotV1 writes, little-endian, design B4's layout. */
#define SLOT_ABSENT 0xFFFFFFFFu
static uint32_t rec(int w, unsigned off) { uint32_t v; memcpy(&v, slot_record[w] + off, 4); return v; }
static bool rec_is(int w, uint32_t requested, uint32_t applied, int32_t status, uint32_t pages, uint32_t own)
{
    return w < slot_writes && rec(w, 0) == 0x5133314au && rec(w, 4) == 1u && rec(w, 8) == 40u &&
           rec(w, 12) == requested && rec(w, 16) == applied && (int32_t)rec(w, 20) == status &&
           rec(w, 24) == pages && rec(w, 28) == own && rec(w, 32) == SLOT_ABSENT && rec(w, 36) == 0u;
}
static void param(bool present, ULONG value) { slot_param_present = present; slot_param = value; }
static bool chunks_are(int from, int to, int cache)
{
    for (int i = from; i <= to; i++) if (chunk_cache[i] != cache) return false;
    return true;
}
static bool pages_in_own_chunks(ULONG slot)
{
    for (SIZE_T i = 0; i < slot_pa_count[slot]; i++) {
        int c = model_pa_chunk(slot_pa[slot][i]);
        if (c <= 32 || chunk_cache[c] != MmWriteCombined) return false;
    }
    return slot_pa_count[slot] != 0;
}
static bool pages_are_pool(ULONG slot)
{
    const AGXW_STANDARD_SNAPSHOT *s = &P->Snapshots[slot];
    for (SIZE_T i = 0; i < slot_pa_count[slot]; i++)
        if (slot_pa[slot][i] != P->Physical[s->First + i]) return false;
    return slot_pa_count[slot] != 0;
}
/* What the DCP reads: the bytes at each slot page's physical address. */
static bool pa_bytes_equal(ULONG slot, const unsigned char *src, SIZE_T length)
{
    for (SIZE_T at = 0; at < length; at += SLOT_PAGE) {
        unsigned char *h = model_pa_host(slot_pa[slot][at / SLOT_PAGE]);
        SIZE_T n = length - at < SLOT_PAGE ? length - at : SLOT_PAGE;
        if (h == NULL || memcmp(h, src + at, n) != 0) return false;
    }
    return true;
}
static void print_record(int w)
{
    printf("RECORD %s %d ", cname, w);
    for (int i = 0; i < SLOT_RECORD_BYTES; i++) printf("%02x", slot_record[w][i]);
    printf("\n");
}

/* 16 */
static void c1a_absent(void)
{
    param(false, 0); setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(chunk_calls == 32 && chunks_are(1, 32, MmNonCached),
          "no parameter: pool init takes only the pool's 32 MmNonCached chunks (no extra contiguous allocation)");
    CHECK(slot_param_reads == 1, "the slot parameter is read once, at pool init");
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && P->Snapshots[0].First == 0 && P->Snapshots[1].First == 1040 &&
          P->Leased == 2080, "the slots come from the pool bitmap (First 0 and 1040, 2080 pages leased)");
    CHECK(pages_are_pool(0), "every slot page's PA is pool->Physical[First + i] (the released expression)");
    canary(&P->Snapshots[0]);
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS && slot_equals(&P->Snapshots[0], A.source_bytes, FRAME_BYTES),
          "every slot page's VA is pool->Cpu[First + i]: the refill's bytes are there");
    AGXW_DISPLAY_PHYSICAL_REFERENCE *refs = calloc(1040, sizeof(*refs));
    SIZE_T n = 0;
    bool same = refs != NULL;
    locked = 1;
    same = same && AgxwStandardSnapshotAcquireLocked(&adapter, &A, FRAME_BYTES, refs, 1040, &n) == 0 && n == 1040;
    locked = 0;
    for (SIZE_T i = 0; same && i < n; i++)
        same = refs[i].PhysicalAddress == P->Physical[P->Snapshots[1].First + i];
    CHECK(same, "an acquire's references name pool->Physical[First + i]");
    free(refs);
    CHECK(slot_writes == 2 && rec_is(0, SLOT_ABSENT, 0, 0, 0, 0) && !slot_record_flush[0],
          "AgxwJ813SnapshotSlotV1 at pool init: requested absent, applied 0, status 0, slot_pages 0, not flushed");
    CHECK(rec_is(1, SLOT_ABSENT, 0, 0, 1040, 0) && slot_record_flush[1] && slot_flushes == 1,
          "AgxwJ813SnapshotSlotV1 at the first reservation: slot_pages 1040, applied 0, one ZwFlushKey");
}

/* 17 */
static void c1a_wc(void)
{
    param(true, 1); setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(chunk_calls == 42 && chunks_are(1, 32, MmNonCached) && chunks_are(33, 42, MmWriteCombined) && chunk_live == 42,
          "parameter 1: pool init takes the pool's 32 MmNonCached chunks, then 2 x 5 own chunks MmWriteCombined");
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && display_slot(FRAME_BYTES, 1) == 0,
          "both slots handed to the display for a 2560x1664 frame");
    CHECK(pages_in_own_chunks(0) && pages_in_own_chunks(1) &&
          model_pa_chunk(slot_pa[0][0]) != model_pa_chunk(slot_pa[1][0]),
          "each slot's pages lie in its own write-combined chunks");
    CHECK(P->Leased == 0, "the reservation leases no pool page");
    CHECK(rec_is(0, 1, 0, 0, 0, 1280) && rec_is(1, 1, 1, 0, 1040, 1280) && slot_flushes == 1,
          "AgxwJ813SnapshotSlotV1: requested 1, applied 1 at the first reservation, status 0, own capacity 1280");
    if (slot_writes > 1) print_record(1);
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS && pa_bytes_equal(0, A.source_bytes, FRAME_BYTES),
          "a refill's bytes are at the slot pages' physical addresses");
}

/* 18 */
static void c1a_unknown(void)
{
    param(true, 7); setup();
    CHECK(chunk_calls == 32 && chunks_are(1, 32, MmNonCached), "parameter 7: no own chunk is allocated (mode 0)");
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && pages_are_pool(0), "parameter 7: the slots are pool pages (mode 0)");
    CHECK(rec_is(1, 7, 0, STATUS_NOT_SUPPORTED, 1040, 0),
          "AgxwJ813SnapshotSlotV1: requested 7, applied 0, status STATUS_NOT_SUPPORTED (unknown)");
}

/* 19 (its source pin is run-standard.py's, reported under this case) */
static void c1a_no_alias(void)
{
    param(true, 1); setup();
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && display_slot(FRAME_BYTES, 1) == 0, "both slots handed to the display");
    static uint64_t leased[8192];
    ULONG count = 0, first;
    uint64_t pa;
    PVOID cpu;
    while (count < 8192 && AgxwG17PrimaryPoolLease(&adapter, 1, &pa, &cpu, &first) == 0) leased[count++] = pa;
    CHECK(count == 8192, "mode 1: every one of the pool's 8192 pages can be leased (no slot takes one)");
    bool apart = slot_pa_count[0] != 0 && slot_pa_count[1] != 0;
    for (ULONG slot = 0; slot < 2 && apart; slot++)
        for (SIZE_T i = 0; i < slot_pa_count[slot] && apart; i++) {
            int c = model_pa_chunk(slot_pa[slot][i]);
            for (ULONG k = 0; k < count && apart; k++) apart = model_pa_chunk(leased[k]) != c;
        }
    CHECK(apart, "no leased PA lies in a chunk that holds a slot page");
}

/* 20 */
static bool one_dsb_after_last_store(void)
{
    int dsb = 0;
    for (int i = 0; i < bar_n; i++) if (bar[i].k == 'D') dsb++;
    return last_copy_seq != 0 && dsb == 1 && bar_n > 0 && bar[bar_n - 1].k == 'D' && bar[bar_n - 1].seq > last_copy_seq;
}
static void c1a_dsb(void)
{
    param(false, 0); setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0, "mode 0: slot 0 handed to the display");
    uint64_t g = P->Snapshots[0].Generation;
    bar_n = 0; last_copy_seq = 0; barrier_watch = 1;
    NTSTATUS st = refill(&A, FRAME_BYTES, 0);
    barrier_watch = 0;
    CHECK(st == STATUS_SUCCESS && one_dsb_after_last_store() && P->Snapshots[0].Generation == g + 1,
          "mode 0: the refill ends with one DSB SY after its last slot store, then the generation");
    adapter.G17PrimaryPool = NULL; /* a second adapter life, mode 1 */
    param(true, 1); setup(); B = primary(2, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && pages_in_own_chunks(0), "mode 1: slot 0 in its own chunks");
    g = P->Snapshots[0].Generation;
    bar_n = 0; last_copy_seq = 0; barrier_watch = 1;
    st = refill(&B, FRAME_BYTES, 0);
    barrier_watch = 0;
    CHECK(st == STATUS_SUCCESS && one_dsb_after_last_store() && P->Snapshots[0].Generation == g + 1,
          "mode 1: the refill ends with one DSB SY after its last slot store, then the generation");
}

/* 21 */
static void c1a_chunk_edge(void)
{
    param(true, 1); setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && pages_in_own_chunks(0) &&
          model_pa_chunk(slot_pa[0][255]) != model_pa_chunk(slot_pa[0][256]),
          "mode 1: the slot's 1040 pages span its own chunks (an own-chunk edge every 256 pages)");
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS, "the refill returns STATUS_SUCCESS");
    CHECK(pa_bytes_equal(0, A.source_bytes, FRAME_BYTES),
          "the bytes at every slot page's physical address equal the source across each own-chunk edge");
}

/* 22 */
static void c1a_alloc_refused(void)
{
    param(true, 1); fail_chunk = 35; /* the third own chunk */
    adapter.G17PrimaryWriteContract = true; cpu_boot.running = true; cpu_state.Boot = &cpu_boot;
    CHECK(AgxwG17InitializePrimaryPool(&adapter) == 0, "pool init still succeeds when an own chunk is refused");
    P = adapter.G17PrimaryPool;
    if (P == NULL) return;
    A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(chunk_ptr[33] == NULL && chunk_ptr[34] == NULL && chunks_are(33, 34, MmWriteCombined) && chunk_live == 32,
          "the two own chunks already taken are freed (with MmWriteCombined: the model checks the type)");
    CHECK(rec_is(0, 1, 0, STATUS_INSUFFICIENT_RESOURCES, 0, 0),
          "AgxwJ813SnapshotSlotV1 at pool init: requested 1, applied 0, status STATUS_INSUFFICIENT_RESOURCES");
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && pages_are_pool(0), "the display starts: the slots are the pool's pages");
    CHECK(refill(&A, FRAME_BYTES, 0) == STATUS_SUCCESS && slot_equals(&P->Snapshots[0], A.source_bytes, FRAME_BYTES),
          "a refill copies into the pool slot");
    CHECK(rec_is(1, 1, 0, STATUS_INSUFFICIENT_RESOURCES, 1040, 0) && slot_flushes == 1,
          "AgxwJ813SnapshotSlotV1 at the first reservation keeps applied 0 and the refusal's status");
}

/* 30 */
static void c1a_capacity_short(void)
{
    const SIZE_T length = 1284u * SLOT_PAGE; /* 1284 slot pages per slot, more than the own 1280 */
    param(true, 1); setup(); A = primary(1, 0, length, 2560, 2054);
    CHECK(display_slot(length, 0) == 0 && P->Snapshots[0].Pages == 1284 && pages_are_pool(0),
          "a 1284-page reservation falls back to the pool's slots");
    CHECK(rec_is(1, 1, 0, STATUS_BUFFER_TOO_SMALL, 1284, 1280),
          "AgxwJ813SnapshotSlotV1: applied 0, status STATUS_BUFFER_TOO_SMALL, slot_pages 1284, own capacity 1280");
    CHECK(refill(&A, length, 0) == STATUS_SUCCESS && slot_equals(&P->Snapshots[0], A.source_bytes, length),
          "a refill copies into the pool slot");
}

/* 31 */
static void c1a_alignment(void)
{
    param(true, 1); setup(); A = primary(1, 0, FRAME_BYTES, 2560, 1664);
    CHECK(display_slot(FRAME_BYTES, 0) == 0 && display_slot(FRAME_BYTES, 1) == 0 && pages_in_own_chunks(0) &&
          pages_in_own_chunks(1), "mode 1: both slots in their own chunks");
    bool aligned = true;
    for (ULONG s = 0; s < 2; s++)
        for (SIZE_T i = 0; i < slot_pa_count[s]; i++)
            aligned = aligned && slot_pa[s][i] % SLOT_PAGE == 0 && slot_pa[s][i] < (UINT64_C(1) << 42);
    CHECK(aligned, "every own-chunk slot page PA is 16 KiB aligned and below 2^42 (the model's bases are 4 KiB aligned)");
    CHECK(refill(&A, FRAME_BYTES, 1) == STATUS_SUCCESS && pa_bytes_equal(1, A.source_bytes, FRAME_BYTES),
          "each slot page's CPU address and physical address name the same bytes (one rounding for both)");
}

static const struct { const char *name; void (*run)(void); } cases[] = {
    {"c1a_absent", c1a_absent}, {"c1a_wc", c1a_wc}, {"c1a_unknown", c1a_unknown}, {"c1a_no_alias", c1a_no_alias},
    {"c1a_dsb", c1a_dsb}, {"c1a_chunk_edge", c1a_chunk_edge}, {"c1a_alloc_refused", c1a_alloc_refused},
    {"c1a_capacity_short", c1a_capacity_short}, {"c1a_alignment", c1a_alignment},
    {"c1b_full_frame", c1b_full_frame}, {"c1b_unaligned_offset", c1b_unaligned_offset},
    {"c1b_odd_length", c1b_odd_length}, {"c1b_bad_pfn", c1b_bad_pfn}, {"c1b_map_refused", c1b_map_refused},
    {"c1b_one_map", c1b_one_map}, {"c1b_mode0_mid_chunk", c1b_mode0_mid_chunk},
};

int main(int argc, char **argv)
{
    for (size_t i = 0; argc == 2 && i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (strcmp(argv[1], cases[i].name) != 0) continue;
        cname = cases[i].name;
        cases[i].run();
        printf("CASE %s %s | checks=%u\n", cfailed ? "FAIL" : "PASS", cname, cchecks);
        return cfailed;
    }
    fprintf(stderr, "usage: r1fast <case>\n");
    return 2;
}
