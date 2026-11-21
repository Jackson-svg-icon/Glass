/* SPDX-License-Identifier: MIT
 *
 * The fence program's stand-in for dxgkrnl and for the rest of the driver
 * (FAILURE-MODES-178-fence.md). What it models:
 *
 * - dxgkrnl's scheduler. DxgkCbSynchronizeExecution runs the routine at
 *   MODEL_DIRQL. DxgkCbNotifyInterrupt is accepted only there. A DMA_COMPLETED
 *   or DMA_PAGE_FAULTED is accepted only for a fence a submit DDI accepted
 *   and newer than the last one reported; anything else is the 0x119 the
 *   real scheduler raises (F4, F5). A DMA_PREEMPTED's LastCompletedFenceId is
 *   kept (F17).
 * - Where LastCompletedFence may change. Its value at every entry into
 *   DxgkCbSynchronizeExecution must equal its value at the previous exit, so
 *   any write outside the boundary is seen (F8); it must never go backwards.
 * - The GPU. A virtual submit the inner path accepts is in flight until the
 *   case completes it through the real AgxwCompletionNotifySchedulerEx (as the
 *   G17 ring does).
 * - The legacy FIFO. DxgkDdiSubmitCommand's paging fence is queued there and
 *   delivered by the real AgxwLegacyNotificationTry, held behind an older GPU
 *   fence as AgxwG17RenderHoldsFence holds it.
 * - The DDI journal: every entry, with the IRQL it was written at (F9).
 * - The try-lock. fm.sync_busy makes ExTryToAcquireFastMutex fail (F10).
 */
KIRQL model_irql = PASSIVE_LEVEL;

#define FM_FENCES 256u
#define FM_JOURNAL 128u
enum fm_kind { FM_NONE = 0, FM_GPU = 1, FM_CPU = 2, FM_HELD = 3, FM_REFUSED = 4 };
enum fm_outcome { FM_ACCEPT = 0, FM_REFUSE = 1, FM_OTHER = 2 };
static struct {
    /* Every fence a submit DDI saw, and what became of it. */
    struct { UINT fence; enum fm_kind kind; BOOLEAN done; } f[FM_FENCES];
    unsigned nf;
    enum fm_outcome outcome;           /* what the inner path answers the next virtual submit */
    BOOLEAN gate_closed, preempt_closed, held_alloc_fail, held_enqueue_fail, sync_busy, tdr_closed;
    /* The legacy FIFO. */
    uint64_t fifo[64];
    unsigned fifo_head, fifo_count;
    /* dxgkrnl. */
    UINT os_last;                      /* the newest fence reported completed or faulted */
    BOOLEAN os_reported_any;
    UINT reports[64];
    unsigned nreports;
    UINT preempt_lcf;
    BOOLEAN preempted;
    unsigned bad_reports;              /* 0x119: a report of a fence not accepted, refused, or not newer */
    char bad_what[160];
    /* The boundary. */
    LONG lcf_exit;
    unsigned outside_writes, backwards, dirql_violations, syncs;
    char violation[160];
    /* The deferred timer and the journal. */
    unsigned armed;
    struct { USHORT ddi, reason; LONG status; ULONG where; ULONGLONG detail; } j[FM_JOURNAL];
    unsigned nj;
    LONG64 qpc;
} fm;

static unsigned fm_find(UINT fence)
{
    for (unsigned i = 0; i < fm.nf; i++)
        if (fm.f[i].fence == fence)
            return i;
    return FM_FENCES;
}
static void fm_note(UINT fence, enum fm_kind kind)
{
    unsigned i = fm_find(fence);

    if (i == FM_FENCES && fm.nf < FM_FENCES) {
        i = fm.nf++;
        fm.f[i].fence = fence;
    }
    if (i != FM_FENCES) {
        fm.f[i].kind = kind;
        fm.f[i].done = FALSE;
    }
}
static BOOLEAN fm_newer(UINT a, UINT b) { return (LONG)(a - b) > 0; }

/* ---- the kernel ---- */
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *OldIrql)
{
    (void)Lock;
    if (model_irql > DISPATCH_LEVEL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "a spin lock taken at IRQL %u", model_irql);
    }
    *OldIrql = model_irql;
    model_irql = DISPATCH_LEVEL;
}
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL OldIrql) { (void)Lock; model_irql = OldIrql; }
BOOLEAN ExTryToAcquireFastMutex(FAST_MUTEX *Mutex)
{
    if (fm.sync_busy || Mutex->Owned)
        return FALSE;
    Mutex->Owned = 1;
    return TRUE;
}
VOID ExReleaseFastMutex(FAST_MUTEX *Mutex) { Mutex->Owned = 0; }
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Frequency)
{
    LARGE_INTEGER v;

    (void)Frequency;
    v.QuadPart = ++fm.qpc;
    return v;
}

/* ---- dxgkrnl ---- */
static NTSTATUS fm_synchronize(HANDLE DeviceHandle, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context,
                               ULONG MessageNumber, PBOOLEAN ReturnValue);
static VOID fm_notify(HANDLE DeviceHandle, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data);
static AGXW_ADAPTER *fm_adapter;

static NTSTATUS fm_synchronize(HANDLE DeviceHandle, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context,
                               ULONG MessageNumber, PBOOLEAN ReturnValue)
{
    KIRQL old = model_irql;
    LONG entry = fm_adapter->LastCompletedFence;

    (void)DeviceHandle;
    (void)MessageNumber;
    fm.syncs++;
    if (entry != fm.lcf_exit) {
        fm.outside_writes++;
        snprintf(fm.violation, sizeof(fm.violation),
                 "LastCompletedFence %u written outside the boundary (it was %u at the last exit)",
                 (UINT)entry, (UINT)fm.lcf_exit);
    }
    model_irql = MODEL_DIRQL;
    *ReturnValue = Routine(Context);
    model_irql = old;
    if (fm_newer((UINT)fm.lcf_exit, (UINT)fm_adapter->LastCompletedFence)) {
        fm.backwards++;
        snprintf(fm.violation, sizeof(fm.violation), "LastCompletedFence went back from %u to %u",
                 (UINT)fm.lcf_exit, (UINT)fm_adapter->LastCompletedFence);
    }
    fm.lcf_exit = fm_adapter->LastCompletedFence;
    return STATUS_SUCCESS;
}

static void fm_report(UINT fence, const char *what)
{
    unsigned i = fm_find(fence);

    if (i == FM_FENCES || fm.f[i].kind == FM_REFUSED || fm.f[i].kind == FM_NONE ||
        (fm.os_reported_any && !fm_newer(fence, fm.os_last))) {
        fm.bad_reports++;
        snprintf(fm.bad_what, sizeof(fm.bad_what), "%s for fence %u (%s; last reported %u)", what, fence,
                 i == FM_FENCES ? "never submitted" : fm.f[i].kind == FM_REFUSED ? "refused" : "not newer",
                 fm.os_last);
        return;
    }
    fm.f[i].done = TRUE;
    fm.os_last = fence;
    fm.os_reported_any = TRUE;
    if (fm.nreports < 64u)
        fm.reports[fm.nreports++] = fence;
}

static VOID fm_notify(HANDLE DeviceHandle, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data)
{
    (void)DeviceHandle;
    if (model_irql != MODEL_DIRQL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "DxgkCbNotifyInterrupt called at IRQL %u", model_irql);
    }
    switch (Data->InterruptType) {
    case DXGK_INTERRUPT_DMA_COMPLETED:
        fm_report(Data->DmaCompleted.SubmissionFenceId, "DMA_COMPLETED");
        break;
    case DXGK_INTERRUPT_DMA_PAGE_FAULTED:
        fm_report(Data->DmaPageFaulted.FaultedFenceId, "DMA_PAGE_FAULTED");
        break;
    case DXGK_INTERRUPT_DMA_PREEMPTED:
        fm.preempt_lcf = Data->DmaPreempted.LastCompletedFenceId;
        fm.preempted = TRUE;
        break;
    default:
        fm.bad_reports++;
        snprintf(fm.bad_what, sizeof(fm.bad_what), "interrupt type %d", (int)Data->InterruptType);
        break;
    }
}

/* ---- the rest of the driver ---- */
BOOLEAN AgxwUsesG17Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return TRUE; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwTdrSubmitAdmissionOpen(PAGXW_ADAPTER Adapter) { (void)Adapter; return !fm.tdr_closed; }
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    for (unsigned i = 0; i < fm.nf; i++)
        if ((fm.f[i].kind == FM_GPU || fm.f[i].kind == FM_HELD) && !fm.f[i].done)
            return TRUE;
    return FALSE;
}
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where,
                          ULONGLONG Detail)
{
    (void)Adapter;
    if (model_irql > DISPATCH_LEVEL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "the DDI journal written at IRQL %u", model_irql);
    }
    if (fm.nj < FM_JOURNAL) {
        fm.j[fm.nj].ddi = Ddi;
        fm.j[fm.nj].reason = Reason;
        fm.j[fm.nj].status = Status;
        fm.j[fm.nj].where = Where;
        fm.j[fm.nj].detail = Detail;
        fm.nj++;
    }
}
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence)
{
    (void)Adapter;
    (void)Flags;
    (void)Fence;
}
BOOLEAN AgxwSubmitDrainGateAcquire(PAGXW_ADAPTER Adapter) { (void)Adapter; return !fm.gate_closed; }
VOID AgxwSubmitDrainGateRelease(PAGXW_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(PAGXW_ADAPTER Adapter, ULONG *Epoch)
{
    (void)Adapter;
    *Epoch = 1u;
    return !fm.preempt_closed;
}
VOID AgxwSubmitPreemptAdmissionRelease(PAGXW_ADAPTER Adapter) { (void)Adapter; }
static VOID AgxwSubmitPreemptAdmissionReleaseNoWake(PAGXW_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(PAGXW_ADAPTER Adapter) { (void)Adapter; return fm.preempt_closed; }

/* Submit.c's preempt-held record (its own private type). */
typedef struct _AGXW_PREEMPT_HELD_SUBMIT {
    LIST_ENTRY AdapterLink;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    ULONG AdmissionEpoch;
} AGXW_PREEMPT_HELD_SUBMIT, *PAGXW_PREEMPT_HELD_SUBMIT;
static AGXW_PREEMPT_HELD_SUBMIT fm_held;
static PAGXW_PREEMPT_HELD_SUBMIT AgxwSubmitPreemptHeldAllocate(PAGXW_ADAPTER Adapter,
                                                               const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
                                                               ULONG AdmissionEpoch)
{
    (void)Adapter;
    if (fm.held_alloc_fail)
        return NULL;
    fm_held.Submit = *Submit;
    fm_held.AdmissionEpoch = AdmissionEpoch;
    return &fm_held;
}
static BOOLEAN AgxwSubmitPreemptHeldEnqueue(PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    (void)Adapter;
    if (fm.held_enqueue_fail)
        return FALSE;
    fm_note(Record->Submit.SubmissionFenceId, FM_HELD);
    return TRUE;
}
static VOID AgxwSubmitPreemptHeldFree(PAGXW_PREEMPT_HELD_SUBMIT Record) { (void)Record; }

/* The inner path: accepted work is in flight on the GPU; a refusal is the
 * no-producer refusal (STATUS_INVALID_PARAMETER); FM_OTHER is an internal
 * status that is not the DDI's (F16). */
static NTSTATUS AgxwSubmitCommandVirtualAdmitted(PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
                                                 ULONG AdmissionEpoch)
{
    (void)Adapter;
    (void)AdmissionEpoch;
    if (fm.outcome == FM_REFUSE)
        return STATUS_INVALID_PARAMETER;
    if (fm.outcome == FM_OTHER)
        return STATUS_NOT_SUPPORTED;
    fm_note(Submit->SubmissionFenceId, FM_GPU);
    return STATUS_SUCCESS;
}

/* DxgkDdiSubmitCommand's helpers. */
static BOOLEAN AgxwCddLegacySubmitValid(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMAND *Submit)
{
    (void)Adapter;
    (void)Submit;
    return TRUE;
}
static BOOLEAN fm_enqueue(PAGXW_ADAPTER Adapter, UINT Fence, BOOLEAN Fault, BOOLEAN Paging)
{
    if (fm.fifo_count >= 64u)
        return FALSE;
    fm.fifo[(fm.fifo_head + fm.fifo_count) % 64u] = agxw_scheduler_notification_pack(Fence, Fault, Paging);
    fm.fifo_count++;
    Adapter->LegacySchedulerCount = fm.fifo_count;
    fm_note(Fence, FM_CPU);
    return TRUE;
}
BOOLEAN AgxwCompletionEnqueueImmediateFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    return fm_enqueue(Adapter, SubmissionFenceId, Fault, FALSE);
}
BOOLEAN AgxwCompletionEnqueuePagingFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    return fm_enqueue(Adapter, SubmissionFenceId, Fault, TRUE);
}
NTSTATUS AgxwCompletionDrainApplicationRing(PAGXW_ADAPTER Adapter) { (void)Adapter; return STATUS_SUCCESS; }

/* Completion.c's deferred timer: counted; a case runs the worker's pass itself. */
static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    fm.armed++;
    return TRUE;
}

/* Copied from Completion.c by run.py; declared here for the FIFO drain. */
static NTSTATUS AgxwLegacyNotificationTry(PAGXW_ADAPTER Adapter, uint64_t Packed);

/* AgxwCompletionRetryLegacyNotification: the FIFO in order, through the real
 * AgxwLegacyNotificationTry, a CPU-completed fence held behind an older GPU
 * fence still in flight (AgxwG17RenderHoldsFence). */
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter)
{
    while (fm.fifo_count != 0u) {
        uint64_t packed = fm.fifo[fm.fifo_head];
        UINT fence = (UINT)(uint32_t)packed;
        BOOLEAN held = FALSE;

        for (unsigned i = 0; i < fm.nf; i++)
            if ((fm.f[i].kind == FM_GPU || fm.f[i].kind == FM_HELD) && !fm.f[i].done &&
                fm_newer(fence, fm.f[i].fence))
                held = TRUE;
        if (held || !NT_SUCCESS(AgxwLegacyNotificationTry(Adapter, packed)))
            break;
        fm.fifo_head = (fm.fifo_head + 1u) % 64u;
        fm.fifo_count--;
        Adapter->LegacySchedulerCount = fm.fifo_count;
    }
    return fm.fifo_count != 0u;
}
