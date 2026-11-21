/* SPDX-License-Identifier: MIT
 *
 * The rest of the kernel, as the paging code sees it: what the functions in
 * OTHER files (Memory.c, G17Render.c, the update and flush paths of
 * Paging.c that this harness does not take) answer. Each case sets the
 * answers it needs; the defaults are a healthy, idle adapter. Included once
 * into out/gen-paging.c, before the copied paging functions.
 */

KIRQL model_irql = PASSIVE_LEVEL;
int model_lock_depth;

#define MODEL_ALLOCATIONS 8192
static struct {
    HANDLE allocation[MODEL_ALLOCATIONS];   /* allocations the kernel knows */
    BOOLEAN busy[MODEL_ALLOCATIONS];        /* owner busy: the GPU as user */
    /* the kernel's own CPU writer of an allocation's pages: active, honours
     * the revoked mark, the mark; writes it made after an unmap returned */
    BOOLEAN cpu_user[MODEL_ALLOCATIONS], cpu_honours[MODEL_ALLOCATIONS], cpu_revoked[MODEL_ALLOCATIONS];
    unsigned cpu_writes, cpu_writes_after_return;
    BOOLEAN unmap_returned;
    NTSTATUS busy_status;                   /* what "busy" answers */
    UINT pctx;                              /* the system context's class */
    HANDLE paging_process;                  /* the process of a virtual op */
    NTSTATUS update_status, drop_status, transfer_status;
    unsigned raw_table_journal, updates, drops;
    BOOLEAN g14;                            /* AgxwUsesG17Backend answers FALSE */
    unsigned g17_flush_notes, tlbi;         /* FLUSH_TLB: G17 notes, per-ASID invalidations */
    /* SetRootPageTable: what hContext resolves to, what the G17 backend was handed */
    uint32_t set_root_vm_id;
    PAGXW_DEVICE set_root_device;
    unsigned set_root_published;
    uint64_t set_root_root;
    /* what a root holds at the moment SetRoot publishes it (cases set the probe) */
    int (*publish_probe)(uint64_t root);
    int publish_zero;
    /* time (100 ns) and waits: an owner that clears after so many waits,
     * and waits made with the device lock held (must stay 0) */
    ULONGLONG time;
    unsigned delays, busy_clear_after, delay_with_lock;
    void (*on_delay)(void);                 /* a case's change while the lock is free */
    /* The display: its translation (the aperture pages its DART maps), the
     * range our unmap revoked, the removal request the flip worker services,
     * the switch's acknowledgement (after so many waits, 0 = never), our
     * display copy of the range (class B), and its reads. */
    BOOLEAN dart[262144];
    SIZE_T revoke_first, revoke_pages;
    BOOLEAN revoke_active, removal_requested, worker_never, switched, display_lost;
    LONG removal_state;
    unsigned removal_waits, ack_after, display_reads_after_return;
    BOOLEAN copy_active, copy_honours;
    BOOLEAN unmap_scanout_fails;            /* the display's UnmapScanout fails */
    unsigned pending_present_steps;         /* a pending present names the surface this long */
    unsigned released_with_pending;         /* releases made while it did (must stay 0) */
    void (*display_release)(SIZE_T first, SIZE_T pages);   /* the case's ledger release */
    /* VidMm's CPU pages and their physical addresses (MmGetPhysicalAddress) */
    struct { uintptr_t va; uint64_t pa; } cpu_page[16];
    unsigned cpu_pages;
    /* the dropped-update journal (AgxwG17RenderNoteDroppedLocked) */
    unsigned drop_journal;
    ULONG drop_where;
    ULONGLONG drop_detail;
} model;

static void model_reset(void)
{
    memset(&model, 0, sizeof(model));
    model.busy_status = STATUS_DEVICE_BUSY;
    model.pctx = AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
    model_irql = PASSIVE_LEVEL;
    model_lock_depth = 0;
}

static int model_allocation_index(HANDLE h)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++)
        if (model.allocation[i] == h && h != NULL)
            return i;
    return -1;
}

static void model_add_allocation(HANDLE h)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++)
        if (model.allocation[i] == NULL) { model.allocation[i] = h; return; }
}

static void model_set_busy(HANDLE h, BOOLEAN busy)
{
    int i = model_allocation_index(h);
    if (i >= 0) model.busy[i] = busy;
}

NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    return i >= 0 && (model.busy[i] || model.cpu_user[i]) ? model.busy_status : STATUS_SUCCESS;
}
/* Memory.c's ruling-2 split (stand-ins): the kernel CPU users of a standard
 * primary's pages, and the mark that makes them drop out. */
BOOLEAN AgxwStandardBackingCpuUserLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    return i >= 0 && model.cpu_user[i];
}
VOID AgxwStandardBackingRevokeCpuUsersLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    if (i >= 0) model.cpu_revoked[i] = TRUE;
}
VOID AgxwStandardBackingClearRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    if (i >= 0) model.cpu_revoked[i] = FALSE;
}
/* One step of every active CPU writer, run while the device lock is free. */
static void model_cpu_writer_step(void)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++) {
        if (!model.cpu_user[i]) continue;
        if (model.cpu_revoked[i] && model.cpu_honours[i]) {
            model.cpu_user[i] = FALSE;              /* drops out at its next row */
            continue;
        }
        model.cpu_writes++;
        if (model.unmap_returned) model.cpu_writes_after_return++;
    }
}

BOOLEAN AgxwGetAllocationPagingPlan(PAGXW_ADAPTER Adapter, HANDLE Handle,
                                    struct agxw_allocation_plan *Plan)
{
    (void)Adapter;
    if (Plan != NULL) memset(Plan, 0, sizeof(*Plan));
    return model_allocation_index(Handle) >= 0;
}

BOOLEAN AgxwUsesG17Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return !model.g14; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
VOID AgxwVaDiagFlushIfDirty(PAGXW_ADAPTER Adapter, ULONG Kind) { (void)Adapter; (void)Kind; }
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, uint64_t Physical)
{ (void)Adapter; (void)Where; (void)Physical; model.raw_table_journal++; }
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter) { (void)Adapter; return STATUS_SUCCESS; }
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter) { (void)Adapter; }
NTSTATUS AgxwMemoryPagingTransferLocked(PAGXW_ADAPTER Adapter, DXGKARG_BUILDPAGINGBUFFER *Args)
{ (void)Adapter; (void)Args; return model.transfer_status; }
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint32_t VmId,
                                               const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *T)
{ (void)Adapter; (void)Process; (void)VmId; (void)T; return model.transfer_status; }
NTSTATUS AgxwMemoryPagingFillVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                           const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *F)
{ (void)Adapter; (void)Process; (void)F; return model.transfer_status; }

/* Paging.c functions this harness does not take (the UPDATE path,
 * the evidence writer, the system-context lookups): same signatures. */
static NTSTATUS AgxwUpdatePageTable(PAGXW_ADAPTER Adapter, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{ (void)Adapter; (void)Update; model.updates++; return model.update_status; }
static NTSTATUS AgxwUpdatePageTableDropLocked(PAGXW_ADAPTER Adapter,
                                              const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
                                              NTSTATUS InternalStatus)
{ (void)Adapter; (void)Update; (void)InternalStatus; model.drops++; return model.drop_status; }
static VOID AgxwCaptureUpdate(PAGXW_ADAPTER Adapter, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
                              BOOLEAN Refused)
{ (void)Adapter; (void)Update; (void)Refused; }
static VOID AgxwPagingPersistEvidence(PAGXW_ADAPTER Adapter) { (void)Adapter; }
UINT AgxwPagingClassifySystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.pctx; }
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return NULL; }
static HANDLE AgxwPagingProcessFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.paging_process; }

/* What SetRootPageTable and FLUSH_TLB reach in other files (Context.c,
 * G17Render.c, Uat.c), and the two G17 journal encoders (core/agxw_g17_boot.c,
 * the same bit layout, not linked: that core needs the whole G17 graph). */
BOOLEAN AgxwResolveSetRootContextLocked(HANDLE hContext, PAGXW_ADAPTER Adapter, uint32_t *VmId,
                                        UINT *ContextKind, PAGXW_DEVICE *Device, UINT *Detail)
{
    (void)hContext; (void)Adapter;
    *VmId = model.set_root_vm_id;
    *ContextKind = AGXW_SET_ROOT_CONTEXT_USER;
    *Device = model.set_root_device;
    *Detail = AGXW_SET_ROOT_DETAIL_NONE;
    return model.set_root_vm_id != 0u;
}
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root)
{
    (void)Adapter; (void)VmId;
    model.set_root_published++;
    model.set_root_root = Root;
    model.publish_zero = model.publish_probe ? model.publish_probe(Root) : -1;
    return STATUS_SUCCESS;
}
static void model_add_cpu_page(void *va, uint64_t pa)
{
    if (model.cpu_pages < 16u) {
        model.cpu_page[model.cpu_pages].va = (uintptr_t)va;
        model.cpu_page[model.cpu_pages++].pa = pa;
    }
}
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID BaseAddress)
{
    PHYSICAL_ADDRESS r;
    r.QuadPart = 0;
    for (unsigned i = 0; i < model.cpu_pages; i++)
        if ((uintptr_t)BaseAddress >= model.cpu_page[i].va && (uintptr_t)BaseAddress < model.cpu_page[i].va + 16384u)
            r.QuadPart = (LONGLONG)(model.cpu_page[i].pa + ((uintptr_t)BaseAddress - model.cpu_page[i].va));
    return r;
}
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter) { (void)Adapter; model.g17_flush_notes++; }
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where, LONG Status,
                                    ULONGLONG Detail, LONG AdapterCount)
{ (void)Adapter; (void)Process; (void)Status; (void)AdapterCount; model.drop_journal++; model.drop_where = Where; model.drop_detail = Detail; }
NTSTATUS AgxwConfigureUserUatVmLocked(PAGXW_ADAPTER Adapter, uint32_t VmId)
{ (void)Adapter; (void)VmId; return STATUS_SUCCESS; }
static void model_display_step(void);
ULONGLONG KeQueryInterruptTime(void) { return model.time; }
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval)
{
    (void)WaitMode; (void)Alertable;
    if (model_lock_depth != 0) model.delay_with_lock++;
    model.time += (ULONGLONG)(Interval->QuadPart < 0 ? -Interval->QuadPart : 0);
    model.delays++;
    if (model.busy_clear_after != 0u && model.delays >= model.busy_clear_after)
        memset(model.busy, 0, sizeof(model.busy));          /* the owner clears, the lock free */
    model_cpu_writer_step();
    model_display_step();
    if (model.on_delay != NULL)
        model.on_delay();
    return STATUS_SUCCESS;
}
/* The display (AppleAgxWddmDisplay.c stand-ins). */
VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER Adapter, SIZE_T FirstPage, SIZE_T Pages)
{ (void)Adapter; model.revoke_first = FirstPage; model.revoke_pages = Pages; model.revoke_active = TRUE; }
VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER Adapter)
{ (void)Adapter; model.removal_requested = TRUE; model.removal_state = 0; model.removal_waits = 0; }
LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER Adapter) { (void)Adapter; return model.removal_state; }
VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; model.revoke_active = FALSE; }
static BOOLEAN model_dart_names(SIZE_T first, SIZE_T pages)
{
    for (SIZE_T p = first; p < first + pages && p < 262144u; p++)
        if (model.dart[p]) return TRUE;
    return FALSE;
}
/* One step of the display, the lock free: our copy reads the range unless it
 * has dropped out at the mark; scan-out reads whatever the DART names; the
 * flip worker services a removal (waits up to one frame, 42 steps, for the
 * switch, then removes the translation whether or not it came). */
static void model_display_step(void)
{
    if (model.copy_active) {
        if (model.revoke_active && model.copy_honours)
            model.copy_active = FALSE;
        else if (model.unmap_returned)
            model.display_reads_after_return++;
    }
    if (model.unmap_returned && model.revoke_pages != 0u && model_dart_names(model.revoke_first, model.revoke_pages))
        model.display_reads_after_return++;
    if (!model.removal_requested || model.worker_never)
        return;
    model.removal_waits++;
    if (model.ack_after != 0u && model.removal_waits >= model.ack_after)
        model.switched = TRUE;
    if (!model.switched && model.removal_waits < 42u)
        return;
    if (model.pending_present_steps != 0u) {
        model.pending_present_steps--;              /* left for a later pass */
        return;
    }
    if (model.unmap_scanout_fails) {
        model.removal_state = 3;                    /* not confirmed: nothing released */
        model.removal_requested = FALSE;
        return;
    }
    for (SIZE_T p = model.revoke_first; p < model.revoke_first + model.revoke_pages && p < 262144u; p++)
        model.dart[p] = FALSE;
    if (model.display_release != NULL)
        model.display_release(model.revoke_first, model.revoke_pages);
    model.display_lost = !model.switched;
    model.removal_state = model.switched ? 1 : 2;
    model.removal_requested = FALSE;
}
static uint64_t model_saturate(uint64_t v, unsigned bits)
{ uint64_t m = (UINT64_C(1) << bits) - 1u; return v > m ? m : v; }
uint32_t agxw_g17_ddi_drop_where(uint32_t operation, uint32_t level, uint32_t flags, uint32_t detail,
                                 uint32_t process_count)
{
    return (uint32_t)(model_saturate(operation, 8) | (model_saturate(level, 2) << 8) |
                      ((uint64_t)(flags & 0xfu) << 10) | (model_saturate(detail, 8) << 14) |
                      (model_saturate(process_count, 10) << 22));
}
uint64_t agxw_g17_ddi_drop_detail(uint64_t va, uint32_t count, uint64_t driver_protection, int has_allocation,
                                  int hardware_skipped, int single_page)
{
    return (va & UINT64_C(0x3ffffffffff)) | (model_saturate(count, 14) << 42) |
           ((driver_protection & 0xfu) << 56) | ((uint64_t)(has_allocation != 0) << 60) |
           ((uint64_t)(hardware_skipped != 0) << 61) | ((uint64_t)(single_page != 0) << 62);
}
static void model_tlbi_asid(void *Context, uint32_t Asid) { (void)Context; (void)Asid; model.tlbi++; }
