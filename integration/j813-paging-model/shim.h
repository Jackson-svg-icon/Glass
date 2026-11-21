/* SPDX-License-Identifier: MIT
 *
 * A stand-in for the Windows side of DxgkDdiBuildPagingBuffer, on the host:
 * just enough WDK types, NT statuses (values from the SDK's ntstatus.h) and
 * AGXW_ADAPTER fields for the REAL code of km/AppleAgxWddmPaging.c, which
 * run.py copies unchanged from the tree into one translation unit
 * (out/gen-paging.c). The paging core (core/agxw_paging.c) is linked as is.
 * Field types follow km/AppleAgxWddm.h; only fields that code reads exist.
 */
#ifndef J813_PAGING_SHIM_H
#define J813_PAGING_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN;
typedef uint32_t ULONG, UINT, UINT32;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG, LONG64;
typedef uint64_t ULONG64, ULONGLONG, UINT64;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR, PFN_NUMBER, *PPFN_NUMBER;
typedef void *HANDLE;
typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    LONGLONG QuadPart;
} LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { uintptr_t Value; } EX_PUSH_LOCK;
typedef UCHAR KIRQL;

#define TRUE 1
#define FALSE 0
#define CONST const
#define _Use_decl_annotations_
#define _Inout_
#define _In_
#define _Out_
#define C_ASSERT(e) _Static_assert(e, #e)
#define PAGE_SIZE 4096u
#define PAGE_SHIFT 12
#define PASSIVE_LEVEL 0
#define ADDRESS_AND_SIZE_TO_SPAN_PAGES(Va, Size)                                \
    ((ULONG)((((ULONG_PTR)(Va) & (PAGE_SIZE - 1u)) + (Size) + (PAGE_SIZE - 1u)) \
             >> PAGE_SHIFT))

#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011L)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_DATA_ERROR ((NTSTATUS)0xC000003EL)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3L)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5L)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#define STATUS_INTERNAL_ERROR ((NTSTATUS)0xC00000E5L)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184L)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#define STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER ((NTSTATUS)0xC01E0001L)
#define STATUS_GRAPHICS_ALLOCATION_BUSY ((NTSTATUS)0xC01E0102L)

/* Single-threaded host: the interlocked operations are plain. */
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) *p = v; return o; }
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
#define KeMemoryBarrier() ((void)0)
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
extern KIRQL model_irql;
extern int model_lock_depth;
#define KeGetCurrentIrql() (model_irql)
#define KeEnterCriticalRegion() ((void)0)
#define KeLeaveCriticalRegion() ((void)0)
#define ExAcquirePushLockExclusive(l) ((void)(l), model_lock_depth++)
#define ExReleasePushLockExclusive(l) ((void)(l), model_lock_depth--)

/* An MDL as the paging code reads it (StartVa + ByteOffset, ByteCount, PFNs). */
#define MODEL_MDL_PAGES 256u
typedef struct _MDL {
    PVOID StartVa;
    ULONG ByteOffset;
    ULONG ByteCount;
    PFN_NUMBER Pfn[MODEL_MDL_PAGES];
} MDL, *PMDL;
#define MmGetMdlByteCount(m) ((m)->ByteCount)
#define MmGetMdlVirtualAddress(m) ((PVOID)((char *)(m)->StartVa + (m)->ByteOffset))
#define MmGetMdlPfnArray(m) ((m)->Pfn)

/* d3dkmddi.h (WDK 26100), the operation codes and the parts of
 * DXGKARG_BUILDPAGINGBUFFER the code reads, by the WDK's field names. */
typedef enum _DXGK_BUILDPAGINGBUFFER_OPERATION {
    DXGK_OPERATION_TRANSFER = 0, DXGK_OPERATION_FILL = 1, DXGK_OPERATION_DISCARD_CONTENT = 2,
    DXGK_OPERATION_READ_PHYSICAL = 3, DXGK_OPERATION_WRITE_PHYSICAL = 4,
    DXGK_OPERATION_MAP_APERTURE_SEGMENT = 5, DXGK_OPERATION_UNMAP_APERTURE_SEGMENT = 6,
    DXGK_OPERATION_SPECIAL_LOCK_TRANSFER = 7, DXGK_OPERATION_VIRTUAL_TRANSFER = 8,
    DXGK_OPERATION_VIRTUAL_FILL = 9, DXGK_OPERATION_INIT_CONTEXT_RESOURCE = 10,
    DXGK_OPERATION_UPDATE_PAGE_TABLE = 11, DXGK_OPERATION_FLUSH_TLB = 12,
    DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION = 13, DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES = 14,
    DXGK_OPERATION_NOTIFY_RESIDENCY = 15, DXGK_OPERATION_SIGNAL_MONITORED_FENCE = 16,
    DXGK_OPERATION_MAP_APERTURE_SEGMENT2 = 17, DXGK_OPERATION_NOTIFY_FENCE_RESIDENCY = 18,
    DXGK_OPERATION_MAP_MMU = 19, DXGK_OPERATION_UNMAP_MMU = 20,
    DXGK_OPERATION_NOTIFY_RESIDENCY2 = 21, DXGK_OPERATION_NOTIFY_ALLOC = 22
} DXGK_BUILDPAGINGBUFFER_OPERATION;
typedef enum { DXGK_PAGETABLEUPDATE_CPU_VIRTUAL = 0, DXGK_PAGETABLEUPDATE_GPU_VIRTUAL = 1 } DXGK_PAGETABLEUPDATE_MODE;
typedef struct { UINT SegmentId; UINT Padding; UINT64 SegmentOffset; } D3DGPU_PHYSICAL_ADDRESS;
typedef union { struct { UINT CacheCoherent : 1; UINT Reserved : 31; }; UINT Value; } DXGK_MAPAPERTUREFLAGS;
typedef struct { UINT Value; } DXGK_UPDATEPAGETABLEFLAGS;
typedef struct {
    HANDLE hDevice, hAllocation; UINT SegmentId; SIZE_T OffsetInPages, NumberOfPages;
    PMDL pMdl; DXGK_MAPAPERTUREFLAGS Flags; ULONG MdlOffset;
} DXGK_BUILDPAGINGBUFFER_MAPAPERTURESEGMENT;
typedef struct {
    HANDLE hDevice, hAllocation; UINT SegmentId; SIZE_T OffsetInPages, NumberOfPages;
    PHYSICAL_ADDRESS DummyPage;
} DXGK_BUILDPAGINGBUFFER_UNMAPAPERTURESEGMENT;
typedef struct {
    UINT PageTableLevel; DXGK_PAGETABLEUPDATE_MODE UpdateMode; UINT64 FirstPteVirtualAddress;
    DXGK_UPDATEPAGETABLEFLAGS Flags; HANDLE hAllocation, hProcess;
} DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE;
typedef struct { UINT64 RootPageTableAddress; HANDLE hProcess; } DXGK_BUILDPAGINGBUFFER_FLUSHTLB;
typedef struct { UINT Reserved; } DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL, DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL;
typedef struct _DXGKARG_BUILDPAGINGBUFFER {
    VOID *pDmaBuffer;
    UINT DmaSize;
    VOID *pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    DXGK_BUILDPAGINGBUFFER_OPERATION Operation;
    HANDLE hSystemContext;
    union {
        DXGK_BUILDPAGINGBUFFER_MAPAPERTURESEGMENT MapApertureSegment;
        DXGK_BUILDPAGINGBUFFER_UNMAPAPERTURESEGMENT UnmapApertureSegment;
        DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE UpdatePageTable;
        DXGK_BUILDPAGINGBUFFER_FLUSHTLB FlushTlb;
        DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL TransferVirtual;
        DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL FillVirtual;
    };
} DXGKARG_BUILDPAGINGBUFFER;

/* The portable cores the real code calls (linked, not modelled). */
#include "agxw_contract.h"
#include "agxw_paging.h"
#include "agxw_context.h"
#include "agxw_vm.h"
#include "agxw_uat_backend.h"
#include "agxw_backing_pool.h"
#include "agxw_hardware.h"
#include "agxw_memory.h"

/* Constants and the two ledger types, copied by run.py from km/AppleAgxWddm.h. */
#include "gen-types.h"

typedef struct _AGXW_ADAPTER AGXW_ADAPTER, *PAGXW_ADAPTER;
typedef struct _AGXW_PROCESS {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct _AGXW_PROCESS *Next;
    ULONG DeviceReferences;
    uint64_t RootPhysicalAddress;
    ULONG RootEntries;
} AGXW_PROCESS, *PAGXW_PROCESS;
typedef struct _AGXW_DEVICE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
} AGXW_DEVICE, *PAGXW_DEVICE;

struct _AGXW_ADAPTER {
    BOOLEAN Started, Stopping, HardwarePrepared;
    struct agxw_hardware_state HardwareState;
    void *Uat;
    struct agxw_uat_backend UserUat;
    struct agxw_vm_table VmTable;
    struct agxw_backing_pool_v1_partition BackingPoolPartition;
    EX_PUSH_LOCK DeviceLock;
    struct _AGXW_PROCESS *ProcessList;
    /* aperture */
    SIZE_T ApertureSegmentSize, AperturePageCount;
    PPFN_NUMBER AperturePagePfns;
    PAGXW_APERTURE_MAPPING ApertureMappings;
    ULONG ApertureMappingCapacity, ApertureMappingCount;
    uint64_t ApertureMappingGeneration;
    /* table twins */
    PAGXW_PAGE_TABLE_SHADOW PageTableShadows;
    ULONG PageTableShadowCapacity, PageTableShadowCount;
    uint64_t PageTableShadowGeneration;
    PVOID PageTableTransactionStorage;
    SIZE_T PageTableTransactionStorageSize;
    volatile LONG PageTableTransactionInUse, PageTableTransactionPrepareOrdinal, PageTableTwinReserveInUse;
    /* the failure record and counters */
    volatile LONG PagingFailureCount, PagingFailureDetail, PagingFailureLatched,
        PagingFailureLatchedDetail, PagingFailureOperation, PagingFailureStatus, PagingPoisoned;
    volatile LONG PagingUpdateAllocationOffsetHigh, PagingUpdateAllocationOffsetLow,
        PagingUpdateAllocationPresent, PagingUpdateAllocationSizeHigh, PagingUpdateAllocationSizeLow,
        PagingUpdateDriverProtectionHigh, PagingUpdateDriverProtectionLow, PagingUpdateEntryCount,
        PagingUpdateFirstPteFlagsHigh, PagingUpdateFirstPteFlagsLow, PagingUpdateFirstVaHigh,
        PagingUpdateFirstVaLow, PagingUpdateFlags, PagingUpdateLevel, PagingUpdateMode,
        PagingUpdatePteAddressHigh, PagingUpdatePteAddressLow, PagingUpdateStartIndex;
    volatile LONG VaDiagByteFreeCount, VaDiagClsCompanionCount, VaDiagClsGlobalCount,
        VaDiagClsUnknownCount, VaDiagCompanionBfCount, VaDiagCompanionTokCount, VaDiagDirty,
        VaDiagFlushTlbCount, VaDiagLastBfUptFlags, VaDiagLastBfUptInfo, VaDiagLastBfUptVaHigh,
        VaDiagLastBfUptVaLow, VaDiagLastDmaSize, VaDiagLastTokUptFlags, VaDiagLastTokUptInfo,
        VaDiagLastTokUptVaHigh, VaDiagLastTokUptVaLow, VaDiagOpMapCount, VaDiagOpOtherCount,
        VaDiagOpOtherLastCode, VaDiagOpUnmapCount, VaDiagTokenCount, VaDiagUptCount,
        VaDiagUptZeroPageCount, VaDiagUptZeroPageLevel;
    volatile LONG64 LocalSegmentRangeRejects;
};

/* What the paging code calls in other kernel files: model.c (the stand-in). */
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
BOOLEAN AgxwGetAllocationPagingPlan(PAGXW_ADAPTER Adapter, HANDLE Handle,
                                    struct agxw_allocation_plan *Plan);
BOOLEAN AgxwUsesG17Backend(const AGXW_ADAPTER *Adapter);
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter);
VOID AgxwVaDiagFlushIfDirty(PAGXW_ADAPTER Adapter, ULONG Kind);
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, uint64_t Physical);
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter);
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwMemoryPagingTransferLocked(PAGXW_ADAPTER Adapter, DXGKARG_BUILDPAGINGBUFFER *Args);
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint32_t VmId,
                                               const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *T);
NTSTATUS AgxwMemoryPagingFillVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                           const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *F);

#endif
