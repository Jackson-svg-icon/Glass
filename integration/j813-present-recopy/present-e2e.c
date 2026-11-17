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
    A->DxgkInterface.DxgkCbNotifyInterrupt = ModelNotifyInterrupt;
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    A->DxgkInterface.DxgkCbSynchronizeExecution = ModelSynchronize;
    AgxwInitializeDisplayFlip(A);
    return AgxwStartDisplayFlip(A);
}

/* The CPU writes frame `seed` into the primary, then the blt completes and
 * queues the same-allocation flip, exactly as DWM on WARP does. */
static NTSTATUS blt(MODEL_ALLOC *a, uint32_t seed)
{
    dm_fill(a->bytes, MS.pages, seed);
    a->seed = seed;
    M.present_seed = seed;
    NTSTATUS st = AgxwDisplayQueueFlipForBlt(A, a, PRIMARY);
    model_pump();
    return st;
}

/* Let `us` of DCP time pass, deliver the D590s, run the worker they wake. */
static void settle(uint32_t us)
{
    dm_serve(us);
    model_deliver();
    model_pump();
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

static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"fresh-each-present", case_fresh_each_present},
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
