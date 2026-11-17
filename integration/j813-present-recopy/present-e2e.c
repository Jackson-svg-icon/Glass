/* SPDX-License-Identifier: MIT */
/* Present-recopy acceptance cases, appended to kmd-tu.c after the actual
 * display bodies. Presents enter only through the real per-blt trigger
 * (AgxwDisplayQueueFlipForBlt -> service DPC -> AgxwQueueDisplayFlipWorker ->
 * work item) and complete only through the DCP model's D590 delivered to the
 * callback the real AgxwStartDisplayFlip registered. One case per run;
 * "PASS"/"FAIL" lines and a final JSON line. */
static unsigned checks, failures;
#define CHECK(c, s) do { checks++; if (c) printf("PASS %s\n", s); else { failures++; printf("FAIL %s\n", s); } } while (0)

static AGXW_ADAPTER *A;
static struct agxw_hardware_profile prof;
static const PHYSICAL_ADDRESS PRIMARY = {.QuadPart = 0x40000};

static MODEL_ALLOC *new_primary(void)
{
    MODEL_ALLOC *a = calloc(1, sizeof(*a));
    a->size = (SIZE_T)MS.pages * MS.page_bytes;
    a->bytes = calloc(1, a->size);
    return a;
}

static int setup(void)
{
    model_slots_init();
    if (dm_start() != 0)
        return -1;
    A = calloc(1, sizeof(*A));
    prof.id = AGXW_PROFILE_J813;
    A->HardwareProfile = &prof;
    A->StartMode = AGXW_START_MODE_FULL;
    A->J813UnifiedResourcesReady = TRUE;
    A->Display.ActiveRefreshMilliHz = 60000u;
    A->Display.ActiveRefreshHz = 60u;
    A->Display.ActiveVsyncPeriod100ns = 166667u;
    A->Display.FrameBuffer.width = MS.width;
    A->Display.FrameBuffer.height = MS.height;
    A->Display.FrameBuffer.stride = MS.stride;
    A->DxgkInterfaceSize = (ULONG)sizeof(A->DxgkInterface);
    A->Started = TRUE; /* StartDevice has completed when dxgkrnl enables vsync */
    A->DxgkInterface.DxgkCbNotifyInterrupt = ModelNotifyInterrupt;
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    A->DxgkInterface.DxgkCbSynchronizeExecution = ModelSynchronize;
    /* The primary pool object the fix's copy record lives in (zeroed, as the
     * real pool header starts); the slots' pages themselves are the model's. */
    A->G17PrimaryPool = calloc(1, 1u << 20);
    M.present_delay_us = 16000;
    AgxwInitializeDisplayFlip(A);
    NTSTATUS st = AgxwStartDisplayFlip(A);
    A->DisplayStarted = NT_SUCCESS(st); /* the display start publishes this after the flip start */
    return st;
}

/* The CPU writes frame `seed` into the primary, then the blt completes and
 * queues the same-allocation flip, exactly as DWM on WARP does. */
static NTSTATUS blt_at(MODEL_ALLOC *a, uint32_t seed, PHYSICAL_ADDRESS address)
{
    dm_fill(a->bytes, MS.pages, seed);
    a->seed = seed;
    M.present_seed = seed;
    NTSTATUS st = AgxwDisplayQueueFlipForBlt(A, a, address);
    model_pump();
    return st;
}
static NTSTATUS blt(MODEL_ALLOC *a, uint32_t seed) { return blt_at(a, seed, PRIMARY); }

/* Let `us` of DCP time pass, deliver the D590s, run the worker they wake. */
static void settle(uint32_t us)
{
    /* In 1 ms steps: DCP time, D590 delivery, workers, and the vsync timer. */
    for (uint32_t done = 0; done < us;) {
        uint32_t step = us - done < 1000u ? us - done : 1000u;
        M.qpc += (LONG64)step * 10;
        dm_serve(step);
        model_deliver();
        model_pump();
        model_tick();
        done += step;
    }
}

static int shown(uint32_t seed)
{
    int k = model_current_slot();
    unsigned maps, unmaps, ranges, violations;
    dm_counts(&maps, &unmaps, &ranges, &violations);
    return k >= 0 && MS.seed[k] == seed && violations == 0;
}

static void case_fresh_each_present(void)
{
    MODEL_ALLOC *p = new_primary();
    char what[160];
    for (unsigned i = 1; i <= 5; i++) {
        uint32_t seed = 0x51000000u + i;
        NTSTATUS st = blt(p, seed);
        settle(20000);
        snprintf(what, sizeof(what), "present %u: the DCP scans the primary's bytes as of this present (seed %08x)", i, seed);
        CHECK(NT_SUCCESS(st) && shown(seed), what);
    }
}

static unsigned fills(void) { return M.fills; }
static int no_scanned_slot_written(void) { return M.fills_into_current == 0 && M.fills_into_pending == 0; }

/* The fix's per-present copy record, as the driver wrote it to its key. */
static int record(struct agxw_j813_snapshot_copy_v1 *r)
{
    ULONG size = 0;
    const uint8_t *d = model_reg("AgxwJ813SnapshotCopyV1", &size);
    memset(r, 0, sizeof(*r));
    if (d == NULL || size != sizeof(*r))
        return 0;
    memcpy(r, d, sizeof(*r));
    return r->magic == AGXW_J813_SNAPSHOT_COPY_MAGIC;
}

static void case_record_counts(void)
{
    MODEL_ALLOC *p = new_primary();
    struct agxw_j813_snapshot_copy_v1 r;
    for (unsigned i = 1; i <= 6; i++) {
        if (i == 6)
            settle(1100000); /* past the once-a-second flush */
        (void)blt(p, 0x52000000u + i);
        settle(20000);
    }
    CHECK(record(&r), "the copy record AgxwJ813SnapshotCopyV1 is written to the driver key");
    CHECK(r.copies == 6u && r.lock_waits == 6u && r.failures == 0u,
          "copies == presents (6), one DeviceLock wait per copy, no failure");
    CHECK(r.held == 0u, "no hold counted: every present found a free slot");
    CHECK(r.copy_bytes == MS.stride * MS.height, "bytes per copy = stride x height");
    printf("INFO copy record: copy_max_us %u copy_total_us %llu lock_wait_max_us %u flushes %u (model time)\n",
           r.copy_max_us, (unsigned long long)r.copy_total_us, r.lock_wait_max_us, r.flushes);
}

/* (a) A present pending (D590 late), a newer blt: the present holds, nothing is copied. */
static void case_hold_both_busy(void)
{
    MODEL_ALLOC *p = new_primary();
    (void)blt(p, 0x53000001u);
    settle(20000);
    M.present_delay_us = 500000; /* swap 2's D590 is late */
    (void)blt(p, 0x53000002u);
    settle(20000);
    unsigned before = fills(), presents = M.presents;
    M.present_delay_us = 16000;
    (void)blt(p, 0x53000003u);
    settle(20000);
    CHECK(fills() == before && M.presents == presents && shown(0x53000001u),
          "(a) with swap 2 pending the third present holds: no copy, no present, frame 1 still shown");
    CHECK(no_scanned_slot_written(), "(a) no copy ever lands in the slot on screen or the pending target");
    settle(600000); /* the late D590, then the held present proceeds */
    settle(20000);  /* and its own D590 */
    CHECK(fills() == before + 1u && shown(0x53000003u),
          "(a) after the late D590 the held present copies once into the freed slot and shows frame 3");
    CHECK(no_scanned_slot_written(), "(a) still no write into a scanned slot");
}

/* (b) The first present goes to slot 0 while the inherited (boot) surface is current. */
static void case_first_into_slot0(void)
{
    MODEL_ALLOC *p = new_primary();
    CHECK(dm_current() == 0 && model_current_slot() < 0,
          "(b) before the first present no slot is on screen (the inherited surface is)");
    (void)blt(p, 0x54000001u);
    CHECK(MS.copies[0] == 1u && MS.copies[1] == 0u && no_scanned_slot_written(),
          "(b) the first copy goes to slot 0 (both retired, the older), not to a scanned surface");
    settle(20000);
    CHECK(shown(0x54000001u) && model_current_slot() == 0, "(b) after its D590 slot 0 shows frame 1");
}

/* (c) A queued refill and the scanout quiesce: after quiesce nothing is copied or presented. */
static void case_quiesce_race(void)
{
    MODEL_ALLOC *p = new_primary();
    (void)blt(p, 0x55000001u);
    settle(20000);
    p->seed = 0x55000002u;
    dm_fill(p->bytes, MS.pages, p->seed);
    M.present_seed = p->seed;
    NTSTATUS q = AgxwDisplayQueueFlipForBlt(A, p, PRIMARY); /* queued, worker not yet run */
    unsigned before = fills(), presents = M.presents;
    NTSTATUS st = AgxwQuiesceDisplayFlip(A);
    model_pump();
    settle(20000);
    printf("INFO quiesce status %08x, queue status %08x, fills %u -> %u, presents %u -> %u\n",
           (unsigned)st, (unsigned)q, before, fills(), presents, M.presents);
    CHECK(fills() == before && M.presents == presents,
          "(c) after BeginScanoutQuiesce the queued refill copies nothing and presents nothing");
    CHECK(no_scanned_slot_written(), "(c) no write into a scanned slot");
}

/* (d) A swap whose D590 never comes: nothing is rewritten, nothing advances. */
static void case_stuck_swap(void)
{
    MODEL_ALLOC *p = new_primary();
    (void)blt(p, 0x56000001u);
    settle(20000);
    M.present_delay_us = 0x7fffffffu; /* never, in model time */
    (void)blt(p, 0x56000002u);
    settle(20000);
    unsigned before = fills(), presents = M.presents, c0 = MS.copies[0], c1 = MS.copies[1];
    M.present_delay_us = 16000;
    for (unsigned i = 3; i <= 8; i++) {
        (void)blt(p, 0x56000000u + i);
        settle(100000);
    }
    CHECK(fills() == before && M.presents == presents && MS.copies[0] == c0 && MS.copies[1] == c1,
          "(d) six more blts over 600 ms with swap 2 stuck: no slot rewritten, no present issued");
    CHECK(shown(0x56000001u), "(d) frame 1 stays on screen; nothing is released by time");
    CHECK(no_scanned_slot_written(), "(d) no write into a scanned slot");
}

/* Rule 3, the cookie: dxgkrnl is told a primary address only after the D590
 * of the swap whose slot holds that present's copy; never on a late or
 * missing D590; and it is the present's primary address, not a slot's. */
static int64_t last_report(void) { return M.reported_n ? M.reported[M.reported_n - 1] : -1; }
static int reports_since(unsigned mark, int64_t want, int only)
{
    unsigned hits = 0;
    for (unsigned i = mark; i < M.reported_n; i++) {
        if (M.reported[i] == want) hits++;
        else if (only) return 0;
    }
    return only ? 1 : hits != 0;
}
/* Blt-driven re-presents (DWM on WARP) carry no promised content, so the
 * driver latches no cookie for them (Display.c: CONTENT_PROMISED test at the
 * completion drain): every vsync reports the cookie that was there before,
 * here none (0), whatever the D590 does, and never a slot address. */
static void case_cookie_blt(void)
{
    MODEL_ALLOC *p = new_primary();
    CHECK(NT_SUCCESS(AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC, TRUE)), "vsync enabled");
    settle(50000);
    CHECK(MT.fired > 0, "the vsync timer runs in model time");
    M.present_delay_us = 30000;
    (void)blt(p, 0x57000001u);
    settle(60000);
    M.present_delay_us = 500000;
    (void)blt(p, 0x57000002u);
    settle(600000);
    M.present_delay_us = 0x7fffffffu;
    (void)blt(p, 0x57000003u);
    settle(400000);
    CHECK(M.reported_n > 50u && reports_since(0, 0, 1),
          "blt presents (on-time, late and never-completing D590): every vsync reports no cookie (0)");
    CHECK(shown(0x57000002u), "the panel shows the last completed blt present (frame 2)");
}

/* Rule 3 for flips dxgkrnl issues (DxgkDdiSetVidPnSourceAddress, content
 * promised): the cookie is the flip's PrimaryAddress, latched at the D590 of
 * the swap whose slot holds that flip's copy, never before, never on a late
 * D590 before it arrives, never on a D590 that never comes. */
static NTSTATUS flip_at(MODEL_ALLOC *a, uint32_t seed, PHYSICAL_ADDRESS address)
{
    DXGKARG_SETVIDPNSOURCEADDRESS args;
    dm_fill(a->bytes, MS.pages, seed);
    a->seed = seed;
    M.present_seed = seed;
    memset(&args, 0, sizeof(args));
    args.VidPnSourceId = 0;
    args.PrimaryAddress = address;
    args.hAllocation = a;
    args.Flags.FlipOnNextVSync = 1; /* DWM's flip-model present */
    NTSTATUS st = AgxwSetVidPnSourceAddress(A, &args);
    model_pump();
    return st;
}
static void case_cookie_flip(void)
{
    MODEL_ALLOC *p1 = new_primary(), *p2 = new_primary();
    const PHYSICAL_ADDRESS x1 = {.QuadPart = 0x40000}, x2 = {.QuadPart = 0x1040000};
    unsigned mark;
    CHECK(NT_SUCCESS(AgxwControlDisplayVsync(A, DXGK_INTERRUPT_CRTC_VSYNC, TRUE)), "vsync enabled");
    settle(50000);
    M.present_delay_us = 30000;
    mark = M.reported_n;
    NTSTATUS f1 = flip_at(p1, 0x58000001u, x1);
    settle(15000);
    printf("INFO flip 1 status %08x\n", (unsigned)f1);
    CHECK(NT_SUCCESS(f1) && !reports_since(mark, x1.QuadPart, 0), "flip 1 to x1: not reported before its D590");
    settle(40000);
    CHECK(shown(0x58000001u) && last_report() == x1.QuadPart,
          "flip 1: after its D590 the vsync reports x1 (the flip's PrimaryAddress)");
    M.present_delay_us = 500000;
    mark = M.reported_n;
    (void)flip_at(p2, 0x58000002u, x2);
    settle(300000);
    CHECK(M.reported_n > mark && reports_since(mark, x1.QuadPart, 1),
          "flip 2 to x2, D590 late: 300 ms of vsyncs report only x1");
    settle(300000);
    CHECK(shown(0x58000002u) && last_report() == x2.QuadPart, "flip 2: its late D590 arrives, the vsync reports x2");
    M.present_delay_us = 0x7fffffffu;
    mark = M.reported_n;
    (void)flip_at(p1, 0x58000003u, x1);
    settle(400000);
    CHECK(M.reported_n > mark && reports_since(mark, x2.QuadPart, 1),
          "flip 3 to x1, D590 never: 400 ms of vsyncs keep reporting x2");
    int slot_named = 0;
    for (unsigned i = 0; i < M.reported_n; i++)
        for (int k = 0; k < 2; k++)
            if ((uint64_t)M.reported[i] == MS.pa[k][0]) slot_named = 1;
    CHECK(!slot_named, "no report names a snapshot slot's address");
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"cookie-blt", case_cookie_blt},
    {"cookie-flip", case_cookie_flip},
    {"fresh-each-present", case_fresh_each_present},
    {"record-counts", case_record_counts},
    {"hold-both-busy", case_hold_both_busy},
    {"first-into-slot0", case_first_into_slot0},
    {"quiesce-race", case_quiesce_race},
    {"stuck-swap", case_stuck_swap},
};

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    NTSTATUS st = setup();
    printf("%s flip start status %08x\n", NT_SUCCESS(st) ? "PASS" : "FAIL", (unsigned)st);
    if (!NT_SUCCESS(st))
        failures++;
    for (unsigned i = 0; NT_SUCCESS(st) && i < sizeof(cases) / sizeof(cases[0]); i++)
        if (!strcmp(argv[1], cases[i].name))
            cases[i].fn();
    unsigned maps, unmaps, ranges, violations;
    dm_counts(&maps, &unmaps, &ranges, &violations);
    printf("{\"case\":\"%s\",\"result\":\"%s\",\"checks\":%u,\"failures\":%u,\"dcp_maps\":%u,\"dcp_unmaps\":%u,"
           "\"range_invalidates\":%u,\"dcp_violations\":%u,\"fills\":%u,\"fills_under_lock\":%u,"
           "\"fill_seconds_max\":%.6f,\"presents\":%u,\"reports\":%u}\n",
           argv[1], failures ? "FAIL" : "PASS", checks, failures, maps, unmaps, ranges, violations, M.fills,
           M.fills_under_lock, M.fill_seconds_max, M.presents, M.reported_n);
    return failures ? 1 : 0;
}
