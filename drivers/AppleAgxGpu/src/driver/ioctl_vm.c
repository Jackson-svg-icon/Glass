/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- VM_CREATE / VM_DESTROY / VM_BIND. See ../../README.md SS4
 * "Object model" (device -> VM) and SS4 "Memory (UAT)".
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_BIND_BATCH_POOL_TAG 'BXGA' /* "AGXB": copied VM_BIND batch */

NTSTATUS
AgxkmdIoctlVmCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_create *args;
    NTSTATUS status;
    size_t len;
    uint32_t vmId;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_create(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    if (AgxkmdObjVmCreate(Dev, args->kernel_start, args->kernel_end, &vmId) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Allocate a real aligned TTBR0 page-table root. If firmware/TTBAT is
     * already live, uat.c also publishes the context under the handoff lock;
     * otherwise it remains staged and VM_BIND fails with DEVICE_NOT_READY. */
    status = AgxkmdUatContextCreate(Dev, vmId, args->kernel_start, args->kernel_end);
    if (!NT_SUCCESS(status)) {
        (VOID) AgxkmdObjVmDestroy(Dev, vmId);
        WdfRequestComplete(Request, status);
        return status;
    }

    if (FileCtx->OwnedVmCount < AGXKMD_MAX_VMS)
        FileCtx->OwnedVmIds[FileCtx->OwnedVmCount++] = vmId;

    args->vm_id = vmId;
    WdfRequestSetInformation(Request, sizeof(*args));
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlVmDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_destroy *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_destroy(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    /* Reject before freeing the staged UAT root. Otherwise the portable
     * destroy could report BUSY after hardware state had already vanished. */
    {
        struct agxkmd_vm vm;
        int rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
        if (vm.bo_count != 0 || vm.queue_count != 0 || vm.binding_count != 0) {
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
    }

    /* Hardware first, bookkeeping second: a published context is cleared
     * from TTBAT under the handoff lock and ASID-invalidated before its page
     * tables or portable identity can disappear. */
    status = AgxkmdUatContextDestroy(Dev, args->vm_id);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjVmDestroy(Dev, args->vm_id);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    for (i = 0; i < FileCtx->OwnedVmCount; i++) {
        if (FileCtx->OwnedVmIds[i] == args->vm_id) {
            FileCtx->OwnedVmIds[i] = FileCtx->OwnedVmIds[FileCtx->OwnedVmCount - 1];
            FileCtx->OwnedVmCount--;
            break;
        }
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlVmBind(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_bind *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;
    struct ntasi_kmd_uapi_gem_bind_op *ops = NULL;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_bind_header(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        struct agxkmd_vm vm;
        int rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    if (args->num_binds == 0) {
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    ops = (struct ntasi_kmd_uapi_gem_bind_op *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)args->num_binds * sizeof(*ops),
        AGXKMD_BIND_BATCH_POOL_TAG);
    if (ops == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Copy and validate the complete batch before touching a page table.
     * Only the first sizeof(op) bytes of each forward-compatible stride are
     * consumed. This prevents op N from failing after ops [0,N) changed. */
    for (i = 0; i < args->num_binds; i++) {
        PVOID userSlotVa = (PVOID)((uintptr_t)args->userptr + (uintptr_t)i * args->stride);

        status = AgxkmdCopyInFromUser(userSlotVa, &ops[i], sizeof(ops[i]));
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, status);
            return status;
        }

        if (agxkmd_validate_gem_bind_op(&ops[i]) != AGXKMD_OK) {
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }

        if ((ops[i].flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0) {
            struct agxkmd_bo bo;
            int rc;
            if (!AgxkmdFileOwnsBo(FileCtx, ops[i].handle)) {
                ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
                WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
                return STATUS_ACCESS_DENIED;
            }
            rc = AgxkmdObjBoLookup(Dev, ops[i].handle, &bo);
            if (rc != AGXKMD_OK) {
                status = AgxkmdNtStatusFromObjStatus(rc);
                ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
                WdfRequestComplete(Request, status);
                return status;
            }
        }
    }

    status = WdfWaitLockAcquire(Dev->BindLock, NULL);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBindingValidateBatch(Dev, args->vm_id, ops, args->num_binds);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfWaitLockRelease(Dev->BindLock);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    status = AgxkmdUatBindBatch(Dev, args->vm_id, ops, args->num_binds);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Dev->BindLock);
        ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBindingCommitBatch(Dev, args->vm_id, ops, args->num_binds);
        if (rc != AGXKMD_OK) {
            /* BindLock reserves the registry capacity between shadow
             * preflight and commit, so this indicates internal corruption,
             * not a recoverable capacity race. Hardware has committed and a
             * reset is required before this VM can be trusted. */
            WdfWaitLockRelease(Dev->BindLock);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, STATUS_INTERNAL_ERROR);
            return STATUS_INTERNAL_ERROR;
        }
    }

    WdfWaitLockRelease(Dev->BindLock);
    ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
