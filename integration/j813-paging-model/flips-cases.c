/* SPDX-License-Identifier: MIT
 *
 * The fifth program, flips (item 178-flips; FAILURE-MODES-178-flips.md): the
 * REAL flip DDIs of km/AppleAgxWddmDisplay.c driven through what boot 178
 * sends them. Every DDI call runs at DIRQL, as dxgkrnl calls a FlipOnVSyncMmIo
 * driver: DxgkDdiSetVidPnSourceAddress, MPO3 and its plane-off. The stop is the
 * real AgxwQuiesceDisplayFlip, RemoveDevice the real AgxwFinalizeDisplayFlip,
 * the vblank the real AgxwDisplayVsyncWorker. What dxgkrnl receives is the
 * model's record of DxgkCbNotifyInterrupt; what the end-of-boot read finds is
 * the model's driver key (value AgxwFlipDropsV1).
 * Output: "PASS|FAIL FLIPS <case>: ...", "FLIPS END" last.
 */
static AGXW_ADAPTER *A;
static struct agxw_hardware_profile fprof;
static unsigned ffails;
static const char *fcase;

#define FCHECK(cond, ...) do {                                                  \
        printf("%s FLIPS %s: ", (cond) ? "PASS" : "FAIL", fcase);              \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ffails++;                                                  \
    } while (0)

/* AgxwFlipDropsV1, as the fix writes it (17 little-endian 32-bit words). */
enum { R_MAGIC, R_VERSION, R_SIZE, R_WRITES, R_STOPPED, R_CLOSED, R_POISONED, R_NO_SLOT, R_NULL_ALLOCATION,
       R_LAST_POISON_REASON, R_LAST_POISON_STATUS, R_LAST_REASON, R_LATCHED, R_SUPERSEDED, R_PUBLISHED, R_REPORTED,
       R_PLANE_OFF, R_WORDS };
#define FLIP_DROP_MAGIC 0x31445046u /* 'FPD1' */
static uint32_t rec[R_WORDS];
static int rec_ok;
static unsigned rec_writes;

static int read_record(void)
{
    ULONG size = 0;
    const uint8_t *r = model_reg("AgxwFlipDropsV1", &size, &rec_writes);
    memset(rec, 0, sizeof(rec));
    rec_ok = r != NULL && size == R_WORDS * 4u;
    if (rec_ok)
        memcpy(rec, r, sizeof(rec));
    rec_ok = rec_ok && rec[R_MAGIC] == FLIP_DROP_MAGIC && rec[R_VERSION] == 1u && rec[R_SIZE] == R_WORDS * 4u;
    return rec_ok;
}

static HANDLE falloc(unsigned k)
{
    FA[k].live = 1;
    FA[k].width = 3024;
    FA[k].height = 1964;
    FA[k].format = D3DDDIFMT_A8R8G8B8;
    return (HANDLE)&FA[k];
}
static LONG64 faddr(unsigned k) { return 0x40000 + (LONG64)k * 0x1000000; }

/* AddDevice's real initialization, then the state AgxwStartDisplayFlip's
 * publication leaves (OpenPublication: poison clear, the gate open), the
 * display started, and dxgkrnl's vsync enabled for the legacy and MPO2
 * types. The scan-out mode stays OFFLINE, so the stop takes no DCP path. */
static void fstart(void)
{
    M.irql = PASSIVE_LEVEL;
    AgxwInitializeDisplayFlip(A);
    A->DisplayFlipPoisoned = 0;
    A->DisplayFlipLastStatus = STATUS_SUCCESS;
    A->DisplayFlipPublicationGate = 0;
    A->DisplayStarted = TRUE;
    A->Started = TRUE;
    A->DisplayVsyncEnabled = 1;
    A->DisplayVsyncLegacyEnabled = 1;
    A->DisplayVsyncMpo2Enabled = 1;
}

static void fbegin(const char *name)
{
    fcase = name;
    if (A == NULL)
        A = calloc(1, sizeof(*A));
    memset(A, 0, sizeof(*A));
    memset(&M, 0, sizeof(M));
    memset(FA, 0, sizeof(FA));
    fprof.id = AGXW_PROFILE_J813;
    A->HardwareProfile = &fprof;
    A->StartMode = AGXW_START_MODE_FULL;
    A->J813UnifiedResourcesReady = TRUE;
    A->PhysicalDeviceObject = (PDEVICE_OBJECT)(uintptr_t)0x5d00u;
    A->DxgkInterfaceSize = (ULONG)sizeof(A->DxgkInterface);
    A->DxgkInterface.DeviceHandle = (HANDLE)(uintptr_t)0xd0u;
    A->DxgkInterface.DxgkCbNotifyInterrupt = ModelNotifyInterrupt;
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    A->DxgkInterface.DxgkCbSynchronizeExecution = ModelSynchronize;
    A->DisplayScanoutCaps.width = 3024u;
    A->DisplayScanoutCaps.height = 1964u;
    fstart();
}

/* DxgkDdiSetVidPnSourceAddress, at DIRQL. */
static NTSTATUS flip_args(DXGKARG_SETVIDPNSOURCEADDRESS *args)
{
    NTSTATUS st;
    M.irql = HARNESS_DIRQL;
    st = AgxwSetVidPnSourceAddress(A, args);
    M.irql = PASSIVE_LEVEL;
    return st;
}
static void flip_init(DXGKARG_SETVIDPNSOURCEADDRESS *args, HANDLE allocation, LONG64 address, UINT flags)
{
    memset(args, 0, sizeof(*args));
    args->VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    args->PrimarySegment = 1;
    args->PrimaryAddress.QuadPart = address;
    args->hAllocation = allocation;
    args->ContextCount = 1;
    args->Flags.Value = flags;
}
static NTSTATUS flip(HANDLE allocation, LONG64 address, UINT flags)
{
    DXGKARG_SETVIDPNSOURCEADDRESS args;
    flip_init(&args, allocation, address, flags);
    return flip_args(&args);
}

/* DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3, one full-mode plane, at
 * DIRQL; Enabled FALSE is the plane-off. */
static NTSTATUS mpo3(HANDLE allocation, LONG64 address, ULONG64 present_id, BOOLEAN enabled, UINT extra_input)
{
    DXGK_PRIMARYCONTEXTDATA ctx, *pctx = &ctx;
    DXGK_MULTIPLANE_OVERLAY_PLANE3 plane, *pplane = &plane;
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 args;
    const RECT full = {0, 0, 3024, 1964};
    NTSTATUS st;

    memset(&ctx, 0, sizeof(ctx));
    memset(&plane, 0, sizeof(plane));
    memset(&args, 0, sizeof(args));
    ctx.hAllocation = allocation;
    ctx.SegmentId = 1;
    ctx.SegmentAddress.QuadPart = address;
    plane.PresentId = present_id;
    plane.InputFlags.Enabled = enabled ? 1u : 0u;
    plane.InputFlags.FlipOnNextVSync = 1u;
    plane.InputFlags.Value |= extra_input;
    plane.MaxImmediateFlipLine = -1;
    plane.ContextCount = 1;
    plane.ppContextData = &pctx;
    plane.PlaneAttributes.SrcRect = full;
    plane.PlaneAttributes.DstRect = full;
    plane.PlaneAttributes.ClipRect = full;
    plane.PlaneAttributes.Rotation = D3DDDI_ROTATION_IDENTITY;
    plane.PlaneAttributes.ColorSpaceType = D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    args.VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    args.PlaneCount = 1;
    args.ppPlanes = &pplane;
    M.irql = HARNESS_DIRQL;
    st = AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(A, &args);
    M.irql = PASSIVE_LEVEL;
    return st;
}

/* One vblank: the work item the vsync timer queues (PASSIVE). */
static void vblank(void)
{
    M.irql = PASSIVE_LEVEL;
    (VOID)InterlockedExchange(&A->DisplayVsyncWorkQueued, 1);
    AgxwDisplayVsyncWorker(A);
}
static void vblanks(unsigned n) { while (n--) vblank(); }

static unsigned reports(int type, int64_t value)
{
    unsigned n = 0;
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type == type && M.report[i].value == value) n++;
    return n;
}
/* Index of the first report of (type, value), or -1. */
static int first_report(int type, int64_t value)
{
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type == type && M.report[i].value == value) return (int)i;
    return -1;
}
static int only_legacy(int64_t value)
{
    for (unsigned i = 0; i < M.report_n; i++)
        if (M.report[i].type != REPORT_LEGACY || M.report[i].value != value) return 0;
    return M.report_n != 0;
}
static unsigned busy_slots(void)
{
    unsigned n = 0;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        n += A->DisplayFlipSlots[k].Busy != 0;
    return n;
}
static LONG refs_total(void)
{
    LONG n = 0;
    for (unsigned k = 0; k < 16u; k++) n += FA[k].refs;
    return n;
}
static LONG gate_count(void) { return A->DisplayFlipPublicationGate & AGXW_DISPLAY_PUBLICATION_COUNT_MASK; }

/* What the flip worker's completion drain does for the queued flip in slot k
 * once DCP confirms it: latch its address as the cookie, then release the
 * slot and its reference. */
static void complete_slot(unsigned k)
{
    PAGXW_DISPLAY_FLIP_SLOT slot = &A->DisplayFlipSlots[k];
    HANDLE allocation = slot->View.Allocation;

    A->DisplayFlipDisplayedAddress = slot->PrimaryAddress.QuadPart;
    A->DisplayFlipDisplayedAddressValid = 1;
    A->DisplayFlipCompletedGeneration = (LONG64)slot->Generation;
    AgxwDisplayReleaseFlipSlot(slot);
    if (allocation != NULL) AgxwDereferenceDisplayAllocation(A, allocation);
}

/* The stop (every StopDevice runs it), then the record as written. */
static NTSTATUS stop(void)
{
    NTSTATUS st;
    M.irql = PASSIVE_LEVEL;
    st = AgxwQuiesceDisplayFlip(A);
    read_record();
    return st;
}

/* A poison setter's state, as it leaves the adapter (Display.c line numbers at a254ea6f). */
struct poison_setter { const char *name; LONG reason; NTSTATUS last; LONG overflow; };
static const struct poison_setter setters[] = {
    {"f3a_poisoned_1953_completion_overflow", AGXW_FLIP_POISON_NO_SLOT, STATUS_SUCCESS, 1},
    {"f3b_poisoned_2772_abandoned_swap", AGXW_FLIP_POISON_INCOMPAT, STATUS_INVALID_DEVICE_STATE, 0},
    {"f3c_poisoned_2789_not_completed", AGXW_FLIP_POISON_NOT_COMPLETED, STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE, 0},
    /* 3915 sets no reason: the start left RESET (the initializer's). */
    {"f3d_poisoned_3915_protocol_error", -1, STATUS_DEVICE_PROTOCOL_ERROR, 0},
    {"f3e_poisoned_4209_power_wake", AGXW_FLIP_POISON_OTHER, STATUS_SUCCESS, 0},
};
static void poison(const struct poison_setter *s)
{
    A->DisplayFlipPoisoned = 1;
    if (s->reason >= 0) A->DisplayFlipPoisonReason = s->reason;
    if (s->last != STATUS_SUCCESS) A->DisplayFlipLastStatus = s->last;
    if (s->overflow) A->DisplayCompletionOverflow = 1;
}

static void case_ordinary(void)
{
    fbegin("f1_ordinary_flip_unchanged");
    HANDLE p = falloc(0);
    NTSTATUS st = flip(p, faddr(0), 0x04u);
    PAGXW_DISPLAY_FLIP_SLOT s = &A->DisplayFlipSlots[0];
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 1u && s->Ready == AGXW_DISPLAY_FLIP_READY && s->View.Allocation == p &&
           s->PrimaryAddress.QuadPart == faddr(0) && s->Generation == 1u && FA[0].refs == 1 &&
           A->DisplayFlipSlotSetAddressFlags[0] == (0x04u | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS),
           "a FlipOnNextVSync flip is queued as before: one READY slot with its view, address, generation 1 and "
           "flags 0x04|FROM_SET_ADDRESS, one reference (status %08x)", (unsigned)st);
    FCHECK(A->DisplayResyncAllocation == p && A->DisplayResyncAddress == faddr(0) &&
           A->DisplaySetAddressAcceptedGeneration == 1 && A->DisplaySetAddressAcceptedCount == 1 &&
           A->DisplaySetAddressRejectedCount == 0 && A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_ACCEPTED && M.service_requests == 1u &&
           gate_count() == 0 && M.violations == 0u,
           "its side effects are unchanged: the resync capture, the accepted generation and count, the trace "
           "(ACCEPTED), one service request, the gate's count back to 0");
    NTSTATUS st3 = mpo3(falloc(1), faddr(1), 0x55u, TRUE, 0u);
    PAGXW_DISPLAY_MPO_STATE ms = &A->DisplayMpoFlipStates[1];
    FCHECK(st3 == STATUS_SUCCESS && busy_slots() == 2u && A->DisplayFlipSlots[1].Ready == AGXW_DISPLAY_FLIP_READY &&
           ms->Kind == AGXW_DISPLAY_MPO3 && ms->PresentId == 0x55u && FA[1].refs == 1,
           "an MPO3 flip is queued as before, its PresentId with it (status %08x)", (unsigned)st3);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "the stop releases both queued flips and their references");
}

static void case_after_quiesce(void)
{
    fbegin("f2_flip_after_quiesce_dropped");
    HANDLE p = falloc(0), p1 = falloc(1);
    M.irql = PASSIVE_LEVEL;
    NTSTATUS q = AgxwQuiesceDisplayFlip(A);
    NTSTATUS s1 = flip(p, faddr(0), 0x04u);
    NTSTATUS s2 = mpo3(p1, faddr(1), 0x91u, TRUE, 0u);
    NTSTATUS s3 = mpo3(NULL, 0, 0x92u, FALSE, 0u);
    FCHECK(q == STATUS_SUCCESS && s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && s3 == STATUS_SUCCESS,
           "after the quiesce (publication closed, poisoned STOP) a legacy flip, an MPO3 flip and an MPO3 plane-off "
           "each return success (statuses %08x %08x %08x)", (unsigned)s1, (unsigned)s2, (unsigned)s3);
    FCHECK(busy_slots() == 0u && refs_total() == 0 && gate_count() == 0 &&
           (A->DisplayFlipPublicationGate & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0 && M.service_requests == 0u,
           "each is dropped: no slot, no reference kept, the closed gate's count still 0, no service request");
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_PUBLICATION_CLOSED &&
           A->DisplaySetAddressRejectedCount == 0,
           "the trace names the case (PUBLICATION_CLOSED) with status SUCCESS; nothing is counted rejected "
           "(status %08x reason %ld rejected %ld)", (unsigned)A->SetAddressTrace.SetAddressStatus,
           (long)A->SetAddressTrace.SetAddressRejectReason, (long)A->DisplaySetAddressRejectedCount);
    A->DisplayStarted = FALSE; /* the end of the stop (AppleAgxWddm.c) */
    M.stopped = 1;
    NTSTATUS s4 = flip(p, faddr(0), 0x04u);
    FCHECK(s4 == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "after the stop (DisplayStarted clear) a flip returns success and is dropped (status %08x)", (unsigned)s4);
    vblanks(3);
    FCHECK(M.notifies == 0u && M.notify_after_stop == 0u,
           "no completion is reported after the stop: vsync is off, and a stopped adapter has no following "
           "vertical sync to report it in (%u notifications)", M.notifies);
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A); /* RemoveDevice */
    read_record();
    FCHECK(rec_ok && rec[R_CLOSED] == 3u && rec[R_STOPPED] == 1u && rec[R_PLANE_OFF] == 1u && rec[R_REPORTED] == 0u &&
           rec[R_LAST_REASON] == AGXW_SET_ADDRESS_DISPLAY_STOPPED,
           "RemoveDevice writes AgxwFlipDropsV1 with every drop: publication closed 3 (legacy, MPO3, plane-off), "
           "display stopped 1, plane-off 1, none reported (record %s, closed %u stopped %u)",
           rec_ok ? "present" : "absent", rec[R_CLOSED], rec[R_STOPPED]);
    FCHECK(rec_ok && M.reg_flushes >= 1u && M.violations == 0u,
           "the record is flushed, at PASSIVE; nothing touched the registry at DIRQL (violations %u)", M.violations);
}

static void case_poisoned(const struct poison_setter *s)
{
    fbegin(s->name);
    A->DisplayFlipDisplayedAddress = faddr(0); /* a flip completed before the poison */
    A->DisplayFlipDisplayedAddressValid = 1;
    LONG reason_before = A->DisplayFlipPoisonReason;
    poison(s);
    NTSTATUS st = flip(falloc(1), faddr(1), 0x04u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0 && gate_count() == 0 && M.service_requests == 0u,
           "poisoned: the flip returns success and is dropped (no slot, no reference, the gate balanced; status %08x)",
           (unsigned)st);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_POISONED && A->DisplaySetAddressRejectedCount == 0,
           "the trace names the case (POISONED) with status SUCCESS; nothing counted rejected");
    vblank();
    FCHECK(reports(REPORT_LEGACY, faddr(1)) == 1u && M.report_n == 1u,
           "the next vblank reports the dropped flip's address once (CRTC_VSYNC, the cookie dxgkrnl retires it by), "
           "though the adapter is poisoned (%u reports)", M.report_n);
    unsigned n = M.notifies;
    vblanks(3);
    FCHECK(M.notifies == n, "with nothing left to retire the poisoned adapter reports no further vblank, as before");
    NTSTATUS q = stop();
    LONG want_reason = s->reason >= 0 ? s->reason : reason_before;
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_LAST_POISON_REASON] == (uint32_t)want_reason &&
           rec[R_LAST_POISON_STATUS] == (uint32_t)s->last && rec[R_LATCHED] == 1u &&
           rec[R_PUBLISHED] == 1u && rec[R_REPORTED] == 1u,
           "the stop writes AgxwFlipDropsV1: poisoned 1, the setter's reason %ld and last flip status %08x, latched, "
           "published and reported 1 (record %s, poisoned %u reason %u status %08x)", (long)want_reason,
           (unsigned)s->last, rec_ok ? "present" : "absent", rec[R_POISONED], rec[R_LAST_POISON_REASON],
           rec[R_LAST_POISON_STATUS]);
}

static void case_poisoned_stuck(void)
{
    fbegin("f4_poisoned_older_flips_stuck");
    NTSTATUS a0 = flip(falloc(0), faddr(0), 0x04u), a1 = flip(falloc(1), faddr(1), 0x04u);
    poison(&setters[1]);
    A->DisplayPendingPresent.InUse = 1; /* a present DCP has not completed yet */
    NTSTATUS st = flip(falloc(2), faddr(2), 0x04u);
    vblanks(3);
    FCHECK(a0 == STATUS_SUCCESS && a1 == STATUS_SUCCESS && st == STATUS_SUCCESS && FA[2].refs == 0 && M.notifies == 0u,
           "two flips queued, then poisoned, a present pending: the third flip returns success, holds nothing, and "
           "no vblank reports anything while DCP may still complete the older present (%u notifications)", M.notifies);
    A->DisplayPendingPresent.InUse = 0;
    vblank();
    FCHECK(reports(REPORT_LEGACY, faddr(2)) == 1u,
           "once nothing older can still complete (the poisoned worker never consumes the two queued flips), the "
           "next vblank reports the drop's address; dxgkrnl's retirement is cumulative, so the two go with it");
    FCHECK(busy_slots() == 2u && FA[0].refs == 1 && FA[1].refs == 1,
           "the two queued flips keep their slots and references until the stop");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0 && rec_ok && rec[R_POISONED] == 1u &&
           rec[R_REPORTED] == 1u, "the stop releases them; the record holds the drop, reported");
}

static void case_no_slot(void)
{
    fbegin("f5_no_free_slot");
    NTSTATUS a = STATUS_SUCCESS;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        if (flip(falloc(k), faddr(k), 0x04u) != STATUS_SUCCESS) a = STATUS_UNSUCCESSFUL;
    NTSTATUS st = flip(falloc(8), faddr(8), 0x04u);
    int unchanged = 1;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        unchanged &= A->DisplayFlipSlots[k].PrimaryAddress.QuadPart == faddr(k) &&
                     A->DisplayFlipSlots[k].Generation == k + 1u && A->DisplayFlipSlots[k].Ready == AGXW_DISPLAY_FLIP_READY;
    FCHECK(a == STATUS_SUCCESS && st == STATUS_SUCCESS && busy_slots() == 8u && FA[8].refs == 0 && unchanged &&
           gate_count() == 0, "every slot busy: the ninth flip returns success, is dropped, holds nothing, and the "
           "eight queued flips are untouched (status %08x)", (unsigned)st);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_NO_SLOT,
           "the trace names the case (NO_SLOT) with status SUCCESS");
    vblanks(3);
    FCHECK(reports(REPORT_LEGACY, faddr(8)) == 0u,
           "while older flips are queued the drop's address is not reported (it would retire them early, and the "
           "cookie would go back when they complete)");
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++) {
        complete_slot(k);
        vblank();
    }
    vblank();
    /* The drop may be published in the vblank that finds the queue empty, so
     * the eighth flip's own address may never be reported alone: dxgkrnl's
     * retirement by the newest address covers it. What must hold: not before
     * the queue drained, and nothing older after it. */
    int seventh = first_report(REPORT_LEGACY, faddr(6)), drop = first_report(REPORT_LEGACY, faddr(8)), older_after = 0;
    for (unsigned i = drop < 0 ? M.report_n : (unsigned)drop; i < M.report_n; i++)
        if (M.report[i].type != REPORT_LEGACY || M.report[i].value != faddr(8)) older_after = 1;
    FCHECK(drop >= 0 && seventh >= 0 && seventh < drop && !older_after,
           "the queue drains in order, then the drop's address is reported, after the queued flips' and never "
           "followed by an older one (first at report %d; the seventh flip's at %d)", drop, seventh);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && refs_total() == 0 && rec_ok && rec[R_NO_SLOT] == 1u && rec[R_PUBLISHED] == 1u &&
           rec[R_REPORTED] == 1u, "the record holds the drop under no slot, published and reported");
}

static void case_superseded(void)
{
    fbegin("f6_newer_flip_supersedes_the_drop");
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    NTSTATUS d = flip(falloc(8), faddr(8), 0x04u);
    complete_slot(0);
    vblank();
    NTSTATUS n = flip(falloc(9), faddr(9), 0x04u);
    FCHECK(d == STATUS_SUCCESS && n == STATUS_SUCCESS && busy_slots() == 8u,
           "a drop, then a newer flip accepted into the freed slot (statuses %08x %08x)", (unsigned)d, (unsigned)n);
    for (unsigned k = 1; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++) {
        complete_slot(k);
        vblank();
    }
    complete_slot(0); /* the newer flip, last in */
    vblanks(3);
    FCHECK(reports(REPORT_LEGACY, faddr(8)) == 0u && M.report[M.report_n - 1].value == faddr(9),
           "the newer flip supersedes the drop: its completion retires it, and the drop's older address is never "
           "reported after it");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_NO_SLOT] == 1u && rec[R_SUPERSEDED] == 1u && rec[R_PUBLISHED] == 0u,
           "the record counts the drop and its supersession, nothing published");
}

static void case_null_allocation(void)
{
    fbegin("f7_null_allocation");
    A->DisplayFlipDisplayedAddress = faddr(0); /* a real cookie, latched earlier */
    A->DisplayFlipDisplayedAddressValid = 1;
    NTSTATUS s1 = flip(NULL, 0, 0x01u);            /* ModeChange, primary 0: the 0.1.776 shape */
    NTSTATUS s2 = flip(NULL, faddr(2), 0x04u);
    FCHECK(s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && busy_slots() == 0u && M.service_requests == 0u &&
           A->DisplayResyncAllocation == NULL && A->DisplayResyncAddress == 0,
           "hAllocation NULL (DXGKARG_SETVIDPNSOURCEADDRESS: \"If non-NULL, a handle ...\"): success, nothing to "
           "reprogram, nothing queued or captured (statuses %08x %08x)", (unsigned)s1, (unsigned)s2);
    FCHECK(A->SetAddressTrace.SetAddressStatus == STATUS_SUCCESS &&
           A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_NULL_ALLOCATION &&
           A->DisplaySetAddressRejectedCount == 0, "the trace names the case (NULL_ALLOCATION) with status SUCCESS");
    NTSTATUS s3 = flip(NULL, 0, 0x01u | 0x08u);   /* a stereo bit: outside the mask */
    FCHECK(s3 == STATUS_INVALID_PARAMETER && A->SetAddressTrace.SetAddressRejectReason == AGXW_SET_ADDRESS_FLAGS,
           "a NULL allocation with a flag outside the mask is still refused, for the flag (status %08x)", (unsigned)s3);
    vblanks(3);
    FCHECK(only_legacy(faddr(0)),
           "nothing is latched: every vblank keeps reporting the last real cookie, never 0 and never the NULL "
           "call's address");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_NULL_ALLOCATION] == 2u && rec[R_LATCHED] == 0u,
           "the record counts the two NULL calls (not the refused one), nothing latched");
}

static void case_refusals_kept(void)
{
    fbegin("f8_refusals_not_ours_kept");
    HANDLE p = falloc(0);
    DXGKARG_SETVIDPNSOURCEADDRESS args;
    NTSTATUS s[7];
    s[0] = flip(p, faddr(0), 0x08u);              /* stereo: outside the mask */
    s[1] = flip(p, faddr(0), 0x06u);              /* FlipImmediate with FlipOnNextVSync */
    flip_init(&args, p, faddr(0), 0x04u);
    args.DriverPrivateDataSize = 4;
    s[2] = flip_args(&args);                      /* driver private data */
    s[3] = flip((HANDLE)&FA[5], faddr(5), 0x04u); /* an allocation that cannot be referenced */
    flip_init(&args, p, faddr(0), 0x04u);
    args.VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID + 1u;
    s[4] = flip_args(&args);                      /* another source */
    A->DxgkInterface.DxgkCbQueueDpc = NULL;
    s[5] = flip(p, faddr(0), 0x04u);              /* no QueueDpc callback */
    A->DxgkInterface.DxgkCbQueueDpc = ModelQueueDpc;
    s[6] = mpo3(p, faddr(0), 0x60u, TRUE, 0x2u);  /* MPO3 FlipImmediate (item 6, not this item) */
    int all = 1;
    for (unsigned i = 0; i < 7u; i++) all &= s[i] == STATUS_INVALID_PARAMETER;
    FCHECK(all && busy_slots() == 0u && refs_total() == 0 && A->DisplaySetAddressRejectedCount == 6,
           "refusals that are not the driver's own state keep INVALID_PARAMETER and are counted rejected (6 through "
           "the trace): %08x %08x %08x %08x %08x %08x %08x", (unsigned)s[0], (unsigned)s[1], (unsigned)s[2],
           (unsigned)s[3], (unsigned)s[4], (unsigned)s[5], (unsigned)s[6]);
}

static void case_mpo3_poisoned(void)
{
    fbegin("f9_mpo3_poisoned_reports_present_id");
    poison(&setters[1]);
    NTSTATUS st = mpo3(falloc(0), faddr(0), 0x77u, TRUE, 0u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u && refs_total() == 0,
           "poisoned: an MPO3 flip returns success and is dropped (status %08x)", (unsigned)st);
    vblank();
    FCHECK(reports(REPORT_MPO2, 0x77) == 1u,
           "the next vblank reports PresentId 0x77 (DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2), once");
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_REPORTED] == 1u,
           "the record holds the MPO3 drop, reported");
}

static void case_plane_off(void)
{
    fbegin("f10_mpo3_plane_off_dropped");
    poison(&setters[2]);
    NTSTATUS st = mpo3(NULL, 0, 0x78u, FALSE, 0u);
    FCHECK(st == STATUS_SUCCESS && busy_slots() == 0u,
           "poisoned: an MPO3 plane-off returns success and is dropped (status %08x)", (unsigned)st);
    vblank();
    FCHECK(reports(REPORT_MPO2, 0x78) == 1u, "the next vblank reports its PresentId 0x78, once");
    A->DisplayFlipPoisoned = 0;
    for (unsigned k = 0; k < AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    NTSTATUS s2 = mpo3(NULL, 0, 0x79u, FALSE, 0u);
    FCHECK(s2 == STATUS_SUCCESS && busy_slots() == 8u,
           "every slot busy: a plane-off returns success and is dropped (status %08x)", (unsigned)s2);
    NTSTATUS q = stop();
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_NO_SLOT] == 1u && rec[R_PLANE_OFF] == 2u &&
           refs_total() == 0, "the record counts both plane-offs (poisoned 1, no slot 1, plane-off 2)");
}

static void case_evidence(void)
{
    fbegin("f11_evidence_survives_to_the_end_of_boot");
    HANDLE p = falloc(0);
    poison(&setters[0]);
    (void)flip(p, faddr(0), 0x04u);                              /* poisoned */
    A->DisplayFlipPoisoned = 0;
    A->DisplayCompletionOverflow = 0;
    (void)flip(NULL, 0, 0x01u);                                  /* NULL */
    (void)flip(p, faddr(0), 0x08u);                              /* refused: not counted */
    for (unsigned k = 1; k <= AGXW_DISPLAY_FLIP_SLOT_COUNT; k++)
        (void)flip(falloc(k), faddr(k), 0x04u);
    (void)flip(falloc(9), faddr(9), 0x04u);                      /* no slot */
    FCHECK(M.violations == 0u && M.reg_opens == 0u,
           "every DDI call ran at DIRQL and none opened the registry (opens %u, violations %u)", M.reg_opens,
           M.violations);
    LONG calls = A->SetAddressTrace.SetAddressCalls;
    LONG sum = A->DisplaySetAddressAcceptedCount + A->DisplaySetAddressRejectedCount;
    NTSTATUS q = stop();
    unsigned w1 = rec_writes;
    FCHECK(q == STATUS_SUCCESS && rec_ok && rec[R_POISONED] == 1u && rec[R_NULL_ALLOCATION] == 1u &&
           rec[R_NO_SLOT] == 1u && rec[R_CLOSED] == 0u && rec[R_STOPPED] == 0u &&
           rec[R_LAST_REASON] == AGXW_SET_ADDRESS_NO_SLOT && calls == sum + 3,
           "the stop writes the record: poisoned 1, NULL 1, no slot 1, the refusal not among them; calls %ld = "
           "accepted + rejected %ld + drops 3", (long)calls, (long)sum);
    (void)flip(p, faddr(0), 0x04u);                              /* after the stop: closed */
    (void)flip(p, faddr(0), 0x04u);
    M.irql = PASSIVE_LEVEL;
    AgxwFinalizeDisplayFlip(A);
    read_record();
    FCHECK(rec_ok && rec[R_CLOSED] == 2u && rec_writes > w1 && M.reg_flushes >= 2u && M.violations == 0u,
           "drops after the stop's write reach the record at RemoveDevice (closed %u; writes %u then %u; flushes %u)",
           rec[R_CLOSED], w1, rec_writes, M.reg_flushes);
    int pointer = 0;
    for (unsigned i = 0; i < R_WORDS; i++)
        for (unsigned k = 0; k < 16u; k++)
            if (rec[i] == (uint32_t)(uintptr_t)&FA[k] || rec[i] == (uint32_t)(uintptr_t)A) pointer = 1;
    FCHECK(rec_ok && !pointer, "no word of the record is a kernel pointer's low half (K1)");
}

static void case_epoch(void)
{
    fbegin("f12_latch_does_not_outlive_the_epoch");
    poison(&setters[1]);
    NTSTATUS st = flip(falloc(0), faddr(0), 0x04u);   /* latched, no vblank yet */
    M.irql = PASSIVE_LEVEL;
    (void)AgxwQuiesceDisplayFlip(A);
    fstart();                                        /* a new epoch: AddDevice's initialization and the start */
    vblanks(3);
    FCHECK(st == STATUS_SUCCESS && reports(REPORT_LEGACY, faddr(0)) == 0u,
           "a drop latched before a stop is not reported in the next epoch (status %08x)", (unsigned)st);
}

/* F18 and F28 together: the start clears the poison, not its reason, and the
 * 3915 setter sets none. After a stop and a warm start the reason still reads
 * STOP; a protocol-error poison then must still complete a dropped flip. The
 * stop's own poison is the one with publication closed. */
static void case_warm_restart(void)
{
    fbegin("f13_poison_after_a_warm_restart");
    M.irql = PASSIVE_LEVEL;
    NTSTATUS q = AgxwQuiesceDisplayFlip(A);          /* reason STOP */
    A->DisplayFlipPoisoned = 0;                       /* the warm start's publication */
    A->DisplayFlipLastStatus = STATUS_SUCCESS;
    A->DisplayFlipPublicationGate = 0;
    A->DisplayVsyncEnabled = 1;
    A->DisplayVsyncLegacyEnabled = 1;
    A->DisplayVsyncMpo2Enabled = 1;
    poison(&setters[3]);                              /* 3915: no reason of its own */
    NTSTATUS st = flip(falloc(1), faddr(1), 0x04u);
    vblank();
    FCHECK(q == STATUS_SUCCESS && A->DisplayFlipPoisonReason == AGXW_FLIP_POISON_STOP && st == STATUS_SUCCESS &&
           reports(REPORT_LEGACY, faddr(1)) == 1u,
           "after a stop and a warm start (the reason still STOP), a 3915 poison drops a flip whose completion is "
           "still reported (status %08x, %u reports)", (unsigned)st, reports(REPORT_LEGACY, faddr(1)));
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("INFO FLIPS drop helpers in this tree: %d\n", HARNESS_FLIP_DROP_HELPERS);
    case_ordinary();
    case_after_quiesce();
    for (unsigned i = 0; i < sizeof(setters) / sizeof(setters[0]); i++)
        case_poisoned(&setters[i]);
    case_poisoned_stuck();
    case_no_slot();
    case_superseded();
    case_null_allocation();
    case_refusals_kept();
    case_mpo3_poisoned();
    case_plane_off();
    case_evidence();
    case_epoch();
    case_warm_restart();
    printf("FLIPS END failures=%u\n", ffails);
    return 0;
}
