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
static NTSTATUS display_slot(SIZE_T length, ULONG slot)
{
    static uint64_t pages[2048];
    SIZE_T n = 0;
    return AgxwStandardSnapshotSlotPages(&adapter, length, slot, pages, 2048, &n);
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

static const struct { const char *name; void (*run)(void); } cases[] = {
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
