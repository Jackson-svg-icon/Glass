/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- the 9 syncobj ioctls (ext ids 11-19), wrapping
 * kmd-syncobj-core's pure fence/timeline state machine directly. See
 * ../../README.md SS4 "Completion" and kmd_syncobj.h's own design notes.
 *
 * UNLIKE every other ioctl_*.c file, most of this file is REAL, complete
 * logic, not TODO_GPU stubs: kmd-syncobj-core is deliberately a pure,
 * hardware-free state machine (its own header: "no threads, no OS waits,
 * no wall-clock time"), so create/destroy/signal/reset/timeline_signal/
 * query/transfer and the immediate (non-blocking) half of wait all need
 * nothing this host lacks. What DOES require hardware is only: (a) a WAIT
 * whose condition is not yet satisfied and must therefore block until a
 * GPU completion interrupt drives completion.c's DPC to signal it later
 * (TODO_GPU below, and NEEDS-HARDWARE.md "Async wait completion"), and
 * (b) the eventual GPU-driven ntasi_kmd_syncobj_timeline_signal() calls
 * completion.c makes on real completion, which this file does not call.
 *
 * ==========================================================================
 * RESOLVED: SYNCOBJ_CREATE's "kind" (see kmd_syncobj.h's own "OBJECT MODEL
 * -- REVISED" and ../../README.md SS5 "Resolved gap: SYNCOBJ_CREATE's kind"
 * for the full writeup). struct drm_syncobj_create (mirrored
 * ntasi_kmd_uapi_syncobj_create) has NO kind field -- real Linux DRM
 * syncobjs are untyped at creation; a caller establishes "timeline" usage
 * only by which ioctls it happens to call afterward (VERIFIED: hk_queue.c's
 * own idiom, plain drmSyncobjCreate(flags=0) at :976 THEN
 * drmSyncobjTimelineSignal on the SAME handle ten lines later at :985-990;
 * generalized by Mesa's OWN shared init path, vk_drm_syncobj_init(),
 * src/vulkan/runtime/vk_drm_syncobj.c:47-75, which calls
 * `device->sync->create(device->sync, flags, &sobj->syncobj)` -- no kind
 * parameter exists anywhere in that call, matching util_sync_provider's own
 * `create` signature, u_sync_provider.h:16).
 *
 * kmd-syncobj-core USED TO require every object's kind to be fixed AT
 * CREATE TIME -- an invented over-constraint with no basis in the uapi or
 * in how Mesa actually uses it, not a faithful stricter reading. That has
 * been fixed AT THE SOURCE (kmd-syncobj-core itself, not here): an object
 * may now be created NTASI_KMD_SYNCOBJ_UNTYPED, and its kind is fixed,
 * permanently, by the FIRST kind-implying operation performed on it
 * afterward (signal/reset -> BINARY; submit/timeline_signal/a
 * nonzero-point transfer or wait -> TIMELINE). This driver now creates
 * every SYNCOBJ_CREATE object NTASI_KMD_SYNCOBJ_UNTYPED (the literal,
 * faithful, kind-less reading of the real ioctl) below, so a real UMD's
 * create-then-TIMELINE_SIGNAL sequence on the same handle succeeds, exactly
 * as it does on real Linux.
 * ==========================================================================
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

static NTSTATUS
AgxkmdNtStatusFromSyncStatus(int rc)
{
    switch (rc) {
    case NTASI_KMD_SYNCOBJ_OK:
        return STATUS_SUCCESS;
    case NTASI_KMD_SYNCOBJ_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND:
        return STATUS_INVALID_HANDLE;
    case NTASI_KMD_SYNCOBJ_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_KMD_SYNCOBJ_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS
AgxkmdNtStatusFromAsyncStatus(int rc)
{
    switch (rc) {
    case AGXKMD_ASYNC_OK:
        return STATUS_SUCCESS;
    case AGXKMD_ASYNC_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXKMD_ASYNC_ERR_NOT_FOUND:
        return STATUS_INVALID_HANDLE;
    case AGXKMD_ASYNC_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXKMD_ASYNC_ERR_STALE:
    case AGXKMD_ASYNC_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXKMD_ASYNC_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

NTSTATUS
AgxkmdIoctlSyncobjCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_create *args;
    NTSTATUS status;
    size_t len;
    uint32_t handle;
    int rc;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_create(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    /* UNTYPED -- the faithful, kind-less reading of the real
     * drm_syncobj_create ioctl (see the file-header "RESOLVED" note above).
     * kmd-syncobj-core commits the actual kind on first use, matching real
     * Linux DRM's own behavior (VERIFIED: hk_queue.c's create-then-
     * timeline-signal idiom). CREATE_SIGNALED (already validated above)
     * is itself a kind-implying operation for an UNTYPED object -- see
     * kmd_syncobj.h's NTASI_KMD_SYNCOBJ_CREATE_SIGNALED comment -- and is
     * handled entirely inside ntasi_kmd_syncobj_create() itself. */
    WdfSpinLockAcquire(Dev->SyncLock);
    rc = ntasi_kmd_syncobj_create(&Dev->SyncStore, NTASI_KMD_SYNCOBJ_UNTYPED, args->flags, &handle);
    WdfSpinLockRelease(Dev->SyncLock);
    if (rc != NTASI_KMD_SYNCOBJ_OK) {
        status = AgxkmdNtStatusFromSyncStatus(rc);
        WdfRequestComplete(Request, status);
        return status;
    }

    if (FileCtx->OwnedSyncCount < NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        FileCtx->OwnedSyncHandles[FileCtx->OwnedSyncCount++] = handle;

    args->handle = handle;
    WdfRequestSetInformation(Request, sizeof(*args));
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlSyncobjDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_destroy *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;
    int rc;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_destroy(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsSync(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    WdfSpinLockAcquire(Dev->SyncLock);
    rc = ntasi_kmd_syncobj_destroy(&Dev->SyncStore, args->handle);
    if (rc == NTASI_KMD_SYNCOBJ_OK) {
        WdfSpinLockAcquire(Dev->AsyncLock);
        if (agxkmd_async_forget_handle(
                &Dev->AsyncBridge, &Dev->AsyncFences,
                args->handle) != AGXKMD_ASYNC_OK)
            rc = NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
        WdfSpinLockRelease(Dev->AsyncLock);
    }
    WdfSpinLockRelease(Dev->SyncLock);
    if (rc == NTASI_KMD_SYNCOBJ_OK)
        AgxkmdSyncWaitService(Dev);
    if (rc != NTASI_KMD_SYNCOBJ_OK) {
        status = AgxkmdNtStatusFromSyncStatus(rc);
        WdfRequestComplete(Request, status);
        return status;
    }

    for (i = 0; i < FileCtx->OwnedSyncCount; i++) {
        if (FileCtx->OwnedSyncHandles[i] == args->handle) {
            FileCtx->OwnedSyncHandles[i] = FileCtx->OwnedSyncHandles[FileCtx->OwnedSyncCount - 1];
            FileCtx->OwnedSyncCount--;
            break;
        }
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/* Shared body for SIGNAL/RESET.  Binary payload replacement must not race an
 * armed GPU output, and a late bad handle must not leave an earlier array
 * element changed.  Therefore the complete array is preflighted under the
 * canonical SyncLock -> AsyncLock order before the first mutation. */
static NTSTATUS
AgxkmdSyncobjArrayApply(PAGXKMD_DEVICE_CONTEXT Dev,
                         PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request,
                         BOOLEAN Reset)
{
    struct ntasi_kmd_uapi_syncobj_array *args;
    NTSTATUS status;
    size_t len;
    uint32_t handlesLocal[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_array(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->handles, handlesLocal,
                                   (SIZE_T)args->count_handles * sizeof(uint32_t));
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    for (i = 0; i < args->count_handles; i++) {
        if (!AgxkmdFileOwnsSync(FileCtx, handlesLocal[i])) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
    }

    WdfSpinLockAcquire(Dev->SyncLock);
    WdfSpinLockAcquire(Dev->AsyncLock);

    /* Transactional validation pass: no syncobj or async binding has been
     * changed if any handle is invalid, wrong-kind, or still retained by a
     * submission. The same gate covers SIGNAL, RESET, and is shared with the
     * transfer-destination path below. */
    for (i = 0; i < args->count_handles; i++) {
        int rc = agxkmd_async_binary_mutation_preflight(
            &Dev->SyncStore, handlesLocal[i]);

        if (rc != AGXKMD_ASYNC_OK) {
            status = AgxkmdNtStatusFromAsyncStatus(rc);
            goto AgxkmdSyncobjArrayUnlock;
        }
    }

    for (i = 0; i < args->count_handles; i++) {
        int asyncRc;
        int syncRc;

        if (!Reset) {
            /* This unbinds the old immutable payload before signaling.  A
             * generic refresh alone would incorrectly signal that replaced
             * payload and release submissions which captured it earlier. */
            asyncRc = agxkmd_async_binary_signal_replace(
                &Dev->AsyncBridge, &Dev->AsyncFences, &Dev->SyncStore,
                handlesLocal[i]);
            if (asyncRc != AGXKMD_ASYNC_OK) {
                status = AgxkmdNtStatusFromAsyncStatus(asyncRc);
                goto AgxkmdSyncobjArrayUnlock;
            }
            continue;
        }

        /* RESET also replaces the current binary payload. Preflight proved
         * reset cannot fail, so detach first to keep an async-store failure
         * from changing the syncobj. */
        asyncRc = agxkmd_async_forget_handle(
                    &Dev->AsyncBridge, &Dev->AsyncFences,
                    handlesLocal[i]);
        if (asyncRc != AGXKMD_ASYNC_OK) {
            status = AgxkmdNtStatusFromAsyncStatus(asyncRc);
            goto AgxkmdSyncobjArrayUnlock;
        }
        syncRc = ntasi_kmd_syncobj_reset(
            &Dev->SyncStore, handlesLocal[i]);
        if (syncRc != NTASI_KMD_SYNCOBJ_OK) {
            status = AgxkmdNtStatusFromSyncStatus(syncRc);
            goto AgxkmdSyncobjArrayUnlock;
        }
    }

    if (!Reset) {
        bool enqueue;
        int rc = agxkmd_async_refresh(
            &Dev->AsyncBridge, &Dev->AsyncScheduler, &Dev->AsyncFences,
            &Dev->SyncStore, &enqueue);

        if (rc != AGXKMD_ASYNC_OK) {
            status = AgxkmdNtStatusFromAsyncStatus(rc);
            goto AgxkmdSyncobjArrayUnlock;
        }
        UNREFERENCED_PARAMETER(enqueue);
    }
    status = STATUS_SUCCESS;

AgxkmdSyncobjArrayUnlock:
    WdfSpinLockRelease(Dev->AsyncLock);
    WdfSpinLockRelease(Dev->SyncLock);

    if (NT_SUCCESS(status) && !Reset) {
        AgxkmdAsyncSubmissionKick(Dev);
        AgxkmdSyncWaitService(Dev);
    }

    WdfRequestComplete(Request, status);
    return status;
}

NTSTATUS
AgxkmdIoctlSyncobjSignal(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    return AgxkmdSyncobjArrayApply(
        Dev, FileCtx, Request, FALSE);
}

NTSTATUS
AgxkmdIoctlSyncobjReset(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    return AgxkmdSyncobjArrayApply(
        Dev, FileCtx, Request, TRUE);
}

NTSTATUS
AgxkmdIoctlSyncobjTimelineSignal(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                  WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_timeline_array *args;
    NTSTATUS status;
    size_t len;
    uint32_t handlesLocal[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    uint64_t pointsLocal[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_timeline_array(args, /* is_query */ false) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->handles, handlesLocal,
                                   (SIZE_T)args->count_handles * sizeof(uint32_t));
    if (NT_SUCCESS(status))
        status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->points, pointsLocal,
                                       (SIZE_T)args->count_handles * sizeof(uint64_t));
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    for (i = 0; i < args->count_handles; i++) {
        if (!AgxkmdFileOwnsSync(FileCtx, handlesLocal[i])) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
    }

    WdfSpinLockAcquire(Dev->SyncLock);
    for (i = 0; i < args->count_handles; i++) {
        int rc = ntasi_kmd_syncobj_timeline_signal(&Dev->SyncStore, handlesLocal[i], pointsLocal[i]);
        if (rc != NTASI_KMD_SYNCOBJ_OK) {
            WdfSpinLockRelease(Dev->SyncLock);
            status = AgxkmdNtStatusFromSyncStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }
    {
        bool enqueue;
        int refreshRc;

        WdfSpinLockAcquire(Dev->AsyncLock);
        refreshRc = agxkmd_async_refresh(
            &Dev->AsyncBridge, &Dev->AsyncScheduler, &Dev->AsyncFences,
            &Dev->SyncStore, &enqueue);
        WdfSpinLockRelease(Dev->AsyncLock);
        if (refreshRc != AGXKMD_ASYNC_OK) {
            WdfSpinLockRelease(Dev->SyncLock);
            WdfRequestComplete(Request,
                               STATUS_DEVICE_CONFIGURATION_ERROR);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        UNREFERENCED_PARAMETER(enqueue);
    }
    WdfSpinLockRelease(Dev->SyncLock);
    AgxkmdAsyncSubmissionKick(Dev);
    AgxkmdSyncWaitService(Dev);

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlSyncobjQuery(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_timeline_array *args;
    NTSTATUS status;
    size_t len;
    uint32_t handlesLocal[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    uint64_t pointsLocal[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    uint32_t queryFlags;
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_timeline_array(args, /* is_query */ true) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->handles, handlesLocal,
                                   (SIZE_T)args->count_handles * sizeof(uint32_t));
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    for (i = 0; i < args->count_handles; i++) {
        if (!AgxkmdFileOwnsSync(FileCtx, handlesLocal[i])) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
    }

    queryFlags = (args->flags & NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED)
                     ? NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED
                     : 0u;

    WdfSpinLockAcquire(Dev->SyncLock);
    for (i = 0; i < args->count_handles; i++) {
        int rc = ntasi_kmd_syncobj_query(&Dev->SyncStore, handlesLocal[i], queryFlags, &pointsLocal[i]);
        if (rc != NTASI_KMD_SYNCOBJ_OK) {
            WdfSpinLockRelease(Dev->SyncLock);
            status = AgxkmdNtStatusFromSyncStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }
    WdfSpinLockRelease(Dev->SyncLock);

    status = AgxkmdCopyOutToUser((PVOID)(uintptr_t)args->points, pointsLocal,
                                  (SIZE_T)args->count_handles * sizeof(uint64_t));
    WdfRequestComplete(Request, status);
    return status;
}

NTSTATUS
AgxkmdIoctlSyncobjTransfer(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_transfer *args;
    NTSTATUS status;
    size_t len;
    int rc;
    int asyncRc = AGXKMD_ASYNC_OK;
    BOOLEAN binaryDestination = FALSE;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_transfer(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsSync(FileCtx, args->src_handle) ||
        !AgxkmdFileOwnsSync(FileCtx, args->dst_handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    WdfSpinLockAcquire(Dev->SyncLock);
    WdfSpinLockAcquire(Dev->AsyncLock);

    /* A point-zero destination is binary/replacement-sensitive unless it is
     * already committed to TIMELINE. Invalid handles still flow to the core
     * operation for its precise error, without indexing outside the store. */
    if (args->dst_point == 0 && args->dst_handle != 0 &&
        args->dst_handle <= NTASI_KMD_SYNCOBJ_MAX_OBJECTS &&
        Dev->SyncStore.objects[args->dst_handle - 1u].in_use &&
        Dev->SyncStore.objects[args->dst_handle - 1u].kind !=
            NTASI_KMD_SYNCOBJ_TIMELINE) {
        binaryDestination = TRUE;
        asyncRc = agxkmd_async_binary_mutation_preflight(
            &Dev->SyncStore, args->dst_handle);
    }

    if (asyncRc != AGXKMD_ASYNC_OK) {
        WdfSpinLockRelease(Dev->AsyncLock);
        WdfSpinLockRelease(Dev->SyncLock);
        status = AgxkmdNtStatusFromAsyncStatus(asyncRc);
        WdfRequestComplete(Request, status);
        return status;
    }

    rc = ntasi_kmd_syncobj_transfer(&Dev->SyncStore, args->dst_handle, args->dst_point,
                                      args->src_handle, args->src_point, args->flags);
    if (rc == NTASI_KMD_SYNCOBJ_OK) {
        bool enqueue = false;
        int refreshRc;

        if (binaryDestination)
            refreshRc = agxkmd_async_forget_handle(
                &Dev->AsyncBridge, &Dev->AsyncFences, args->dst_handle);
        else
            refreshRc = AGXKMD_ASYNC_OK;
        if (refreshRc == AGXKMD_ASYNC_OK)
            refreshRc = agxkmd_async_refresh(
                &Dev->AsyncBridge, &Dev->AsyncScheduler, &Dev->AsyncFences,
                &Dev->SyncStore, &enqueue);
        if (refreshRc != AGXKMD_ASYNC_OK)
            rc = NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
        UNREFERENCED_PARAMETER(enqueue);
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    WdfSpinLockRelease(Dev->SyncLock);

    status = AgxkmdNtStatusFromSyncStatus(rc);
    if (NT_SUCCESS(status))
        AgxkmdAsyncSubmissionKick(Dev);
    if (NT_SUCCESS(status))
        AgxkmdSyncWaitService(Dev);
    WdfRequestComplete(Request, status);
    return status;
}

/* Shared body for WAIT/TIMELINE_WAIT. The pure syncobj core owns condition
 * evaluation; sync_wait.c binds a PENDING waiter to this exact cancellable
 * WDF request until a direct mutation, WAIT_FOR_SUBMIT publication, GPU
 * completion, cancellation, or absolute monotonic deadline terminalizes it. */
static NTSTATUS
AgxkmdSyncobjWaitEvaluate(PAGXKMD_DEVICE_CONTEXT Dev, WDFREQUEST Request,
                           const struct ntasi_kmd_syncobj_point *points, uint32_t count,
                           uint32_t flags, int64_t timeoutNanoseconds,
                           enum ntasi_agx_sync_wait_kind kind,
                           uint32_t *outFirstIndex)
{
    uint32_t waiterId;
    enum ntasi_kmd_syncobj_wait_result result;
    uint64_t deadlineNanoseconds;
    BOOLEAN startTimer = FALSE;
    int rc;
    NTSTATUS status;

    deadlineNanoseconds = timeoutNanoseconds == INT64_MAX ? UINT64_MAX :
        (timeoutNanoseconds <= 0 ? 0 : (uint64_t)timeoutNanoseconds);
    WdfSpinLockAcquire(Dev->SyncLock);
    rc = ntasi_kmd_syncobj_wait_begin(&Dev->SyncStore, points, count, flags,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiterId,
                                        &result, outFirstIndex);
    if (rc == NTASI_KMD_SYNCOBJ_OK &&
        result == NTASI_KMD_SYNCOBJ_WAIT_PENDING) {
        status = AgxkmdSyncWaitPendLocked(
            Dev, Request, waiterId, kind,
            (flags & NTASI_KMD_SYNCOBJ_WAIT_ALL) != 0,
            deadlineNanoseconds, &startTimer);
        if (status != STATUS_PENDING)
            ntasi_kmd_syncobj_wait_cancel(&Dev->SyncStore, waiterId);
    } else {
        status = AgxkmdNtStatusFromSyncStatus(rc);
    }
    if (rc == NTASI_KMD_SYNCOBJ_OK &&
        result != NTASI_KMD_SYNCOBJ_WAIT_PENDING)
        ntasi_kmd_syncobj_wait_cancel(&Dev->SyncStore, waiterId);
    WdfSpinLockRelease(Dev->SyncLock);

    if (rc != NTASI_KMD_SYNCOBJ_OK) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (result == NTASI_KMD_SYNCOBJ_WAIT_PENDING) {
        if (status != STATUS_PENDING) {
            WdfRequestComplete(Request, status);
            return status;
        }
        if (startTimer)
            AgxkmdSyncWaitStartTimer(Dev);
        if (deadlineNanoseconds == 0)
            AgxkmdSyncWaitService(Dev);
        return STATUS_PENDING;
    }

    switch (result) {
    case NTASI_KMD_SYNCOBJ_WAIT_SATISFIED:
        if ((flags & NTASI_KMD_SYNCOBJ_WAIT_ALL) == 0) {
            if (kind == NTASI_AGX_SYNC_WAIT_TIMELINE) {
                struct ntasi_kmd_uapi_syncobj_timeline_wait *args;
                size_t length;

                status = WdfRequestRetrieveOutputBuffer(
                    Request, sizeof(*args), (PVOID *)&args, &length);
                if (NT_SUCCESS(status))
                    args->first_signaled = *outFirstIndex;
            } else {
                struct ntasi_kmd_uapi_syncobj_wait *args;
                size_t length;

                status = WdfRequestRetrieveOutputBuffer(
                    Request, sizeof(*args), (PVOID *)&args, &length);
                if (NT_SUCCESS(status))
                    args->first_signaled = *outFirstIndex;
            }
            if (!NT_SUCCESS(status)) {
                WdfRequestComplete(Request, status);
                return status;
            }
        }
        WdfRequestSetInformation(
            Request, kind == NTASI_AGX_SYNC_WAIT_TIMELINE ?
                sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait) :
                sizeof(struct ntasi_kmd_uapi_syncobj_wait));
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    case NTASI_KMD_SYNCOBJ_WAIT_ENOENT:
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    case NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT:
        WdfRequestComplete(Request, STATUS_TIMEOUT);
        return STATUS_TIMEOUT;
    default:
        WdfRequestComplete(Request, STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

NTSTATUS
AgxkmdIoctlSyncobjWait(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_wait *args;
    NTSTATUS status;
    size_t len;
    uint32_t handlesLocal[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    struct ntasi_kmd_syncobj_point points[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint32_t firstIndex = 0;
    uint32_t i;
    uint32_t waitFlags;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_wait(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    /* Linux's non-timeline drm_syncobj_wait ioctl rejects AVAILABLE. Mesa
     * routes availability waits through TIMELINE_WAIT even for binary
     * Vulkan sync objects, so do not invent a binary-wait extension here. */
    if ((args->flags &
         NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->handles, handlesLocal,
                                   (SIZE_T)args->count_handles * sizeof(uint32_t));
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    for (i = 0; i < args->count_handles; i++) {
        if (!AgxkmdFileOwnsSync(FileCtx, handlesLocal[i])) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
    }
    for (i = 0; i < args->count_handles; i++) {
        points[i].handle = handlesLocal[i];
        points[i].point = 0; /* BINARY: point is ignored (kmd_syncobj.h). */
    }

    waitFlags = 0;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_ALL;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE;
    /* WAIT_DEADLINE's deadline_nsec is a scheduler hint for the waited
     * fence, not the blocking timeout. This KMD has no deadline scheduler
     * sink yet, so accept it as an explicit no-op hint; timeout_nsec alone
     * continues to control request expiry. */

    return AgxkmdSyncobjWaitEvaluate(
        Dev, Request, points, args->count_handles, waitFlags,
        args->timeout_nsec, NTASI_AGX_SYNC_WAIT_BINARY, &firstIndex);
}

NTSTATUS
AgxkmdIoctlSyncobjTimelineWait(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_syncobj_timeline_wait *args;
    NTSTATUS status;
    size_t len;
    uint32_t handlesLocal[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint64_t pointsLocal[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    struct ntasi_kmd_syncobj_point points[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint32_t firstIndex = 0;
    uint32_t i;
    uint32_t waitFlags;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (agxkmd_validate_syncobj_timeline_wait(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->handles, handlesLocal,
                                   (SIZE_T)args->count_handles * sizeof(uint32_t));
    if (NT_SUCCESS(status))
        status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->points, pointsLocal,
                                       (SIZE_T)args->count_handles * sizeof(uint64_t));
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    for (i = 0; i < args->count_handles; i++) {
        if (!AgxkmdFileOwnsSync(FileCtx, handlesLocal[i])) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
    }
    for (i = 0; i < args->count_handles; i++) {
        points[i].handle = handlesLocal[i];
        points[i].point = pointsLocal[i];
    }

    waitFlags = 0;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_ALL;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT;
    if (args->flags & NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)
        waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE;
    /* WAIT_DEADLINE is only a scheduler hint; see binary WAIT above. */

    return AgxkmdSyncobjWaitEvaluate(
        Dev, Request, points, args->count_handles, waitFlags,
        args->timeout_nsec, NTASI_AGX_SYNC_WAIT_TIMELINE, &firstIndex);
}
