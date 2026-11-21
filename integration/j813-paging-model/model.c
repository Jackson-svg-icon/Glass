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
    BOOLEAN busy[MODEL_ALLOCATIONS];        /* owner busy (GPU/CPU/display work) */
    NTSTATUS busy_status;                   /* what "busy" answers */
    UINT pctx;                              /* the system context's class */
    HANDLE paging_process;                  /* the process of a virtual op */
    NTSTATUS update_status, drop_status, flush_status, transfer_status;
    unsigned raw_table_journal, flushes, updates, drops;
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
    return i >= 0 && model.busy[i] ? model.busy_status : STATUS_SUCCESS;
}

BOOLEAN AgxwGetAllocationPagingPlan(PAGXW_ADAPTER Adapter, HANDLE Handle,
                                    struct agxw_allocation_plan *Plan)
{
    (void)Adapter;
    if (Plan != NULL) memset(Plan, 0, sizeof(*Plan));
    return model_allocation_index(Handle) >= 0;
}

BOOLEAN AgxwUsesG17Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return TRUE; }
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

/* Paging.c functions this harness does not take (the UPDATE and FLUSH paths,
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
static NTSTATUS AgxwFlushTlb(PAGXW_ADAPTER Adapter, const DXGK_BUILDPAGINGBUFFER_FLUSHTLB *Flush)
{ (void)Adapter; (void)Flush; model.flushes++; return model.flush_status; }
static VOID AgxwPagingPersistEvidence(PAGXW_ADAPTER Adapter) { (void)Adapter; }
UINT AgxwPagingClassifySystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.pctx; }
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return NULL; }
static HANDLE AgxwPagingProcessFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.paging_process; }
