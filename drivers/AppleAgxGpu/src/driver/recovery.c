/* SPDX-License-Identifier: MIT */
/*
 * Windows adapter for the AGX firmware halt/resume recovery handshake.
 *
 * Before this file, a Fault or Timeout Event message was terminal: the ISR
 * poisoned the completion path, cleared FirmwareBooted, and the adapter stayed
 * dead until the machine was rebooted. During bring-up faults are the expected
 * outcome of nearly every early submission, so that policy costs one reboot per
 * experiment. Asahi instead resumes the firmware in place, which is what this
 * adapter does.
 *
 * The protocol itself lives in cores/agx-recovery-core, which is pure and
 * host-tested, and is cited line-by-line to linux-asahi's
 * `GpuManager::recover()` (gpu.rs:1058-1091). This file only supplies the
 * platform half:
 *
 *   - locating fw_status in the published initdata graph,
 *   - cache maintenance so each observation is a real firmware value rather
 *     than a stale line, and each store is visible to firmware,
 *   - the 1-us stall that turns the core's poll budget into Asahi's 100 ms,
 *   - honest reporting of what happened.
 *
 * IMPORTANT SCOPE: only the Fault/Timeout halt/resume handshake is wired.
 * ChannelError recovery needs DeviceControlMsg::RecoverChannel, whose
 * `work_queue` field is the firmware QueueInfo pointer of the *specific*
 * event slot's owning queue (gpu.rs:1495-1519 resolves it through
 * `event_manager.get_owner(event_slot)`). This driver has no event-slot ->
 * owning-queue reverse map yet, and a RecoverChannel naming the wrong queue is
 * worse than none, so ChannelError stays fail-closed. The encoder and the
 * state machine for it exist and are tested; only the ownership lookup is
 * missing. See NEEDS-HARDWARE.md SS8.
 */

#include "agxkmd.h"

/* Asahi's HALT_ENTER_TIMEOUT is 100 ms (gpu.rs:139); a 1-us stall per
 * observation reproduces it exactly. */
#define AGXKMD_RECOVERY_STALL_USEC 1u

static volatile struct ntasi_agx_initdata_fw_status *
AgxkmdRecoveryFwStatus(PAGXKMD_DEVICE_CONTEXT Dev,
                       PAGXKMD_INITDATA_ALLOCATION *OutRecord)
{
    PAGXKMD_INITDATA_ALLOCATION record;

    if (Dev == NULL || !Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware ||
        Dev->InitdataAllocationCount <= NTASI_AGX_INITDATA_ALLOC_FW_STATUS)
        return NULL;
    record = &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS];
    if (!record->PrimaryMapped || record->Backing.CpuAddress == NULL ||
        record->Backing.Mdl == NULL ||
        record->Backing.Size < sizeof(struct ntasi_agx_initdata_fw_status))
        return NULL;
    if (OutRecord != NULL)
        *OutRecord = record;
    return (volatile struct ntasi_agx_initdata_fw_status *)
        record->Backing.CpuAddress;
}

/* Make the next read of the firmware-shared page observe firmware's value. */
static VOID
AgxkmdRecoveryInvalidate(PAGXKMD_INITDATA_ALLOCATION Record)
{
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
}

/* Make a store to the firmware-shared page visible to firmware. */
static VOID
AgxkmdRecoveryFlush(PAGXKMD_INITDATA_ALLOCATION Record)
{
    KeMemoryBarrier();
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, FALSE, TRUE);
}

/*
 * Run the halt/resume handshake to completion.
 *
 * Returns STATUS_SUCCESS only when firmware was observed halted and both
 * ordered stores were published. That means "resume was requested", not "the
 * GPU is proven healthy" -- only subsequent firmware traffic shows that, so the
 * caller must not treat success as a guarantee.
 *
 * Any other outcome leaves firmware in whatever state it was already in and
 * returns a failure the caller converts into the existing fail-closed poison
 * path. Callers must be at PASSIVE_LEVEL (the ISR is a passive ISR).
 */
NTSTATUS
AgxkmdRecoveryHaltResume(PAGXKMD_DEVICE_CONTEXT Dev,
                          PAGXKMD_RECOVERY_REPORT Report)
{
    struct ntasi_agx_recovery recovery;
    PAGXKMD_INITDATA_ALLOCATION record = NULL;
    volatile struct ntasi_agx_initdata_fw_status *fwStatus;
    uint32_t guard;

    if (Report != NULL)
        RtlZeroMemory(Report, sizeof(*Report));
    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    fwStatus = AgxkmdRecoveryFwStatus(Dev, &record);
    if (fwStatus == NULL) {
        /* No published fw_status means there is nothing to hand a resume to.
         * This is not a protocol violation, just an unrecoverable adapter. */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: recovery unavailable, fw_status is not "
                   "published\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (ntasi_agx_recovery_begin_halt_resume(
            &recovery, NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US) !=
        NTASI_AGX_RECOVERY_OK)
        return STATUS_INTERNAL_ERROR;

    /*
     * The core is a strict state machine: every iteration is one fresh
     * observation followed by at most one authorized action. The guard bound is
     * belt-and-braces only -- the budget already terminates the walk.
     */
    for (guard = 0; guard <= NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US + 8u;
         guard++) {
        enum ntasi_agx_recovery_action action;
        uint64_t haltCount;
        uint32_t halted;
        BOOLEAN performed = TRUE;

        AgxkmdRecoveryInvalidate(record);
        haltCount = fwStatus->halt_count;
        halted = fwStatus->halted;

        if (ntasi_agx_recovery_step(&recovery, haltCount, halted, &action) !=
            NTASI_AGX_RECOVERY_OK) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: recovery state machine rejected a step\n");
            return STATUS_INTERNAL_ERROR;
        }
        if (action == NTASI_AGX_RECOVERY_ACTION_NONE)
            break;

        switch (action) {
        case NTASI_AGX_RECOVERY_ACTION_POLL_HALTED:
            KeStallExecutionProcessor(AGXKMD_RECOVERY_STALL_USEC);
            break;
        case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED:
            /* gpu.rs:1085 -- strictly before the resume store. */
            fwStatus->halted = 0;
            AgxkmdRecoveryFlush(record);
            break;
        case NTASI_AGX_RECOVERY_ACTION_SET_RESUME:
            /* gpu.rs:1086. */
            fwStatus->resume = 1;
            AgxkmdRecoveryFlush(record);
            break;
        default:
            /* SEND_RECOVER_CHANNEL cannot arise from a halt/resume begin. */
            performed = FALSE;
            break;
        }
        if (ntasi_agx_recovery_ack(&recovery, action, performed) !=
            NTASI_AGX_RECOVERY_OK)
            return STATUS_INTERNAL_ERROR;
        if (!performed)
            break;
    }

    if (Report != NULL) {
        Report->HaltCountAtEntry = recovery.halt_count_at_entry;
        Report->HaltCountAtExit = recovery.halt_count_at_exit;
        Report->HaltedAtEntry = recovery.halted_at_entry;
        Report->PollCount = recovery.poll_count;
        Report->Succeeded = ntasi_agx_recovery_succeeded(&recovery) ?
            TRUE : FALSE;
    }

    if (!ntasi_agx_recovery_complete(&recovery)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: recovery walk did not terminate\n");
        return STATUS_INTERNAL_ERROR;
    }
    if (!ntasi_agx_recovery_succeeded(&recovery)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware did not halt within 100 ms "
                   "(halted=%lu at entry, %lu polls, halt_count %llu); no "
                   "resume was written\n",
                   (ULONG)recovery.halted_at_entry,
                   (ULONG)recovery.poll_count,
                   (unsigned long long)recovery.halt_count_at_exit);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
               "AppleAgxGpu: firmware resume published (halt_count %llu -> "
               "%llu, %lu polls); all previously in-flight work has been "
               "failed\n",
               (unsigned long long)recovery.halt_count_at_entry,
               (unsigned long long)recovery.halt_count_at_exit,
               (ULONG)recovery.poll_count);
    return STATUS_SUCCESS;
}
