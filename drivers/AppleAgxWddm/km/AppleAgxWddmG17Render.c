/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 render-only adapter (AGXW_START_MODE_G17_RENDER, checkpoint 2b/2c):
 * the glue between dxgkrnl's GpuMmu paths and the WDK-free G17 cores.
 *
 *   CreateDevice    -> AgxwG17rVmCreate: a TTBAT slot 5..62 for the VM, never
 *                      one a retained job session still owns; a per-VM empty
 *                      upper root (ttb1).
 *   SetRootPageTable-> AgxwG17RenderSetRootLocked: TTBAT[ctx] = (VidMm's root
 *                      twin, empty root) through the boot session's handoff
 *                      lock (publish, or replace for a slot this VM owns).
 *   SubmitCommand-  -> AgxwG17RenderSubmitLocked: one drm_asahi RENDER command
 *   Virtual            per DMA buffer; the VM's first submit opens a job
 *                      session over a 42/42 mapper configured on that root,
 *                      then every submit is agxw_g17_job_submit(tag = fence).
 *   2 ms poll       -> AgxwG17RenderService: agxw_g17_job_service per VM in
 *                      flight; fences are reported in submission order, with
 *                      no driver lock held, through AgxwCompletionNotifyScheduler.
 *   any failure     -> terminal: the session is faulted (firmware stopped,
 *                      everything retained), the fence is reported as a page
 *                      fault and every later submit is refused (adapter lost).
 *
 * Nothing allocated here is ever freed: roots, mappers, tables, jobs and
 * shadow leases may be reachable from TTBAT or a firmware queue until reboot.
 * Every refusal and failure is journaled (AgxwG17DdiJournal in the driver key,
 * integration/agx-wddm-g17-render-start/decode-ddi-journal.py).
 *
 * Locking: every VM/job/fence-ring mutation runs under Adapter->DeviceLock
 * (CreateDevice, DestroyDevice, SetRootPageTable, BuildPagingBuffer and
 * SubmitCommandVirtual already hold it; the service takes it). The journal has
 * its own spin lock. Scheduler notifications are sent with no lock held:
 * dxgkrnl may call ResetFromTimeout synchronously from DxgkCbNotifyInterrupt.
 */
#include "AppleAgxWddm.h"
#include "agxw_g17_boot.h"
#include "agxw_g17_job.h"

#define AGXW_G17R_TAG 'R71G'
#define AGXW_G17R_MAGIC 0x52373147u /* 'G17R' */
#define AGXW_G17R_PAGE 0x4000u
#define AGXW_G17R_FENCES 64u
#define AGXW_G17R_PENDING 8u
#define AGXW_G17R_PAYLOAD_MAX 1024u
#define AGXW_G17R_TABLES 1024u
#define AGXW_G17R_RETAINED 64u
#define AGXW_G17R_WHERE(vm, ctx, cid) \
    ((ULONG)((vm) & 0xffu) | ((ULONG)((ctx) & 0xffu) << 8) | ((ULONG)((cid) & 0xffffu) << 16))

enum agxw_g17r_fence_state {
    AGXW_G17R_FENCE_QUEUED = 1,    /* accepted, waiting behind the VM's in-flight generation */
    AGXW_G17R_FENCE_PUBLISHED = 2, /* agxw_g17_job_submit accepted it */
    AGXW_G17R_FENCE_RETIRED = 3,
    AGXW_G17R_FENCE_FAULTED = 4,
    AGXW_G17R_FENCE_DROPPED = 5    /* after the adapter was lost: never reported */
};

typedef struct _AGXW_G17R_FENCE {
    UINT Fence;
    uint8_t VmId;
    uint8_t State;
    uint8_t NotifyFailed;
    uint8_t Reserved;
} AGXW_G17R_FENCE;

typedef struct _AGXW_G17R_PENDING_SUBMIT {
    UINT Fence;
    uint32_t Bytes;
    uint8_t Payload[AGXW_G17R_PAYLOAD_MAX];
} AGXW_G17R_PENDING_SUBMIT;

typedef struct _AGXW_G17R_VM {
    uint32_t Context; /* TTBAT slot 5..62, 0 = none */
    BOOLEAN Assigned;
    BOOLEAN Published;
    BOOLEAN Stale;     /* root replaced under a live job session */
    BOOLEAN JobBroken; /* open failed or the private mapping vanished */
    BOOLEAN Inflight;
    UINT InflightFence;
    uint64_t EmptyRoot;
    PUCHAR EmptyRootCpu;
    uint64_t Root;
    uint64_t Ttb[2];
    struct agxw_kernel_uat_mapper *Mapper;
    struct agxw_g17_job *Job;
    uint64_t ProbeVa; /* a driver object the M6 check re-translates before each submit */
    uint64_t ProbePa;
    AGXW_G17R_PENDING_SUBMIT *Pending; /* AGXW_G17R_PENDING slots, allocated with the job */
    uint32_t PendingHead;
    uint32_t PendingCount;
    uint32_t Submits;
    uint32_t Retired;
} AGXW_G17R_VM;

typedef struct _AGXW_G17R_TABLE {
    uint64_t Physical;
    PUCHAR Cpu;
} AGXW_G17R_TABLE;

typedef struct _AGXW_G17R_STATE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct agxw_g17_boot *Boot;
    const uint8_t *GfxData;
    struct agxw_g17_job_ops JobOps;
    /* DeviceLock */
    uint64_t ContextsBusy;     /* assigned to a live VM, or retained */
    uint64_t ContextsRetained; /* kept for a retained job session until reboot */
    AGXW_G17R_VM Vm[AGXW_VM_CONTEXT_COUNT];
    AGXW_G17R_FENCE Fences[AGXW_G17R_FENCES];
    uint32_t FenceHead;
    uint32_t FenceCount;
    struct agxw_g17_job *Retained[AGXW_G17R_RETAINED];
    ULONG RetainedCount;
    AGXW_G17R_TABLE Tables[AGXW_G17R_TABLES];
    ULONG TableCount;
    /* interlocked */
    volatile LONG Outstanding;
    volatile LONG Lost;
    volatile LONG TimeoutPending;
    volatile LONG ShadowLive;
    volatile LONG ShadowLeases;
    volatile LONG FlushTlb;
    volatile LONG FirstNotifyJournaled;
    /* Idle firmware service: with no generation in flight nothing else drains
     * the mailboxes and report rings (the firmware's periodic reports keep
     * arriving), so the poll keeps running and calls agxw_g17_boot_poll every
     * IdleServiceMs (AgxwG17IdleServiceMs, default 16; 0 = off). */
    ULONG IdleServiceMs;
    ULONGLONG LastIdlePoll; /* DeviceLock */
    ULONG IdlePolls;        /* DeviceLock */
    /* journal */
    KSPIN_LOCK JournalLock;
    struct agxw_g17_ddi_journal Journal;
    struct agxw_g17_ddi_journal JournalCopy; /* FlushOwner */
    volatile LONG JournalDirty;  /* anything changed since the last write */
    volatile LONG JournalUrgent; /* a refusal/failure: write and flush now */
    volatile LONG64 JournalLastWrite;
    volatile LONG JournalWorkQueued;
    volatile LONG FlushOwner;
    WORK_QUEUE_ITEM JournalWork;
    /* job evidence to persist at the next PASSIVE, lock-free flush */
    volatile LONG PersistPending;
    struct agxw_g17_job *PersistJob;
    LONG PersistResult;
} AGXW_G17R_STATE;

static AGXW_G17R_STATE *AgxwG17rState(PAGXW_ADAPTER Adapter)
{
    PVOID *slot;
    AGXW_G17R_STATE *st;

    if (!AgxwIsG17Render(Adapter))
        return NULL;
    slot = AgxwG17SessionRenderSlot(Adapter);
    st = slot != NULL ? (AGXW_G17R_STATE *)*slot : NULL;
    return st != NULL && st->Magic == AGXW_G17R_MAGIC ? st : NULL;
}

/* ---- Journal ------------------------------------------------------------------------ */

static VOID AgxwG17rJournalWorker(PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    if (st == NULL)
        return;
    (VOID)InterlockedExchange(&st->JournalWorkQueued, 0);
    AgxwG17RenderFlushJournal(st->Adapter);
}

static VOID AgxwG17rRequestFlush(AGXW_G17R_STATE *St)
{
    /* Registry writes need PASSIVE_LEVEL; never write while a DDI holds a push
     * lock in a critical region (APCs disabled). Defer to a system worker. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreApcsDisabled())
    {
        AgxwG17RenderFlushJournal(St->Adapter);
        return;
    }
    if (InterlockedCompareExchange(&St->JournalWorkQueued, 1, 0) == 0)
        ExQueueWorkItem(&St->JournalWork, DelayedWorkQueue);
}

static VOID AgxwG17rRecord(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status,
                           ULONG Where, ULONGLONG Detail)
{
    KIRQL irql;

    KeAcquireSpinLock(&St->JournalLock, &irql);
    agxw_g17_ddi_journal_record(&St->Journal, Ddi, Reason, (int32_t)Status, Where, Detail);
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    if (Reason != AGXW_G17_REASON_OK)
    {
        (VOID)InterlockedExchange(&St->JournalUrgent, 1);
        AgxwG17rRequestFlush(St);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status,
                          ULONG Where, ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        AgxwG17rRecord(st, Ddi, Reason, Status, Where, Detail);
}

static VOID AgxwG17rSchedulePersist(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    St->PersistJob = Job;
    St->PersistResult = Result;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&St->PersistPending, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rRequestFlush(St);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    HANDLE key = NULL;
    UNICODE_STRING name;
    KIRQL irql;
    NTSTATUS status;
    LONG urgent;
    ULONGLONG now;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(&st->FlushOwner, 1, 0) != 0)
        return; /* the owner writes; the flags stay set for the next flush */
    /* Refusals and failures are written and flushed at once; counters and
     * milestones at most once a second, so the 2 ms poll and the submit path
     * never sit in the registry. */
    urgent = InterlockedExchange(&st->JournalUrgent, 0);
    now = KeQueryInterruptTime();
    if (urgent == 0 &&
        now - (ULONGLONG)InterlockedCompareExchange64(&st->JournalLastWrite, 0, 0) <
            10000000u)
    {
        if (InterlockedExchange(&st->PersistPending, 0) != 0)
            AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
        (VOID)InterlockedExchange(&st->FlushOwner, 0);
        return;
    }
    if (InterlockedExchange(&st->JournalDirty, 0) != 0 || urgent != 0)
    {
        (VOID)InterlockedExchange64(&st->JournalLastWrite, (LONG64)now);
        KeAcquireSpinLock(&st->JournalLock, &irql);
        st->Journal.lost = (uint32_t)InterlockedCompareExchange(&st->Lost, 0, 0);
        st->Journal.inflight = (uint32_t)InterlockedCompareExchange(&st->Outstanding, 0, 0);
        st->Journal.shadow_live = (uint32_t)InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        st->Journal.shadow_leases = (uint32_t)InterlockedCompareExchange(&st->ShadowLeases, 0, 0);
        st->Journal.flush_tlb = (uint32_t)InterlockedCompareExchange(&st->FlushTlb, 0, 0);
        RtlCopyMemory(&st->JournalCopy, &st->Journal, sizeof(st->JournalCopy));
        KeReleaseSpinLock(&st->JournalLock, irql);
        status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                         KEY_WRITE, &key);
        if (NT_SUCCESS(status))
        {
            RtlInitUnicodeString(&name, L"AgxwG17DdiJournal");
            status = ZwSetValueKey(key, &name, 0, REG_BINARY, &st->JournalCopy,
                                   (ULONG)sizeof(st->JournalCopy));
            if (urgent != 0)
                (VOID)ZwFlushKey(key);
            ZwClose(key);
        }
        if (NT_SUCCESS(status))
        {
            KeAcquireSpinLock(&st->JournalLock, &irql);
            st->Journal.persisted++;
            KeReleaseSpinLock(&st->JournalLock, irql);
        }
        else
        {
            (VOID)InterlockedExchange(&st->JournalDirty, 1);
            if (urgent != 0)
                (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        }
    }
    if (InterlockedExchange(&st->PersistPending, 0) != 0)
        AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
    (VOID)InterlockedExchange(&st->FlushOwner, 0);
}

static VOID AgxwG17rNoteNotify(AGXW_G17R_STATE *St, NTSTATUS Sync, BOOLEAN DpcCalled,
                               BOOLEAN Dpc, BOOLEAN Fault)
{
    KIRQL irql;

    KeAcquireSpinLock(&St->JournalLock, &irql);
    /* S5: the first callback result and every failure are written at once. */
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE || !NT_SUCCESS(Sync))
        (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE)
        St->Journal.sync_first = (int32_t)Sync;
    St->Journal.sync_last = (int32_t)Sync;
    if (NT_SUCCESS(Sync))
        St->Journal.sync_ok++;
    else
        St->Journal.sync_fail++;
    if (DpcCalled)
    {
        if (Dpc)
            St->Journal.dpc_true++;
        else
            St->Journal.dpc_false++;
    }
    if (NT_SUCCESS(Sync))
    {
        if (Fault)
            St->Journal.faults++;
        else
            St->Journal.notified++;
    }
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
}

/* ---- Device-VM mapper callbacks (DeviceLock held) ----------------------------------- */

static int32_t AgxwG17rUatAllocate(void *Context, uint32_t Level, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;
    uint64_t pa = 0;
    PUCHAR cpu;

    AGXW_UNUSED(Level);
    if (st == NULL || Out == NULL || st->TableCount >= AGXW_G17R_TABLES)
        return -1;
    cpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &pa);
    if (cpu == NULL)
        return -1;
    st->Tables[st->TableCount].Physical = pa;
    st->Tables[st->TableCount].Cpu = cpu;
    st->TableCount++;
    Out->physical_address = pa;
    Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
    Out->platform_cookie = pa;
    return 0;
}

/* Never free a table: the firmware may have walked it. */
static void AgxwG17rUatFree(void *Context, const struct agxw_kernel_uat_page *Page)
{
    AGXW_UNUSED(Context);
    AGXW_UNUSED(Page);
}

static int32_t AgxwG17rUatRead(void *Context, const struct agxw_kernel_uat_page *Page,
                               uint32_t Offset, uint64_t *Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Value == NULL || Page->cpu_cookie == 0u ||
        Offset > AGXW_G17R_PAGE - 8u || (Offset & 7u) != 0u)
        return -1;
    *Value = *(volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    return 0;
}

static int32_t AgxwG17rUatWrite(void *Context, const struct agxw_kernel_uat_page *Page,
                                uint32_t Offset, uint64_t Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Page->cpu_cookie == 0u || Offset > AGXW_G17R_PAGE - 8u ||
        (Offset & 7u) != 0u)
        return -1;
    *(volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset) = Value;
    return 0;
}

static void AgxwG17rUatTlbi(void *Context)
{
    AGXW_UNUSED(Context);
    AgxwG17SessionTlbiAll();
}

/* VidMm's tables are reached through their retained hardware twins; tables
 * this file allocated through its own ledger. Nothing else is admitted. */
static int32_t AgxwG17rUatResolve(void *Context, uint64_t Physical, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;
    uint64_t cpu = 0;

    if (st == NULL || Out == NULL || (Physical & (AGXW_G17R_PAGE - 1u)) != 0u)
        return -1;
    if (!AgxwResolveGpuCpuPageLocked(st->Adapter, Physical, &cpu) || cpu == 0u)
    {
        cpu = 0;
        for (ULONG i = 0; i < st->TableCount; i++)
        {
            if (st->Tables[i].Physical == Physical)
            {
                cpu = (uint64_t)(ULONG_PTR)st->Tables[i].Cpu;
                break;
            }
        }
        for (ULONG v = 1; cpu == 0u && v < AGXW_VM_CONTEXT_COUNT; v++)
        {
            if (st->Vm[v].EmptyRootCpu != NULL && st->Vm[v].EmptyRoot == Physical)
                cpu = (uint64_t)(ULONG_PTR)st->Vm[v].EmptyRootCpu;
        }
        if (cpu == 0u)
            return -1;
    }
    Out->physical_address = Physical;
    Out->cpu_cookie = cpu;
    Out->platform_cookie = Physical;
    return 0;
}

/* ---- VM backend (CreateDevice / DestroyDevice, DeviceLock held) --------------------- */

static int32_t AgxwG17rVmCreate(void *Context, uint32_t VmId,
                                const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    PUCHAR emptyCpu;
    uint64_t emptyRoot, busy;
    uint32_t ctx;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT || Description == NULL)
        return -1;
    vm = &st->Vm[VmId];
    if (vm->Assigned)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_DEVICE_STATE, AGXW_G17R_WHERE(VmId, vm->Context, 0), 0);
        return -2;
    }
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, AGXW_G17R_WHERE(VmId, 0, 0), 0);
        return -3;
    }
    busy = st->ContextsBusy | st->ContextsRetained | st->Boot->job_contexts;
    ctx = agxw_vm_g17_pick_context(busy);
    if (ctx == 0u)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_CONTEXT_RANGE,
                       STATUS_INSUFFICIENT_RESOURCES, AGXW_G17R_WHERE(VmId, 0, 0), busy);
        return -4;
    }
    emptyRoot = vm->EmptyRoot;
    emptyCpu = vm->EmptyRootCpu;
    if (emptyCpu == NULL)
    {
        emptyCpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &emptyRoot);
        if (emptyCpu == NULL)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, AGXW_G17R_WHERE(VmId, ctx, 0), 0);
            return -5;
        }
    }
    RtlZeroMemory(vm, sizeof(*vm));
    vm->EmptyRoot = emptyRoot;
    vm->EmptyRootCpu = emptyCpu;
    vm->Context = ctx;
    vm->Assigned = TRUE;
    st->ContextsBusy |= UINT64_C(1) << ctx;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(VmId, ctx, 0), Description->pasid);
    return 0;
}

static int32_t AgxwG17rVmDestroy(void *Context, uint32_t VmId,
                                 const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    BOOLEAN retain;
    uint32_t ctx;
    int result = 0;

    AGXW_UNUSED(Description);
    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return -1;
    vm = &st->Vm[VmId];
    if (!vm->Assigned)
        return 0;
    ctx = vm->Context;
    /* A job session owns its slot for the life of the boot (job item 84), and
     * its driver objects hang off the root this slot names: keep both. */
    retain = vm->Job != NULL || vm->Inflight || vm->PendingCount != 0u;
    if (vm->Published && !retain)
    {
        result = agxw_g17_boot_replace_context(st->Boot, ctx, 0, 0);
        if (result != 0)
            retain = TRUE;
    }
    if (retain)
    {
        st->ContextsRetained |= UINT64_C(1) << ctx;
        if (vm->Job != NULL && st->RetainedCount < AGXW_G17R_RETAINED)
            st->Retained[st->RetainedCount++] = vm->Job;
        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_RETAINED, result,
                       AGXW_G17R_WHERE(VmId, ctx, 0), vm->Ttb[0]);
        /* The retained slot still names this empty root: the next device on
         * this VmId allocates its own. Nothing is freed. */
        RtlZeroMemory(vm, sizeof(*vm));
        return 0;
    }
    st->ContextsBusy &= ~(UINT64_C(1) << ctx);
    AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(VmId, ctx, 0), vm->Ttb[0]);
    {
        uint64_t emptyRoot = vm->EmptyRoot;
        PUCHAR emptyCpu = vm->EmptyRootCpu;
        RtlZeroMemory(vm, sizeof(*vm));
        vm->EmptyRoot = emptyRoot; /* cleared from TTBAT; reused by the next device */
        vm->EmptyRootCpu = emptyCpu;
    }
    return 0;
}

/* ---- Context backend: no firmware queue until the first submit --------------------- */

static int32_t AgxwG17rQueueCreate(void *Context, uint32_t ContextId,
                                   const struct agxw_context_description *Description,
                                   uint64_t *Cookie)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    if (st == NULL || Description == NULL || Cookie == NULL || ContextId == 0u)
        return -1;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
        return -2;
    }
    *Cookie = ContextId;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(Description->vm_id,
                                   Description->vm_id < AGXW_VM_CONTEXT_COUNT
                                       ? st->Vm[Description->vm_id].Context
                                       : 0u,
                                   ContextId),
                   Description->priority);
    return 0;
}

/* The job session belongs to the VM, not to this context: nothing to undo. */
static int32_t AgxwG17rQueueDestroy(void *Context, uint32_t ContextId, uint64_t Cookie,
                                    const struct agxw_context_description *Description)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    AGXW_UNUSED(Cookie);
    if (st != NULL && Description != NULL)
        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
    return 0;
}

/* ---- Start -------------------------------------------------------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderInitialize(PAGXW_ADAPTER Adapter)
{
    PVOID *slot = AgxwG17SessionRenderSlot(Adapter);
    struct agxw_g17_boot *boot = AgxwG17SessionBoot(Adapter);
    AGXW_G17R_STATE *st;
    uint32_t bits;
    NTSTATUS status;

    if (Adapter == NULL || slot == NULL || *slot != NULL || boot == NULL || !boot->running ||
        boot->faulted || AgxwG17SessionGfxData(Adapter) == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    bits = agxw_profile_root_index_bits(AgxwHardwareProfile(Adapter));
    if (bits == 0u || agxw_paging_set_root_index_bits(bits) != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    st = (AGXW_G17R_STATE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*st), AGXW_G17R_TAG);
    if (st == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    st->Magic = AGXW_G17R_MAGIC;
    st->Adapter = Adapter;
    st->Boot = boot;
    st->GfxData = AgxwG17SessionGfxData(Adapter);
    if (!AgxwG17SessionJobOps(Adapter, &st->JobOps))
    {
        ExFreePoolWithTag(st, AGXW_G17R_TAG); /* not yet reachable */
        return STATUS_INVALID_DEVICE_STATE;
    }
    st->IdleServiceMs = 16u;
    {
        ULONG value = 0;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwG17IdleServiceMs",
                                   &value))
            st->IdleServiceMs = value > 1000u ? 1000u : value;
    }
    KeInitializeSpinLock(&st->JournalLock);
    agxw_g17_ddi_journal_init(&st->Journal);
    st->Journal.root_bits = bits;
    ExInitializeWorkItem(&st->JournalWork, AgxwG17rJournalWorker, st);
    KeMemoryBarrier();
    *slot = st; /* retained until reboot, like the session */

    status = AgxwG17InitializeAllocationState(Adapter);
    if (!NT_SUCCESS(status))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_ALLOCATION, status, 0, bits);
        return status;
    }
    /* No G14 stage ran in this mode: these backends replace nothing live. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    RtlZeroMemory(&Adapter->VmBackend, sizeof(Adapter->VmBackend));
    Adapter->VmBackend.context = Adapter;
    Adapter->VmBackend.create_context = AgxwG17rVmCreate;
    Adapter->VmBackend.destroy_context = AgxwG17rVmDestroy;
    RtlZeroMemory(&Adapter->ContextBackend, sizeof(Adapter->ContextBackend));
    RtlZeroMemory(&Adapter->ContextInfoTemplate, sizeof(Adapter->ContextInfoTemplate));
    Adapter->ContextBackend.context = Adapter;
    Adapter->ContextBackend.create_queue = AgxwG17rQueueCreate;
    Adapter->ContextBackend.destroy_queue = AgxwG17rQueueDestroy;
    /* The G14 template's limits, so the shared argument checks are unchanged. */
    Adapter->ContextInfoTemplate.DmaBufferSize =
        AGXW_MAX_CMDBUF_BYTES + (UINT)sizeof(struct agxw_dma_header);
    Adapter->ContextInfoTemplate.DmaBufferSegmentSet = AGXW_APERTURE_SEGMENT_SET;
    Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize =
        (UINT)sizeof(struct agxw_submit_private_v4) +
        2u * AGXW_MAX_READ_RANGES_PER_SUBMIT * (UINT)sizeof(struct agxw_submit_read_range) +
        AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT *
            (UINT)sizeof(struct agxw_submit_fence_dependency) +
        AGXW_MAX_SYNCS_PER_SUBMIT * (UINT)sizeof(struct agxw_sync);
    Adapter->ContextInfoTemplate.Caps.NoPatchingRequired = 1u;
    Adapter->ContextInfoTemplate.PagingCompanionNodeId = AGXW_NODE_3D;
    Adapter->ContextBackendInstalled = TRUE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* Proof that persistence works at all (D1): written synchronously. */
    AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_OK, STATUS_SUCCESS, 0,
                   bits | ((ULONGLONG)st->IdleServiceMs << 16) |
                       ((ULONGLONG)st->JobOps.split_delay_us << 32));
    (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    AgxwG17RenderFlushJournal(Adapter);
    return STATUS_SUCCESS;
}

/* ---- Publish (SetRootPageTable, DeviceLock held) ------------------------------------ */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17R_VM *vm;
    uint64_t ttb0, ttb1, readback[2] = {0, 0};
    ULONG where;
    int result;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, 0);
    if (!vm->Assigned || vm->Context == 0u || vm->EmptyRootCpu == NULL)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_NOT_READY,
                       STATUS_INVALID_DEVICE_STATE, where, Root);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Root == 0u || (Root & (AGXW_G17R_PAGE - 1u)) != 0u || (Root >> 48) != 0u)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_PARAMETER, where, Root);
        return STATUS_INVALID_PARAMETER;
    }
    ttb0 = Root | 1u | ((uint64_t)vm->Context << 48);
    ttb1 = vm->EmptyRoot | 1u | ((uint64_t)vm->Context << 48);
    if (vm->Published && vm->Ttb[0] == ttb0 && vm->Ttb[1] == ttb1)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, ttb0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* First publication must find the slot empty; this VM's own later root
     * moves replace it (VidMm owns the root, TTBAT must follow it). */
    result = vm->Published ? agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1)
                           : agxw_g17_boot_publish_context(st->Boot, vm->Context, ttb0, ttb1);
    if (result != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED, result,
                       where, ttb0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (vm->Published && vm->Job != NULL && !vm->Stale)
    {
        /* The job's driver objects live under the previous root's tables. */
        vm->Stale = TRUE;
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ROOT_STALE, STATUS_SUCCESS,
                       where, vm->Ttb[0]);
    }
    vm->Published = TRUE;
    vm->Root = Root;
    vm->Ttb[0] = ttb0;
    vm->Ttb[1] = ttb1;
    (VOID)agxw_g17_boot_read_context(st->Boot, vm->Context, readback);
    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT,
                   readback[0] == ttb0 && readback[1] == ttb1 ? AGXW_G17_REASON_OK
                                                               : AGXW_G17_REASON_PUBLISH_FAILED,
                   STATUS_SUCCESS, where, ttb0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t *Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (Root != NULL)
        *Root = 0;
    if (st == NULL || Root == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT ||
        !st->Vm[VmId].Published)
        return FALSE;
    *Root = st->Vm[VmId].Root;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Context == NULL || TtbatPhysical == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || !st->Vm[VmId].Published ||
        st->Boot->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return FALSE;
    *Context = st->Vm[VmId].Context;
    *TtbatPhysical = st->Boot->config.regions[AGXW_G17_REGION_TTBS].physical;
    return TRUE;
}

_Use_decl_annotations_
int AgxwG17RenderTtbsRead64(PAGXW_ADAPTER Adapter, uint64_t Physical, uint64_t *Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_memory_region *r;

    if (st == NULL || Value == NULL)
        return -1;
    r = &st->Boot->config.regions[AGXW_G17_REGION_TTBS];
    if (r->cpu == NULL || r->size < 8u || Physical < r->physical ||
        Physical - r->physical > r->size - 8u || (Physical & 7u) != 0u)
        return -1;
    KeMemoryBarrier();
    *Value = *(volatile const uint64_t *)(r->cpu + (SIZE_T)(Physical - r->physical));
    return 0;
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    /* No per-ASID invalidate is proven for G17: invalidate everything, as the
     * boot session does after each TTBAT change. */
    AgxwG17SessionTlbiAll();
    if (st != NULL)
    {
        (VOID)InterlockedIncrement(&st->FlushTlb);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

/* ---- Shadow leases (BuildPagingBuffer, DeviceLock held) ----------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderLeaseShadowPage(PAGXW_ADAPTER Adapter, uint64_t *Physical,
                                      PVOID *CpuAddress)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    uint64_t pa = 0;
    PUCHAR cpu;

    if (Physical != NULL)
        *Physical = 0;
    if (CpuAddress != NULL)
        *CpuAddress = NULL;
    if (st == NULL || Physical == NULL || CpuAddress == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    cpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &pa);
    if (cpu == NULL)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_ALLOCATION,
                       STATUS_INSUFFICIENT_RESOURCES, 0, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    (VOID)InterlockedIncrement(&st->ShadowLive);
    (VOID)InterlockedIncrement(&st->ShadowLeases);
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_SHADOW_LEASE, STATUS_SUCCESS,
                   0, pa);
    *Physical = pa;
    *CpuAddress = cpu;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowReleased(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG live;

    if (st == NULL)
        return;
    /* The page itself is retained: it was GPU-visible. */
    do
    {
        live = InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        if (live <= 0)
            return;
    } while (InterlockedCompareExchange(&st->ShadowLive, live - 1, live) != live);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

/* ---- Submit (SubmitCommandVirtual, DeviceLock held, PASSIVE) ------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext,
                                           PAGXW_CONTEXT *Context, uint32_t *VmId)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    struct agxw_context_slot slot;

    if (Context != NULL)
        *Context = NULL;
    if (VmId != NULL)
        *VmId = 0;
    if (Adapter == NULL || Context == NULL || VmId == NULL || context == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC || context->Adapter != Adapter ||
        context->Device == NULL || context->SystemContext || context->InternalContext ||
        context->Device->Magic != AGXW_DEVICE_MAGIC || context->Device->Adapter != Adapter ||
        context->ContextId == 0u || context->Generation == 0u ||
        context->Device->VmId == 0u || context->Device->VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_HANDLE;
    if (!Adapter->ContextBackendInstalled || Adapter->Stopping || !Adapter->Started)
        return STATUS_DEVICE_NOT_READY;
    if (agxw_context_lookup(&Adapter->ContextTable, context->ContextId, context->Generation,
                            &slot) != AGXW_CONTEXT_OK ||
        slot.description.vm_id != context->Device->VmId ||
        (slot.description.private_flags & AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u ||
        slot.backend_cookie != context->ContextId)
        return STATUS_INVALID_HANDLE;
    *Context = context;
    *VmId = context->Device->VmId;
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwG17rFencePush(AGXW_G17R_STATE *St, UINT Fence, uint32_t VmId, uint8_t State)
{
    AGXW_G17R_FENCE *f;

    if (St->FenceCount >= AGXW_G17R_FENCES)
        return FALSE;
    f = &St->Fences[(St->FenceHead + St->FenceCount) % AGXW_G17R_FENCES];
    RtlZeroMemory(f, sizeof(*f));
    f->Fence = Fence;
    f->VmId = (uint8_t)VmId;
    f->State = State;
    St->FenceCount++;
    (VOID)InterlockedExchange(&St->Outstanding, (LONG)St->FenceCount);
    return TRUE;
}

static AGXW_G17R_FENCE *AgxwG17rFenceFind(AGXW_G17R_STATE *St, UINT Fence, uint32_t VmId)
{
    for (uint32_t i = 0; i < St->FenceCount; i++)
    {
        AGXW_G17R_FENCE *f = &St->Fences[(St->FenceHead + i) % AGXW_G17R_FENCES];
        if (f->Fence == Fence && f->VmId == VmId &&
            (f->State == AGXW_G17R_FENCE_QUEUED || f->State == AGXW_G17R_FENCE_PUBLISHED))
            return f;
    }
    return NULL;
}

/* After a loss: nothing still queued or running is ever reported, except the
 * fence the failure belongs to (FAULTED). */
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St)
{
    for (uint32_t i = 0; i < St->FenceCount; i++)
    {
        AGXW_G17R_FENCE *f = &St->Fences[(St->FenceHead + i) % AGXW_G17R_FENCES];
        if (f->State == AGXW_G17R_FENCE_QUEUED || f->State == AGXW_G17R_FENCE_PUBLISHED)
            f->State = AGXW_G17R_FENCE_DROPPED;
    }
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        St->Vm[v].Inflight = FALSE;
        St->Vm[v].PendingCount = 0;
    }
}

static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    (VOID)InterlockedExchange(&St->Lost, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rSchedulePersist(St, Job, Result);
}

static NTSTATUS AgxwG17rOpenJob(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId,
                                PAGXW_CONTEXT Context, const uint8_t *Payload, uint32_t Bytes)
{
    static const struct ntasi_agx_uat_params geometry = {42, 42};
    struct agxw_kernel_uat_ops ops = {NULL,           AgxwG17rUatAllocate, AgxwG17rUatFree,
                                      AgxwG17rUatRead, AgxwG17rUatWrite,    AgxwG17rUatTlbi,
                                      AgxwG17rUatResolve};
    struct agxw_kernel_uat_page root0, root1;
    struct agxw_g17_job_vm jvm;
    struct agxw_g17_job *job;
    const struct agxw_g17_job_object *probe;
    ULONG where = AGXW_G17R_WHERE(VmId, Vm->Context, Context->ContextId);
    ULONGLONG start;
    uint64_t rootCpu = 0, elapsedUs;
    int result;

    if (Vm->Mapper == NULL)
    {
        struct agxw_kernel_uat_mapper *mapper;

        if (!AgxwResolveGpuCpuPageLocked(St->Adapter, Vm->Root, &rootCpu) || rootCpu == 0u)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                           STATUS_INVALID_ADDRESS, where, Vm->Root);
            return STATUS_INVALID_PARAMETER;
        }
        mapper = (struct agxw_kernel_uat_mapper *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*mapper), AGXW_G17R_TAG);
        if (mapper == NULL)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*mapper));
            return STATUS_INVALID_PARAMETER;
        }
        ops.context = St;
        agxw_kernel_uat_init(mapper, &ops);
        root0.physical_address = Vm->Root;
        root0.cpu_cookie = rootCpu;
        root0.platform_cookie = Vm->Root;
        root1.physical_address = Vm->EmptyRoot;
        root1.cpu_cookie = (uint64_t)(ULONG_PTR)Vm->EmptyRootCpu;
        root1.platform_cookie = Vm->EmptyRoot;
        /* Same window as the job core's own VM and the replay's device VM. */
        result = agxw_kernel_uat_configure_geometry(mapper, &root0, &root1, AGXW_G17R_PAGE,
                                                    (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                                    &geometry);
        Vm->Mapper = mapper; /* retained either way */
        if (result != AGXW_KERNEL_UAT_OK)
        {
            Vm->JobBroken = TRUE;
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result,
                           where, Vm->Root);
            return STATUS_INVALID_PARAMETER;
        }
    }
    job = (struct agxw_g17_job *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*job),
                                                 AGXW_G17R_TAG);
    Vm->Pending = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, AGXW_G17R_PENDING * sizeof(AGXW_G17R_PENDING_SUBMIT),
        AGXW_G17R_TAG);
    if (job == NULL || Vm->Pending == NULL)
    {
        /* Nothing firmware-visible yet: these two may still go back. */
        if (job != NULL)
            ExFreePoolWithTag(job, AGXW_G17R_TAG);
        if (Vm->Pending != NULL)
            ExFreePoolWithTag(Vm->Pending, AGXW_G17R_TAG);
        Vm->Pending = NULL;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                       STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*job));
        return STATUS_INVALID_PARAMETER;
    }
    jvm.mapper = Vm->Mapper;
    jvm.context = Vm->Context;
    jvm.ttb0 = Vm->Ttb[0];
    jvm.ttb1 = Vm->Ttb[1];
    start = KeQueryInterruptTime();
    result = agxw_g17_job_open(job, St->Boot, &St->JobOps, St->GfxData, &jvm, Payload, Bytes);
    elapsedUs = (KeQueryInterruptTime() - start) / 10u;
    Vm->Job = job; /* one session per job and per slot: retained whatever happened */
    if (result != 0)
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result,
                       where,
                       ((ULONGLONG)job->trace.failed_stage << 56) |
                           ((ULONGLONG)(job->trace.detail & 0xffffffu) << 32) |
                           (elapsedUs & 0xffffffffu));
        if (job->published || job->faulted || St->Boot->faulted)
        {
            AgxwG17rLose(St, job, result);
            AgxwG17rDropOutstanding(St);
        }
        else
        {
            AgxwG17rSchedulePersist(St, job, result);
        }
        return STATUS_INVALID_PARAMETER;
    }
    /* M6: one driver object re-translated before every later submit. */
    probe = job->usc_directory.mapped ? &job->usc_directory
            : job->target.mapped      ? &job->target
                                      : NULL;
    if (probe != NULL)
    {
        Vm->ProbeVa = probe->va;
        Vm->ProbePa = probe->memory.physical;
    }
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_OK, STATUS_SUCCESS, where,
                   ((ULONGLONG)job->trace.allocations << 32) | (elapsedUs & 0xffffffffu));
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwG17rProbeIntact(AGXW_G17R_VM *Vm)
{
    uint64_t pa = 0, pte = 0;

    if (Vm->ProbeVa == 0u)
        return TRUE; /* nothing to check */
    return agxw_kernel_uat_translate(Vm->Mapper, Vm->ProbeVa, &pa, &pte) == 0 &&
           pa == Vm->ProbePa;
}

/* Publish one generation. Returns STATUS_SUCCESS, a refusal (nothing written),
 * or a terminal failure (the session faulted; *Lost set). */
static NTSTATUS AgxwG17rPublish(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId,
                                const void *Payload, uint32_t Bytes, UINT Fence, BOOLEAN *Lost)
{
    ULONG where = AGXW_G17R_WHERE(VmId, Vm->Context, 0);
    int result;

    *Lost = FALSE;
    if (!AgxwG17rProbeIntact(Vm))
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_PRIVATE_MAPPING_LOST,
                       STATUS_INVALID_ADDRESS, where, Vm->ProbeVa);
        return STATUS_INVALID_PARAMETER;
    }
    result = agxw_g17_job_submit(Vm->Job, Payload, Bytes, Fence, NULL);
    if (result == 0)
    {
        Vm->Inflight = TRUE;
        Vm->InflightFence = Fence;
        if (Vm->Submits++ == 0u)
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
        return STATUS_SUCCESS;
    }
    if (Vm->Job->faulted || St->Boot->faulted)
    {
        *Lost = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_FAULTED, result, where,
                       ((ULONGLONG)Vm->Job->trace.failed_stage << 32) | Fence);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_SUBMIT_REFUSED, result,
                   where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
    return STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                   uint32_t VmId, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    struct ntasi_kmd_uapi_cmd_header header;
    AGXW_G17R_VM *vm;
    const uint8_t *payload;
    ULONG where;
    BOOLEAN first = FALSE, lost = FALSE;
    NTSTATUS status;

    if (ArmPoll != NULL)
        *ArmPoll = FALSE;
    if (st == NULL || Context == NULL || Cmdbuf == NULL || ArmPoll == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, Context->ContextId);
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, SubmissionFenceId);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* Exactly one drm_asahi RENDER command, no barriers (first scope). */
    if (CmdbufSize < sizeof(header))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where, CmdbufSize);
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(&header, Cmdbuf, sizeof(header));
    if (header.cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE, STATUS_NOT_SUPPORTED,
                       where, header.cmd_type | ((ULONGLONG)header.size << 16));
        return STATUS_NOT_SUPPORTED;
    }
    if (header.vdm_barrier != NTASI_KMD_UAPI_BARRIER_NONE ||
        header.cdm_barrier != NTASI_KMD_UAPI_BARRIER_NONE || header.size == 0u ||
        header.size > AGXW_G17R_PAYLOAD_MAX ||
        (uint32_t)sizeof(header) + header.size != CmdbufSize)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where,
                       header.size | ((ULONGLONG)header.vdm_barrier << 16) |
                           ((ULONGLONG)header.cdm_barrier << 32) |
                           ((ULONGLONG)CmdbufSize << 48));
        return STATUS_INVALID_PARAMETER;
    }
    payload = Cmdbuf + sizeof(header);
    if (!vm->Assigned || !vm->Published)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (vm->Stale || vm->JobBroken)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT,
                       vm->Stale ? AGXW_G17_REASON_ROOT_STALE : AGXW_G17_REASON_JOB_OPEN_FAILED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* M3: the GPU must never render through a shadow nobody synchronizes. */
    if (InterlockedCompareExchange(&st->ShadowLive, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_SHADOW_PRESENT,
                       STATUS_NOT_SUPPORTED, where,
                       (ULONGLONG)InterlockedCompareExchange(&st->ShadowLive, 0, 0));
        return STATUS_NOT_SUPPORTED;
    }
    if (st->FenceCount >= AGXW_G17R_FENCES ||
        (vm->Job != NULL && (vm->Inflight || vm->PendingCount != 0u) &&
         vm->PendingCount >= AGXW_G17R_PENDING))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_QUEUE_FULL,
                       STATUS_DEVICE_BUSY, where, st->FenceCount | ((ULONGLONG)vm->PendingCount << 32));
        return STATUS_DEVICE_BUSY;
    }
    if (vm->Job == NULL)
    {
        status = AgxwG17rOpenJob(st, vm, VmId, Context, payload, header.size);
        if (!NT_SUCCESS(status))
            return status;
        first = TRUE;
    }
    if (vm->Inflight || vm->PendingCount != 0u)
    {
        /* The scheduler may run ahead of the GPU; one generation is in flight
         * per job, so later ones wait here in submission order. */
        AGXW_G17R_PENDING_SUBMIT *p =
            &vm->Pending[(vm->PendingHead + vm->PendingCount) % AGXW_G17R_PENDING];
        p->Fence = SubmissionFenceId;
        p->Bytes = header.size;
        RtlCopyMemory(p->Payload, payload, header.size);
        vm->PendingCount++;
        (VOID)AgxwG17rFencePush(st, SubmissionFenceId, VmId, AGXW_G17R_FENCE_QUEUED);
        *ArmPoll = TRUE;
        return STATUS_SUCCESS;
    }
    /* Generation 1 repeats the command open translated (the replayed path). */
    status = AgxwG17rPublish(st, vm, VmId, first ? NULL : payload, first ? 0u : header.size,
                             SubmissionFenceId, &lost);
    if (lost)
    {
        AgxwG17rLose(st, vm->Job, (LONG)status);
        AgxwG17rDropOutstanding(st);
        return status;
    }
    if (!NT_SUCCESS(status))
        return status;
    (VOID)AgxwG17rFencePush(st, SubmissionFenceId, VmId, AGXW_G17R_FENCE_PUBLISHED);
    *ArmPoll = TRUE;
    return STATUS_SUCCESS;
}

/* ---- Completion (the 2 ms poll worker) ---------------------------------------------- */

_Use_decl_annotations_
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && (InterlockedCompareExchange(&st->Outstanding, 0, 0) > 0 ||
                          InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0 ||
                          (st->IdleServiceMs != 0u &&
                           InterlockedCompareExchange(&st->Lost, 0, 0) == 0 &&
                           st->Boot->running && !st->Boot->faulted));
}

/* DeviceLock held. One bounded service step for every VM with work. */
static VOID AgxwG17rServiceLocked(AGXW_G17R_STATE *St)
{
    if (InterlockedCompareExchange(&St->TimeoutPending, 0, 0) != 0)
    {
        /* A TDR with G17 work outstanding: there is no G17 recovery. Stop both
         * firmware CPUs, keep everything, report nothing further. */
        (VOID)InterlockedExchange(&St->TimeoutPending, 0);
        if (St->Boot->running && !St->Boot->faulted)
            agxw_g17_boot_fault(St->Boot, AGXW_G17_JOB_ERR_TIMEOUT, 0x544452u /* 'TDR' */);
        AgxwG17rDropOutstanding(St);
        AgxwG17rLose(St, NULL, AGXW_G17_JOB_ERR_TIMEOUT);
        return;
    }
    if (InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return;
    {
        BOOLEAN busy = FALSE;
        ULONGLONG now = KeQueryInterruptTime();

        for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT && !busy; v++)
            busy = St->Vm[v].Inflight && St->Vm[v].Job != NULL;
        if (!busy && St->IdleServiceMs != 0u && St->Boot->running && !St->Boot->faulted &&
            now - St->LastIdlePoll >= (ULONGLONG)St->IdleServiceMs * 10000u)
        {
            int result = agxw_g17_boot_poll(St->Boot);

            St->LastIdlePoll = now;
            St->IdlePolls++;
            if (result != 0)
            {
                /* A recovery report or a crash with nothing in flight. */
                agxw_g17_boot_fault(St->Boot, result, 0x49444c45u /* 'IDLE' */);
                AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result,
                               0, ((ULONGLONG)0x49444c45u << 32) | St->IdlePolls);
                AgxwG17rDropOutstanding(St);
                AgxwG17rLose(St, NULL, result);
                return;
            }
        }
        if (!busy)
            return;
    }
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        AGXW_G17R_VM *vm = &St->Vm[v];
        AGXW_G17R_FENCE *f;
        uint64_t tag = 0;
        int result;

        if (!vm->Inflight || vm->Job == NULL)
            continue;
        result = agxw_g17_job_service(vm->Job, &tag);
        if (result == AGXW_G17_JOB_SERVICE_PENDING)
            continue;
        f = AgxwG17rFenceFind(St, vm->InflightFence, v);
        if (result < 0)
        {
            if (f != NULL)
                f->State = AGXW_G17R_FENCE_FAULTED;
            vm->Inflight = FALSE;
            vm->JobBroken = TRUE;
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result,
                           AGXW_G17R_WHERE(v, vm->Context, 0),
                           ((ULONGLONG)vm->Job->trace.failed_stage << 32) | vm->InflightFence);
            AgxwG17rDropOutstanding(St);
            if (f != NULL)
                f->State = AGXW_G17R_FENCE_FAULTED; /* DropOutstanding spared it */
            AgxwG17rLose(St, vm->Job, result);
            return;
        }
        /* RETIRED, or IDLE (nothing in flight after all): the generation is done. */
        if (result != AGXW_G17_JOB_SERVICE_RETIRED || tag != vm->InflightFence)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_ARGUMENT, result,
                           AGXW_G17R_WHERE(v, vm->Context, 0),
                           (tag << 32) | vm->InflightFence);
        if (f != NULL)
            f->State = AGXW_G17R_FENCE_RETIRED;
        vm->Inflight = FALSE;
        if (vm->Retired++ == 0u)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           AGXW_G17R_WHERE(v, vm->Context, 0),
                           ((ULONGLONG)vm->Job->generation << 32) | vm->InflightFence);
        while (vm->PendingCount != 0u && !vm->Inflight)
        {
            AGXW_G17R_PENDING_SUBMIT *p = &vm->Pending[vm->PendingHead];
            BOOLEAN lost = FALSE;
            NTSTATUS status;

            vm->PendingHead = (vm->PendingHead + 1u) % AGXW_G17R_PENDING;
            vm->PendingCount--;
            f = AgxwG17rFenceFind(St, p->Fence, v);
            status = vm->Stale || vm->JobBroken
                         ? STATUS_INVALID_DEVICE_STATE
                         : AgxwG17rPublish(St, vm, v, p->Payload, p->Bytes, p->Fence, &lost);
            if (lost)
            {
                AgxwG17rDropOutstanding(St);
                if (f != NULL)
                    f->State = AGXW_G17R_FENCE_FAULTED;
                AgxwG17rLose(St, vm->Job, (LONG)status);
                return;
            }
            if (f != NULL)
                f->State = NT_SUCCESS(status) ? AGXW_G17R_FENCE_PUBLISHED : AGXW_G17R_FENCE_FAULTED;
            if (!NT_SUCCESS(status))
            {
                /* An accepted packet the job refused: report it as a fault
                 * (TDR) rather than as work that ran. */
                vm->JobBroken = TRUE;
                AgxwG17rDropOutstanding(St);
                if (f != NULL)
                    f->State = AGXW_G17R_FENCE_FAULTED;
                AgxwG17rLose(St, vm->Job, (LONG)status);
                return;
            }
        }
    }
}

/* No lock held. Reports fences strictly in submission order. */
static VOID AgxwG17rNotify(AGXW_G17R_STATE *St)
{
    PAGXW_ADAPTER adapter = St->Adapter;

    for (;;)
    {
        struct agxw_completion_notification n;
        AGXW_G17R_FENCE head;
        BOOLEAN dpc = FALSE, dpcCalled = FALSE;
        NTSTATUS status;

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (St->FenceCount == 0u)
        {
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
            return;
        }
        head = St->Fences[St->FenceHead];
        if (head.State == AGXW_G17R_FENCE_DROPPED)
        {
            St->FenceHead = (St->FenceHead + 1u) % AGXW_G17R_FENCES;
            St->FenceCount--;
            (VOID)InterlockedExchange(&St->Outstanding, (LONG)St->FenceCount);
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
            continue;
        }
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (head.State != AGXW_G17R_FENCE_RETIRED && head.State != AGXW_G17R_FENCE_FAULTED)
            return;

        RtlZeroMemory(&n, sizeof(n));
        n.token = 1u; /* no G14 completion-store owner: the fence is the identity */
        n.submission_fence_id = head.Fence;
        n.succeeded = head.State == AGXW_G17R_FENCE_RETIRED;
        n.fault = n.succeeded ? NTASI_AGX_QUEUE_FAULT_NONE : NTASI_AGX_QUEUE_FAULT_FIRMWARE;
        status = AgxwCompletionNotifyScheduler(adapter, &n);
        if (NT_SUCCESS(status))
        {
            dpcCalled = TRUE;
            dpc = AgxwCompletionQueueDpc(adapter);
        }
        AgxwG17rNoteNotify(St, status, dpcCalled, dpc, !n.succeeded);
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (St->FenceCount != 0u && St->Fences[St->FenceHead].Fence == head.Fence)
        {
            if (NT_SUCCESS(status))
            {
                St->FenceHead = (St->FenceHead + 1u) % AGXW_G17R_FENCES;
                St->FenceCount--;
                (VOID)InterlockedExchange(&St->Outstanding, (LONG)St->FenceCount);
                if (St->FenceCount == 0u)
                    (VOID)InterlockedExchange(&St->JournalUrgent, 1); /* quiescent: write */
            }
            else
            {
                St->Fences[St->FenceHead].NotifyFailed = 1;
            }
        }
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (!NT_SUCCESS(status))
        {
            /* C4: retried at the next poll, never dropped. Journal once per fence. */
            if (!head.NotifyFailed)
                AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_NOTIFY_FAILED, status,
                               head.VmId, head.Fence);
            return;
        }
        if (!n.succeeded ||
            InterlockedCompareExchange(&St->FirstNotifyJournaled, 1, 0) == 0)
            AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY,
                           n.succeeded ? AGXW_G17_REASON_OK : AGXW_G17_REASON_JOB_FAULTED,
                           status, head.VmId, ((ULONGLONG)dpc << 32) | head.Fence);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderService(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    AgxwG17rServiceLocked(st);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    AgxwG17rNotify(st);
    AgxwG17RenderFlushJournal(Adapter);
}

/* ---- TDR ------------------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderTimeout(PAGXW_ADAPTER Adapter, BOOLEAN Restart)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return STATUS_SUCCESS;
    /* No lock: this can run synchronously inside DxgkCbNotifyInterrupt from
     * the service's notify loop. The next service step faults the session. */
    if (!Restart && InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
        (VOID)InterlockedExchange(&st->TimeoutPending, 1);
    AgxwG17rRecord(st, Restart ? AGXW_G17_DDI_RESTART : AGXW_G17_DDI_RESET,
                   AGXW_G17_REASON_TIMEOUT, STATUS_SUCCESS, 0,
                   (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                       ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
    (VOID)AgxwCompletionArmPoll(Adapter);
    return STATUS_SUCCESS;
}
