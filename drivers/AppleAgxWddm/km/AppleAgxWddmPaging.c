/* SPDX-License-Identifier: MIT */
/*
 * WDDM 2 CPU-virtual page-table updates for the AGX UAT.
 *
 * DXGK_PTE is a Windows description, not the hardware descriptor. VidMm
 * always describes leaf updates in 4 KiB units even though this GPU walks
 * 16 KiB pages. Four Windows entries therefore become one UAT leaf after the
 * portable paging core proves that they are physically contiguous and have
 * identical attributes. Upper levels remain one entry for one table pointer.
 *
 * The operation is deliberately transactional from VidMm's perspective:
 * every source entry is converted into nonpaged staging memory before the
 * first destination descriptor changes. Commit uses aligned atomic 64-bit
 * exchanges. Once commit starts there is no fallible operation, so an error
 * can never expose a partly validated page table. Explicit FLUSH_TLB performs
 * the required per-ASID TLBI after a memory barrier.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_compute.h"

/* Guard both the primary and optional secondary KMD driver ranges (J516c G15C
 * CLIENT_APERTURE [0x70_0000_0000, 0x71_0000_0000)); a 32 MiB leaf table can
 * overlap at most one of the two ranges. */
static int AgxwLeafUpdateProfileDriverSpan(
    const struct agxw_hardware_profile *Profile, uint64_t FirstPteVa,
    uint32_t StartIndex, uint32_t LogicalPageSize, uint32_t DestinationIndex,
    uint32_t OutputCount, uint32_t *SkipFirst, uint32_t *SkipCount)
{
    int rc = agxw_leaf_update_driver_span(
        FirstPteVa, StartIndex, LogicalPageSize, DestinationIndex, OutputCount,
        Profile->private_start, Profile->private_end, SkipFirst, SkipCount);
    if (rc == 0 && *SkipCount == 0u &&
        Profile->private2_end > Profile->private2_start) {
        rc = agxw_leaf_update_driver_span(
            FirstPteVa, StartIndex, LogicalPageSize, DestinationIndex,
            OutputCount, Profile->private2_start, Profile->private2_end,
            SkipFirst, SkipCount);
    }
    return rc;
}

/* Dynamic UMA aperture can exceed AGXW_APERTURE_SEGMENT_SIZE (up to 12 GiB).
 * AGXW_APERTURE_MAPPING_CAPACITY bounds concurrent disjoint MAP intervals
 * (262,144 allocations), while AperturePagePfns / ApertureRevokeFrames scale
 * with Adapter->AperturePageCount. */
C_ASSERT(AGXW_APERTURE_MAPPING_CAPACITY >= AGXW_APERTURE_SEGMENT_SIZE / 4096u);

struct agxw_paging_dma_token {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
};

C_ASSERT(sizeof(struct agxw_paging_dma_token) == AGXW_PAGING_DMA_TOKEN_SIZE);

#define AGXW_APERTURE_POOL_TAG 'PWGA'
#define AGXW_APERTURE_PFN_POOL_TAG 'FWGA'
#define AGXW_PAGE_TABLE_SHADOW_POOL_TAG 'SWGA'
#define AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG 'TWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG 'LWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY 16384u
#define AGXW_DXGK_PTE_KNOWN_FLAGS_MASK ((UINT64_C(1) << 19) - 1u)
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_VA_LIMIT (UINT64_C(1) << AGXW_VA_BITS)
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
/* The portable contract owns the complete 64-KiB Honeykrisp zero anchor.
 * Keep the VA-interlock triage census on that same span. */
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
/* Part 4: a request past a class A bound whose GPU off was not confirmed
 * (nothing applied; the request fails). Boot 2 (item 21): 198, no longer
 * 197, which core/agxw_paging.h gives AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT
 * (a shared surface's leaf refusal, NOT_SUPPORTED): the one exit kept every
 * 197 as this stop, so a shared refusal it should take reached
 * AgxwPagingFailClosed. Boot 178's record (197, 0xC00000BB) is the shared
 * surface's. */
#define AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED 198u
#define AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS \
    (AGXW_PAGING_MAX_STAGED_ENTRIES + 1u)

#define AGXW_PAGE_TABLE_TWIN_FREE 0u
#define AGXW_PAGE_TABLE_TWIN_PREPARED 1u
#define AGXW_PAGE_TABLE_TWIN_LIVE 2u
/* Allocate the fixed transaction reserve in bounded slabs, not 4,096
 * individual MmAllocateContiguousMemory calls.  On Windows ARM64 each call
 * can trade pages and initiate a system-wide cache sweep.  The old loop was
 * caught twice in that path during AddDevice; one boot accumulated enough
 * time at DISPATCH_LEVEL to trip 0x133.  A 4-MiB slab retains the exact same
 * 16-KiB physical-contiguity contract for all 4,096 twins with only 16
 * allocator/cache-maintenance transactions. */
#define AGXW_PAGE_TABLE_TWINS_PER_SLAB 256u
#define AGXW_PAGE_TABLE_TWIN_SLAB_COUNT \
    ((AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY + \
      AGXW_PAGE_TABLE_TWINS_PER_SLAB - 1u) / \
     AGXW_PAGE_TABLE_TWINS_PER_SLAB)

typedef struct _AGXW_PAGE_TABLE_TWIN_RECORD {
    PVOID CpuAddress;
    PHYSICAL_ADDRESS PhysicalAddress;
    ULONG State;
} AGXW_PAGE_TABLE_TWIN_RECORD, *PAGXW_PAGE_TABLE_TWIN_RECORD;

typedef struct _AGXW_PAGE_TABLE_TWIN_SLAB {
    PVOID AllocationCpuAddress;
    SIZE_T AllocationSize;
    PVOID AlignedCpuAddress;
    PHYSICAL_ADDRESS AlignedPhysicalAddress;
    ULONG FirstTwinIndex;
    ULONG TwinCount;
} AGXW_PAGE_TABLE_TWIN_SLAB, *PAGXW_PAGE_TABLE_TWIN_SLAB;

/* Records remain the first member so the existing adapter field continues to
 * point at the same array ABI while also owning the slab teardown metadata.
 * No AGXW_ADAPTER field or crash-snapshot offset needs to move. */
typedef struct _AGXW_PAGE_TABLE_TWIN_RESERVE {
    AGXW_PAGE_TABLE_TWIN_RECORD
        Records[AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY];
    AGXW_PAGE_TABLE_TWIN_SLAB
        Slabs[AGXW_PAGE_TABLE_TWIN_SLAB_COUNT];
} AGXW_PAGE_TABLE_TWIN_RESERVE, *PAGXW_PAGE_TABLE_TWIN_RESERVE;

_Static_assert(offsetof(AGXW_PAGE_TABLE_TWIN_RESERVE, Records) == 0u,
               "table-twin reserve record ABI");

/* A13: VidMm's page a new twin is built from (its CPU alias, valid during
 * this callback) and the table's level (0 leaf, 1-2 directory). Boot 2
 * (item 1): for a leaf, the GPU VA the table covers, from the UPDATE's own
 * arguments, when they give one (BaseKnown). */
typedef struct _AGXW_PAGE_TABLE_TWIN_SOURCE {
    const volatile LONG64 *Entries;
    UINT Level;
    BOOLEAN BaseKnown;
    uint64_t BaseVa;
} AGXW_PAGE_TABLE_TWIN_SOURCE, *PAGXW_PAGE_TABLE_TWIN_SOURCE;

/* Boot 2 (M3): the kinds of change (PagingWalkedChangeKind). */
#define AGXW_WALKED_CHANGE_REVOKE 0u
#define AGXW_WALKED_CHANGE_UPDATE 1u
#define AGXW_WALKED_CHANGE_DROP 2u
#define AGXW_WALKED_CHANGE_COPY 3u

/* Boot 2 (item 1): AGXW_PAGE_TABLE_SHADOW.LeafBaseState. */
#define AGXW_LEAF_BASE_UNKNOWN 0u
#define AGXW_LEAF_BASE_KNOWN 1u
#define AGXW_LEAF_BASE_MIXED 2u

typedef struct _AGXW_PAGE_TABLE_TRANSACTION_SHADOW {
    PAGXW_PAGE_TABLE_SHADOW Shadow;
    uint64_t CanonicalPhysicalAddress;
    SIZE_T BackingAperturePage;
    uint64_t BackingGeneration;
    HANDLE OwnerProcess;
    BOOLEAN NewShadow;
    BOOLEAN BackingBound;
    /* A13: built from VidMm's page, at this level; its valid entries the
     * resolution wrote invalid (counted and marked at the commit). */
    BOOLEAN Rebuilt;
    UINT RebuildLevel;
    ULONG RebuildInvalidated;
} AGXW_PAGE_TABLE_TRANSACTION_SHADOW,
    *PAGXW_PAGE_TABLE_TRANSACTION_SHADOW;

typedef struct _AGXW_PAGE_TABLE_TRANSACTION {
    PAGXW_ADAPTER Adapter;
    ULONG ShadowCount;
    ULONG ReclaimCount;
    /* Part 6 (C72): a rebuild's COPY marks, spent only at the commit: the
     * marked twins whose marks it applied exactly (up to four; beyond that
     * the marks stay, the safe direction), and the entries it wrote invalid,
     * counted and journalled at the commit. An abort leaves the marks. */
    PAGXW_PAGE_TABLE_SHADOW CopySpent[4];
    ULONG CopySpentCount;
    ULONG CopyInvalidated;
    UINT CopyLevel;
    uint64_t CopyVa;
    /* Boot 2 (item 1): the GPU VA of the leaf table the request names, from
     * its own arguments (AgxwLeafUpdateBaseVa), for a twin built from
     * VidMm's page; set by the UPDATE paths after the begin. */
    BOOLEAN LeafBaseKnown;
    uint64_t LeafBaseVa;
    UCHAR LeafInitialUnit;
    BOOLEAN ContinuedLeafInitial;
    /* Boot 2 (M3): valid entries of found twins this transaction zeroed
     * because their table changed hands (AgxwTwinZeroForNewUseLocked), and
     * the process the zeroing was for; ended with the invalidate at the
     * commit (by the UPDATE) or at the abort. */
    ULONG ChangedValid;
    HANDLE ChangedOwner;
    AGXW_PAGE_TABLE_TRANSACTION_SHADOW
        Shadow[AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS];
    PAGXW_PAGE_TABLE_SHADOW Reclaim[AGXW_PAGE_TABLE_SHADOW_CAPACITY];
} AGXW_PAGE_TABLE_TRANSACTION, *PAGXW_PAGE_TABLE_TRANSACTION;

_Static_assert(sizeof(DXGK_PTE) == 16u, "DXGK_PTE ABI drift");
_Static_assert(offsetof(DXGK_PTE, Flags) == 0u, "DXGK_PTE.Flags ABI drift");
_Static_assert(offsetof(DXGK_PTE, PageAddress) == 8u,
               "DXGK_PTE.PageAddress ABI drift");
_Static_assert(sizeof(DXGK_UPDATEPAGETABLEFLAGS) == sizeof(UINT),
               "DXGK_UPDATEPAGETABLEFLAGS ABI drift");
_Static_assert(PAGE_SIZE == AGXW_WDDM_PAGE_SIZE,
               "WDDM aperture pages must be 4 KiB");

static NTSTATUS AgxwAllocatePageTableTwinSlab(
    PAGXW_PAGE_TABLE_TWIN_SLAB Slab, ULONG FirstTwinIndex,
    ULONG TwinCount, PAGXW_PAGE_TABLE_TWIN_RECORD Records)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS raw_physical;
    PHYSICAL_ADDRESS aligned_physical;
    SIZE_T twin_bytes;
    SIZE_T allocation_size;
    SIZE_T alignment_offset;
    PVOID raw;
    PUCHAR aligned;
    ULONG index;

    if (Slab == NULL || Records == NULL || TwinCount == 0u ||
        TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
        FirstTwinIndex >= AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY ||
        TwinCount > AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY - FirstTwinIndex)
        return STATUS_INVALID_PARAMETER;
    twin_bytes = (SIZE_T)TwinCount * (SIZE_T)AGXW_PAGE_SIZE;
    if (twin_bytes / (SIZE_T)AGXW_PAGE_SIZE != (SIZE_T)TwinCount ||
        twin_bytes > MAXSIZE_T - ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE))
        return STATUS_INTEGER_OVERFLOW;
    /* Windows guarantees a page-aligned contiguous allocation.  Reserve the
     * maximum additional 12 KiB needed to align that physical run to the
     * AGX native 16-KiB page boundary, then carve fixed-size twins from it. */
    allocation_size = twin_bytes + ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE);
    lowest.QuadPart = (LONGLONG)PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = 0;
    raw = MmAllocateContiguousMemorySpecifyCache(
        allocation_size, lowest, highest, boundary, MmCached);
    if (raw == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    raw_physical = MmGetPhysicalAddress(raw);
    if (raw_physical.QuadPart <= 0) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    alignment_offset =
        ((SIZE_T)AGXW_PAGE_SIZE -
         ((SIZE_T)raw_physical.QuadPart &
          ((SIZE_T)AGXW_PAGE_SIZE - 1u))) &
        ((SIZE_T)AGXW_PAGE_SIZE - 1u);
    if (alignment_offset > allocation_size ||
        twin_bytes > allocation_size - alignment_offset) {
        MmFreeContiguousMemory(raw);
        return STATUS_INTEGER_OVERFLOW;
    }
    aligned = (PUCHAR)raw + alignment_offset;
    aligned_physical.QuadPart =
        raw_physical.QuadPart + (LONGLONG)alignment_offset;
    if (((uint64_t)aligned_physical.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)aligned_physical.QuadPart >=
            AGXW_PHYSICAL_ADDRESS_LIMIT ||
        twin_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT -
                         (uint64_t)aligned_physical.QuadPart) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(aligned, twin_bytes);
    AgxwCleanDcachePoc(aligned, twin_bytes);
    KeMemoryBarrier();
    Slab->AllocationCpuAddress = raw;
    Slab->AllocationSize = allocation_size;
    Slab->AlignedCpuAddress = aligned;
    Slab->AlignedPhysicalAddress = aligned_physical;
    Slab->FirstTwinIndex = FirstTwinIndex;
    Slab->TwinCount = TwinCount;
    for (index = 0u; index < TwinCount; index++) {
        PAGXW_PAGE_TABLE_TWIN_RECORD record =
            &Records[FirstTwinIndex + index];

        record->CpuAddress =
            aligned + (SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE;
        record->PhysicalAddress.QuadPart =
            aligned_physical.QuadPart +
            (LONGLONG)((SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE);
        record->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwAllocatePagingDmaTwin(
    PVOID *HardwareOut, PHYSICAL_ADDRESS *PhysicalOut)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    PVOID hardware;

    if (HardwareOut != NULL) {
        *HardwareOut = NULL;
    }
    if (PhysicalOut != NULL) {
        RtlZeroMemory(PhysicalOut, sizeof(*PhysicalOut));
    }
    if (HardwareOut == NULL || PhysicalOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    lowest.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    hardware = MmAllocateContiguousMemorySpecifyCache(
        (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE, lowest, highest,
        boundary, MmCached);
    if (hardware == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    physical = MmGetPhysicalAddress(hardware);
    if (physical.QuadPart <= 0 ||
        ((uint64_t)physical.QuadPart &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)physical.QuadPart >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            AGXW_PHYSICAL_ADDRESS_LIMIT -
                (uint64_t)physical.QuadPart) {
        MmFreeContiguousMemory(hardware);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(hardware, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
    KeMemoryBarrier();
    *HardwareOut = hardware;
    *PhysicalOut = physical;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwFreePagingDmaTwin(
    PVOID *Hardware, PHYSICAL_ADDRESS *PhysicalAddress)
{
    if (Hardware != NULL && *Hardware != NULL) {
        MmFreeContiguousMemory(*Hardware);
        *Hardware = NULL;
    }
    if (PhysicalAddress != NULL) {
        RtlZeroMemory(PhysicalAddress, sizeof(*PhysicalAddress));
    }
}

/* Part 6 (C70, C71): the marks a COPY leaves on a twin (AppleAgxWddm.h).
 * DeviceLock held. */
#define AGXW_TWIN_ENTRIES ((ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)))
_Static_assert(sizeof(((AGXW_PAGE_TABLE_SHADOW *)0)->CopyMarks) * 8u ==
                   AGXW_PAGE_SIZE / sizeof(uint64_t),
               "one COPY mark per entry of a 16 KiB table");

static VOID AgxwCopyMarksResetLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin)
{
    if (Twin->CopyMarkCount != 0u && Adapter != NULL)
        (VOID)InterlockedDecrement(&Adapter->PagingCopyMarkedTwins);
    Twin->CopyMarkCount = 0u;
    Twin->CopyMarkBaseVa = 0u;
    RtlZeroMemory(Twin->CopyMarks, sizeof(Twin->CopyMarks));
}

static VOID AgxwCopyMarkSetLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    const uint64_t bit = UINT64_C(1) << (Index & 63u);

    if (Index >= AGXW_TWIN_ENTRIES || (Twin->CopyMarks[Index >> 6] & bit) != 0u)
        return;
    Twin->CopyMarks[Index >> 6] |= bit;
    if (Twin->CopyMarkCount++ == 0u)
        (VOID)InterlockedIncrement(&Adapter->PagingCopyMarkedTwins);
}

static VOID AgxwCopyMarkClearLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    const uint64_t bit = UINT64_C(1) << (Index & 63u);

    if (Twin->CopyMarkCount == 0u || Index >= AGXW_TWIN_ENTRIES ||
        (Twin->CopyMarks[Index >> 6] & bit) == 0u)
        return;
    Twin->CopyMarks[Index >> 6] &= ~bit;
    if (--Twin->CopyMarkCount == 0u) {
        Twin->CopyMarkBaseVa = 0u;
        (VOID)InterlockedDecrement(&Adapter->PagingCopyMarkedTwins);
    }
}

static VOID AgxwPageTableShadowDiscardBacking(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL)
        return;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    if (twin != NULL) {
        if (twin->CpuAddress != NULL) {
            RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
            if (AgxwNeedsUatTableClean(Adapter))
                AgxwCleanDcachePoc(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        }
        if (twin->State != AGXW_PAGE_TABLE_TWIN_FREE && Adapter != NULL)
            (VOID)InterlockedDecrement(
                &Adapter->PageTableTwinReserveInUse);
        twin->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    /* Part 6: its COPY marks go with it. */
    AgxwCopyMarksResetLocked(Adapter, Shadow);
    RtlZeroMemory(Shadow, sizeof(*Shadow));
}

/* Rule A (revoke): the 16 KiB frame a valid UAT entry names, and one bit of
 * a twin's frame summary for it. */
static uint64_t AgxwUatEntryFrame(uint64_t Entry)
{
    return (Entry & NTASI_AGX_UAT_OFFSET_MASK) >> NTASI_AGX_UAT_PAGE_BITS;
}

static uint64_t AgxwFrameBloomBit(uint64_t Frame)
{
    return UINT64_C(1) << ((Frame * UINT64_C(0x9E3779B97F4A7C15)) >> 58);
}

/* The frame summary of a whole twin (2,048 entries), for a twin whose bytes
 * were copied rather than written entry by entry. */
static uint64_t AgxwTwinFrameBloom(const volatile LONG64 *Entries)
{
    uint64_t bloom = 0u;
    ULONG index;

    for (index = 0u; index < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
         index++) {
        uint64_t entry = (uint64_t)Entries[index];

        if ((entry & NTASI_AGX_UAT_PTE_VALID) != 0u)
            bloom |= AgxwFrameBloomBit(AgxwUatEntryFrame(entry));
    }
    return bloom;
}

static NTSTATUS AgxwInitializePageTableTransactionState(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG slab_index;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL ||
        Adapter->PageTableTwinReserveRecords != NULL ||
        Adapter->PageTableTransactionStorage != NULL)
        return STATUS_INVALID_PARAMETER;

    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*reserve),
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (reserve == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(reserve, sizeof(*reserve));
    records = reserve->Records;
    slabs = reserve->Slabs;
    Adapter->PageTableTwinReserveRecords = records;
    Adapter->PageTableTwinReserveCapacity =
        AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        ULONG first =
            slab_index * AGXW_PAGE_TABLE_TWINS_PER_SLAB;
        ULONG remaining =
            Adapter->PageTableTwinReserveCapacity - first;
        ULONG count = remaining < AGXW_PAGE_TABLE_TWINS_PER_SLAB
                          ? remaining
                          : AGXW_PAGE_TABLE_TWINS_PER_SLAB;

        status = AgxwAllocatePageTableTwinSlab(
            &slabs[slab_index], first, count, records);
        if (!NT_SUCCESS(status))
            return status;
    }

    Adapter->PageTableTransactionStorageSize =
        sizeof(AGXW_PAGE_TABLE_TRANSACTION);
    Adapter->PageTableTransactionStorage = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        Adapter->PageTableTransactionStorageSize,
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (Adapter->PageTableTransactionStorage == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(
        Adapter->PageTableTransactionStorage,
        Adapter->PageTableTransactionStorageSize);
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveExhaustions, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    return STATUS_SUCCESS;
}

static VOID AgxwDestroyPageTableTransactionState(PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG index;

    if (Adapter == NULL)
        return;
    if (Adapter->PageTableShadows != NULL) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[index];

            AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        }
    }
    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    slabs = reserve != NULL ? reserve->Slabs : NULL;
    for (index = 0u;
         slabs != NULL && index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         index++) {
        if (slabs[index].AllocationCpuAddress != NULL) {
            RtlZeroMemory(
                slabs[index].AlignedCpuAddress,
                (SIZE_T)slabs[index].TwinCount *
                    (SIZE_T)AGXW_PAGE_SIZE);
            MmFreeContiguousMemory(slabs[index].AllocationCpuAddress);
        }
    }
    if (reserve != NULL) {
        RtlZeroMemory(reserve, sizeof(*reserve));
        ExFreePoolWithTag(
            reserve, AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    if (Adapter->PageTableTransactionStorage != NULL) {
        RtlZeroMemory(
            Adapter->PageTableTransactionStorage,
            Adapter->PageTableTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->PageTableTransactionStorage,
            AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    Adapter->PageTableTwinReserveRecords = NULL;
    Adapter->PageTableTwinReserveCapacity = 0u;
    Adapter->PageTableTransactionStorage = NULL;
    Adapter->PageTableTransactionStorageSize = 0u;
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwInitializePagingState(PAGXW_ADAPTER Adapter)
{
    SIZE_T mapping_bytes;
    SIZE_T aperture_pfn_bytes;
    SIZE_T shadow_bytes;
    SIZE_T lookup_bytes;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->ApertureMappings != NULL ||
        Adapter->AperturePagePfns != NULL ||
        Adapter->PageTableShadows != NULL ||
        Adapter->AllocationShadowLookupBuckets != NULL ||
        Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL ||
        Adapter->ApertureSegmentSize < PAGE_SIZE ||
        (Adapter->ApertureSegmentSize & (PAGE_SIZE - 1u)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    mapping_bytes = (SIZE_T)AGXW_APERTURE_MAPPING_CAPACITY *
                    sizeof(*Adapter->ApertureMappings);
    Adapter->ApertureMappings =
        (PAGXW_APERTURE_MAPPING)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mapping_bytes, AGXW_APERTURE_POOL_TAG);
    if (Adapter->ApertureMappings == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->ApertureMappings, mapping_bytes);
    Adapter->ApertureMappingCapacity = AGXW_APERTURE_MAPPING_CAPACITY;
    Adapter->ApertureMappingCount = 0u;
    Adapter->ApertureMappingGeneration = 0u;

    Adapter->AperturePageCount =
        Adapter->ApertureSegmentSize / PAGE_SIZE;
    if (Adapter->AperturePageCount > MAXSIZE_T / sizeof(PFN_NUMBER) ||
        Adapter->AperturePageCount > MAXSIZE_T / sizeof(uint64_t)) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INTEGER_OVERFLOW;
    }
    aperture_pfn_bytes =
        Adapter->AperturePageCount * sizeof(PFN_NUMBER);
    Adapter->AperturePagePfns = (PPFN_NUMBER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, aperture_pfn_bytes,
        AGXW_APERTURE_PFN_POOL_TAG);
    if (Adapter->AperturePagePfns == NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlFillMemory(
        Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);

    shadow_bytes = (SIZE_T)AGXW_PAGE_TABLE_SHADOW_CAPACITY *
                   sizeof(*Adapter->PageTableShadows);
    Adapter->PageTableShadows =
        (PAGXW_PAGE_TABLE_SHADOW)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, shadow_bytes,
            AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
    if (Adapter->PageTableShadows == NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->PageTableShadows, shadow_bytes);
    Adapter->PageTableShadowCapacity = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    Adapter->PageTableShadowCount = 0u;
    status = AgxwInitializePageTableTransactionState(Adapter);
    if (!NT_SUCCESS(status)) {
        AgxwDestroyPagingState(Adapter);
        return status;
    }
    /* Rule A: the revoke's scratch, so an unmap never allocates. */
    Adapter->ApertureRevokeFrames = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Adapter->AperturePageCount * sizeof(uint64_t),
        AGXW_APERTURE_PFN_POOL_TAG);
    if (Adapter->ApertureRevokeFrames == NULL) {
        AgxwDestroyPagingState(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    lookup_bytes =
        (SIZE_T)AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY *
        sizeof(*Adapter->AllocationShadowLookupBuckets);
    Adapter->AllocationShadowLookupBuckets =
        (PAGXW_SHADOW_LOOKUP_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, lookup_bytes,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
    if (Adapter->AllocationShadowLookupBuckets == NULL) {
        AgxwDestroyPagingState(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(
        Adapter->AllocationShadowLookupBuckets, lookup_bytes);
    Adapter->AllocationShadowLookupCapacity =
        AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY;
    Adapter->AllocationShadowLookupCount = 0u;
    Adapter->AllocationShadowLookupGeneration = 0u;
    Adapter->UatMutationGeneration = 1u;
    Adapter->G17PrimaryWriteCache = NULL;
    /* Paging-DMA twins are process-owned. Keep the historical adapter fields
     * zero to preserve the append-only crash ABI without retaining a writable
     * alias shared by unrelated clients. */
    Adapter->PagingDmaTwinCpuAddress = NULL;
    RtlZeroMemory(&Adapter->PagingDmaTwinPhysicalAddress,
                  sizeof(Adapter->PagingDmaTwinPhysicalAddress));
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
    KeInitializeEvent(
        &Adapter->AllocationShadowSubmissionEvent,
        SynchronizationEvent, TRUE);
    /* Notification, not synchronization: several submits may be waiting on the
     * same retirement and all of them must wake. The waiter clears it while
     * holding DeviceLock, which is the same lock retirement needs, so a wake
     * cannot be lost between the clear and the wait. */
    KeInitializeEvent(
        &Adapter->PriorEventRetirementEvent, NotificationEvent, FALSE);
    (VOID)InterlockedExchange(
        &Adapter->AllocationShadowSubmissionOwned, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyPagingState(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    AgxwFreePagingDmaTwin(
        &Adapter->PagingDmaTwinCpuAddress,
        &Adapter->PagingDmaTwinPhysicalAddress);
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    if (Adapter->G17PrimaryWriteCache != NULL) {
        ExFreePoolWithTag(Adapter->G17PrimaryWriteCache, 'wPGA');
        Adapter->G17PrimaryWriteCache = NULL;
    }
    Adapter->UatMutationGeneration = 0u;
    AgxwDestroyAllocationFallbackPool(Adapter);
    if (Adapter->AllocationShadowLookupBuckets != NULL) {
        /* Entries are embedded in live allocation metadata. Normal stop
         * destroys allocations first; bucket storage owns no entry objects. */
        RtlZeroMemory(
            Adapter->AllocationShadowLookupBuckets,
            (SIZE_T)Adapter->AllocationShadowLookupCapacity *
                sizeof(*Adapter->AllocationShadowLookupBuckets));
        ExFreePoolWithTag(
            Adapter->AllocationShadowLookupBuckets,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
        Adapter->AllocationShadowLookupBuckets = NULL;
        Adapter->AllocationShadowLookupCapacity = 0u;
        Adapter->AllocationShadowLookupCount = 0u;
        Adapter->AllocationShadowLookupGeneration = 0u;
    }
    if (Adapter->PageTableShadows != NULL) {
        AgxwDestroyPageTableTransactionState(Adapter);
        RtlZeroMemory(
            Adapter->PageTableShadows,
            (SIZE_T)Adapter->PageTableShadowCapacity *
                sizeof(*Adapter->PageTableShadows));
        ExFreePoolWithTag(
            Adapter->PageTableShadows, AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
        Adapter->PageTableShadows = NULL;
        Adapter->PageTableShadowCapacity = 0u;
        Adapter->PageTableShadowCount = 0u;
    }
    if (Adapter->ApertureMappings != NULL) {
        RtlZeroMemory(
            Adapter->ApertureMappings,
            (SIZE_T)Adapter->ApertureMappingCapacity *
                sizeof(*Adapter->ApertureMappings));
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->ApertureMappingCount = 0u;
    }
    if (Adapter->ApertureRevokeFrames != NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureRevokeFrames, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->ApertureRevokeFrames = NULL;
    }
    if (Adapter->AperturePagePfns != NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns,
            Adapter->AperturePageCount * sizeof(PFN_NUMBER), 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
    }
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
}

static BOOLEAN AgxwApertureRangeValid(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T aperture_pages;

    if (Adapter == NULL || NumberOfPages == 0u ||
        Adapter->ApertureSegmentSize < PAGE_SIZE) {
        return FALSE;
    }
    aperture_pages = Adapter->ApertureSegmentSize / PAGE_SIZE;
    return OffsetInPages < aperture_pages &&
           NumberOfPages <= aperture_pages - OffsetInPages;
}

static BOOLEAN AgxwApertureRangesOverlap(
    SIZE_T FirstOffset, SIZE_T FirstPages,
    SIZE_T SecondOffset, SIZE_T SecondPages)
{
    return FirstOffset < SecondOffset + SecondPages &&
           SecondOffset < FirstOffset + FirstPages;
}

static BOOLEAN AgxwApertureMdlValid(PMDL Mdl, ULONG MdlOffset,
                                    SIZE_T NumberOfPages)
{
    ULONG byte_count;
    ULONG page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Mdl == NULL || NumberOfPages == 0u) {
        return FALSE;
    }
    byte_count = MmGetMdlByteCount(Mdl);
    if (byte_count == 0u) {
        return FALSE;
    }
    page_count = ADDRESS_AND_SIZE_TO_SPAN_PAGES(
        MmGetMdlVirtualAddress(Mdl), byte_count);
    if ((SIZE_T)MdlOffset > (SIZE_T)page_count ||
        NumberOfPages > (SIZE_T)page_count - (SIZE_T)MdlOffset) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (index = 0u; index < NumberOfPages; index++) {
        uint64_t pfn = (uint64_t)pfns[(SIZE_T)MdlOffset + index];

        if (pfn >= (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held. The PFN snapshot, unlike the callback MDL, remains
 * valid until the matching UNMAP transaction replaces it. */
static BOOLEAN AgxwApertureSnapshotMatchesLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns;
    SIZE_T page;

    if (Adapter == NULL || Adapter->AperturePagePfns == NULL ||
        OffsetInPages > Adapter->AperturePageCount ||
        NumberOfPages > Adapter->AperturePageCount - OffsetInPages ||
        !AgxwApertureMdlValid(Mdl, MdlOffset, NumberOfPages)) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (page = 0u; page < NumberOfPages; page++) {
        if (Adapter->AperturePagePfns[OffsetInPages + page] !=
            pfns[(SIZE_T)MdlOffset + page]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held and every fallible part of MAP has completed. */
static VOID AgxwApertureSnapshotMapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns = MmGetMdlPfnArray(Mdl);
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            pfns[(SIZE_T)MdlOffset + page];
    }
    KeMemoryBarrier();
}

/* DeviceLock is held and every fallible part of UNMAP has completed. Dummy
 * translations remain in the interval ledger, but deferred scanout must
 * never treat them as allocation pixels. */
static VOID AgxwApertureSnapshotUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            AGXW_APERTURE_INVALID_PFN;
    }
    KeMemoryBarrier();
}

/* DeviceLock must be held. VidMm writes parent DXGK_PTEs with the system
 * physical address of a child table's canonical CPU alias. That address can
 * be only 4 KiB aligned and its four PFNs need not be contiguous, so AGX must
 * consume the physically contiguous hardware twin instead. The canonical PA
 * is captured while VidMm's CPU alias is valid in the creating UPDATE
 * callback. Never pass a retained alias back to MmGetPhysicalAddress here:
 * VidMm may revoke that VA before a later parent update, and the PA field is
 * the ledger's durable identity. Return FALSE only for corrupt/ambiguous
 * shadow state; a successful NULL result means the address is not a
 * driver-shadowed page table. */
static BOOLEAN AgxwFindPageTableShadowByCanonicalPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    PAGXW_PAGE_TABLE_SHADOW unowned = NULL;
    ULONG index;
    ULONG active_seen = 0u;

    if (ShadowOut != NULL) {
        *ShadowOut = NULL;
    }
    if (Adapter == NULL || ShadowOut == NULL || CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->PageTableShadows == NULL) {
        return FALSE;
    }

    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_seen < Adapter->PageTableShadowCount;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        const uint64_t identity = shadow->CanonicalPhysicalAddress;

        if (!shadow->InUse) {
            continue;
        }
        active_seen++;
        if (identity == 0u ||
            (identity & (PAGE_SIZE - 1u)) != 0u ||
            identity >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (identity != CanonicalPhysical) {
            continue;
        }
        if (shadow->HardwareCpuAddress == NULL ||
            shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart &
             (AGXW_PAGE_SIZE - 1u)) != 0u ||
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >=
                AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (OwnerProcess != NULL) {
            if (shadow->OwnerProcess == OwnerProcess) {
                if (found != NULL) {
                    return FALSE;
                }
                found = shadow;
            } else if (shadow->OwnerProcess == NULL) {
                if (unowned != NULL) {
                    return FALSE;
                }
                unowned = shadow;
            }
            /* A different process is allowed to retain a distinct hardware
             * twin for the same recycled canonical PFN. */
        } else {
            if (found != NULL) {
                return FALSE;
            }
            found = shadow;
        }
    }
    *ShadowOut = found != NULL ? found : unowned;
    return TRUE;
}

/* The twin reserve's diagnostics (the reserve stays 4,096), DeviceLock
 * held: Owner's count of live twins moves by one, and a new high-water is
 * kept on the process and, when it is the largest, on the adapter with the
 * process's id (written as evidence at 1, 2, 4, ... twins). A twin of no
 * process (VidMm's own tables) and a process DestroyProcess has already
 * unlinked are not counted. */
static VOID AgxwPageTableTwinOwnerNoteLocked(
    PAGXW_ADAPTER Adapter, HANDLE Owner, BOOLEAN Added)
{
    PAGXW_PROCESS process;

    if (Adapter == NULL || Owner == NULL)
        return;
    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == Owner)
            break;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter)
        return;
    if (!Added) {
        if (process->PageTableTwins != 0u)
            process->PageTableTwins--;
        return;
    }
    process->PageTableTwins++;
    if (process->PageTableTwins <= process->PageTableTwinHighWater)
        return;
    process->PageTableTwinHighWater = process->PageTableTwins;
    if ((LONG)process->PageTableTwinHighWater <=
        Adapter->PageTableTwinProcessHighWater)
        return;
    Adapter->PageTableTwinProcessHighWater =
        (LONG)process->PageTableTwinHighWater;
    Adapter->PageTableTwinProcessHighWaterPid =
        (LONG64)(ULONG_PTR)process->OwnerProcessId;
    if ((process->PageTableTwinHighWater &
         (process->PageTableTwinHighWater - 1u)) == 0u)
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_TWINS);
}

/* The reserve could not give Owner's request a twin: the last exhaustion's
 * process (id, ordinal, its live twins) on the adapter, journalled, and the
 * evidence part due (flushed at 1, 2, 4, ... exhaustions). DeviceLock held. */
static VOID AgxwPageTableTwinExhaustedLocked(
    PAGXW_ADAPTER Adapter, HANDLE Owner, LONG Count)
{
    PAGXW_PROCESS process = NULL;
    ULONG64 process_id = 0u;
    ULONG twins = 0u;

    if (Owner != NULL) {
        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == Owner)
                break;
        }
    }
    if (process != NULL && process->Magic == AGXW_PROCESS_MAGIC &&
        process->Adapter == Adapter) {
        process_id = (ULONG64)(ULONG_PTR)process->OwnerProcessId;
        twins = process->PageTableTwins;
        Adapter->PageTableTwinExhaustionOrdinal =
            (LONG64)AgxwProcessOrdinalLocked(Adapter, Owner);
    } else {
        Adapter->PageTableTwinExhaustionOrdinal = 0;
    }
    Adapter->PageTableTwinExhaustionPid = (LONG64)process_id;
    (VOID)InterlockedExchange(
        &Adapter->PageTableTwinExhaustionProcessTwins, (LONG)twins);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_TWINS);
    if (Count > 0 && (Count & (Count - 1)) == 0)
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderJournalTwinExhausted(
        Adapter, twins,
        (ULONG)InterlockedCompareExchange(
            &Adapter->PageTableTwinReserveInUse, 0, 0),
        process_id);
}

/* DeviceLock must be held. */
static VOID AgxwReleasePageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    if (Adapter == NULL || Shadow == NULL || !Shadow->InUse) {
        return;
    }
    AgxwPageTableTwinOwnerNoteLocked(Adapter, Shadow->OwnerProcess, FALSE);
    AgxwPageTableShadowDiscardBacking(Adapter, Shadow);
    if (Adapter->PageTableShadowCount != 0u) {
        Adapter->PageTableShadowCount--;
    }
}

/* DeviceLock must be held. A KMD process object can outlive its last device
 * and the VidMm page-table allocations that device used. If VidMm recycles a
 * canonical PFN for a different process before DestroyProcess, the old
 * unbound hardware twin is stale. Reclaim it only after proving that neither
 * a device, VM slot nor published UAT root can still reach it. */
static BOOLEAN AgxwPageTableTransactionAppendReclaimLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    ULONG index;

    if (Transaction == NULL || Shadow == NULL)
        return FALSE;
    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        if (Transaction->Reclaim[index] == Shadow)
            return TRUE;
    }
    if (Transaction->ReclaimCount >=
        AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        return FALSE;
    Transaction->Reclaim[Transaction->ReclaimCount++] = Shadow;
    return TRUE;
}

/* Validate every stale canonical-PFN owner without changing the live ledger.
 * Reclaimable objects are transferred only by the final no-fail commit. */
static BOOLEAN AgxwPageTableTransactionPreflightOwnerLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE RequestedOwner)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;
    ULONG active_remaining;

    if (Transaction == NULL || Transaction->Adapter == NULL ||
        RequestedOwner == NULL)
        return TRUE;
    Adapter = Transaction->Adapter;
    if (
        Adapter->PageTableShadows == NULL) {
        return TRUE;
    }
    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    active_remaining = Adapter->PageTableShadowCount;
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_remaining != 0u;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        PAGXW_PROCESS owner = NULL;
        PAGXW_PROCESS process;
        uint32_t device_references = 0u;
        uint32_t vm_references = 0u;
        uint32_t vm_index;
        int action;

        if (!shadow->InUse) {
            continue;
        }
        active_remaining--;
        if (shadow->CanonicalPhysicalAddress != CanonicalPhysical ||
            shadow->OwnerProcess == NULL ||
            shadow->OwnerProcess == RequestedOwner) {
            continue;
        }

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess) {
                owner = process;
                break;
            }
        }
        if (owner != NULL) {
            if (owner->Magic != AGXW_PROCESS_MAGIC ||
                owner->Adapter != Adapter) {
                return FALSE;
            }
            device_references = owner->DeviceReferences;
        }
        /* Rule B: a root twin is released only at its owner's
         * DestroyProcess, never reclaimed for another process: both keep
         * their own twin. */
        if (shadow->RootOwner != NULL ||
            (owner != NULL &&
             owner->RootPhysicalAddress ==
                 (uint64_t)shadow->HardwarePhysicalAddress.QuadPart)) {
            continue;
        }
        for (vm_index = 0u; vm_index < AGXW_VM_MAX_USER_CONTEXTS;
             vm_index++) {
            const struct agxw_vm_slot *slot =
                &Adapter->VmTable.slots[vm_index];
            const struct agxw_uat_context *context =
                &Adapter->UserUat.contexts[vm_index];

            if (slot->state != AGXW_VM_SLOT_FREE &&
                slot->description.process_cookie ==
                    (uint64_t)(ULONG_PTR)shadow->OwnerProcess) {
                vm_references++;
            }
            if (context->state != AGXW_UAT_CONTEXT_FREE &&
                context->root.physical_address ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                vm_references++;
            }
        }
        action = agxw_page_table_shadow_owner_action(
            (uint64_t)(ULONG_PTR)shadow->OwnerProcess,
            (uint64_t)(ULONG_PTR)RequestedOwner,
            shadow->BackingBound ? 1u : 0u,
            device_references, vm_references);
        if (action == AGXW_SHADOW_OWNER_REFUSE) {
            return FALSE;
        }
        if (action == AGXW_SHADOW_OWNER_RECLAIM) {
            if (!AgxwPageTableTransactionAppendReclaimLocked(
                    Transaction, shadow))
                return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwFindPageTableApertureBackingLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    SIZE_T *AperturePage, uint64_t *Generation)
{
    BOOLEAN found = FALSE;
    ULONG mapping_index;

    if (AperturePage != NULL)
        *AperturePage = 0u;
    if (Generation != NULL)
        *Generation = 0u;
    if (Adapter == NULL || AperturePage == NULL || Generation == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL)
        return FALSE;
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL || mapping->Generation == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (relative = 0u;
             relative + AGXW_PAGES_PER_UAT_PAGE <=
                 mapping->NumberOfPages;
             relative++) {
            SIZE_T page = mapping->OffsetInPages + relative;

            if (((uint64_t)Adapter->AperturePagePfns[page] <<
                 PAGE_SHIFT) != CanonicalPhysical)
                continue;
            if (found)
                return FALSE;
            *AperturePage = page;
            *Generation = mapping->Generation;
            found = TRUE;
        }
    }
    return found;
}

/* DeviceLock must be held. MAP_APERTURE_SEGMENT can legally follow the first
 * CPU_VIRTUAL UPDATE_PAGE_TABLE. Bind every provisional shadow whose CPU pages
 * now resolve through the published MDL. Once bound, upper-table descriptors,
 * SetRootPageTable and exact unmap all use the stable MDL identity. */
static VOID AgxwBindProvisionalPageTableShadowsLocked(
    PAGXW_ADAPTER Adapter)
{
    ULONG index;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        SIZE_T aperture_page;
        uint64_t generation;

        if (!shadow->InUse || shadow->BackingBound) {
            continue;
        }
        if (!AgxwFindPageTableApertureBackingLocked(
                Adapter, shadow->CanonicalPhysicalAddress,
                &aperture_page, &generation)) {
            continue;
        }
        shadow->BackingAperturePage = aperture_page;
        shadow->BackingGeneration = generation;
        shadow->LastBackingAperturePage = aperture_page;
        shadow->LastBackingGeneration = generation;
        shadow->BackingBound = TRUE;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
    }
}

static NTSTATUS AgxwPageTableTransactionBeginLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (Adapter == NULL || TransactionOut == NULL ||
        Adapter->PageTableTransactionStorage == NULL ||
        Adapter->PageTableTransactionStorageSize <
            sizeof(AGXW_PAGE_TABLE_TRANSACTION) ||
        InterlockedCompareExchange(
            &Adapter->PageTableTransactionInUse, 1, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    transaction = (PAGXW_PAGE_TABLE_TRANSACTION)
        Adapter->PageTableTransactionStorage;
    /* Header only. The release path scrubs the used prefix, so the arrays are
     * already clean up to the counts, and an entry above the counts can never
     * be read. */
    transaction->ShadowCount = 0u;
    transaction->ReclaimCount = 0u;
    transaction->CopySpentCount = 0u;
    transaction->CopyInvalidated = 0u;
    transaction->LeafInitialUnit = 0u;
    transaction->ContinuedLeafInitial = FALSE;
    transaction->LeafBaseKnown = FALSE;
    transaction->LeafBaseVa = 0u;
    transaction->ChangedValid = 0u;
    transaction->ChangedOwner = NULL;
    transaction->Adapter = Adapter;
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

static PAGXW_PAGE_TABLE_TWIN_RECORD AgxwPageTableTwinReserveLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD records =
        (PAGXW_PAGE_TABLE_TWIN_RECORD)
            Adapter->PageTableTwinReserveRecords;
    ULONG index;

    for (index = 0u;
         records != NULL && index < Adapter->PageTableTwinReserveCapacity;
         index++) {
        LONG in_use;
        LONG high_water;

        if (records[index].State != AGXW_PAGE_TABLE_TWIN_FREE)
            continue;
        records[index].State = AGXW_PAGE_TABLE_TWIN_PREPARED;
        in_use = InterlockedIncrement(
            &Adapter->PageTableTwinReserveInUse);
        high_water = InterlockedCompareExchange(
            &Adapter->PageTableTwinReserveHighWater, 0, 0);
        while (in_use > high_water &&
               InterlockedCompareExchange(
                   &Adapter->PageTableTwinReserveHighWater,
                   in_use, high_water) != high_water) {
            high_water = InterlockedCompareExchange(
                &Adapter->PageTableTwinReserveHighWater, 0, 0);
        }
        return &records[index];
    }
    AgxwPageTableTwinExhaustedLocked(
        Adapter, OwnerProcess,
        InterlockedIncrement(&Adapter->PageTableTwinReserveExhaustions));
    return NULL;
}

static BOOLEAN AgxwPageTableTransactionFaultInjected(
    PAGXW_ADAPTER Adapter)
{
    LONG ordinal = InterlockedIncrement(
        &Adapter->PageTableTransactionPrepareOrdinal);
    LONG fail_after = InterlockedCompareExchange(
        &Adapter->PageTableTransactionFaultAfter, 0, 0);

    return agxw_page_table_transaction_fault_hit(
               (uint32_t)fail_after, (uint32_t)ordinal) != 0
               ? TRUE
               : FALSE;
}

static PAGXW_PAGE_TABLE_TRANSACTION_SHADOW
AgxwPageTableTransactionFindPrepared(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE OwnerProcess)
{
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW unowned = NULL;
    ULONG index;

    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->CanonicalPhysicalAddress != CanonicalPhysical)
            continue;
        if (OwnerProcess == NULL || plan->OwnerProcess == OwnerProcess)
            return plan;
        if (plan->OwnerProcess == NULL) {
            if (unowned != NULL)
                return NULL;
            unowned = plan;
        }
    }
    return unowned;
}

static BOOLEAN AgxwPageTableShadowLiveValid(
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL || !Shadow->InUse || Shadow->Prepared ||
        Shadow->HardwareCpuAddress == NULL ||
        Shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
        ((uint64_t)Shadow->HardwarePhysicalAddress.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    return twin != NULL && twin->State == AGXW_PAGE_TABLE_TWIN_LIVE &&
           twin->CpuAddress == Shadow->HardwareCpuAddress &&
           twin->PhysicalAddress.QuadPart ==
               Shadow->HardwarePhysicalAddress.QuadPart;
}

static ULONG AgxwFramesSortUnique(uint64_t *Frames, ULONG Count);

/* A13: the scratch entries of a twin build carry flags above the frame
 * number (a frame number is below 2^34): the 4 KiB parts of the frame seen
 * mapped (bits 60-63), a part under revocation (bit 59), and, for the
 * aperture VIRTUAL_TRANSFER, a frame some chunk reads (bit 57). */
#define AGXW_TWIN_BUILD_FRAME_MASK ((UINT64_C(1) << 52) - 1u)
/* Part 8 (V1): the four 4 KiB parts of a frame a VIRTUAL op's own
 * allocation maps now (AgxwApertureFramesMarkOwnedLocked). */
#define AGXW_TWIN_BUILD_OWNED_PARTS (UINT64_C(0xf) << 52)
#define AGXW_TWIN_BUILD_SOURCE (UINT64_C(1) << 57)
/* Part 8 (ruling 2): a part of the frame another allocation maps now
 * (bit 56), or an allocationless mapping (bit 58)
 * (AgxwApertureFramesMarkMappersLocked). */
#define AGXW_TWIN_BUILD_OTHER_ALLOCATION (UINT64_C(1) << 56)
#define AGXW_TWIN_BUILD_ALLOCATIONLESS (UINT64_C(1) << 58)
#define AGXW_TWIN_BUILD_REVOKING (UINT64_C(1) << 59)
#define AGXW_TWIN_BUILD_ALL_PARTS (UINT64_C(0xf) << 60)

static LONG AgxwTwinBuildFrameIndex(
    const uint64_t *Frames, ULONG Count, uint64_t Frame)
{
    ULONG low = 0u;
    ULONG high = Count;

    while (low < high) {
        ULONG mid = low + (high - low) / 2u;
        uint64_t value = Frames[mid] & AGXW_TWIN_BUILD_FRAME_MASK;

        if (value == Frame)
            return (LONG)mid;
        if (value < Frame)
            low = mid + 1u;
        else
            high = mid;
    }
    return -1;
}

/* Which of the sorted, unique 16 KiB frames Frames[0, Count) the aperture
 * backs now: for every 4 KiB page of a live entry (the PFN snapshot), the
 * part bit of its frame, and the revoking bit when the page is in the range
 * an unmap is revoking from the display. A frame is backed when all four
 * part bits are set and the revoking bit is not. The rule the A13 builder
 * and the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL share. DeviceLock held. */
static VOID AgxwApertureFramesMarkLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages;
             page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(
                Frames, Count,
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at < 0)
                continue;
            Frames[at] |= UINT64_C(1) << (60u + (uint32_t)(pfn & 3u));
            if (InterlockedCompareExchange(&Adapter->DisplayRevokeActive, 0, 0) != 0 &&
                page >= Adapter->DisplayRevokeFirstPage &&
                page - Adapter->DisplayRevokeFirstPage < Adapter->DisplayRevokePages)
                Frames[at] |= AGXW_TWIN_BUILD_REVOKING;
        }
    }
}

/* Boot 2 (item 1, a16; the independent review's C2; the delta reader's
 * widening at 7945373e): the resolver's owner bits, set by
 * AgxwApertureFramesMarkOwnerLocked. The VIRTUAL op gives bits 52-56 other
 * meanings (AGXW_TWIN_BUILD_OWNED_PARTS, _OTHER_ALLOCATION); the two never
 * share the scratch, both run under DeviceLock. */
#define AGXW_TWIN_BUILD_OWNER_PARTS (UINT64_C(0xf) << 52)
#define AGXW_TWIN_BUILD_OWNER_CONFLICT (UINT64_C(1) << 56)
/* Boot 2 (C2; C2 round 3): at levels 1-2, why a frame that is a twin is
 * refused as a table frame (AGXW_TABLE_REFUSE_*, bits 52-54; counted when an
 * entry names it). */
#define AGXW_TWIN_BUILD_REASON_SHIFT 52u
#define AGXW_TWIN_BUILD_REASON_MASK (UINT64_C(7) << AGXW_TWIN_BUILD_REASON_SHIFT)
/* An allocationless entry's owner key: its MAP generation, tagged. */
#define AGXW_TWIN_OWNER_KEY_ALLOCATIONLESS (UINT64_C(1) << 63)

static HANDLE AgxwMappingLiveOwnerLocked(PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping);
static VOID AgxwPagingWalkedChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind);
static VOID AgxwPagingChangeEndLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind, ULONG Changed, UINT Operation,
    UINT Level, uint64_t Va);
static uint64_t AgxwUatEntryFrame(uint64_t Entry);
static uint64_t AgxwFrameBloomBit(uint64_t Frame);

/* Which of the sorted, unique frames Frames[0, Count) one live owner maps
 * now, whole and in order: part k of a frame (its 4 KiB page with PFN & 3 ==
 * k) sets owner bit k when it is mapped by a live ledger entry of a live
 * allocation (its stamp found by value in the live list, and not destroyed
 * and deferred) or of an allocationless MAP, at allocation offset o + k,
 * where (owner, o) is the frame's anchor, set by the first part seen
 * (Anchors[2 at], Anchors[2 at + 1]). A part of a frame mapped by a dead or
 * destroy-pending allocation's entry, or by another owner or at another
 * offset than the anchor, sets the conflict bit. A frame is one owner's,
 * mapped now, when all four owner bits are set and the conflict bit is not.
 * The live list is asked once per ledger entry with a page in the frames
 * (FAILURE-MODES-boot2-paging F5). DeviceLock held. */
static VOID AgxwApertureFramesMarkOwnerLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, uint64_t *Anchors)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        LONG usable = -1;
        uint64_t key = 0u;
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages;
             page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            uint64_t part, offset;
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(
                Frames, Count,
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at < 0)
                continue;
            if (usable < 0) {
                if (mapping->Allocation == NULL) {
                    key = AGXW_TWIN_OWNER_KEY_ALLOCATIONLESS | mapping->Generation;
                    usable = mapping->Generation != 0u ? 1 : 0;
                } else {
                    HANDLE owner = AgxwMappingLiveOwnerLocked(Adapter, mapping);

                    key = mapping->AllocationStamp;
                    usable = owner != NULL &&
                             !AgxwAllocationDestroyPendingByLookupLocked(
                                 Adapter, owner, mapping->AllocationStamp)
                                 ? 1 : 0;
                }
            }
            part = (uint64_t)pfn & 3u;
            offset = (uint64_t)mapping->AllocationPageOffset +
                     (uint64_t)(page - mapping->OffsetInPages);
            if ((Frames[at] & AGXW_TWIN_BUILD_OWNER_CONFLICT) != 0u)
                continue;
            if (usable == 0 || offset < part) {
                Frames[at] |= AGXW_TWIN_BUILD_OWNER_CONFLICT;
                continue;
            }
            if ((Frames[at] & AGXW_TWIN_BUILD_OWNER_PARTS) == 0u) {
                Anchors[2u * (ULONG)at] = key;
                Anchors[2u * (ULONG)at + 1u] = offset - part;
            } else if (Anchors[2u * (ULONG)at] != key ||
                       Anchors[2u * (ULONG)at + 1u] != offset - part) {
                Frames[at] |= AGXW_TWIN_BUILD_OWNER_CONFLICT;
                continue;
            }
            Frames[at] |= UINT64_C(1) << (52u + (uint32_t)part);
        }
    }
}

/* Boot 2 (item 1): the GPU VA a level-0 UPDATE's table covers, from its own
 * arguments (FirstPteVirtualAddress less StartIndex logical pages, as the
 * COPY marks take it); FALSE when they give none (F2). */
static BOOLEAN AgxwLeafUpdateBaseVa(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, uint64_t LogicalPageSize, uint64_t *BaseVa)
{
    uint64_t back;

    *BaseVa = 0u;
    if (Update->PageTableLevel != 0u || LogicalPageSize == 0u ||
        (uint64_t)Update->StartIndex > UINT64_MAX / LogicalPageSize)
        return FALSE;
    back = (uint64_t)Update->StartIndex * LogicalPageSize;
    if (back > (uint64_t)Update->FirstPteVirtualAddress)
        return FALSE;
    *BaseVa = (uint64_t)Update->FirstPteVirtualAddress - back;
    return TRUE;
}

/* Boot 2 (item 1): a leaf twin written or built for the table at BaseVa.
 * A second base, or none, makes it mixed: no one's authority (F4). */
static VOID AgxwLeafTwinBaseNoteLocked(
    PAGXW_PAGE_TABLE_SHADOW Twin, BOOLEAN Known, uint64_t BaseVa)
{
    if (Twin == NULL)
        return;
    if (!Known) {
        Twin->LeafBaseState = AGXW_LEAF_BASE_MIXED;
    } else if (Twin->LeafBaseState == AGXW_LEAF_BASE_UNKNOWN) {
        Twin->LeafBaseVa = BaseVa;
        Twin->LeafBaseState = AGXW_LEAF_BASE_KNOWN;
    } else if (Twin->LeafBaseState == AGXW_LEAF_BASE_KNOWN && Twin->LeafBaseVa != BaseVa) {
        Twin->LeafBaseState = AGXW_LEAF_BASE_MIXED;
    }
}

/* Boot 2 (item 1): the authority for the leaves of OwnerProcess's table at
 * BaseVa: the live leaf twin of that process (or of no process, for the
 * paging process) last written at that base (the highest Generation, F1),
 * NULL when there is none. Rule A keeps every valid entry of a live twin
 * current: an unmap revokes every entry naming its pages, so an entry the
 * authority still holds names a frame mapped, since the UPDATE that wrote
 * it for this address, by the allocation it was written for, at the offset
 * it was written for. A twin being built is Prepared, not InUse, so it is
 * never its own authority. DeviceLock held. */
static const volatile LONG64 *AgxwLeafTwinAuthorityLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t BaseVa)
{
    PAGXW_PAGE_TABLE_SHADOW best = NULL;
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (!shadow->InUse || shadow->Prepared || shadow->HardwareCpuAddress == NULL ||
            shadow->OwnerProcess != OwnerProcess || shadow->TableLevel != 0u ||
            shadow->LeafBaseState != AGXW_LEAF_BASE_KNOWN || shadow->LeafBaseVa != BaseVa)
            continue;
        if (best == NULL || shadow->Generation > best->Generation)
            best = shadow;
    }
    return best != NULL ? (const volatile LONG64 *)best->HardwareCpuAddress : NULL;
}

/* Boot 2 (C2 round 3; the coordinator's rule A, FAILURE-MODES-boot2-paging.md
 * section 9): why a table pointer is not admitted. */
#define AGXW_TABLE_ADMIT 0u
#define AGXW_TABLE_REFUSE_UNOWNED 1u
#define AGXW_TABLE_REFUSE_OWNER 2u
#define AGXW_TABLE_REFUSE_LEVEL 3u
#define AGXW_TABLE_REFUSE_ROOT 4u

/* Rule A: a twin's recorded level, the one its own UPDATEs gave it (TableUnit
 * set) or the one the door that created, claimed, zeroed or re-purposed it
 * recorded (LevelRecorded). FALSE: none is recorded. */
static BOOLEAN AgxwTwinLevelLocked(const AGXW_PAGE_TABLE_SHADOW *Twin, UINT *Level)
{
    *Level = Twin->TableLevel;
    return Twin->TableUnit != 0u || Twin->LevelRecorded ? TRUE : FALSE;
}

/* Rule A: Twin is somebody's root: recorded as one (RootOwner), or named by
 * a live process's root record. DeviceLock held. */
static BOOLEAN AgxwTwinIsRootLocked(PAGXW_ADAPTER Adapter, const AGXW_PAGE_TABLE_SHADOW *Twin)
{
    PAGXW_PROCESS process;

    if (Twin->RootOwner != NULL)
        return TRUE;
    for (process = Adapter->ProcessList; process != NULL; process = process->Next) {
        if (process->RootPhysicalAddress != 0u &&
            process->RootPhysicalAddress == (uint64_t)Twin->HardwarePhysicalAddress.QuadPart)
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (C2 round 3): the one admission of a table pointer, on every door
 * (rule A). A valid entry at level Level (1 or 2) of a twin owned by Process
 * may name Child only if Child's owner is Process, Child's recorded level is
 * Level - 1, and Child is nobody's root. A twin with no owner or no recorded
 * level qualifies only when this same transaction created it or claimed it
 * empty for Process at that level (CreatedOrClaimedHere, given only by the
 * segment-0 door D1). For the paging process (Process NULL) the admission is
 * rule E's: any twin not recorded as a process's root; D1 adds one thing for
 * it, a child whose recorded level does not match is re-purposed (un-named,
 * zeroed, recorded at the level below) rather than adopted. Returns
 * AGXW_TABLE_ADMIT or the reason. DeviceLock held. */
static ULONG AgxwTableChildAdmitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level, const AGXW_PAGE_TABLE_SHADOW *Child,
    BOOLEAN CreatedOrClaimedHere)
{
    UINT recorded;

    if (Process == NULL)
        return Child->RootOwner != NULL ? AGXW_TABLE_REFUSE_ROOT : AGXW_TABLE_ADMIT;
    if (AgxwTwinIsRootLocked(Adapter, Child))
        return AGXW_TABLE_REFUSE_ROOT;
    if (Child->OwnerProcess == NULL)
        return CreatedOrClaimedHere ? AGXW_TABLE_ADMIT : AGXW_TABLE_REFUSE_UNOWNED;
    if (Child->OwnerProcess != Process)
        return AGXW_TABLE_REFUSE_OWNER;
    if (CreatedOrClaimedHere)
        return AGXW_TABLE_ADMIT;
    if (Level == 0u || !AgxwTwinLevelLocked(Child, &recorded) || recorded + 1u != Level)
        return AGXW_TABLE_REFUSE_LEVEL;
    return AGXW_TABLE_ADMIT;
}

/* Rule C's census: a table pointer refused, by reason (AgxwP8UnownedTwinRefused
 * first, then another owner, a wrong level, a root). DeviceLock held. */
static VOID AgxwTableRefusalNoteLocked(PAGXW_ADAPTER Adapter, ULONG Reason)
{
    switch (Reason) {
    case AGXW_TABLE_REFUSE_UNOWNED:
        (VOID)InterlockedIncrement(&Adapter->PagingUnownedTwinRefused);
        break;
    case AGXW_TABLE_REFUSE_OWNER:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedOwner);
        break;
    case AGXW_TABLE_REFUSE_LEVEL:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedLevel);
        break;
    case AGXW_TABLE_REFUSE_ROOT:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedRoot);
        break;
    default:
        return;
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
}

/* The doors' census by form (segment 0 created or found, aperture found),
 * written with the census at most once a second. DeviceLock held. */
static VOID AgxwTableDoorNoteLocked(volatile LONG *Counter, PAGXW_ADAPTER Adapter)
{
    (VOID)InterlockedIncrement(Counter);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
}

/* A13 (the coordinator's fix direction, 2026-11-21): the one construction
 * path for the contents of a twin built from VidMm's page (a table seen
 * first by a non-initial UPDATE, a table VidMm restored at another page, a
 * recycled page). Nothing is copied as is: VidMm's entries are read once
 * into the twin, which is not reachable yet, and each valid one is kept only
 * if the UPDATE path could give it to this twin now.
 *   - A leaf (level 0) names a 16 KiB frame. It is kept when all four of the
 *     frame's 4 KiB pages are mapped in the aperture now (the PFN snapshot of
 *     a live entry) and none is in the range an unmap is revoking from the
 *     display, and (boot 2, item 1) all four are one live owner's, in order
 *     (AgxwApertureFramesMarkOwnerLocked: a live, not destroy-pending
 *     allocation's entries at consecutive offsets, or one allocationless
 *     MAP's), and, for a twin built from VidMm's page, the authority for the
 *     table's address (AgxwLeafTwinAuthorityLocked: our twin last written at
 *     that GPU VA, which rule A keeps current) holds exactly the same entry
 *     at the same index. So the frame is mapped now, for the allocation and
 *     address the entry stands for. A build with no authority keeps no
 *     aperture leaf. Or the leaf names this process's paging DMA twin; or, on
 *     the non-G17 adapter, the local memory segment (the segment rule A does
 *     not cover, which the UPDATE path resolves there).
 *   - A table pointer (levels 1-2) is kept when the one admission
 *     (AgxwTableChildAdmitLocked, rule A; boot 2, C2 round 3) admits the
 *     live twin it names: for a process, its own twin only, recorded at the
 *     level below, nobody's root; each refusal counted by reason (an unowned
 *     twin PagingUnownedTwinRefused, another owner, a wrong level, a root).
 *     For the paging process (no process), any live twin that is not a
 *     process's root, so an unowned twin or a process's non-root twin (rule
 *     E). That is harmless to what the GPU reaches: the GPU never walks the
 *     paging process's tree. One exception is not about the GPU's reach: a
 *     client's twin the paging process names (admitted here, or mapped as
 *     data by its initial-table leaf) that the client then re-purposes at
 *     another level, or claims, is un-named from the paging process's tree
 *     with the hole state set (PagingSystemNotEstablished), which arms COPY's
 *     GPU off (rule B, condition (b); the delta reader at df9d4936, N-4).
 *     And no user tree names a system twin, since every door that writes a
 *     table pointer into a process's twin (the rebuild and COPY here, UPDATE
 *     by aperture through the same admission, UPDATE by segment 0, which
 *     claims an unowned twin empty for the process first) takes the
 *     process's own twins only; the root bind and SetRoot take only the
 *     process's own root, and the device-VM mapper names no twin.
 * Everything else is written invalid and counted; the caller marks the
 * process at the commit. VidMm's revoked or freed pages, another process's
 * tables and stale entries of a recycled page therefore never enter a twin.
 * Without the scratch (the adapter not started) nothing is kept. DeviceLock
 * held; the scratch is the revoke's (both run under DeviceLock). */
/* The resolver of the one construction path (A13), on Entries[0, Count) of
 * a table of level Level owned by OwnerProcess: each valid entry is kept
 * only if the UPDATE path could give it now; the rest are written invalid.
 * Its rules are the ones stated above. Used by the builder and by
 * COPY_PAGE_TABLE_ENTRIES (part 4). Boot 2 (item 1): with AuthorityRequired
 * (the builder) a leaf is kept only where Authority, the twin last written
 * for the table's address, holds exactly the same entry at the same index
 * (Authority NULL: no aperture leaf is kept); COPY's entries are its own
 * live twin's, which rule A keeps current, so COPY passes FALSE. Returns
 * the entries written invalid. DeviceLock held. */
static ULONG AgxwTwinEntriesResolveLocked(
    PAGXW_ADAPTER Adapter, volatile LONG64 *Twin, ULONG Count, UINT Level,
    HANDLE OwnerProcess, BOOLEAN AuthorityRequired, const volatile LONG64 *Authority)
{
    const ULONG entries = Count;
    const ULONG table_entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    /* The owner pass's anchors, above the frames in the scratch (F6). */
    uint64_t *anchors = frames != NULL && entries <= table_entries &&
                                Adapter->AperturePageCount >= 3u * (SIZE_T)table_entries
                            ? frames + table_entries
                            : NULL;
    uint64_t dma_twin = 0u;
    BOOLEAN has_dma_twin = FALSE;
    ULONG count = 0u;
    ULONG invalidated = 0u;
    ULONG index;

    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Twin[index];

        if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u)
            Twin[index] = 0;
        else if (frames != NULL)
            frames[count++] = AgxwUatEntryFrame(value);
    }
    if (frames != NULL && count != 0u) {
        count = AgxwFramesSortUnique(frames, count);
        if (Level == 0u) {
            AgxwApertureFramesMarkLocked(Adapter, frames, count);
            if (anchors != NULL)
                AgxwApertureFramesMarkOwnerLocked(Adapter, frames, count, anchors);
            has_dma_twin = OwnerProcess != NULL &&
                           AgxwProcessPagingDmaTwinLocked(Adapter, OwnerProcess, &dma_twin) &&
                           dma_twin != 0u;
        } else {
            for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
                PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
                LONG at;

                ULONG reason;

                if (!shadow->InUse || shadow->HardwarePhysicalAddress.QuadPart <= 0)
                    continue;
                at = AgxwTwinBuildFrameIndex(
                    frames, count,
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS);
                if (at < 0)
                    continue;
                /* Boot 2 (C2, then C2 round 3, D3 and D4): the one admission
                 * without create or claim. Under a process's directory only
                 * that process's own twins, recorded at the level below and
                 * nobody's root, are table frames; the reason of a refusal
                 * is kept to be counted. The paging process (OwnerProcess
                 * NULL) keeps any twin not recorded as a process's root
                 * (rule E); the GPU never walks the paging process's tree. */
                reason = AgxwTableChildAdmitLocked(Adapter, OwnerProcess, Level, shadow, FALSE);
                if (reason != AGXW_TABLE_ADMIT) {
                    frames[at] |= (uint64_t)reason << AGXW_TWIN_BUILD_REASON_SHIFT;
                    continue;
                }
                frames[at] |= AGXW_TWIN_BUILD_ALL_PARTS;
            }
        }
    }
    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Twin[index];
        uint64_t frame;
        LONG at;
        BOOLEAN keep = FALSE;

        if (value == 0u)
            continue;
        frame = AgxwUatEntryFrame(value);
        at = frames != NULL ? AgxwTwinBuildFrameIndex(frames, count, frame) : -1;
        if (at >= 0 && (frames[at] & AGXW_TWIN_BUILD_ALL_PARTS) == AGXW_TWIN_BUILD_ALL_PARTS &&
            (frames[at] & AGXW_TWIN_BUILD_REVOKING) == 0u &&
            (Level != 0u ||
             (anchors != NULL &&
              (frames[at] & AGXW_TWIN_BUILD_OWNER_PARTS) == AGXW_TWIN_BUILD_OWNER_PARTS &&
              (frames[at] & AGXW_TWIN_BUILD_OWNER_CONFLICT) == 0u &&
              (!AuthorityRequired ||
               (Authority != NULL && (uint64_t)Authority[index] == value)))))
            keep = TRUE;
        else if (Level == 0u && has_dma_twin &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) >= dma_twin &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) - dma_twin < (uint64_t)AGXW_WDDM_LARGE_PAGE_SIZE)
            keep = TRUE;
        else if (Level == 0u &&
                 (!AgxwUsesAgx3Backend(Adapter) || AgxwG17LocalPoolReady(Adapter)) &&
                 Adapter->BackingPoolPartition.vidmm_local_size != 0u &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) >= Adapter->BackingPoolPartition.vidmm_local_base &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) - Adapter->BackingPoolPartition.vidmm_local_base <
                     Adapter->BackingPoolPartition.vidmm_local_size &&
                 (!AgxwUsesAgx3Backend(Adapter) || !AuthorityRequired ||
                  (Authority != NULL && (uint64_t)Authority[index] == value)))
            keep = TRUE;
        if (!keep) {
            /* Boot 2 (C2; C2 round 3, rule C): a pointer to a twin the
             * admission refused is counted by reason. */
            if (Level != 0u && at >= 0)
                AgxwTableRefusalNoteLocked(
                    Adapter, (ULONG)((frames[at] & AGXW_TWIN_BUILD_REASON_MASK) >>
                                     AGXW_TWIN_BUILD_REASON_SHIFT));
            Twin[index] = 0;
            invalidated++;
        }
    }
    return invalidated;
}

static ULONG AgxwPageTableTwinBuildLocked(
    PAGXW_ADAPTER Adapter, volatile LONG64 *Twin,
    const AGXW_PAGE_TABLE_TWIN_SOURCE *Source, HANDLE OwnerProcess)
{
    const ULONG entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    /* Boot 2 (item 1): our twin last written for this table's address. */
    const volatile LONG64 *authority =
        Source->Level == 0u && Source->BaseKnown
            ? AgxwLeafTwinAuthorityLocked(Adapter, OwnerProcess, Source->BaseVa)
            : NULL;
    ULONG index;

    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Source->Entries[index];

        Twin[index] = (value & NTASI_AGX_UAT_PTE_VALID) != 0u ? (LONG64)value : 0;
    }
    return AgxwTwinEntriesResolveLocked(Adapter, Twin, entries, Source->Level, OwnerProcess, TRUE,
                                        authority);
}

static NTSTATUS AgxwPageTableTransactionPrepareNewLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, const AGXW_PAGE_TABLE_TWIN_SOURCE *Source,
    HANDLE OwnerProcess, BOOLEAN BackingBound,
    SIZE_T BackingAperturePage, uint64_t BackingGeneration,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    PAGXW_PAGE_TABLE_TWIN_RECORD twin = NULL;
    ULONG rebuild_invalidated = 0u;
    ULONG index;

    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (AgxwPageTableTransactionFaultInjected(Adapter))
        return STATUS_INSUFFICIENT_RESOURCES;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        if (!Adapter->PageTableShadows[index].InUse &&
            !Adapter->PageTableShadows[index].Prepared) {
            shadow = &Adapter->PageTableShadows[index];
            break;
        }
    }
    if (shadow == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    shadow->Prepared = TRUE;
    /* Part 6: a twin is made with no COPY marks. */
    AgxwCopyMarksResetLocked(Adapter, shadow);
    twin = AgxwPageTableTwinReserveLocked(Adapter, OwnerProcess);
    if (twin == NULL) {
        AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    shadow->TwinRecord = twin;
    shadow->HardwareCpuAddress = twin->CpuAddress;
    shadow->HardwarePhysicalAddress = twin->PhysicalAddress;
    /* A13: never a copy. Built from VidMm's page through the resolution
     * (AgxwPageTableTwinBuildLocked), or zeroed. */
    if (Source != NULL && Source->Entries != NULL)
        rebuild_invalidated = AgxwPageTableTwinBuildLocked(
            Adapter, (volatile LONG64 *)twin->CpuAddress, Source, OwnerProcess);
    else
        RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    if (AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    /* Rule A: the twin's frame summary starts from what it now holds. */
    shadow->LeafFrameBloom =
        Source != NULL && Source->Entries != NULL
            ? AgxwTwinFrameBloom((const volatile LONG64 *)twin->CpuAddress)
            : 0u;
    shadow->LeafSummaryValid = TRUE;
    /* Boot 2 (item 1): a twin built for a leaf table's address covers it. */
    if (Source != NULL && Source->Entries != NULL && Source->Level == 0u)
        AgxwLeafTwinBaseNoteLocked(shadow, Source->BaseKnown, Source->BaseVa);
    shadow->CanonicalPhysicalAddress = CanonicalPhysical;
    shadow->OwnerProcess = OwnerProcess;
    shadow->BackingBound = BackingBound;
    shadow->BackingAperturePage = BackingAperturePage;
    shadow->BackingGeneration = BackingGeneration;
    if (BackingBound && BackingGeneration != 0u) {
        shadow->LastBackingAperturePage = BackingAperturePage;
        shadow->LastBackingGeneration = BackingGeneration;
    }
    shadow->Prepared = TRUE;

    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->BackingAperturePage = BackingAperturePage;
    plan->BackingGeneration = BackingGeneration;
    plan->OwnerProcess = OwnerProcess;
    plan->NewShadow = TRUE;
    plan->BackingBound = BackingBound;
    plan->Rebuilt = Source != NULL && Source->Entries != NULL ? TRUE : FALSE;
    plan->RebuildLevel = Source != NULL ? Source->Level : 0u;
    plan->RebuildInvalidated = rebuild_invalidated;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

/* Part 8 (C1; the independent review's C1, FAILURE-MODES B29-B33): a twin
 * found for a request whose table changed hands is zeroed, and its level
 * set to the request's: an InitialUpdate of a found twin (the table is new
 * to VidMm), a process's claim of an unowned (system) twin, a change of
 * level. Its old entries are never walked again; a GPU walk of a parent
 * that still names it faults. Its COPY marks and frame summary go too. The
 * request then writes what VidMm asked. Counted. DeviceLock held. */
static ULONG AgxwTwinZeroForNewUseLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, LONG Level, volatile LONG *Counter)
{
    const volatile LONG64 *entries;
    ULONG valid = 0u;
    ULONG index;

    if (Twin == NULL || Twin->HardwareCpuAddress == NULL)
        return 0u;
    /* Boot 2 (M3): a twin found for the request may still be reachable; its
     * valid entries removed here are a change, invalidated at its end. */
    entries = (const volatile LONG64 *)Twin->HardwareCpuAddress;
    for (index = 0u; index < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
        if (((uint64_t)entries[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
            valid++;
    }
    RtlZeroMemory(Twin->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    if (AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc(Twin->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    KeMemoryBarrier();
    Twin->LeafFrameBloom = 0u;
    Twin->LeafSummaryValid = TRUE;
    Twin->TableLevel = Level >= 0 ? (UCHAR)Level : 0u;
    Twin->TableUnit = 0u;
    Twin->LeafInitialUnit = 0u;
    /* C2 round 4 (N-2): if VidMm moved a process's root elsewhere and is now
     * reusing the old root's page at a non-root level (or a claim), clear its
     * stale RootOwner so the new root can admit it as a child table. */
    if (Twin->RootOwner != NULL && (Level < 0 || Level != 2)) {
        BOOLEAN still_root = FALSE;
        PAGXW_PROCESS proc_entry;

        for (proc_entry = Adapter->ProcessList; proc_entry != NULL; proc_entry = proc_entry->Next) {
            if ((HANDLE)proc_entry == Twin->RootOwner &&
                proc_entry->RootPhysicalAddress == (uint64_t)Twin->HardwarePhysicalAddress.QuadPart) {
                still_root = TRUE;
                break;
            }
        }
        if (!still_root)
            Twin->RootOwner = NULL;
    }
    /* C2 round 3 (rule A): zeroed for a known level, it is recorded; a claim
     * (Level -1) leaves it to the claiming door. */
    Twin->LevelRecorded = Level >= 0 ? TRUE : FALSE;
    /* Boot 2 (item 1, F3): no longer the authority for its old address. */
    Twin->LeafBaseVa = 0u;
    Twin->LeafBaseState = AGXW_LEAF_BASE_UNKNOWN;
    AgxwCopyMarksResetLocked(Adapter, Twin);
    (VOID)InterlockedIncrement(Counter);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    return valid;
}

/* Rule B's events (boot 2, C2 round 3). */
#define AGXW_UNNAME_RECLAIM 0u
#define AGXW_UNNAME_CLAIM 1u
#define AGXW_UNNAME_LEVEL 2u
#define AGXW_UNNAME_RELEASE 3u

/* Boot 2 (M4, then C2 round 3: rule B, one un-naming routine for every
 * event). Before a twin changes hands (a claim), changes level, is reclaimed
 * or is released (DestroyProcess), every valid entry of every other live twin
 * that names one of the 16 KiB frames Frames[0, Count) (sorted, unique) is
 * written invalid: directories, roots, and the paging process's leaves (its
 * initial-table leaf names a twin as data). Skipped: Self (a single twin's
 * event), the twins of Releasing (released together), and a leaf twin whose
 * frame summary shares no bit with Bloom; every other twin is scanned whole
 * (2,048 words, a binary search over Frames per valid entry).
 *   - A process's twin that named one is marked (rule B detail 40) and
 *     journalled, once, as M4 marked; at a release that is an anomaly (rule A
 *     forbids it) and counted on its own (PagingReleaseClientNamed).
 *   - The paging process's entries: at a release counted
 *     (PagingReleaseSystemUnnamed) and nothing else (condition (a)); at a
 *     claim or a level change, an anomaly, the conservative setting: the
 *     paging process's hole state (PagingSystemNotEstablished), the one
 *     exit's, since COPY and the VIRTUAL plan read that tree for live
 *     clients' tables (condition (b)); at a reclaim counted, as M4 did.
 *   - Counted by event (PagingReclaimNamesInvalidated, PagingUnnamedClaim,
 *     PagingUnnamedLevel), and the change ended with the invalidate once, with
 *     no process (the owners are marked above; L9).
 * Returns the entries written invalid. No allocation, nothing can fail.
 * DeviceLock held. */
/* C2 round 4 (N-1): TRUE when Target is reachable from OwnerProcess's live
 * RootPhysicalAddress (the root itself, a level-1 directory named by it, or a
 * level-0 table named by one of those level-1 directories). Bounded 3-level
 * walk over live twins; detached stale parents return FALSE. DeviceLock held. */
static BOOLEAN AgxwShadowReachableFromRootLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW Target)
{
    PAGXW_PROCESS owner = NULL;
    PAGXW_PAGE_TABLE_SHADOW root = NULL;
    uint64_t target_frame;
    const volatile LONG64 *root_entries;
    ULONG index;
    ULONG entry;

    if (Adapter == NULL || OwnerProcess == NULL || Target == NULL ||
        Adapter->PageTableShadows == NULL || Target->HardwarePhysicalAddress.QuadPart <= 0)
        return FALSE;
    for (owner = Adapter->ProcessList; owner != NULL; owner = owner->Next) {
        if ((HANDLE)owner == OwnerProcess)
            break;
    }
    if (owner == NULL || owner->RootPhysicalAddress == 0u)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW s = &Adapter->PageTableShadows[index];

        if (s->InUse && s->HardwareCpuAddress != NULL &&
            (uint64_t)s->HardwarePhysicalAddress.QuadPart == owner->RootPhysicalAddress) {
            root = s;
            break;
        }
    }
    if (root == NULL)
        return FALSE;
    if (Target == root)
        return TRUE;
    target_frame = (uint64_t)Target->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    root_entries = (const volatile LONG64 *)root->HardwareCpuAddress;
    for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
        uint64_t val = (uint64_t)root_entries[entry];
        uint64_t dir_frame;

        if ((val & NTASI_AGX_UAT_PTE_VALID) == 0u)
            continue;
        dir_frame = AgxwUatEntryFrame(val);
        if (dir_frame == target_frame)
            return TRUE;
        if (Target->TableLevel == 0u || !Target->LevelRecorded) {
            for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
                PAGXW_PAGE_TABLE_SHADOW dir = &Adapter->PageTableShadows[index];
                const volatile LONG64 *dir_entries;
                ULONG d;

                if (!dir->InUse || dir->HardwareCpuAddress == NULL ||
                    ((uint64_t)dir->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS) !=
                        dir_frame)
                    continue;
                dir_entries = (const volatile LONG64 *)dir->HardwareCpuAddress;
                for (d = 0u; d < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); d++) {
                    uint64_t dval = (uint64_t)dir_entries[d];

                    if ((dval & NTASI_AGX_UAT_PTE_VALID) != 0u &&
                        AgxwUatEntryFrame(dval) == target_frame)
                        return TRUE;
                }
                break;
            }
        }
    }
    return FALSE;
}

static ULONG AgxwTwinFramesUnnameLocked(
    PAGXW_ADAPTER Adapter, const uint64_t *Frames, ULONG Count, uint64_t Bloom,
    PAGXW_PAGE_TABLE_SHADOW Self, HANDLE Releasing, ULONG Event)
{
    uint64_t low;
    uint64_t high;
    ULONG total = 0u;
    ULONG index;

    if (Count == 0u || Frames == NULL || Adapter->PageTableShadows == NULL)
        return 0u;
    low = Frames[0];
    high = Frames[Count - 1u];
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        volatile LONG64 *entries;
        ULONG named = 0u;
        ULONG entry;

        /* The coordinator's ruling on merge 9: the summary is used only for
         * a twin known to be a leaf (level 0 with a leaf unit). Any other twin
         * (a directory, a root, a level never recorded or mixed) is scanned
         * whole. The device-VM mapper's unrecorded stores, leaves and table
         * pointers alike, cannot hide a name: its pages come from an
         * allocator that never frees, and no reserve twin sits inside them
         * (frame disjointness). */
        if (!shadow->InUse || shadow == Self || shadow->HardwareCpuAddress == NULL ||
            (Releasing != NULL && shadow->OwnerProcess == Releasing) ||
            (shadow->LeafSummaryValid && shadow->TableLevel == 0u &&
             (shadow->TableUnit == 1u || shadow->TableUnit == 2u) &&
             (shadow->LeafFrameBloom & Bloom) == 0u))
            continue;
        entries = (volatile LONG64 *)shadow->HardwareCpuAddress;
        for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
            uint64_t value = (uint64_t)entries[entry];
            uint64_t frame;

            if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u)
                continue;
            frame = AgxwUatEntryFrame(value);
            if (frame < low || frame > high || AgxwTwinBuildFrameIndex(Frames, Count, frame) < 0)
                continue;
            entries[entry] = 0;
            if (shadow->TableLevel == 0u && shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
                AgxwG17TraceLeafEdit(Adapter, shadow, shadow->LeafBaseVa + entry * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                                     1u, 'T', (UCHAR)Event, NULL, 0u, 0u);
            named++;
        }
        if (named == 0u)
            continue;
        if (AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        KeMemoryBarrier();
        total += named;
        if (Event == AGXW_UNNAME_RECLAIM)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingReclaimNamesInvalidated, (LONG)named);
        else if (Event == AGXW_UNNAME_CLAIM)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingUnnamedClaim, (LONG)named);
        else if (Event == AGXW_UNNAME_LEVEL)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingUnnamedLevel, (LONG)named);
        if (shadow->OwnerProcess == NULL) {
            if (Event == AGXW_UNNAME_RELEASE)
                (VOID)InterlockedExchangeAdd(&Adapter->PagingReleaseSystemUnnamed, (LONG)named);
            else if (Event == AGXW_UNNAME_CLAIM ||
                     (Event == AGXW_UNNAME_LEVEL && (Self == NULL || Self->OwnerProcess == NULL)))
                /* C2 round 4 (N-4): rule E permits the paging process to name
                 * a client twin; that client changing its own table level is
                 * normal (un-named above without setting hole state). */
                (VOID)InterlockedIncrement(&Adapter->PagingSystemNotEstablished);
            continue;
        }
        if (Event == AGXW_UNNAME_RELEASE)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingReleaseClientNamed, (LONG)named);
        /* C2 round 4 (N-1): a client reusing its own freed table page at
         * another level may still be named in a detached/stale parent twin
         * (zeroed above). Mark the process only if that parent is actually
         * reachable from the process's live root. */
        if (Event == AGXW_UNNAME_LEVEL && Self != NULL &&
            shadow->OwnerProcess == Self->OwnerProcess &&
            !AgxwShadowReachableFromRootLocked(Adapter, shadow->OwnerProcess, shadow))
            continue;
        AgxwG17RenderNoteDroppedLocked(
            Adapter, shadow->OwnerProcess,
            agxw_g17_ddi_drop_where(
                (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, shadow->TableLevel, 0u,
                AGXW_RULE_B_DETAIL_RECLAIM_NAMED,
                (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                    Adapter, shadow->OwnerProcess, Frames[0] << NTASI_AGX_UAT_PAGE_BITS,
                    AGXW_RULE_B_DETAIL_RECLAIM_NAMED,
                    (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, shadow->TableLevel, 0u)),
            STATUS_SUCCESS,
            agxw_g17_ddi_drop_detail(Frames[0] << NTASI_AGX_UAT_PAGE_BITS, named, 0u, 0, 0, 0),
            InterlockedIncrement(&Adapter->PagingDroppedUpdates));
    }
    if (total == 0u)
        return 0u;
    AgxwPagingChangeEndLocked(
        Adapter, NULL /* L9: the owners are marked once, above */, AGXW_WALKED_CHANGE_UPDATE, total,
        (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, 0u, Frames[0] << NTASI_AGX_UAT_PAGE_BITS);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    return total;
}

/* Rule B for one twin (a claim, a level change, a reclaim): its frame
 * un-named everywhere else. DeviceLock held. */
static ULONG AgxwTwinUnnameLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Event)
{
    uint64_t frame;

    if (Twin == NULL || Twin->HardwarePhysicalAddress.QuadPart <= 0)
        return 0u;
    frame = (uint64_t)Twin->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    return AgxwTwinFramesUnnameLocked(Adapter, &frame, 1u, AgxwFrameBloomBit(frame), Twin, NULL, Event);
}

/* Part 8 (C1(b), H2): the twin of the system process (no process) for a
 * canonical page is the one with no owner; another process's twin for the
 * same page is never adopted. TRUE with *ShadowOut the twin or NULL; FALSE
 * only when two unowned twins name the page (the table cannot be trusted). */
static BOOLEAN AgxwFindSystemTwinByCanonicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    ULONG index;

    *ShadowOut = NULL;
    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (!shadow->InUse || shadow->OwnerProcess != NULL ||
            shadow->CanonicalPhysicalAddress != CanonicalPhysical)
            continue;
        if (*ShadowOut != NULL)
            return FALSE;
        *ShadowOut = shadow;
    }
    return TRUE;
}

static NTSTATUS AgxwPageTableTransactionPrepareShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, const AGXW_PAGE_TABLE_TWIN_SOURCE *Source,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    SIZE_T backing_aperture_page = 0u;
    uint64_t backing_generation = 0u;
    BOOLEAN has_backing;

    if (ShadowOut != NULL)
        *ShadowOut = NULL;
    if (CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        ShadowOut == NULL)
        return STATUS_INVALID_PARAMETER;

    plan = AgxwPageTableTransactionFindPrepared(
        Transaction, CanonicalPhysical, OwnerProcess);
    if (plan != NULL) {
        if (OwnerProcess != NULL && plan->OwnerProcess == NULL)
            plan->OwnerProcess = OwnerProcess;
        *ShadowOut = plan->Shadow;
        return STATUS_SUCCESS;
    }

    has_backing = AgxwFindPageTableApertureBackingLocked(
        Adapter, CanonicalPhysical,
        &backing_aperture_page, &backing_generation);
    if (!(OwnerProcess != NULL
              ? AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, CanonicalPhysical, OwnerProcess, &shadow)
              : AgxwFindSystemTwinByCanonicalLocked(Adapter, CanonicalPhysical, &shadow))) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 192);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL &&
        (shadow == NULL || shadow->OwnerProcess != OwnerProcess) &&
        !AgxwPageTableTransactionPreflightOwnerLocked(
            Transaction, CanonicalPhysical, OwnerProcess)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 191);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow == NULL) {
        return AgxwPageTableTransactionPrepareNewLocked(
            Transaction, CanonicalPhysical, Source,
            OwnerProcess, has_backing, backing_aperture_page,
            backing_generation, ShadowOut);
    }
    if (!AgxwPageTableShadowLiveValid(shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 193);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow->CanonicalPhysicalAddress != CanonicalPhysical) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 194);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (has_backing && shadow->BackingBound &&
        (shadow->BackingAperturePage != backing_aperture_page ||
         shadow->BackingGeneration != backing_generation)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 195);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL && shadow->OwnerProcess != NULL &&
        shadow->OwnerProcess != OwnerProcess) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 196);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Part 8 (C1(c)): a process claims an unowned twin: it changes hands.
     * Boot 2 (C2 round 3, rule B): un-named everywhere first (the paging
     * process's directories and initial-table leaves included), then
     * zeroed; its level is left for the claiming door to record. */
    if (OwnerProcess != NULL && shadow->OwnerProcess == NULL) {
        (VOID)AgxwTwinUnnameLocked(Adapter, shadow, AGXW_UNNAME_CLAIM);
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Adapter, shadow, -1, &Adapter->PagingTwinReuseZeroedOwner);
        Transaction->ChangedOwner = OwnerProcess;
    }
    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->OwnerProcess = OwnerProcess != NULL
                             ? OwnerProcess : shadow->OwnerProcess;
    plan->BackingBound = has_backing ? TRUE : shadow->BackingBound;
    plan->BackingAperturePage = has_backing
                                    ? backing_aperture_page
                                    : shadow->BackingAperturePage;
    plan->BackingGeneration = has_backing
                                  ? backing_generation
                                  : shadow->BackingGeneration;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

/* A twin made for VidMm's table at VidMmCpuAddress, a table of level Level.
 * Rule B (B22): on an InitialUpdate the table is new to VidMm; the page may
 * be one VidMm recycled from another process and still hold the
 * hardware-format entries the driver wrote there for that process, so a new
 * twin is zeroed and VidMm's initialization fills it. A13: otherwise it is
 * built from VidMm's page through the resolution
 * (AgxwPageTableTwinBuildLocked): an evicted and restored table keeps every
 * entry the UPDATE path could still give it, and nothing else. */
static NTSTATUS AgxwPageTableTransactionPrepareCpuShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PVOID VidMmCpuAddress, HANDLE OwnerProcess, BOOLEAN InitialUpdate,
    UINT Level, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    AGXW_PAGE_TABLE_TWIN_SOURCE source;
    PHYSICAL_ADDRESS canonical;
    NTSTATUS status;
    ULONG index;
    BOOLEAN recorded;
    UINT recorded_level;

    if (VidMmCpuAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    canonical = MmGetPhysicalAddress(VidMmCpuAddress);
    if (canonical.QuadPart <= 0)
        return STATUS_DATATYPE_MISALIGNMENT;
    source.Entries = (const volatile LONG64 *)VidMmCpuAddress;
    source.Level = Level;
    source.BaseKnown = Transaction->LeafBaseKnown;
    source.BaseVa = Transaction->LeafBaseVa;
    status = AgxwPageTableTransactionPrepareShadowLocked(
        Transaction, (uint64_t)canonical.QuadPart,
        InitialUpdate ? NULL : &source, OwnerProcess, ShadowOut);
    if (!NT_SUCCESS(status) || *ShadowOut == NULL)
        return status;
    /* Part 8 (C1(a)): a found twin, not one this transaction made, is zeroed
     * on an InitialUpdate (the table is new to VidMm) and on a change of
     * level; a new one was built or zeroed already (A13, B22). */
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        if (Transaction->Shadow[index].Shadow == *ShadowOut && Transaction->Shadow[index].NewShadow) {
            /* C2 round 3 (rule A): a twin made for a table of Level. */
            (*ShadowOut)->TableLevel = (UCHAR)Level;
            (*ShadowOut)->LevelRecorded = TRUE;
            return status;
        }
    }
    recorded = AgxwTwinLevelLocked(*ShadowOut, &recorded_level);
    if (recorded && recorded_level != Level) {
        /* Boot 2 (C2 round 3, rule B): a change of level, an InitialUpdate's
         * included: un-named everywhere first, then zeroed. */
        (VOID)AgxwTwinUnnameLocked(Transaction->Adapter, *ShadowOut, AGXW_UNNAME_LEVEL);
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Transaction->Adapter, *ShadowOut, (LONG)Level,
            &Transaction->Adapter->PagingTwinReuseZeroedLevel);
        Transaction->ChangedOwner = OwnerProcess;
    } else if (InitialUpdate && OwnerProcess != NULL && Level == 0u &&
               Transaction->LeafInitialUnit != 0u &&
               (*ShadowOut)->LeafInitialUnit == Transaction->LeafInitialUnit &&
               (*ShadowOut)->OwnerProcess == OwnerProcess && recorded &&
               (*ShadowOut)->TableUnit == Transaction->LeafInitialUnit &&
               (*ShadowOut)->LeafBaseState == AGXW_LEAF_BASE_KNOWN &&
               Transaction->LeafBaseKnown && (*ShadowOut)->LeafBaseVa == Transaction->LeafBaseVa) {
        /* VidMm can populate a newly resident table with several ranged
         * InitialUpdates. The preceding fragment already sanitized this twin.
         * A detach, owner/level change, ordinary update or COPY closes it. */
        Transaction->ContinuedLeafInitial = TRUE;
    } else if (InitialUpdate) {
        if (Level == 0u && (*ShadowOut)->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
            AgxwG17TraceLeafEdit(Transaction->Adapter, *ShadowOut, (*ShadowOut)->LeafBaseVa,
                                 agxw_page_table_entry_count(0u), 'Z', 2u, NULL, 0u, 0u);
        /* Condition (ii) (the coordinator's (c)): not a B event. Owner and
         * level are unchanged, so it un-names nothing; its zeroing is a
         * change and ends with the invalidate. */
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Transaction->Adapter, *ShadowOut, (LONG)Level,
            &Transaction->Adapter->PagingTwinReuseZeroedInitial);
        Transaction->ChangedOwner = OwnerProcess;
    } else if (!recorded) {
        (*ShadowOut)->TableLevel = (UCHAR)Level;
        (*ShadowOut)->LevelRecorded = TRUE;
    }
    return status;
}

/* Release the shared page-table transaction, zeroing only what was used.
 *
 * The transaction embeds Shadow[2049] and Reclaim[4096] -- about 130 KB -- and
 * a typical UPDATE_PAGE_TABLE fills one to three shadow slots. Zeroing the
 * whole object at begin AND again at commit/abort was ~260 KB of memset per
 * paging operation, under DeviceLock, to scrub a few hundred used bytes. Under
 * a MakeResident burst that is tens of MB/s of pure memset on the paging
 * thread.
 *
 * Only the prefixes are zeroed because only the prefixes are ever read: every
 * iteration in this file is bounded by ShadowCount or ReclaimCount, never by
 * the array capacity, and each shadow plan is explicitly zeroed as it is
 * appended (AgxwPageTableTransactionAppendShadow). Entries above the counts
 * are unreachable by construction, so scrubbing them bought nothing. */
static VOID AgxwPageTableTransactionScrubLocked(
    _Inout_ PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    ULONG shadow_count = Transaction->ShadowCount;
    ULONG reclaim_count = Transaction->ReclaimCount;

    if (shadow_count > AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        shadow_count = AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS;
    if (reclaim_count > AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        reclaim_count = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    if (shadow_count != 0u) {
        RtlZeroMemory(Transaction->Shadow,
                      (SIZE_T)shadow_count * sizeof(Transaction->Shadow[0]));
    }
    if (reclaim_count != 0u) {
        RtlZeroMemory(Transaction->Reclaim,
                      (SIZE_T)reclaim_count * sizeof(Transaction->Reclaim[0]));
    }
    Transaction->Adapter = NULL;
    Transaction->ShadowCount = 0u;
    Transaction->ReclaimCount = 0u;
    Transaction->CopySpentCount = 0u;
    Transaction->CopyInvalidated = 0u;
    Transaction->LeafInitialUnit = 0u;
    Transaction->ContinuedLeafInitial = FALSE;
    Transaction->LeafBaseKnown = FALSE;
    Transaction->LeafBaseVa = 0u;
    Transaction->ChangedValid = 0u;
    Transaction->ChangedOwner = NULL;
}

static VOID AgxwPageTableTransactionAbortLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;

    if (Transaction == NULL || Transaction->Adapter == NULL)
        return;
    Adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->NewShadow)
            AgxwPageTableShadowDiscardBacking(Adapter, plan->Shadow);
    }
    /* Boot 2 (M3; the fresh reader's M3): a found twin zeroed in prepare
     * stays zeroed when the transaction aborts, and a later prepare (the drop
     * path, the one exit) finds nothing valid there: the change is ended with
     * the invalidate here, before the scrub forgets it, so the request still
     * returns only after it (a walked owner is case A). */
    if (Transaction->ChangedValid != 0u)
        AgxwPagingChangeEndLocked(
            Adapter, Transaction->ChangedOwner, AGXW_WALKED_CHANGE_UPDATE, Transaction->ChangedValid,
            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, 0u, 0u);
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* A13, at the commit (nothing can fail now): valid entries of VidMm's page
 * that a twin built from it got invalid (AgxwPageTableTwinBuildLocked). The
 * process's VA space now has holes VidMm does not know about, so it is
 * marked like a dropped update (detail 28: its devices' submits are refused
 * from here on), and the entries are counted and journalled. */
static VOID AgxwPageTableRebuildNoteLocked(
    PAGXW_ADAPTER Adapter, const AGXW_PAGE_TABLE_TRANSACTION_SHADOW *Plan)
{
    (VOID)InterlockedExchangeAdd(
        &Adapter->PagingRebuildInvalidatedEntries, (LONG)Plan->RebuildInvalidated);
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Plan->OwnerProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Plan->RebuildLevel, 0u,
            AGXW_RULE_A_DETAIL_REBUILD,
            (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                Adapter, Plan->OwnerProcess, 0u, AGXW_RULE_A_DETAIL_REBUILD,
                (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Plan->RebuildLevel, 0u)),
        STATUS_SUCCESS,
        agxw_g17_ddi_drop_detail(0u, Plan->RebuildInvalidated, 0u, 0, 0, 0),
        InterlockedIncrement(&Adapter->PagingDroppedUpdates));
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
}

/* Boot 2 (M4; the independent review's M4): before a reclaimed twin is freed
 * (its record zeroed and free for the next twin of any process), every valid
 * entry of every other live twin naming its 16 KiB frame is written invalid,
 * each owner marked (detail 40), counted (PagingReclaimNamesInvalidated) and
 * the change ended with the invalidate: rule B's routine
 * (AgxwTwinFramesUnnameLocked). Nothing can fail. DeviceLock held. */
static VOID AgxwReclaimedTwinUnnameLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Reclaimed)
{
    (VOID)AgxwTwinUnnameLocked(Adapter, Reclaimed, AGXW_UNNAME_RECLAIM);
}

/* All resource work and semantic validation has completed. This routine is a
 * mechanical ownership transfer: it allocates, maps, copies and validates
 * nothing, so no prefix of the hierarchy can become live on failure. */
static VOID AgxwPageTableTransactionCommitLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    ULONG index;

    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = Transaction->Reclaim[index];
        PAGXW_PROCESS process;

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess &&
                process->RootPhysicalAddress ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                process->RootPhysicalAddress = 0u;
                process->RootEntries = 0u;
                break;
            }
        }
        /* Boot 2 (M4): no live twin names it once it is freed. */
        AgxwReclaimedTwinUnnameLocked(Adapter, shadow);
        AgxwReleasePageTableShadowLocked(Adapter, shadow);
    }
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];
        PAGXW_PAGE_TABLE_SHADOW shadow = plan->Shadow;

        shadow->CanonicalPhysicalAddress =
            plan->CanonicalPhysicalAddress;
        shadow->BackingAperturePage = plan->BackingAperturePage;
        shadow->BackingGeneration = plan->BackingGeneration;
        if (plan->BackingBound && plan->BackingGeneration != 0u) {
            shadow->LastBackingAperturePage =
                plan->BackingAperturePage;
            shadow->LastBackingGeneration =
                plan->BackingGeneration;
        }
        /* The reserve's diagnostics: a new twin counts for its owner; an
         * existing one whose owner changes (an unowned twin claimed) moves. */
        if (plan->NewShadow) {
            AgxwPageTableTwinOwnerNoteLocked(Adapter, plan->OwnerProcess, TRUE);
        } else if (shadow->OwnerProcess != plan->OwnerProcess) {
            AgxwPageTableTwinOwnerNoteLocked(Adapter, shadow->OwnerProcess, FALSE);
            AgxwPageTableTwinOwnerNoteLocked(Adapter, plan->OwnerProcess, TRUE);
        }
        shadow->OwnerProcess = plan->OwnerProcess;
        shadow->BackingBound = plan->BackingBound;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
        if (plan->NewShadow) {
            PAGXW_PAGE_TABLE_TWIN_RECORD twin =
                (PAGXW_PAGE_TABLE_TWIN_RECORD)shadow->TwinRecord;

            if (twin != NULL)
                twin->State = AGXW_PAGE_TABLE_TWIN_LIVE;
            shadow->Prepared = FALSE;
            shadow->InUse = TRUE;
            Adapter->PageTableShadowCount++;
            if (plan->Rebuilt && plan->RebuildInvalidated != 0u)
                AgxwPageTableRebuildNoteLocked(Adapter, plan);
        }
    }
    /* Part 6 (C72): the rebuild's COPY marks are spent here, and only here. */
    for (index = 0u; index < Transaction->CopySpentCount; index++) {
        if (Transaction->CopySpent[index] != NULL && Transaction->CopySpent[index]->InUse)
            AgxwCopyMarksResetLocked(Adapter, Transaction->CopySpent[index]);
    }
    if (Transaction->CopyInvalidated != 0u) {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyRebuildInvalidated,
                                     (LONG)Transaction->CopyInvalidated);
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Transaction->CopyLevel, 0u,
                                    AGXW_RULE_C_DETAIL_COPY_REBUILD, 0u),
            agxw_g17_ddi_drop_detail(Transaction->CopyVa, Transaction->CopyInvalidated, 0u, 0, 0, 0));
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    }
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* DeviceLock must be held. DestroyProcess calls this only after device and VM
 * references are gone, so no hardware root can still name these twins. This
 * is the deterministic lifetime boundary for UPDATE-before-MAP provisional
 * shadows, which never acquire an MDL identity and therefore cannot rely on a
 * later UNMAP_APERTURE_SEGMENT callback for collection. */
_Use_decl_annotations_
VOID AgxwReleasePageTableShadowsForProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    uint64_t *frames;
    ULONG capacity;
    ULONG index;

    if (Adapter == NULL || ProcessHandle == NULL ||
        Adapter->PageTableShadows == NULL) {
        return;
    }
    /* Boot 2 (C2 round 3, rule B; the coordinator's condition (a)): before
     * the release, every other live twin's entry naming one of the
     * process's twins is un-named (AgxwTwinFramesUnnameLocked, the process's
     * own twins skipped: they go together). Its frames are gathered in the
     * revoke's scratch (DeviceLock held, nothing allocated), sorted, and every
     * other live twin is scanned once, in chunks of the scratch when it is
     * smaller than the twins (never on this adapter: 262,144 entries against
     * 4,096 twins); with no scratch, twin by twin. Nothing can fail. In the
     * ordinary case nothing names them but the paging process (counted, no
     * mark): no hole state and no GPU off. In the anomaly, another client's
     * twin naming one of them, that client is marked
     * (AgxwG17RenderNoteDroppedLocked), and as with any mark its work in
     * flight or queued takes the confirmed GPU off (AgxwG17rLose, then the
     * halt; an off not confirmed is the 'G17H' stop), here inside
     * DestroyProcess. The model's stub of that function shows the mark only
     * (the delta reader at df9d4936, N-6). The hole state is never set. */
    frames = Adapter->ApertureRevokeFrames;
    capacity = frames != NULL
                   ? (Adapter->AperturePageCount > (SIZE_T)0xffffffffu ? 0xffffffffu : (ULONG)Adapter->AperturePageCount)
                   : 0u;
    index = 0u;
    while (index < Adapter->PageTableShadowCapacity) {
        ULONG count = 0u;
        uint64_t bloom = 0u;

        for (; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
            uint64_t frame;

            if (!shadow->InUse || shadow->OwnerProcess != ProcessHandle ||
                shadow->HardwarePhysicalAddress.QuadPart <= 0)
                continue;
            frame = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
            if (capacity == 0u) {
                (VOID)AgxwTwinFramesUnnameLocked(
                    Adapter, &frame, 1u, AgxwFrameBloomBit(frame), NULL, ProcessHandle,
                    AGXW_UNNAME_RELEASE);
                continue;
            }
            if (count == capacity)
                break;
            frames[count++] = frame;
            bloom |= AgxwFrameBloomBit(frame);
        }
        if (count != 0u) {
            count = AgxwFramesSortUnique(frames, count);
            (VOID)AgxwTwinFramesUnnameLocked(
                Adapter, frames, count, bloom, NULL, ProcessHandle, AGXW_UNNAME_RELEASE);
        }
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->OwnerProcess == ProcessHandle) {
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
        }
    }
}

/* DeviceLock must be held. Partial destruction of one 16 KiB hardware table
 * is never representable and must be refused before the aperture split. */
static NTSTATUS AgxwPageTableShadowUnmapPreflightLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction = NULL;
    ULONG index;
    NTSTATUS status;

    if (TransactionOut == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &transaction);
    if (!NT_SUCCESS(status))
        return status;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        int classification;

        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        classification = agxw_page_table_shadow_unmap_classify(
            shadow->BackingAperturePage, FirstAperturePage,
            NumberOfPages);
        /* Ruling 5: a range that cuts a table page's 16 KiB is no longer
         * refused; its twin is detached as a contained one is
         * (AgxwDetachPageTableShadowsForUnmapLocked). */
        AGXW_UNUSED(classification);
    }
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

/* Keep process-owned twins alive across VidMm eviction: a root or parent
 * descriptor may still reach them. DestroyProcess is the exact final
 * ownership boundary. */
static VOID AgxwDetachPageTableShadowsForUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages)
{
    ULONG index;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        /* Ruling 5: a twin whose 16 KiB the range cuts (PARTIAL) is detached
         * like one it contains: it stays ours until DestroyProcess, the GPU
         * keeps walking it (our memory, not VidMm's pages), it is no longer
         * bound to aperture pages VidMm has taken back, and a later map of
         * other pages there cannot rebind it (a rebind needs all four of its
         * canonical pages in one mapping). */
        if (agxw_page_table_shadow_unmap_classify(
                shadow->BackingAperturePage, FirstAperturePage,
                NumberOfPages) != AGXW_SHADOW_UNMAP_DISJOINT) {
            /* Preserve LastBacking* as the exact owner-qualified historical
             * identity for a later per-context SetRootPageTable callback. */
            shadow->BackingAperturePage = 0u;
            shadow->BackingGeneration = 0u;
            shadow->BackingBound = FALSE;
            shadow->LeafInitialUnit = 0u;
            Adapter->PageTableShadowGeneration++;
            if (Adapter->PageTableShadowGeneration == 0u)
                Adapter->PageTableShadowGeneration++;
            shadow->Generation = Adapter->PageTableShadowGeneration;
        }
    }
}

/* DeviceLock held. Rule B: Shadow is a root of exactly Process: owned by it
 * and recorded as its root (RootOwner), or, not yet recorded, the twin that
 * Process's own root record names. Found by address alone, a twin is not. */
static BOOLEAN AgxwShadowIsRootOfLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow, HANDLE Process)
{
    PAGXW_PROCESS process;

    if (Shadow == NULL || Process == NULL || Shadow->OwnerProcess != Process)
        return FALSE;
    if (Shadow->RootOwner != NULL)
        return Shadow->RootOwner == Process ? TRUE : FALSE;
    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == Process)
            return process->RootPhysicalAddress != 0u &&
                           process->RootPhysicalAddress ==
                               (uint64_t)Shadow->HardwarePhysicalAddress
                                   .QuadPart
                       ? TRUE
                       : FALSE;
    }
    return FALSE;
}

/* DeviceLock must be held. Rule B (MEMORY-MODEL.md): Purpose says what the
 * caller writes the answer into. A TABLE answer (a parent entry: always
 * 16 KiB) is only ever a kernel-owned twin, never a root of another process;
 * a ROOT answer (SetRootPageTable, the FLUSH_TLB root) is only a twin that is
 * a root of exactly OwnerProcess (AgxwShadowIsRootOfLocked). With no such
 * twin there is no address, never VidMm's raw page. A LEAF answer is the page
 * itself and never a twin, at any length: a twin is not data. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuPhysicalAddressLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    SIZE_T Length, HANDLE OwnerProcess, ULONG Purpose,
    uint64_t *PhysicalAddress)
{
    uint64_t offset;
    ULONG index;
    ULONG active_seen = 0u;
    ULONG raw_table_where = 0u;
    const BOOLEAN root = Purpose == AGXW_RESOLVE_ROOT ? TRUE : FALSE;
    const BOOLEAN table =
        (Purpose == AGXW_RESOLVE_TABLE || root) ? TRUE : FALSE;

    if (PhysicalAddress != NULL) {
        *PhysicalAddress = 0u;
    }
    if (Adapter == NULL || Address == NULL || PhysicalAddress == NULL ||
        (Purpose != AGXW_RESOLVE_LEAF && !table) ||
        (root && OwnerProcess == NULL) ||
        (table && Length != (SIZE_T)AGXW_PAGE_SIZE) ||
        Length == 0u || Address->Padding != 0u ||
        (Address->SegmentOffset & (PAGE_SIZE - 1u)) != 0u ||
        (Length & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    offset = Address->SegmentOffset;
    if (offset >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - offset) {
        return FALSE;
    }
    if (Address->SegmentId == 0u) {
        PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

        /* UPDATE_PAGE_TABLE parent entries, FLUSH_TLB and SetRootPageTable all
         * name the canonical first PFN even when VidMm's four backing PFNs are
         * discontiguous: only that page's exact hardware twin answers, and
         * only under the ownership its purpose needs. */
        if (table) {
            if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, offset, OwnerProcess, &shadow) ||
                shadow == NULL ||
                (root ? !AgxwShadowIsRootOfLocked(
                            Adapter, shadow, OwnerProcess)
                      : shadow->RootOwner != NULL &&
                            shadow->RootOwner != OwnerProcess)) {
                return FALSE;
            }
            *PhysicalAddress =
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
            return TRUE;
        }
        *PhysicalAddress = offset;
        return TRUE;
    }
    if (Address->SegmentId == AGXW_SEGMENT_LOCAL) {
        uint64_t local_physical = 0u;

        /* No page table lives in the local segment (PageTableSegmentId is
         * the aperture, AgxwProfileLevelDesc), so nothing here has a twin. */
        if (table) {
            return FALSE;
        }
        if (agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition, offset, (uint64_t)Length,
                (uint64_t)PAGE_SIZE, &local_physical) !=
                AGXW_BACKING_POOL_OK ||
            local_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (uint64_t)Length >
                AGXW_PHYSICAL_ADDRESS_LIMIT - local_physical) {
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentRangeRejects);
            return FALSE;
        }
        *PhysicalAddress = local_physical;
        return TRUE;
    }
    if (Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->ApertureMappings == NULL ||
        offset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - offset) {
        return FALSE;
    }

    if (Adapter->ApertureMappingCount >
        Adapter->ApertureMappingCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->ApertureMappingCount &&
             active_seen < Adapter->ApertureMappingCount;
         index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T request_page = (SIZE_T)(offset / PAGE_SIZE);
        SIZE_T request_pages = Length / PAGE_SIZE;
        SIZE_T relative_page;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (request_page < mapping->OffsetInPages ||
            request_page - mapping->OffsetInPages > mapping->NumberOfPages ||
            request_pages > mapping->NumberOfPages -
                                (request_page - mapping->OffsetInPages)) {
            continue;
        }
        relative_page = request_page - mapping->OffsetInPages;
        if (mapping->Dummy) {
            /* DummyPage is one 4 KiB page repeated over the unmapped aperture
             * range. It can safely satisfy a single system PTE, but it cannot
             * masquerade as a contiguous 16 KiB hardware page table. */
            /* Part 8 (point 2(b)): a dummy DestroyAllocation's purge left
             * names no dummy page (0), so it gives no address. */
            if (table || request_pages != 1u ||
                mapping->DummyPage.QuadPart <= 0 ||
                ((uint64_t)mapping->DummyPage.QuadPart &
                 (PAGE_SIZE - 1u)) != 0u ||
                (uint64_t)mapping->DummyPage.QuadPart >=
                    AGXW_PHYSICAL_ADDRESS_LIMIT) {
                return FALSE;
            }
            *PhysicalAddress = (uint64_t)mapping->DummyPage.QuadPart;
            return TRUE;
        } else {
            PFN_NUMBER first_pfn;
            uint64_t first;
            SIZE_T page;

            if (Adapter->AperturePagePfns == NULL ||
                request_page > Adapter->AperturePageCount ||
                request_pages >
                    Adapter->AperturePageCount - request_page) {
                return FALSE;
            }
            first_pfn = Adapter->AperturePagePfns[request_page];
            if (first_pfn == AGXW_APERTURE_INVALID_PFN) {
                return FALSE;
            }
            first = (uint64_t)first_pfn << PAGE_SHIFT;

            if (table) {
                PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

                if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                        Adapter, first, OwnerProcess, &shadow))
                    return FALSE;
                if (shadow != NULL && shadow->BackingBound &&
                    shadow->BackingAperturePage == request_page &&
                    shadow->BackingGeneration == mapping->Generation &&
                    shadow->HardwarePhysicalAddress.QuadPart > 0) {
                    /* Bound here, but owned as the purpose needs? */
                    if (root ? !AgxwShadowIsRootOfLocked(
                                   Adapter, shadow, OwnerProcess)
                             : shadow->RootOwner != NULL &&
                                   shadow->RootOwner != OwnerProcess)
                        return FALSE;
                    *PhysicalAddress =
                        (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
                    return TRUE;
                }
                /* Q12, rule B: no twin bound to this page. Journalled, and
                 * no address: the raw pages are never a table. */
                raw_table_where =
                    (shadow != NULL ? 1u : 0u) |
                    (shadow != NULL && shadow->BackingBound ? 2u : 0u) |
                    (shadow != NULL && shadow->BackingAperturePage == request_page ? 4u : 0u) |
                    (shadow != NULL && shadow->BackingGeneration == mapping->Generation ? 8u
                                                                                       : 0u) |
                    ((ULONG)(request_page > 0xffffffu ? 0xffffffu : request_page) << 8);
                AgxwG17RenderJournalRawTablePage(Adapter, raw_table_where, first);
                return FALSE;
            }

            for (page = 1u; page < request_pages; page++) {
                uint64_t physical =
                    (uint64_t)Adapter->AperturePagePfns[
                        request_page + page] << PAGE_SHIFT;

                if (Adapter->AperturePagePfns[request_page + page] ==
                        AGXW_APERTURE_INVALID_PFN ||
                    physical != first + (uint64_t)page * PAGE_SIZE) {
                    return FALSE;
                }
            }
            if (first >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - first) {
                return FALSE;
            }
            *PhysicalAddress = first;
            return TRUE;
        }
    }
    return FALSE;
}

static void AgxwApertureLedgerRead(void *Context, uint32_t Index,
                                   struct agxw_aperture_entry *Out);

/* DeviceLock must be held. VidMm may issue the per-context SetRoot callback
 * after UNMAP_APERTURE_SEGMENT has removed the live MDL/PFN provenance. This
 * resolver accepts only the exact formerly bound table twin for the same
 * process and latest desired root, and only while no live mapping has reused
 * any page in the requested 16-KiB aperture range. */
_Use_decl_annotations_
BOOLEAN AgxwResolveHistoricalPageTableRootLocked(
    PAGXW_ADAPTER Adapter,
    CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess,
    uint64_t DesiredRoot,
    uint64_t *PhysicalAddress,
    UINT *Detail)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    SIZE_T request_page;
    SIZE_T request_end;
    ULONG active_mappings = 0u;
    ULONG active_shadows = 0u;
    ULONG index;
    UINT mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Detail != NULL)
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;
    if (Adapter == NULL || Address == NULL || OwnerProcess == NULL ||
        PhysicalAddress == NULL || Detail == NULL ||
        Address->Padding != 0u ||
        Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        (Address->SegmentOffset & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        Address->SegmentOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        AGXW_PAGE_SIZE >
            (uint64_t)Adapter->ApertureSegmentSize -
                Address->SegmentOffset ||
        DesiredRoot == 0u ||
        (DesiredRoot & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (DesiredRoot >> 48) != 0u) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    if (Adapter->ApertureMappings == NULL ||
        Adapter->ApertureMappingCount >
            Adapter->ApertureMappingCapacity ||
        Adapter->PageTableShadows == NULL ||
        Adapter->PageTableShadowCount >
            Adapter->PageTableShadowCapacity) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    request_page = (SIZE_T)(Address->SegmentOffset / PAGE_SIZE);
    request_end = request_page + AGXW_PAGES_PER_UAT_PAGE;
    if (request_end < request_page ||
        request_end > Adapter->AperturePageCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        struct agxw_aperture_entry entry;

        if (!mapping->InUse)
            continue;
        active_mappings++;
        if (mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
            return FALSE;
        }
        /* FAILURE-MODES-user-present-path-2.md Q11: only a LIVE mapping over
         * the range blocks; the placeholder the unmap left there does not
         * (core/agxw_paging.c agxw_aperture_history_blocks). */
        AgxwApertureLedgerRead(Adapter, index, &entry);
        if (agxw_aperture_history_blocks(&entry, (uint64_t)request_page,
                                         (uint64_t)(request_end - request_page))) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LIVE_OVERLAP;
            return FALSE;
        }
    }
    if (active_mappings != Adapter->ApertureMappingCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (!shadow->InUse)
            continue;
        active_shadows++;
        if (shadow->LastBackingGeneration == 0u ||
            shadow->LastBackingAperturePage != request_page)
            continue;
        if (shadow->Prepared || shadow->BackingBound ||
            !AgxwPageTableShadowLiveValid(shadow)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
            continue;
        }
        if (shadow->OwnerProcess != OwnerProcess) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_OWNER;
            continue;
        }
        if ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart !=
                DesiredRoot ||
            !agxw_page_table_historical_root_match(
                Address->SegmentId, Address->SegmentOffset, 0u,
                shadow->InUse ? 1u : 0u,
                shadow->Prepared ? 1u : 0u,
                shadow->BackingBound ? 1u : 0u,
                (uint64_t)shadow->LastBackingAperturePage,
                shadow->LastBackingGeneration,
                shadow->OwnerProcess == OwnerProcess ? 1u : 0u,
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart,
                DesiredRoot)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ROOT;
            continue;
        }
        if (found != NULL) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_AMBIGUOUS;
            return FALSE;
        }
        found = shadow;
    }
    if (active_shadows != Adapter->PageTableShadowCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }
    if (found == NULL) {
        *Detail = mismatch_detail;
        return FALSE;
    }
    *PhysicalAddress =
        (uint64_t)found->HardwarePhysicalAddress.QuadPart;
    *Detail = AGXW_SET_ROOT_DETAIL_SUCCESS_HISTORY;
    return TRUE;
}

/* DeviceLock must be held.  Hardware twins already live in sixteen physically
 * contiguous slabs.  Resolve through that ownership ledger directly instead
 * of linearly scanning all 4,096 shadow objects for every command-stream read.
 * A LIVE reserve record is equivalent to an InUse shadow: transaction commit
 * publishes both under DeviceLock and shadow release returns the record to
 * FREE before the lock is dropped. */
static BOOLEAN AgxwResolvePageTableTwinSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    ULONG slab_index;

    if (CpuCookie != NULL)
        *CpuCookie = 0u;
    if (Adapter == NULL || CpuCookie == NULL || Length == 0u ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress ||
        Adapter->PageTableTwinReserveRecords == NULL ||
        Adapter->PageTableTwinReserveCapacity !=
            AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY)
        return FALSE;

    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        PAGXW_PAGE_TABLE_TWIN_SLAB slab = &reserve->Slabs[slab_index];
        uint64_t base;
        uint64_t slab_bytes;
        uint64_t offset;
        uint64_t twin_offset;
        SIZE_T within_twin;
        ULONG twin_in_slab;
        ULONG record_index;
        PAGXW_PAGE_TABLE_TWIN_RECORD record;

        if (slab->AlignedCpuAddress == NULL ||
            slab->AlignedPhysicalAddress.QuadPart <= 0 ||
            slab->TwinCount == 0u ||
            slab->TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
            slab->FirstTwinIndex >=
                Adapter->PageTableTwinReserveCapacity ||
            slab->TwinCount > Adapter->PageTableTwinReserveCapacity -
                                  slab->FirstTwinIndex)
            return FALSE;
        base = (uint64_t)slab->AlignedPhysicalAddress.QuadPart;
        slab_bytes = (uint64_t)slab->TwinCount * AGXW_PAGE_SIZE;
        if ((base & (AGXW_PAGE_SIZE - 1u)) != 0u ||
            base >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            slab_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT - base)
            return FALSE;
        if (PhysicalAddress < base ||
            PhysicalAddress - base >= slab_bytes)
            continue;

        offset = PhysicalAddress - base;
        within_twin = (SIZE_T)(offset & (AGXW_PAGE_SIZE - 1u));
        if (Length > (SIZE_T)AGXW_PAGE_SIZE - within_twin)
            return FALSE;
        twin_in_slab = (ULONG)(offset / AGXW_PAGE_SIZE);
        record_index = slab->FirstTwinIndex + twin_in_slab;
        record = &records[record_index];
        twin_offset = (uint64_t)twin_in_slab * AGXW_PAGE_SIZE;
        if (record->State != AGXW_PAGE_TABLE_TWIN_LIVE ||
            record->CpuAddress !=
                (PVOID)((PUCHAR)slab->AlignedCpuAddress +
                        (SIZE_T)twin_offset) ||
            record->PhysicalAddress.QuadPart <= 0 ||
            (uint64_t)record->PhysicalAddress.QuadPart !=
                base + twin_offset)
            return FALSE;
        *CpuCookie = (uint64_t)(ULONG_PTR)(
            (PUCHAR)record->CpuAddress + within_twin);
        return TRUE;
    }
    return FALSE;
}

/* DeviceLock must be held. Imported tables are allocationless VidMm paging
 * allocations; ordinary BO MDLs are deliberately excluded from this reverse
 * lookup so a large render allocation cannot be mistaken for a page table. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuCpuPageLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, uint64_t *CpuCookie)
{
    if ((PhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, (SIZE_T)AGXW_PAGE_SIZE, CpuCookie);
}

/* DeviceLock must be held. Resolve only memory whose lifetime is represented
 * by the live paging ledgers. This is the submission-read counterpart to the
 * table-only resolver above: a UAT walk proves the physical address, and this
 * function proves that the CPU alias still belongs to the same retained MDL
 * (or to a retained hardware table twin). */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuReadbackCpuSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, Length, CpuCookie);
}

static VOID AgxwPagingLock(PAGXW_ADAPTER Adapter)
{
    /* BuildPagingBuffer is PASSIVE_LEVEL in the WDK contract. A push lock in a
     * critical region preserves that IRQL, so the staging allocation and any
     * future page-table backend allocation remain legal. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwPagingUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static BOOLEAN AgxwPagingAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* Firmware state is deliberately absent from this predicate.  Every
     * supported paging operation mutates CPU aliases and driver-owned table
     * twins; the firmware observes them only after a later submission.  A
     * protocol/completion fault can therefore clear FirmwareBooted before
     * dxgkrnl invokes ResetFromTimeout, while VidMm must keep issuing UPDATEs
     * to tear down the failed process.  Gating those UPDATEs on either a live
     * firmware endpoint or a completed TDR stop creates an unbounded
     * INSUFFICIENT_DMA_BUFFER retry storm and prevents ResetFromTimeout from
     * ever reaching its physical-stop boundary.  Stopping is the sole point
     * at which these retained paging resources cease to be usable. */
    /* Part 5 (C67): on G17, StopDevice does not end paging. Windows calls
     * StopDevice before it destroys its contexts and VMs (AppleAgxWddm.c,
     * the stop's own record), so VidMm may still page while it tears them
     * down. Every G17 paging operation is CPU work on driver-owned twins and
     * the aperture ledger, which the stop retains until RemoveDevice, and
     * its flush is a CPU TLB broadcast (none after the GPU off): the normal
     * path is as safe during and after the stop as before it. So a request
     * after Stopping, or after the stop completed (Started clear), goes
     * through its normal path while those structures exist. The legacy
     * backend keeps the gate: its flush writes registers the stop powers
     * down. */
    if (Adapter != NULL && Adapter->Stopping && AgxwUsesAgx3Backend(Adapter))
        return Adapter->HardwarePrepared && Adapter->Uat != NULL;
    /* G17 render: no G14 hardware graph or kernel UAT root exists; the G17
     * firmware session owns TTBAT (AgxwG17RenderSetRootLocked). */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           ((Adapter->HardwareState.started != 0u && Adapter->Uat != NULL &&
             Adapter->UserUat.kernel_root_configured != 0u) ||
            (AgxwUsesAgx3Backend(Adapter) && Adapter->Uat != NULL));
}

static BOOLEAN AgxwPagingRootAddressValid(
    const D3DGPU_PHYSICAL_ADDRESS *Address)
{
    return Address != NULL && Address->Padding == 0u &&
           agxw_root_page_table_address_validate(
               Address->SegmentId, Address->SegmentOffset) == 0;
}

/* DeviceLock held. Rule B: a root names a table page that has no twin of
 * this process. Bind a fresh EMPTY twin taken from the reserve FOR
 * OwnerProcess: zeroed (every entry invalid) by its preparation, owned by and
 * recorded as a root of exactly OwnerProcess (RootOwner) before the commit
 * makes it reachable, released only at that process's DestroyProcess. The GPU
 * walks an empty table and faults. Its identity is the root's canonical first
 * PFN when the address still has one (segment 0, or a mapped aperture page),
 * so VidMm's own UPDATE of that table later fills this very twin; an aperture
 * root with no live PFN has no identity, so its twin is keyed by its own
 * hardware address, which no VidMm address can name, and the process's one
 * such recorded twin is reused. Whatever the preparation finds instead (an
 * existing twin it would rebind, an unowned twin it would claim) is never
 * taken: the transaction is aborted. FALSE: no fresh twin of this process can
 * be had; nothing has changed. */
static BOOLEAN AgxwBindEmptyRootTwinLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess, uint64_t *PhysicalAddress)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    uint64_t canonical = 0u;
    SIZE_T page;
    ULONG index;
    NTSTATUS status;

    *PhysicalAddress = 0u;
    if (OwnerProcess == NULL || Adapter->PageTableShadows == NULL ||
        !AgxwPagingRootAddressValid(Address))
        return FALSE;
    if (Address->SegmentId == 0u) {
        canonical = Address->SegmentOffset;
    } else {
        page = (SIZE_T)(Address->SegmentOffset / PAGE_SIZE);
        if (Adapter->AperturePagePfns != NULL &&
            page < Adapter->AperturePageCount &&
            Adapter->AperturePagePfns[page] != AGXW_APERTURE_INVALID_PFN)
            canonical = (uint64_t)Adapter->AperturePagePfns[page]
                        << PAGE_SHIFT;
    }
    /* Boot 2 (C2 round 3, D5): a twin the preparation would take or claim
     * for this canonical page (OwnerProcess's own, or an unowned one) aborts
     * the bind before anything is touched: the claim would un-name and zero
     * a twin the bind then refuses. Another process's twin is never taken
     * (the lookup does not return it): a fresh twin is made, as before. */
    if (canonical != 0u) {
        PAGXW_PAGE_TABLE_SHADOW existing = NULL;

        if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                Adapter, canonical, OwnerProcess, &existing) ||
            existing != NULL)
            return FALSE;
    }
    if (canonical == 0u) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            shadow = &Adapter->PageTableShadows[index];
            if (shadow->InUse && shadow->OwnerProcess == OwnerProcess &&
                shadow->RootOwner == OwnerProcess && !shadow->BackingBound &&
                shadow->CanonicalPhysicalAddress ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart &&
                AgxwPageTableShadowLiveValid(shadow)) {
                *PhysicalAddress = shadow->CanonicalPhysicalAddress;
                return TRUE;
            }
        }
        shadow = NULL;
    }
    if (!NT_SUCCESS(AgxwPageTableTransactionBeginLocked(
            Adapter, &transaction)))
        return FALSE;
    status = canonical != 0u
                 ? AgxwPageTableTransactionPrepareShadowLocked(
                       transaction, canonical, NULL, OwnerProcess, &shadow)
                 : AgxwPageTableTransactionPrepareNewLocked(
                       transaction, 0u, NULL, OwnerProcess, FALSE, 0u, 0u,
                       &shadow);
    plan = NT_SUCCESS(status) && transaction->ShadowCount != 0u
               ? &transaction->Shadow[transaction->ShadowCount - 1u]
               : NULL;
    if (plan == NULL || shadow == NULL || plan->Shadow != shadow ||
        !plan->NewShadow || plan->OwnerProcess != OwnerProcess ||
        shadow->HardwarePhysicalAddress.QuadPart <= 0) {
        AgxwPageTableTransactionAbortLocked(transaction);
        return FALSE;
    }
    if (canonical == 0u) {
        shadow->CanonicalPhysicalAddress =
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
        plan->CanonicalPhysicalAddress = shadow->CanonicalPhysicalAddress;
    }
    shadow->RootOwner = OwnerProcess;
    AgxwPageTableTransactionCommitLocked(transaction);
    *PhysicalAddress = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
    return TRUE;
}

/* Part 8, for SetRootPageTable (178-setroot, the coordinator's ruling on
 * open point 3: a smaller NumEntries is honoured by forcing the root twin's
 * entries at or above it invalid; FAILURE-MODES-178-paging.md S1-S8).
 * - Which twin: the live twin at RootHardwarePhysical, only when it is a
 *   root of exactly OwnerProcess (AgxwShadowIsRootOfLocked: owned by it and
 *   recorded as its root, or the twin its own root record names), not
 *   prepared by a transaction, of no other known level, and only while no
 *   page-table transaction is open.
 * - What it writes: entries FirstEntry to the root's last
 *   (agxw_page_table_entry_count(2): 8 at a 39-bit IAS, 64 at J813's 42),
 *   invalid, in the twin only. VidMm's page is not touched: a root VidMm
 *   moves is followed by another SetRoot, which forces them again.
 * - Bookkeeping: an entry written invalid loses its COPY mark (it no longer
 *   holds what a COPY wrote; PagingCopyMarkedTwins follows). The frame
 *   summary only ever gains bits, and a root names tables, not leaf
 *   frames, so it stays right. Generation is the twin's binding epoch,
 *   which an entry write does not change (an UPDATE's commit does not
 *   either). The level is unchanged.
 * - *ValidBefore: how many of those entries were valid before the write.
 * - FALSE, with nothing written and *ValidBefore 0, when the twin is not
 *   that process's root or a transaction is open. TRUE otherwise, also when
 *   FirstEntry is past the last entry (nothing to write).
 * - It marks, flushes and journals nothing: a shrink is legal, the caller
 *   counts and journals, and the GPU translation cache is boot 2's
 *   (MEMORY-MODEL.md). FirstEntry 0 covers NumEntries 0.
 * DeviceLock held. */
_Use_decl_annotations_
BOOLEAN AgxwRootTwinInvalidateFromLocked(
    PAGXW_ADAPTER Adapter, uint64_t RootHardwarePhysical, HANDLE OwnerProcess,
    ULONG FirstEntry, ULONG *ValidBefore)
{
    const ULONG entries = (ULONG)agxw_page_table_entry_count(2u);
    PAGXW_PAGE_TABLE_SHADOW twin = NULL;
    volatile LONG64 *hardware;
    ULONG index;

    if (ValidBefore != NULL)
        *ValidBefore = 0u;
    if (Adapter == NULL || ValidBefore == NULL || OwnerProcess == NULL ||
        RootHardwarePhysical == 0u || Adapter->PageTableShadows == NULL ||
        entries == 0u || entries > AGXW_TWIN_ENTRIES ||
        InterlockedCompareExchange(&Adapter->PageTableTransactionInUse, 0, 0) != 0)
        return FALSE;
    for (index = 0u; twin == NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwareCpuAddress != NULL &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart == RootHardwarePhysical)
            twin = shadow;
    }
    if (twin == NULL || twin->Prepared ||
        (twin->TableUnit != 0u && twin->TableLevel != 2u) ||
        !AgxwShadowIsRootOfLocked(Adapter, twin, OwnerProcess))
        return FALSE;
    hardware = (volatile LONG64 *)twin->HardwareCpuAddress;
    for (index = FirstEntry; index < entries; index++) {
        if ((((uint64_t)hardware[index]) & NTASI_AGX_UAT_PTE_VALID) != 0u)
            (*ValidBefore)++;
        hardware[index] = 0;
        AgxwCopyMarkClearLocked(Adapter, twin, index);
    }
    if (FirstEntry < entries && AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc((const VOID *)&hardware[FirstEntry],
                           (SIZE_T)(entries - FirstEntry) * sizeof(uint64_t));
    KeMemoryBarrier();
    return TRUE;
}

/* DeviceLock held. Rule B: TRUE when HardwarePhysical is a live twin owned by
 * exactly OwnerProcess and recorded as its root (RootOwner): the twin a root
 * path bound for it earlier, or a root a level-2 update published for it.
 * Nothing about the twin's contents is consulted. */
_Use_decl_annotations_
BOOLEAN AgxwRecordedRootTwinLocked(
    PAGXW_ADAPTER Adapter, uint64_t HardwarePhysical, HANDLE OwnerProcess)
{
    ULONG index;

    if (Adapter->PageTableShadows == NULL || OwnerProcess == NULL ||
        HardwarePhysical == 0u)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart ==
                HardwarePhysical)
            return shadow->OwnerProcess == OwnerProcess &&
                           shadow->RootOwner == OwnerProcess
                       ? TRUE
                       : FALSE;
    }
    return FALSE;
}

/* DeviceLock held. Rule B for the two root callers (SetRootPageTable and the
 * FLUSH_TLB root) once the root has resolved to no twin: never a raw page,
 * never an adapter-wide failure. TRUE: a fresh empty twin is bound and is the
 * answer. FALSE: none can be had; OwnerProcess is marked as with a dropped
 * update, so every later submit of its devices is refused (a per-device
 * error, FAILURE-MODES-singlepage.md D4), and the event is counted. */
_Use_decl_annotations_
BOOLEAN AgxwRootWithoutTwinLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess, ULONG Operation, uint64_t *PhysicalAddress)
{
    if (AgxwBindEmptyRootTwinLocked(
            Adapter, Address, OwnerProcess, PhysicalAddress))
        return TRUE;
    (VOID)AgxwProcessNoteDroppedUpdateLocked(
        Adapter, OwnerProcess, 0u, AGXW_RULE_B_DETAIL_ROOT_NO_TWIN,
        Operation, 2u, 0u);
    (VOID)InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return FALSE;
}

static BOOLEAN AgxwDxgkPteConvert(const DXGK_PTE *Source,
                                  struct agxw_dxgk_pte *Destination)
{
    if (Source == NULL || Destination == NULL ||
        (Source->Flags & ~AGXW_DXGK_PTE_KNOWN_FLAGS_MASK) != 0u) {
        return FALSE;
    }

    RtlZeroMemory(Destination, sizeof(*Destination));
    if (Source->Valid != 0u &&
        agxw_dxgk_pte_address_to_bytes(
            Source->PageAddress, &Destination->page_address) != 0) {
        return FALSE;
    }
    Destination->valid = (uint8_t)Source->Valid;
    Destination->zero = (uint8_t)Source->Zero;
    Destination->cache_coherent = (uint8_t)Source->CacheCoherent;
    Destination->read_only = (uint8_t)Source->ReadOnly;
    Destination->no_execute = (uint8_t)Source->NoExecute;
    Destination->large_page = (uint8_t)Source->LargePage;
    Destination->segment = (uint8_t)Source->Segment;
    Destination->physical_adapter_index =
        (uint8_t)Source->PhysicalAdapterIndex;
    Destination->page_table_page_size =
        (uint8_t)Source->PageTablePageSize;
    return TRUE;
}

static UINT AgxwUpdateFlagsValue(
    const DXGK_UPDATEPAGETABLEFLAGS *Flags)
{
    UINT value;

    RtlCopyMemory(&value, Flags, sizeof(value));
    return value;
}

static BOOLEAN AgxwPagingOwnersValidLocked(
    PAGXW_ADAPTER Adapter, HANDLE DeviceHandle, HANDLE AllocationHandle)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)DeviceHandle;
    struct agxw_allocation_plan plan;

    if (DeviceHandle != NULL &&
        (device->Magic != AGXW_DEVICE_MAGIC ||
         device->Adapter != Adapter)) {
        return FALSE;
    }
    if (AllocationHandle == NULL) {
        /* System page-table commits are allocationless. The MDL/PFN array is
         * sufficient provenance and rejecting this path bugchecks paging. */
        return TRUE;
    }
    return AgxwGetAllocationPagingPlan(Adapter, AllocationHandle, &plan);
}

/* Memory.c owns the standard CPU/GPU source lifetime. */
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);

/* The aperture ledger as core/agxw_paging.c's map plan reads and changes it
 * (FAILURE-MODES-aperture-map.md). DeviceLock is held throughout. */
/* Part 8 (point 2(a)): a ledger entry is Allocation's only when its stamp,
 * recorded at MAP from the allocation's CreateGeneration, is Stamp, the
 * stamp of the allocation Allocation names now. The handle alone never
 * matches again: a recycled address gives a new allocation an old handle.
 * A stamp of 0 (no allocation) matches nothing. A handle that matches with
 * another stamp, a destroyed allocation's entry, is counted. */
static BOOLEAN AgxwMappingIsAllocationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping, HANDLE Allocation, uint64_t Stamp)
{
    if (Allocation == NULL || Mapping->Allocation != Allocation)
        return FALSE;
    if (Stamp != 0u && Mapping->AllocationStamp == Stamp)
        return TRUE;
    (VOID)InterlockedIncrement(&Adapter->PagingLedgerStampMismatches);
    return FALSE;
}

/* Part 8 (P2): the live allocation a ledger entry belongs to, for the
 * owner checks a request asks of it (busy, CPU users): its handle, while
 * that handle names the allocation the entry was made for (the stamp,
 * looked up by value in the live allocation list, so a dead allocation's
 * freed handle is never read), and NULL for an allocationless entry or a
 * dead allocation's, whose handle may name a new allocation at a recycled
 * address. The delta reader's M2: the allocation is the one the MAP's
 * handle resolved to (ResolvedAllocation), so an entry MAPped with an
 * open-allocation handle is its allocation's, live while that allocation
 * is, and its owner checks ask that allocation, never the open node. */
static HANDLE AgxwMappingLiveOwnerLocked(PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping)
{
    if (Mapping->ResolvedAllocation == NULL || Mapping->AllocationStamp == 0u ||
        AgxwAllocationStampByLookupLocked(Adapter, Mapping->ResolvedAllocation) != Mapping->AllocationStamp)
        return NULL;
    return Mapping->ResolvedAllocation;
}

static void AgxwApertureLedgerRead(void *Context, uint32_t Index,
                                   struct agxw_aperture_entry *Out)
{
    const AGXW_APERTURE_MAPPING *mapping =
        &((PAGXW_ADAPTER)Context)->ApertureMappings[Index];

    Out->offset = (uint64_t)mapping->OffsetInPages;
    Out->pages = (uint64_t)mapping->NumberOfPages;
    Out->owner_device = (uint64_t)(ULONG_PTR)mapping->Device;
    Out->owner_allocation = (uint64_t)(ULONG_PTR)mapping->Allocation;
    Out->dummy_page = (uint64_t)mapping->DummyPage.QuadPart;
    Out->in_use = (uint8_t)(mapping->InUse ? 1u : 0u);
    Out->dummy = (uint8_t)(mapping->Dummy ? 1u : 0u);
}

static void AgxwApertureLedgerCopy(void *Context, uint32_t From, uint32_t To)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    adapter->ApertureMappings[To] = adapter->ApertureMappings[From];
    adapter->ApertureMappingCount++;
}

/* A remnant keeps [Offset, Offset + Pages) of itself: it begins further into
 * the allocation by exactly the pages it gave up at its start. */
static void AgxwApertureLedgerKeep(void *Context, uint32_t Index,
                                   uint64_t Offset, uint64_t Pages)
{
    PAGXW_APERTURE_MAPPING mapping =
        &((PAGXW_ADAPTER)Context)->ApertureMappings[Index];

    mapping->AllocationPageOffset += (SIZE_T)Offset - mapping->OffsetInPages;
    mapping->OffsetInPages = (SIZE_T)Offset;
    mapping->NumberOfPages = (SIZE_T)Pages;
}

static void AgxwApertureLedgerRelease(void *Context, uint32_t Index)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    RtlZeroMemory(&adapter->ApertureMappings[Index],
                  sizeof(adapter->ApertureMappings[Index]));
    adapter->ApertureMappingCount--;
}

/* Item 4: after a map or unmap, keep the in-use entries dense in
 * [0, ApertureMappingCount), in order. Nothing holds a slot index across a
 * request: display references, twins and read retention name a mapping by
 * its generation, and the core's plan uses indices within one request. Bound
 * is the walk that request's plan had (no entry lies beyond it). */
static VOID AgxwApertureLedgerCompactLocked(PAGXW_ADAPTER Adapter, ULONG Bound)
{
    ULONG read;
    ULONG write = 0u;

    if (Bound > Adapter->ApertureMappingCapacity)
        Bound = Adapter->ApertureMappingCapacity;
    for (read = 0u; read < Bound; read++) {
        if (!Adapter->ApertureMappings[read].InUse)
            continue;
        if (read != write) {
            Adapter->ApertureMappings[write] = Adapter->ApertureMappings[read];
            RtlZeroMemory(&Adapter->ApertureMappings[read],
                          sizeof(Adapter->ApertureMappings[read]));
        }
        write++;
    }
    Adapter->ApertureMappingCount = write;
}

static VOID AgxwApertureLedger(PAGXW_ADAPTER Adapter,
                               struct agxw_aperture_ledger_ops *Ledger)
{
    /* Item 4: the entries are dense in [0, ApertureMappingCount); the plan
     * walks them and the two free slots after them, never the capacity. */
    Ledger->context = Adapter;
    Ledger->capacity =
        Adapter->ApertureMappingCount + 2u < Adapter->ApertureMappingCapacity
            ? Adapter->ApertureMappingCount + 2u
            : Adapter->ApertureMappingCapacity;
    if ((LONG)Ledger->capacity >
        InterlockedCompareExchange(&Adapter->ApertureLedgerLongestWalk, 0, 0))
        (VOID)InterlockedExchange(
            &Adapter->ApertureLedgerLongestWalk, (LONG)Ledger->capacity);
    Ledger->read = AgxwApertureLedgerRead;
    Ledger->copy = AgxwApertureLedgerCopy;
    Ledger->keep = AgxwApertureLedgerKeep;
    Ledger->release = AgxwApertureLedgerRelease;
}

/* MAP/UNMAP_APERTURE_SEGMENT refusals, one PagingFailureDetail each
 * (FAILURE-MODES-aperture-map.md, the record). All are 200 or more, so no
 * >= 161/181/191 hand-off of the update path can read one as its own. */
#define AGXW_APERTURE_DETAIL_MAP_BUSY 200u          /* the new allocation's owner is busy */
#define AGXW_APERTURE_DETAIL_MAP_ARGUMENT 201u      /* a malformed request */
#define AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY 202u     /* a live overlap's owner is busy */
#define AGXW_APERTURE_DETAIL_MAP_NOT_REPLAY 203u    /* the one live overlap is not an exact replay */
#define AGXW_APERTURE_DETAIL_MAP_LIVE_OVERLAP 204u  /* a live overlap among others */
#define AGXW_APERTURE_DETAIL_MAP_LEDGER 205u        /* the ledger breaks its own rules */
#define AGXW_APERTURE_DETAIL_MAP_SLOTS 206u         /* no free ledger slot */
#define AGXW_APERTURE_DETAIL_UNMAP_ARGUMENT 210u    /* a malformed request */
#define AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY 211u   /* a live entry's owner is busy */
#define AGXW_APERTURE_DETAIL_UNMAP_DISPLAY 212u     /* the display still holds a live entry */
#define AGXW_APERTURE_DETAIL_UNMAP_SHADOW 213u      /* shadow preflight: a 16 KiB table page cut,
                                                     * or the table transaction already in use */
#define AGXW_APERTURE_DETAIL_UNMAP_LEDGER 215u      /* the ledger breaks its own rules */
#define AGXW_APERTURE_DETAIL_UNMAP_SLOTS 216u       /* no free ledger slot */
/* Boot 2 (M3, case B): a walked process whose twin names the range has
 * work in flight; refused only to be waited for, never returned. */
#define AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY 218u
#define AGXW_APERTURE_DETAIL_CPU_USER 217u          /* a kernel CPU user did not drop out within
                                                     * the bound: fatal by design (ruling 2) */

/* A refused map or unmap: its detail, and in the update-shape fields of the
 * failure record (written for UPDATE_PAGE_TABLE otherwise; read them with
 * AgxwPagingFailureOperation 5 or 6) the request and the conflicting entry:
 * StartIndex/EntryCount = the request's first page and pages,
 * AllocationOffset/AllocationSize = the conflicting entry's first page and
 * pages, Mode = 0 none, 1 live, 2 dummy, HasAllocation = the request named an
 * allocation; the other shape fields are zero. Like AgxwCaptureUpdate, an
 * earlier kept refusal (PagingPoisoned) keeps its shape. */
static NTSTATUS AgxwApertureRefuse(PAGXW_ADAPTER Adapter, ULONG Detail, NTSTATUS Status,
                                   SIZE_T Offset, SIZE_T Pages, HANDLE Allocation,
                                   const AGXW_APERTURE_MAPPING *Conflict)
{
    uint64_t conflict_offset = 0u;
    uint64_t conflict_pages = 0u;
    LONG kind = 0;

    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, (LONG)Detail);
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return Status;
    if (Conflict != NULL) {
        conflict_offset = (uint64_t)Conflict->OffsetInPages;
        conflict_pages = (uint64_t)Conflict->NumberOfPages;
        kind = Conflict->Dummy ? 2 : 1;
    }
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFlags, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateLevel, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateStartIndex, (LONG)(ULONG)Offset);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateEntryCount, (LONG)(ULONG)Pages);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationPresent,
                              Allocation != NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateMode, kind);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstVaLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstVaHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationOffsetLow,
                              (LONG)(ULONG)conflict_offset);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationOffsetHigh,
                              (LONG)(ULONG)(conflict_offset >> 32));
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationSizeLow,
                              (LONG)(ULONG)conflict_pages);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationSizeHigh,
                              (LONG)(ULONG)(conflict_pages >> 32));
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteAddressLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteAddressHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateDriverProtectionLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateDriverProtectionHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteFlagsLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteFlagsHigh, 0);
    return Status;
}

/* OwnerForced (ruling 2): the busy owner did not clear within the bound and
 * the adapter has stopped taking GPU work; its GPU users are no longer asked.
 * The kernel's own CPU users of the pages are always asked: a busy owner
 * gets the revoked mark, so its CPU users drop out, and one still there
 * refuses the request (AGXW_APERTURE_DETAIL_CPU_USER, fatal by design). */
static NTSTATUS AgxwApertureOwnerReadyLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, BOOLEAN OwnerForced,
    ULONG *Detail, ULONG BusyDetail)
{
    NTSTATUS status;

    *Detail = BusyDetail;
    if (OwnerForced) {
        *Detail = AGXW_APERTURE_DETAIL_CPU_USER;
        status = AgxwStandardBackingCpuUserLocked(Adapter, Allocation)
                     ? STATUS_DEVICE_BUSY
                     : STATUS_SUCCESS;
    } else {
        status = AgxwStandardBackingMutationReadyLocked(Adapter, Allocation);
    }
    if (!NT_SUCCESS(status))
        AgxwStandardBackingRevokeCpuUsersLocked(Adapter, Allocation);
    return status;
}

/* A MAP's own argument and range checks (detail 201 when they fail).
 * Part 8 (the delta reader's M3): the MAP's implied unmaps
 * (AgxwApertureMapUnmapDeadLocked) run only after these pass, so a
 * malformed MAP is refused before anything changes. DeviceLock held. */
static BOOLEAN AgxwMapArgumentsValidLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;

    return Args->MapApertureSegment.SegmentId == AGXW_SEGMENT_APERTURE &&
           (Args->MapApertureSegment.Flags.Value & ~0x1u) == 0u && Adapter->AperturePagePfns != NULL &&
           AgxwApertureRangeValid(Adapter, Args->MapApertureSegment.OffsetInPages, pages) &&
           AgxwApertureMdlValid(Args->MapApertureSegment.pMdl, Args->MapApertureSegment.MdlOffset, pages) &&
           AgxwPagingOwnersValidLocked(Adapter, Args->MapApertureSegment.hDevice,
                                       Args->MapApertureSegment.hAllocation);
}

static NTSTATUS AgxwMapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    const SIZE_T offset = Args->MapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;
    PAGXW_APERTURE_MAPPING overlap = NULL;
    struct agxw_aperture_ledger_ops ledger;
    struct agxw_aperture_map_plan plan;
    ULONG index;
    ULONG detail;
    NTSTATUS ownership;
    int result;

    /* Details describe this call only (0: AGXW_UPDATE_DETAIL_NONE). */
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 0);
    if (!AgxwMapArgumentsValidLocked(Adapter, Args)) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_ARGUMENT,
                                  STATUS_INVALID_PARAMETER, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }

    /* The interval decision and the ledger change live in core/agxw_paging.c
     * (host-tested); nothing changes unless the plan returns OK.
     *
     * Rule C (MEMORY-MODEL.md R3; integration/j813-paging-model case c4): an
     * exact replay changes nothing, so it is answered before any owner is
     * asked. A duplicate Map callback is harmless and can occur while VidMm
     * rebuilds a paging buffer; refusing it because the owner is busy was a
     * refusal of a legal request, which dxgmms2 bugchecks on. Any different
     * overlap would destroy PFN provenance for one of the mappings and is
     * refused atomically. */
    AgxwApertureLedger(Adapter, &ledger);
    result = agxw_aperture_map_plan(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    if (result == AGXW_APERTURE_MAP_REPLAY) {
        overlap = &Adapter->ApertureMappings[plan.live_index];
        if (overlap->OffsetInPages == offset &&
            overlap->NumberOfPages == pages &&
            overlap->Device == Args->MapApertureSegment.hDevice &&
            /* Point 2(a): the same allocation, not only the same handle. */
            (Args->MapApertureSegment.hAllocation == NULL
                 ? overlap->Allocation == NULL
                 : AgxwMappingIsAllocationLocked(
                       Adapter, overlap, Args->MapApertureSegment.hAllocation,
                       AgxwAllocationStampLocked(Adapter, Args->MapApertureSegment.hAllocation))) &&
            overlap->MapFlags == Args->MapApertureSegment.Flags.Value &&
            AgxwApertureSnapshotMatchesLocked(
                Adapter, offset, pages,
                Args->MapApertureSegment.pMdl,
                Args->MapApertureSegment.MdlOffset)) {
            return STATUS_SUCCESS;
        }
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_NOT_REPLAY,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation, overlap);
    }
    ownership = AgxwApertureOwnerReadyLocked(
        Adapter, Args->MapApertureSegment.hAllocation, OwnerForced, &detail,
        AGXW_APERTURE_DETAIL_MAP_BUSY);
    if (!NT_SUCCESS(ownership))
        return AgxwApertureRefuse(Adapter, detail, ownership, offset,
                                  pages, Args->MapApertureSegment.hAllocation, NULL);
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING current =
            &Adapter->ApertureMappings[index];

        /* A dummy's pages are VidMm's free space (INVALID in the PFN
         * snapshot, no display reference) and its Allocation may name a
         * destroyed allocation: only a live overlap's owner is asked. */
        if (!current->InUse || current->Dummy ||
            !AgxwApertureRangesOverlap(
                offset, pages, current->OffsetInPages,
                current->NumberOfPages)) {
            continue;
        }
        /* N3: the entry's live allocation, never a dead entry's handle
         * (freed, or a new allocation at its recycled address). */
        ownership = AgxwApertureOwnerReadyLocked(
            Adapter, AgxwMappingLiveOwnerLocked(Adapter, current), OwnerForced, &detail,
            AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY);
        if (!NT_SUCCESS(ownership))
            return AgxwApertureRefuse(Adapter, detail, ownership,
                                      offset, pages, Args->MapApertureSegment.hAllocation,
                                      current);
    }

    if (result == AGXW_APERTURE_MAP_ERR_SLOTS) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_SLOTS,
                                  STATUS_INSUFFICIENT_RESOURCES, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }
    if (result == AGXW_APERTURE_MAP_ERR_LIVE) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_LIVE_OVERLAP,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation,
                                  &Adapter->ApertureMappings[plan.live_index]);
    }
    /* The apply returns without a change on arguments the plan never passes
     * with OK; the slot written below must exist (the damage read's item 2). */
    if (result != AGXW_APERTURE_MAP_OK ||
        plan.new_slot >= Adapter->ApertureMappingCapacity) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_LEDGER,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }
    /* The full transaction is preflighted. Remnants are published before the
     * new mapping's slot is written, while DeviceLock excludes readers. */
    agxw_aperture_map_apply(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    overlap = &Adapter->ApertureMappings[plan.new_slot];
    if (plan.new_slot_fresh) {
        Adapter->ApertureMappingCount++;
    }

    RtlZeroMemory(overlap, sizeof(*overlap));
    overlap->OffsetInPages = offset;
    overlap->NumberOfPages = pages;
    overlap->AllocationPageOffset =
        (SIZE_T)Args->MapApertureSegment.MdlOffset;
    Adapter->ApertureMappingGeneration++;
    if (Adapter->ApertureMappingGeneration == 0u)
        Adapter->ApertureMappingGeneration++;
    overlap->Generation = Adapter->ApertureMappingGeneration;
    overlap->Device = Args->MapApertureSegment.hDevice;
    overlap->Allocation = Args->MapApertureSegment.hAllocation;
    /* M2: the MAP's own handle, validated live above, read through only here. */
    overlap->ResolvedAllocation = AgxwAllocationResolveLocked(Adapter, Args->MapApertureSegment.hAllocation);
    overlap->AllocationStamp = AgxwAllocationStampLocked(Adapter, Args->MapApertureSegment.hAllocation);
    /* N3: the device is the MAP's own, validated live above. */
    overlap->OwnerProcess = Args->MapApertureSegment.hDevice != NULL
                                ? ((PAGXW_DEVICE)Args->MapApertureSegment.hDevice)->KmdProcess
                                : NULL;
    overlap->OwnerProcessOrdinal = overlap->OwnerProcess != NULL
                                       ? AgxwProcessOrdinalLocked(Adapter, overlap->OwnerProcess)
                                       : 0u;
    overlap->MapFlags = Args->MapApertureSegment.Flags.Value;
    overlap->InUse = TRUE;
    AgxwApertureSnapshotMapLocked(
        Adapter, offset, pages, Args->MapApertureSegment.pMdl,
        Args->MapApertureSegment.MdlOffset);
    AgxwBindProvisionalPageTableShadowsLocked(Adapter);
    /* New pages: the allocation's CPU users may write again. */
    AgxwStandardBackingClearRevokedLocked(
        Adapter, Args->MapApertureSegment.hAllocation);
    AgxwApertureLedgerCompactLocked(Adapter, ledger.capacity);
    return STATUS_SUCCESS;
}

/* Rule A (revoke): heapsort Frames[0..Count) ascending and drop repeats;
 * returns the new count. In place, no allocation. */
static ULONG AgxwFramesSortUnique(uint64_t *Frames, ULONG Count)
{
    ULONG start;
    ULONG end;
    ULONG out;
    ULONG index;

    if (Count < 2u)
        return Count;
    for (start = Count / 2u; start-- > 0u;) {
        ULONG root = start;

        for (;;) {
            ULONG child = 2u * root + 1u;
            uint64_t swap;

            if (child >= Count)
                break;
            if (child + 1u < Count && Frames[child] < Frames[child + 1u])
                child++;
            if (Frames[root] >= Frames[child])
                break;
            swap = Frames[root];
            Frames[root] = Frames[child];
            Frames[child] = swap;
            root = child;
        }
    }
    for (end = Count - 1u; end > 0u; end--) {
        uint64_t swap = Frames[0];
        ULONG root = 0u;

        Frames[0] = Frames[end];
        Frames[end] = swap;
        for (;;) {
            ULONG child = 2u * root + 1u;

            if (child >= end)
                break;
            if (child + 1u < end && Frames[child] < Frames[child + 1u])
                child++;
            if (Frames[root] >= Frames[child])
                break;
            swap = Frames[root];
            Frames[root] = Frames[child];
            Frames[child] = swap;
            root = child;
        }
    }
    for (out = 1u, index = 1u; index < Count; index++) {
        if (Frames[index] != Frames[out - 1u])
            Frames[out++] = Frames[index];
    }
    return out;
}

static BOOLEAN AgxwFramesContain(
    const uint64_t *Frames, ULONG Count, uint64_t Frame)
{
    ULONG low = 0u;
    ULONG high = Count;

    while (low < high) {
        ULONG middle = low + (high - low) / 2u;

        if (Frames[middle] == Frame)
            return TRUE;
        if (Frames[middle] < Frame)
            low = middle + 1u;
        else
            high = middle;
    }
    return FALSE;
}

/* Rule A (ruling 1), DeviceLock held. The unmap of aperture pages
 * [First, First + Count) is certain and their PFN snapshot not yet cleared:
 * revoke every valid entry of every live twin that names a 16 KiB frame
 * holding one of those pages, then flush the GPU's translation cache, so the
 * unmap completes with no reachable leaf naming the range. A twin whose
 * recorded frame summary (LeafFrameBloom, kept when its entries are written)
 * shares no bit with the range is skipped; any other live twin is scanned,
 * 2,048 entries, so the work is bounded by the twins in use. A table pointer
 * names a table page, never an aperture page, and is never matched: a twin,
 * or a page the G17 device-VM mapper allocated itself. The process of
 * every twin that lost a leaf is marked, as with a dropped update (its VA
 * space has a hole VidMm does not know about), and the leaves are counted. */
/* Part 4: the adapter is dead until reboot (the GPU off confirmed). */
static BOOLEAN AgxwPagingGpuDeadLocked(PAGXW_ADAPTER Adapter)
{
    return InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0 ? TRUE : FALSE;
}
/* Part 4: the GPU off past a class A bound (defined below, with the UPDATE). */
static NTSTATUS AgxwPagingGpuOffLocked(PAGXW_ADAPTER Adapter, UINT Operation);

/* The revoke primitive (rule A): every valid entry of
 * every live twin that names one of the sorted, unique 16 KiB frames
 * Frames[0, FrameCount) is zeroed, and the process of each twin that lost
 * one is marked (detail 27) and the event journalled under Operation. The
 * caller flushes. Returns the entries revoked. DeviceLock held. */
static ULONG AgxwRevokeFramesLocked(
    PAGXW_ADAPTER Adapter, const uint64_t *Frames, ULONG FrameCount,
    UINT Operation, uint64_t JournalVa)
{
    HANDLE marked[16];
    ULONG marked_count = 0u;
    ULONG revoked = 0u;
    uint64_t range_bloom = 0u;
    ULONG index;

    if (Frames == NULL || FrameCount == 0u || Adapter->PageTableShadows == NULL)
        return 0u;
    for (index = 0u; index < FrameCount; index++)
        range_bloom |= AgxwFrameBloomBit(Frames[index]);
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        volatile LONG64 *entries;
        ULONG entry;
        ULONG hit = 0u;
        ULONG seen;

        if (!shadow->InUse || shadow->HardwareCpuAddress == NULL ||
            (shadow->LeafSummaryValid &&
             (shadow->LeafFrameBloom & range_bloom) == 0u))
            continue;
        entries = (volatile LONG64 *)shadow->HardwareCpuAddress;
        for (entry = 0u;
             entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
            uint64_t value = (uint64_t)entries[entry];

            if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u ||
                !AgxwFramesContain(Frames, FrameCount,
                                   AgxwUatEntryFrame(value)))
                continue;
            entries[entry] = 0;
            if (shadow->TableLevel == 0u && shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
                AgxwG17TraceLeafEdit(Adapter, shadow, shadow->LeafBaseVa + entry * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                                     1u, 'A', (UCHAR)Operation, NULL, 0u, 0u);
            hit++;
        }
        if (hit == 0u)
            continue;
        if (AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        revoked += hit;
        for (seen = 0u; seen < marked_count; seen++) {
            if (marked[seen] == shadow->OwnerProcess)
                break;
        }
        if (seen < marked_count)
            continue;
        if (marked_count < RTL_NUMBER_OF(marked))
            marked[marked_count++] = shadow->OwnerProcess;
        /* Boot 2 (M3, case A): the revoke's own mark refuses the walked
         * process's submits; it is counted as a walked change. */
        if (AgxwUsesAgx3Backend(Adapter) && shadow->OwnerProcess != NULL &&
            AgxwG17RenderProcessWalkedLocked(Adapter, shadow->OwnerProcess))
            AgxwPagingWalkedChangeLocked(Adapter, shadow->OwnerProcess, AGXW_WALKED_CHANGE_REVOKE);
        AgxwG17RenderNoteDroppedLocked(
            Adapter, shadow->OwnerProcess,
            agxw_g17_ddi_drop_where(
                (uint32_t)Operation, 0u, 0u,
                AGXW_RULE_A_DETAIL_REVOKED,
                (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                    Adapter, shadow->OwnerProcess, 0u,
                    AGXW_RULE_A_DETAIL_REVOKED, (ULONG)Operation, 0u, 0u)),
            STATUS_SUCCESS,
            agxw_g17_ddi_drop_detail(JournalVa, hit, 0u, 0, 0, 0),
            InterlockedIncrement(&Adapter->PagingDroppedUpdates));
    }
    return revoked;
}

static ULONG AgxwRevokeApertureRangeLocked(
    PAGXW_ADAPTER Adapter, SIZE_T First, SIZE_T Count)
{
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    ULONG frame_count = 0u;
    ULONG revoked;
    SIZE_T page;
    ULONG index;

    if (frames == NULL || Adapter->AperturePagePfns == NULL ||
        Adapter->PageTableShadows == NULL)
        return 0u;
    for (page = First; page < First + Count; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[page];

        if (pfn != AGXW_APERTURE_INVALID_PFN)
            frames[frame_count++] =
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS;
    }
    if (frame_count == 0u)
        return 0u;
    frame_count = AgxwFramesSortUnique(frames, frame_count);
    revoked = AgxwRevokeFramesLocked(
        Adapter, frames, frame_count,
        (UINT)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, (uint64_t)First * PAGE_SIZE);
    /* Boot 2 (M3; the independent review's M3): the flush is not skipped when
     * nothing was revoked. VidMm may have invalidated the leaves itself (an
     * UPDATE) with its FLUSH_TLB not yet sent; every unmap of mapped pages
     * returns only after the invalidate. */
    KeMemoryBarrier();
    if (AgxwUsesAgx3Backend(Adapter)) {
        /* After the GPU off nothing is left to invalidate, and nothing of
         * the GPU's is touched. */
        if (!AgxwPagingGpuDeadLocked(Adapter))
            AgxwG17RenderNoteFlushTlb(Adapter);
    } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
        for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++)
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
    }
    (VOID)InterlockedExchangeAdd(&Adapter->PagingRevokedLeaves, (LONG)revoked);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return revoked;
}

/* Boot 2 (M3; M3-REFERENCE step 2, the coordinator's ruling): the end of a
 * change that removed or replaced Changed valid twin entries of Process's
 * tables (an UPDATE, its drop, a rebuild, COPY): the invalidate, as Linux
 * does inside every unmap, not resting on VidMm's FLUSH_TLB. On G17 the
 * TLBI-all of AgxwG17RenderNoteFlushTlb, the path FLUSH_TLB takes (nothing
 * after the GPU off); counted (PagingChangeFlushes). It does not replace the
 * fallback (case A): its delivery to the GPU is not established. Other
 * backends rely on FLUSH_TLB as before. DeviceLock held. */
/* Item 50 (lifts Boot 2 R3): Boot 183 proved native OS-form TLBI ASIDE1OS and
 * VMALLE1OS reach the G17G UAT directly with zero traps. Walked-process page
 * table changes are still counted (and case-B idle wait + GPU-off-on-hang
 * stays intact), without setting WalkedChangeMarked or refusing future submits.
 * DeviceLock held. */
static VOID AgxwPagingWalkedChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind)
{
    AGXW_UNUSED(Process);
    (VOID)InterlockedIncrement(&Adapter->PagingWalkedChanges);
    if (Kind < RTL_NUMBER_OF(Adapter->PagingWalkedChangeKind))
        (VOID)InterlockedIncrement(&Adapter->PagingWalkedChangeKind[Kind]);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
}

static VOID AgxwPagingChangeEndLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind, ULONG Changed, UINT Operation,
    UINT Level, uint64_t Va)
{
    uint32_t active_context = 0u;
    BOOLEAN needs_flush;

    AGXW_UNUSED(Operation);
    AGXW_UNUSED(Level);
    AGXW_UNUSED(Va);
    if (Changed == 0u || !AgxwUsesAgx3Backend(Adapter))
        return;
    AgxwBumpUatMutationGenerationLocked(Adapter);
    AgxwG17RenderNotePteChangeLocked(Adapter, Process);
    /* Item 50 (H2):
     * - Process == NULL (multi-owner un-naming, system, COPY): flush active
     *   translations globally (VMALLE1OS).
     * - Process != NULL and currently published in hardware TTBAT[ctx]: flush
     *   that ASID via native TLBI ASIDE1OS(ctx) after dsb sy.
     * - Process != NULL and NOT currently published in hardware TTBAT: skip
     *   immediate TLBI (already flushed at retract and flushed again at next
     *   publish before submit). */
    needs_flush = (Process == NULL) ||
                  AgxwG17RenderProcessPublishedLocked(Adapter, Process, &active_context);
    if (needs_flush) {
        KeMemoryBarrier();
        if (!AgxwPagingGpuDeadLocked(Adapter)) {
            if (Process != NULL && active_context != 0u)
                AgxwG17RenderFlushAsidLocked(Adapter, active_context);
            else
                AgxwG17RenderNoteFlushTlb(Adapter);
        }
        (VOID)InterlockedIncrement(&Adapter->PagingChangeFlushes);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    if (Process == NULL || !AgxwG17RenderProcessWalkedLocked(Adapter, Process))
        return;
    AgxwPagingWalkedChangeLocked(Adapter, Process, Kind);
}

/* Boot 2 (M3, case B): Process (or, with AnyProcess, any process) is walked
 * (an accepted G17 submit, AgxwG17RenderProcessWalkedLocked) and has work in
 * flight, queued, unproven, faulted, broken or lost
 * (AgxwG17RenderProcessInflightLocked). Never after the GPU off, and never
 * on other backends. DeviceLock held. */
static BOOLEAN AgxwPagingWalkedBusyLocked(PAGXW_ADAPTER Adapter, HANDLE Process, BOOLEAN AnyProcess)
{
    PAGXW_PROCESS process;

    if (!AgxwUsesAgx3Backend(Adapter) || AgxwPagingGpuDeadLocked(Adapter))
        return FALSE;
    if (!AnyProcess)
        return Process != NULL && AgxwG17RenderProcessWalkedLocked(Adapter, Process) &&
               AgxwG17RenderProcessInflightLocked(Adapter, Process);
    for (process = Adapter->ProcessList; process != NULL; process = process->Next) {
        if (AgxwG17RenderProcessWalkedLocked(Adapter, (HANDLE)process) &&
            AgxwG17RenderProcessInflightLocked(Adapter, (HANDLE)process))
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (M3, case B): a live twin of a walked process with work in flight
 * holds a valid entry naming a 16 KiB frame of the aperture range [First,
 * First + Count): the unmap's change would cut a translation that work may
 * use. The owners are asked once each; the frames are the revoke's own
 * scratch, before the revoke uses it. DeviceLock held. */
static BOOLEAN AgxwRangeWalkedInflightLocked(PAGXW_ADAPTER Adapter, SIZE_T First, SIZE_T Count)
{
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    HANDLE asked[16];
    BOOLEAN busy[16];
    ULONG asked_count = 0u;
    ULONG frame_count = 0u;
    uint64_t range_bloom = 0u;
    SIZE_T page;
    ULONG index;

    if (!AgxwUsesAgx3Backend(Adapter) || AgxwPagingGpuDeadLocked(Adapter) || frames == NULL ||
        Adapter->AperturePagePfns == NULL || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (page = First; page < First + Count; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[page];

        if (pfn != AGXW_APERTURE_INVALID_PFN)
            frames[frame_count++] = ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS;
    }
    if (frame_count == 0u)
        return FALSE;
    frame_count = AgxwFramesSortUnique(frames, frame_count);
    for (index = 0u; index < frame_count; index++)
        range_bloom |= AgxwFrameBloomBit(frames[index]);
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        const volatile LONG64 *entries;
        BOOLEAN owner_busy = FALSE;
        ULONG seen;
        ULONG entry;

        if (!shadow->InUse || shadow->HardwareCpuAddress == NULL || shadow->OwnerProcess == NULL ||
            (shadow->LeafSummaryValid && (shadow->LeafFrameBloom & range_bloom) == 0u))
            continue;
        for (seen = 0u; seen < asked_count; seen++) {
            if (asked[seen] == shadow->OwnerProcess)
                break;
        }
        if (seen < asked_count) {
            owner_busy = busy[seen];
        } else {
            owner_busy = AgxwPagingWalkedBusyLocked(Adapter, shadow->OwnerProcess, FALSE);
            if (asked_count < RTL_NUMBER_OF(asked)) {
                asked[asked_count] = shadow->OwnerProcess;
                busy[asked_count++] = owner_busy;
            }
        }
        if (!owner_busy)
            continue;
        entries = (const volatile LONG64 *)shadow->HardwareCpuAddress;
        for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
            uint64_t value = (uint64_t)entries[entry];

            if ((value & NTASI_AGX_UAT_PTE_VALID) != 0u &&
                AgxwFramesContain(frames, frame_count, AgxwUatEntryFrame(value)))
                return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS AgxwUnmapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    const SIZE_T offset = Args->UnmapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->UnmapApertureSegment.NumberOfPages;
    const uint64_t dummy =
        (uint64_t)Args->UnmapApertureSegment.DummyPage.QuadPart;
    HANDLE unmap_device;
    HANDLE unmap_allocation;
    PAGXW_APERTURE_MAPPING mapping = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    struct agxw_aperture_ledger_ops ledger;
    struct agxw_aperture_map_plan plan;
    ULONG index;
    ULONG detail;
    int result;
    NTSTATUS status;

    /* Details describe this call only (0: AGXW_UPDATE_DETAIL_NONE). */
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 0);
    /* The malformed-range refusals stay (class 1). */
    if (Args->UnmapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->AperturePagePfns == NULL ||
        !AgxwApertureRangeValid(Adapter, offset, pages) ||
        Args->UnmapApertureSegment.DummyPage.QuadPart < 0 ||
        (dummy & (PAGE_SIZE - 1u)) != 0u ||
        dummy >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_ARGUMENT,
                                  STATUS_INVALID_PARAMETER, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* Part 8 (the coordinator's ruling on P2): "An UNMAP is governed by its
     * range. It is never refused for the device or allocation handle it
     * names." A device handle that does not resolve, an allocation handle
     * that does not (a destroyed allocation's: freed memory), or one that is
     * not the allocation of every live entry in the range (NULL over an
     * allocation's entries, another allocation's handle) is counted
     * (PagingUnmapHandleMismatches) and journalled (rule C detail 37), and
     * the range is unmapped as for any UNMAP. Nothing below asks the
     * UNMAP's own handles anything; the dummy records only handles that
     * resolve. Microsoft's page gives NULL only for a DMA buffer
     * (hAllocation) and the primary (hDevice).
     * Neither handle is ever read through (the coordinator's P2 addition):
     * the allocation is looked up by value in the live allocation list
     * (AgxwAllocationStampByLookupLocked). The driver keeps no list of every
     * device (UserDevices holds only devices with a VM), so the device
     * handle is only compared by value with the device each live entry in
     * the range recorded at MAP; a destroyed device named for its own range
     * cannot be told from a live one until such a list exists. */
    {
        const uint64_t stamp =
            AgxwAllocationStampByLookupLocked(Adapter, Args->UnmapApertureSegment.hAllocation);
        const BOOLEAN allocation_resolves =
            Args->UnmapApertureSegment.hAllocation == NULL || stamp != 0u;
        BOOLEAN device_resolves = TRUE;
        BOOLEAN device_seen = FALSE;
        BOOLEAN entries_match = TRUE;
        LONG count;

        for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
            mapping = &Adapter->ApertureMappings[index];
            if (!mapping->InUse || mapping->Dummy ||
                !AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages, mapping->NumberOfPages))
                continue;
            if (mapping->AllocationStamp != stamp)
                entries_match = FALSE;
            if (mapping->Device != Args->UnmapApertureSegment.hDevice)
                device_resolves = FALSE;
            else
                device_seen = TRUE;
        }
        unmap_device = device_resolves && device_seen ? Args->UnmapApertureSegment.hDevice : NULL;
        unmap_allocation = allocation_resolves ? Args->UnmapApertureSegment.hAllocation : NULL;
        if (!device_resolves || !allocation_resolves || !entries_match) {
            count = InterlockedIncrement(&Adapter->PagingUnmapHandleMismatches);
            if (count <= 16 || (count & (count - 1)) == 0)
                AgxwG17RenderJournal(
                    Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
                    agxw_g17_ddi_drop_where(
                        (uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u,
                        (device_resolves ? 0u : 1u) | (allocation_resolves ? 0u : 2u) | (entries_match ? 0u : 4u),
                        AGXW_RULE_C_DETAIL_UNMAP_HANDLE_MISMATCH, 0u),
                    agxw_g17_ddi_drop_detail((uint64_t)offset << PAGE_SHIFT, (uint32_t)pages, 0u,
                                             Args->UnmapApertureSegment.hAllocation != NULL, 0, 0));
            (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                                AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
        }
    }

    /* The interval decision and the ledger change live in core/agxw_paging.c
     * (host-tested); nothing changes unless the plan returns OK. */
    AgxwApertureLedger(Adapter, &ledger);
    result = agxw_aperture_unmap_plan(
        &ledger, (uint64_t)offset, (uint64_t)pages,
        (uint64_t)(ULONG_PTR)Args->UnmapApertureSegment.hDevice,
        (uint64_t)(ULONG_PTR)Args->UnmapApertureSegment.hAllocation,
        (uint64_t)Args->UnmapApertureSegment.DummyPage.QuadPart, &plan);
    if (result == AGXW_APERTURE_UNMAP_NOTHING) {
        /* No entry overlaps the range (dxgkrnl may issue an allocationless
         * detach for system paging state that never acquired a driver
         * allocation; there is no hardware GART to tear down) or an exact
         * replay of the same detach: success, and failing a paging detach is
         * fatal. */
        return STATUS_SUCCESS;
    }
    if (result == AGXW_APERTURE_MAP_ERR_SLOTS) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_SLOTS,
                                  STATUS_INSUFFICIENT_RESOURCES, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* As in the map: the slot written below must exist (item 2). */
    if (result != AGXW_APERTURE_MAP_OK ||
        plan.new_slot >= Adapter->ApertureMappingCapacity) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_LEDGER,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* Every live entry the range takes over, whatever its handles (Windows
     * owns the range; FAILURE-MODES-aperture-map.md U4): direct scanout
     * retains its exact durable aperture generation until the display
     * transport retires it, and accepted GPU/CPU work holds a standard
     * primary's pages. A dummy has no pages and its Allocation may name a
     * destroyed allocation: it is not asked. */
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        mapping = &Adapter->ApertureMappings[index];
        if (!mapping->InUse || mapping->Dummy ||
            !AgxwApertureRangesOverlap(
                offset, pages, mapping->OffsetInPages,
                mapping->NumberOfPages)) {
            continue;
        }
        /* P2: the entry's live allocation, never a new one at a dead
         * entry's recycled handle. */
        status = AgxwApertureOwnerReadyLocked(
            Adapter, AgxwMappingLiveOwnerLocked(Adapter, mapping), OwnerForced, &detail,
            AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY);
        if (!NT_SUCCESS(status))
            return AgxwApertureRefuse(Adapter, detail, status,
                                      offset, pages, Args->UnmapApertureSegment.hAllocation,
                                      mapping);
        if (InterlockedCompareExchange(
                &mapping->DisplayReferenceCount, 0, 0) != 0) {
            return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_DISPLAY,
                                      STATUS_DEVICE_BUSY, offset, pages,
                                      Args->UnmapApertureSegment.hAllocation, mapping);
        }
    }
    /* Boot 2 (M3, case B): every allocation, not only standard primaries:
     * a walked process whose twin names the range's pages and has work in
     * flight makes the unmap wait (AgxwApertureRequestOneLocked), and past
     * the bound the confirmed GPU off forces it. */
    if (!OwnerForced && AgxwRangeWalkedInflightLocked(Adapter, offset, pages))
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY,
                                  STATUS_DEVICE_BUSY, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    if (plan.live != 0u) {
        status = AgxwPageTableShadowUnmapPreflightLocked(
            Adapter, offset, pages, &table_transaction);
        if (!NT_SUCCESS(status))
            return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_SHADOW, status,
                                      offset, pages, Args->UnmapApertureSegment.hAllocation,
                                      NULL);
        AgxwPageTableTransactionCommitLocked(table_transaction);
        table_transaction = NULL;
        AgxwDetachPageTableShadowsForUnmapLocked(
            Adapter, offset, pages);
    }
    /* The full transaction is preflighted. Remnants are published before the
     * dummy is written, while DeviceLock excludes readers. */
    agxw_aperture_map_apply(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    mapping = &Adapter->ApertureMappings[plan.new_slot];
    if (plan.new_slot_fresh) {
        Adapter->ApertureMappingCount++;
    }

    RtlZeroMemory(mapping, sizeof(*mapping));
    mapping->OffsetInPages = offset;
    mapping->NumberOfPages = pages;
    mapping->DummyPage = Args->UnmapApertureSegment.DummyPage;
    mapping->Device = unmap_device;
    mapping->Allocation = unmap_allocation;
    mapping->InUse = TRUE;
    mapping->Dummy = TRUE;
    /* Rule A: every check has passed and nothing below can fail; the PFN
     * snapshot still names the range's pages. */
    (VOID)AgxwRevokeApertureRangeLocked(Adapter, offset, pages);
    AgxwApertureSnapshotUnmapLocked(Adapter, offset, pages);
    AgxwApertureLedgerCompactLocked(Adapter, ledger.capacity);
    return STATUS_SUCCESS;
}

/* Ruling 2: the bound on waiting for a busy owner is the firmware's own job
 * timeout, the longest a job may run before the driver's service faults it:
 * a compute job's install (AGXW_G17_COMPUTE_INSTALL_BUDGET_MS, 1 s) and then
 * its dispatch (AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS, 10 s), each from its
 * doorbell (core/agxw_agx3_compute.h); a render generation after the boot's
 * first has 10 s from publication (core/agxw_agx3_job.c NEXT_WAIT_US). Polled
 * every 10 ms, outside DeviceLock. */
#define AGXW_PAGING_OWNER_WAIT_MS 11000u
#define AGXW_PAGING_OWNER_POLL_MS 10u
/* Part 3 (detail 217's condition a): the bound of our own CPU users (class
 * B) is our own critical sections, not the GPU's. Each holds DeviceLock for
 * its whole use of the pages (a CDD present: AgxwExecuteCddPresentInternal;
 * the display's fallback copy: AgxwResyncDisplayFallbackBacking; TRANSFER and
 * the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL: BuildPagingBuffer), so this
 * request's reacquisition of DeviceLock after one poll has waited out any of
 * them. One still flagged then has kept its flag past its own exit, or
 * ignores the revoked mark: the wait ends (detail 217, fatal by design). */
#define AGXW_PAGING_CPU_USER_POLLS 1u
C_ASSERT(AGXW_PAGING_OWNER_WAIT_MS ==
         AGXW_G17_COMPUTE_INSTALL_BUDGET_MS +
             AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS);

/* Boot 2 (M3, case B): the longest walked wait, in ms. DeviceLock held. */
static VOID AgxwPagingWalkedWaitNoteLocked(PAGXW_ADAPTER Adapter, ULONGLONG Start)
{
    ULONGLONG now = KeQueryInterruptTime();
    LONG ms = now > Start ? (LONG)((now - Start) / 10000u) : 0;

    if (ms <= 0)
        ms = 1;
    if (ms > InterlockedCompareExchange(&Adapter->PagingWalkedWaitLongestMs, 0, 0))
        (VOID)InterlockedExchange(&Adapter->PagingWalkedWaitLongestMs, ms);
}

/* Boot 2 (M3, case B; the coordinator's ruling): DeviceLock held on entry
 * and on return (*LockHeld says so). Before an UPDATE or COPY that may
 * remove or replace a valid entry of Process's tables (COPY: AnyProcess),
 * wait at PASSIVE outside DeviceLock in 10 ms polls while a walked process
 * has work in flight. The check is made under DeviceLock immediately before
 * the return, so the change follows it with the lock held (a submit runs
 * under DeviceLock too). Past the bound (the firmware's job timeout, 11 s)
 * the GPU is taken off, confirmed, and the change goes on; an off not
 * confirmed fails the request (detail 198, the one stop). Counted: waits,
 * the longest, the offs. */
static NTSTATUS AgxwPagingWalkedIdleWaitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, BOOLEAN AnyProcess, UINT Operation, BOOLEAN *LockHeld)
{
    ULONGLONG start = 0u;
    ULONGLONG deadline = 0u;
    BOOLEAN waited = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    for (;;) {
        ULONGLONG now;
        LARGE_INTEGER interval;

        if (!AgxwPagingWalkedBusyLocked(Adapter, Process, AnyProcess))
            break;
        now = KeQueryInterruptTime();
        if (!waited) {
            waited = TRUE;
            start = now;
            deadline = now + (ULONGLONG)AGXW_PAGING_OWNER_WAIT_MS * 10000u;
            (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaits);
        }
        if (now >= deadline) {
            status = AgxwPagingGpuOffLocked(Adapter, Operation);
            if (NT_SUCCESS(status))
                (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaitOffs);
            break;
        }
        if (AgxwUsesAgx3Backend(Adapter)) {
            AgxwG17RenderPrepareIdleWaitLocked(Adapter);
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            AgxwG17RenderWaitIdleEvent(Adapter, -10000ll); /* event-driven, 1 ms cap */
        } else {
            interval.QuadPart = -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
        AgxwPagingLock(Adapter);
        *LockHeld = TRUE;
        if (!AgxwPagingAdapterReady(Adapter)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
    }
    if (waited) {
        AgxwPagingWalkedWaitNoteLocked(Adapter, start);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    return status;
}


static NTSTATUS AgxwApertureOperationLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    return Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT
               ? AgxwMapApertureSegment(Adapter, Args, OwnerForced)
               : AgxwUnmapApertureSegment(Adapter, Args, OwnerForced);
}

/* The unmap was refused only because the display holds a live entry. */
static BOOLEAN AgxwApertureDisplayHeldLocked(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    return Status == STATUS_DEVICE_BUSY &&
                   InterlockedCompareExchange(
                       &Adapter->PagingFailureDetail, 0, 0) ==
                       (LONG)AGXW_APERTURE_DETAIL_UNMAP_DISPLAY
               ? TRUE
               : FALSE;
}

/* Ruling 2: a kernel CPU user of any owner the request touches is still
 * there (the map's allocation, every live entry the range overlaps). */
static BOOLEAN AgxwApertureCpuUsersRemainLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const BOOLEAN map =
        Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT ? TRUE : FALSE;
    const SIZE_T offset = map ? Args->MapApertureSegment.OffsetInPages
                              : Args->UnmapApertureSegment.OffsetInPages;
    const SIZE_T pages = map ? Args->MapApertureSegment.NumberOfPages
                             : Args->UnmapApertureSegment.NumberOfPages;
    ULONG index;

    if (map && AgxwStandardBackingCpuUserLocked(
                   Adapter, Args->MapApertureSegment.hAllocation))
        return TRUE;
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

        if (mapping->InUse && !mapping->Dummy &&
            AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages,
                                      mapping->NumberOfPages) &&
            AgxwStandardBackingCpuUserLocked(Adapter, AgxwMappingLiveOwnerLocked(Adapter, mapping)))
            return TRUE;
    }
    return FALSE;
}

/* The map or unmap was refused only because an owner is busy. */
static BOOLEAN AgxwApertureOwnerBusyLocked(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    LONG detail =
        InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);

    return Status == STATUS_DEVICE_BUSY &&
                   (detail == (LONG)AGXW_APERTURE_DETAIL_MAP_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY)
               ? TRUE
               : FALSE;
}

/* Ruling 3: how long the flip worker may take to move scan-out off a range
 * (its own wait for the switch is one frame) and remove the range from the
 * display's translation. That work is ours (class B): past this bound the
 * unmap does not complete. */
#define AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS 1000u

/* DeviceLock held on entry and on return (*LockHeld says so). A map or unmap
 * that is refused only because an owner is busy (ruling 2) or the display
 * holds the range (ruling 3) is waited for at PASSIVE outside DeviceLock and
 * re-run from its arguments after each wait, so nothing decided before the
 * unlock is kept.
 *
 * There are two kinds of user and no third. Class A is a device we cut off by
 * removing its translation: the GPU through the twins, the display through
 * its DART. Class B is our own code, which must leave. A busy owner's GPU
 * use is waited for up to the firmware's job timeout and then forced: the
 * adapter stops taking GPU work and an unmap revokes its leaves and flushes;
 * its kernel CPU users are never forced (detail 217). The display is never
 * forced past: the range is revoked for it (no new flip takes it), the flip
 * worker moves scan-out off it and removes it from the display's translation
 * whether or not the switch was acknowledged, and the unmap completes only
 * once the display holds nothing of the range; if our worker has not done
 * that within its bound the unmap fails (fatal by design).
 * Part 8 (N2): this is one request's own loop (AgxwApertureRequestOneLocked);
 * AgxwApertureRequestLocked, below, first has a MAP unmap every dead
 * allocation's live entry over its range (AgxwApertureMapUnmapDeadLocked),
 * each through this loop, then runs the MAP through it, planned from the
 * ledger as it then stands. No path recurses. */
static NTSTATUS AgxwApertureRequestOneLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld);

/* Part 8 (N2; the coordinator's ruling): "A live entry whose allocation is
 * dead (its stamp names no live allocation) never blocks a MAP." Every such
 * entry over the MAP's range (its stamp nonzero and not the stamp its
 * allocation's value names in the live allocation list,
 * AgxwAllocationStampByLookupLocked; the allocation is the one its MAP's
 * handle resolved to, ResolvedAllocation (M2); allocationless entries and
 * dummies are never dead) is unmapped first by the UNMAP path itself, inside the same
 * request: one UNMAP per entry through AgxwApertureRequestOneLocked, naming
 * the entry's own range, device and allocation as recorded (P2 never reads
 * through them) and no dummy page, with that UNMAP's revoke, flush, waits,
 * bounds and failure (its record, returned). Each is counted
 * (PagingMapDeadEntriesUnmapped) and journalled (rule C detail 38). The
 * ledger is looked at again from the start each round, since an UNMAP's
 * wait releases DeviceLock; the MAP's own plan is made only after the last.
 * A live allocation's entry that is not an exact replay stays refused.
 * The coordinator's ruling on DestroyPending: an entry whose allocation
 * Windows has destroyed but whose destroy we deferred (DestroyPending, read
 * from the live allocation found by value with the entry's stamp,
 * AgxwAllocationDestroyPendingByLookupLocked) is taken the same way and
 * counted on its own (PagingMapDestroyPendingUnmapped); the UNMAP path's
 * owner checks still see that allocation live, so its busy owner and CPU
 * users are waited out on their bounds as for any UNMAP. The pending
 * destroy's later retire never touches the ledger: the entries are dummies.
 * The delta reader's M3: nothing is unmapped for a MAP whose own argument
 * and range checks fail (AgxwMapArgumentsValidLocked); the MAP then refuses
 * itself with detail 201 and nothing has changed. An implied UNMAP that
 * fails leaves the request's record as BuildPagingBuffer writes it
 * (operation 5, the MAP, with the UNMAP's 21x detail) and its own journal
 * line here (detail 38, flags 2, the UNMAP's status), which tells it apart.
 * DeviceLock held on entry and on return. */
static NTSTATUS AgxwApertureMapUnmapDeadLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args, BOOLEAN *LockHeld)
{
    const SIZE_T offset = Args->MapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;
    DXGKARG_BUILDPAGINGBUFFER unmap;
    ULONG round;

    if (Adapter->ApertureMappings == NULL || !AgxwMapArgumentsValidLocked(Adapter, Args))
        return STATUS_SUCCESS;                      /* the MAP refuses it itself, nothing changed */
    RtlZeroMemory(&unmap, sizeof(unmap));
    unmap.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    unmap.hSystemContext = Args->hSystemContext;
    for (round = 0u; round <= Adapter->ApertureMappingCapacity; round++) {
        PAGXW_APERTURE_MAPPING dead = NULL;
        BOOLEAN pending = FALSE;
        ULONG index;
        LONG count;
        NTSTATUS status;

        for (index = 0u; dead == NULL && index < Adapter->ApertureMappingCount; index++) {
            PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

            if (!mapping->InUse || mapping->Dummy || mapping->AllocationStamp == 0u ||
                !AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages, mapping->NumberOfPages))
                continue;
            if (AgxwAllocationStampByLookupLocked(Adapter, mapping->ResolvedAllocation) !=
                mapping->AllocationStamp) {
                dead = mapping;
            } else if (AgxwAllocationDestroyPendingByLookupLocked(
                           Adapter, mapping->ResolvedAllocation, mapping->AllocationStamp)) {
                dead = mapping;
                pending = TRUE;
            }
        }
        if (dead == NULL)
            return STATUS_SUCCESS;
        RtlZeroMemory(&unmap.UnmapApertureSegment, sizeof(unmap.UnmapApertureSegment));
        unmap.UnmapApertureSegment.hDevice = dead->Device;
        /* Boot 2 (K5): the allocation the entry resolved to at MAP (M2), not
         * a recorded open handle no live allocation has, so the implied
         * UNMAP is no handle mismatch. */
        unmap.UnmapApertureSegment.hAllocation =
            dead->ResolvedAllocation != NULL ? dead->ResolvedAllocation : dead->Allocation;
        unmap.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
        unmap.UnmapApertureSegment.OffsetInPages = dead->OffsetInPages;
        unmap.UnmapApertureSegment.NumberOfPages = dead->NumberOfPages;
        status = AgxwApertureRequestOneLocked(Adapter, &unmap, LockHeld);
        if (!NT_SUCCESS(status)) {
            AgxwG17RenderJournal(
                Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, status,
                agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_MAP_APERTURE_SEGMENT, 0u, pending ? 3u : 2u,
                                        AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED, 0u),
                agxw_g17_ddi_drop_detail((uint64_t)unmap.UnmapApertureSegment.OffsetInPages << PAGE_SHIFT,
                                         (uint32_t)unmap.UnmapApertureSegment.NumberOfPages, 0u,
                                         unmap.UnmapApertureSegment.hAllocation != NULL, 0, 0));
            return status;
        }
        count = InterlockedIncrement(pending ? &Adapter->PagingMapDestroyPendingUnmapped
                                             : &Adapter->PagingMapDeadEntriesUnmapped);
        if (count <= 16 || (count & (count - 1)) == 0)
            AgxwG17RenderJournal(
                Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
                agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_MAP_APERTURE_SEGMENT, 0u, pending ? 1u : 0u,
                                        AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED, 0u),
                agxw_g17_ddi_drop_detail((uint64_t)unmap.UnmapApertureSegment.OffsetInPages << PAGE_SHIFT,
                                         (uint32_t)unmap.UnmapApertureSegment.NumberOfPages, 0u,
                                         unmap.UnmapApertureSegment.hAllocation != NULL, 0, 0));
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                            AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
    return STATUS_SUCCESS;
}

/* One MAP or UNMAP, as BuildPagingBuffer sends it: a MAP first unmaps the
 * dead allocations' entries over its range (N2), then each goes through its
 * own wait loop. */
static NTSTATUS AgxwApertureRequestLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld)
{
    if (Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT) {
        NTSTATUS status = AgxwApertureMapUnmapDeadLocked(Adapter, Args, LockHeld);

        if (!NT_SUCCESS(status))
            return status;
    }
    return AgxwApertureRequestOneLocked(Adapter, Args, LockHeld);
}

static NTSTATUS AgxwApertureRequestOneLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld)
{
    BOOLEAN owner_forced = FALSE;
    BOOLEAN display_revoked = FALSE;
    BOOLEAN walked_wait = FALSE;
    ULONG cpu_user_polls = 0u;
    ULONGLONG owner_deadline = 0u;
    ULONGLONG display_deadline = 0u;
    ULONGLONG walked_start = 0u;
    NTSTATUS status = AgxwApertureOperationLocked(Adapter, Args, FALSE);

    for (;;) {
        const BOOLEAN owner = AgxwApertureOwnerBusyLocked(Adapter, status);
        const BOOLEAN display =
            !owner && AgxwApertureDisplayHeldLocked(Adapter, status);
        ULONGLONG now;
        LARGE_INTEGER interval;

        if ((!owner && !display) || (owner && owner_forced))
            break;
        now = KeQueryInterruptTime();
        if (owner) {
            /* Class B: a CPU user that outlasts its bound ends the wait
             * now: the forced attempt refuses it (217) before anything
             * changes, whatever the GPU's bound still allows. */
            if (AgxwApertureCpuUsersRemainLocked(Adapter, Args)) {
                if (cpu_user_polls >= AGXW_PAGING_CPU_USER_POLLS) {
                    owner_forced = TRUE;
                    status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                    continue;
                }
                cpu_user_polls++;
            } else if (AgxwPagingGpuDeadLocked(Adapter)) {
                /* Part 4: the adapter is dead, so no GPU user exists: the
                 * request goes through its normal path at once. */
                owner_forced = TRUE;
                status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                continue;
            }
            if (owner_deadline == 0u) {
                owner_deadline =
                    now + (ULONGLONG)AGXW_PAGING_OWNER_WAIT_MS * 10000u;
                (VOID)InterlockedIncrement(&Adapter->PagingOwnerWaits);
            }
            /* Boot 2 (M3, case B): a walked process's work in flight. */
            if (!walked_wait &&
                InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0) ==
                    (LONG)AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY) {
                walked_wait = TRUE;
                walked_start = now;
                (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaits);
            }
            if (now >= owner_deadline) {
                /* The owner did not clear (a quarantined primary keeps its
                 * references for the boot). Only the GPU as user may be
                 * forced, and only with no kernel CPU user left (each dropped
                 * out at the revoked mark). On G17 the GPU is taken off
                 * (part 4: AgxwPagingGpuOffLocked), and the request then goes
                 * through its normal path; an off not confirmed fails it,
                 * nothing applied. Other backends stop taking GPU work
                 * (PagingPoisoned), and an unmap revokes its leaves and
                 * flushes before completing. A kernel CPU user still there
                 * makes the forced attempt refuse (detail 217) before
                 * anything changes: fatal by design. */
                if (!AgxwApertureCpuUsersRemainLocked(Adapter, Args)) {
                    if (AgxwUsesAgx3Backend(Adapter)) {
                        status = AgxwPagingGpuOffLocked(Adapter, (UINT)Args->Operation);
                        if (!NT_SUCCESS(status))
                            break;
                        if (walked_wait)
                            (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaitOffs);
                    } else {
                        (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
                    }
                    (VOID)InterlockedIncrement(
                        &Adapter->PagingOwnerWaitTimeouts);
                }
                owner_forced = TRUE;
                status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                continue;
            }
            interval.QuadPart =
                -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
        } else {
            if (!display_revoked) {
                /* (1) no new flip takes the range; (2)-(3) the flip worker
                 * moves scan-out off it and removes it from the display's
                 * translation, whether or not the switch is acknowledged. */
                AgxwDisplayRevokeApertureRangeLocked(
                    Adapter, Args->UnmapApertureSegment.OffsetInPages,
                    Args->UnmapApertureSegment.NumberOfPages);
                AgxwDisplayRequestApertureRemoval(Adapter);
                (VOID)InterlockedIncrement(&Adapter->PagingDisplayRemovals);
                display_revoked = TRUE;
                display_deadline =
                    now + (ULONGLONG)AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS *
                              10000u;
            }
            if (now >= display_deadline ||
                AgxwDisplayApertureRemovalState(Adapter) == 3)
                break; /* not removed, or not confirmed: the refusal stands */
            interval.QuadPart = -10000; /* 1 ms */
        }
        if (walked_wait && AgxwUsesAgx3Backend(Adapter)) {
            AgxwG17RenderPrepareIdleWaitLocked(Adapter);
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            AgxwG17RenderWaitIdleEvent(Adapter, -10000ll); /* event-driven, 1 ms cap */
        } else {
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
        AgxwPagingLock(Adapter);
        *LockHeld = TRUE;
        if (!AgxwPagingAdapterReady(Adapter)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = AgxwApertureOperationLocked(Adapter, Args, owner_forced);
    }
    /* (4) the unmap completed, or it stands refused; the range is the
     * display's to take again either way. */
    if (display_revoked)
        AgxwDisplayEndApertureRevokeLocked(Adapter);
    if (walked_wait && *LockHeld) {
        AgxwPagingWalkedWaitNoteLocked(Adapter, walked_start);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    if (NT_SUCCESS(status) && *LockHeld)
        AgxwBumpUatMutationGenerationLocked(Adapter);
    return status;
}

/* Part 8 (the coordinator's ruling on P1): what DestroyAllocation does with
 * the ledger for boot 178. It never fails and never unmaps (the purge,
 * AgxwApertureUnmapDestroyedAllocationLocked, is boot 2's). Every live entry
 * still carrying the allocation's stamp is counted, entries and pages, and
 * journalled as "allocation destroyed while still mapped" (rule C detail
 * 36, the entries in the where's count). The entries stay live with a stamp
 * no allocation has any more: no lookup matches them (point 2(a)), and
 * VidMm's own UNMAP of the range unmaps them whatever handle it names (P2).
 * DeviceLock held. */
_Use_decl_annotations_
VOID AgxwApertureNoteDestroyedAllocationLocked(PAGXW_ADAPTER Adapter, uint64_t Stamp)
{
    uint64_t first_offset = 0u;
    LONG entries = 0;
    LONG pages = 0;
    ULONG index;

    if (Adapter == NULL || Stamp == 0u || Adapter->ApertureMappings == NULL)
        return;
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        const AGXW_APERTURE_MAPPING *mapping = &Adapter->ApertureMappings[index];

        if (!mapping->InUse || mapping->Dummy || mapping->AllocationStamp != Stamp)
            continue;
        if (entries == 0)
            first_offset = (uint64_t)mapping->OffsetInPages;
        entries++;
        pages += (LONG)mapping->NumberOfPages;
    }
    if (entries == 0)
        return;
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedEntries, entries);
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedPages, pages);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
        agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u, 0u,
                                AGXW_RULE_C_DETAIL_DESTROYED_MAPPED, (uint32_t)entries),
        agxw_g17_ddi_drop_detail(first_offset << PAGE_SHIFT, (uint32_t)pages, 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
}

static NTSTATUS AgxwPagingFailClosed(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args, NTSTATUS InternalStatus,
    BOOLEAN ProcessLatched);

/* Part 8 (point 2(b)): DestroyAllocation's purge. Not called since the
 * coordinator's ruling on P1 (boot 2's list: "the purge at destroy, with P1
 * settled"); kept with its cases. As written it ran first under DeviceLock
 * in AgxwDestroyAllocationSingle, before the allocation's memory was
 * freed. Every live ledger entry carrying the allocation's stamp
 * (whatever handle it recorded) is unmapped by the UNMAP path itself, one
 * UNMAP per entry through AgxwApertureRequestLocked, as BuildPagingBuffer
 * sends VidMm's: the same readiness gate, waits, bounds, revoke, flush and
 * marks, and the same failure (the fail-closed record, whose status is
 * returned: where an UNMAP would end in the one stop, so does this). The
 * UNMAP names the entry's device, range and handle, and no dummy page: the
 * dummy it leaves gives no address (AgxwResolveGpuPhysicalAddressLocked),
 * and VidMm's own later UNMAP of the range replaces it, finding nothing left
 * to revoke. Each UNMAP's waits release DeviceLock, so the ledger is looked
 * at again from the start each round; each successful UNMAP ends at least
 * one entry, so the rounds are bounded by the ledger's capacity. Counted
 * and journalled as "allocation destroyed while still mapped"
 * (PagingDestroyedMappedEntries, PagingDestroyedMappedPages; rule C detail
 * 36, the entries in the where's count). DeviceLock held on entry and on
 * return. */
_Use_decl_annotations_
NTSTATUS AgxwApertureUnmapDestroyedAllocationLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t Stamp)
{
    DXGKARG_BUILDPAGINGBUFFER args;
    uint64_t first_offset = 0u;
    LONG entries = 0;
    LONG pages = 0;
    ULONG round;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL || Stamp == 0u || Adapter->ApertureMappings == NULL)
        return STATUS_SUCCESS;
    RtlZeroMemory(&args, sizeof(args));
    args.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    for (round = 0u; round <= Adapter->ApertureMappingCapacity; round++) {
        PAGXW_APERTURE_MAPPING found = NULL;
        BOOLEAN held = TRUE;
        ULONG index;

        for (index = 0u; found == NULL && index < Adapter->ApertureMappingCount; index++) {
            PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

            if (mapping->InUse && !mapping->Dummy && mapping->AllocationStamp == Stamp)
                found = mapping;
        }
        if (found == NULL)
            break;
        RtlZeroMemory(&args.UnmapApertureSegment, sizeof(args.UnmapApertureSegment));
        args.UnmapApertureSegment.hDevice = found->Device;
        args.UnmapApertureSegment.hAllocation = found->Allocation;
        args.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
        args.UnmapApertureSegment.OffsetInPages = found->OffsetInPages;
        args.UnmapApertureSegment.NumberOfPages = found->NumberOfPages;
        if (entries == 0)
            first_offset = (uint64_t)found->OffsetInPages;
        entries++;
        pages += (LONG)found->NumberOfPages;
        /* BuildPagingBuffer's own gate, then its UNMAP. */
        status = AgxwPagingAdapterReady(Adapter)
                     ? AgxwApertureRequestLocked(Adapter, &args, &held)
                     : STATUS_DEVICE_NOT_READY;
        if (!held)
            AgxwPagingLock(Adapter);
        if (!NT_SUCCESS(status)) {
            status = AgxwPagingFailClosed(Adapter, &args, status, FALSE);
            break;
        }
    }
    if (entries == 0)
        return status;
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedEntries, entries);
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedPages, pages);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, status,
        agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u, 0u,
                                AGXW_RULE_C_DETAIL_DESTROYED_MAPPED, (uint32_t)entries),
        agxw_g17_ddi_drop_detail(first_offset << PAGE_SHIFT, (uint32_t)pages, 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    return status;
}

static BOOLEAN AgxwNormalizeDxgkPteLocked(
    PAGXW_ADAPTER Adapter, struct agxw_dxgk_pte *Pte, SIZE_T Length,
    ULONG Purpose, HANDLE OwnerProcess)
{
    D3DGPU_PHYSICAL_ADDRESS address;
    uint64_t physical;

    if (Pte == NULL || !Pte->valid) {
        return Pte != NULL;
    }
    RtlZeroMemory(&address, sizeof(address));
    address.SegmentId = Pte->segment;
    address.SegmentOffset = Pte->page_address;
    if (!AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &address, Length, OwnerProcess, Purpose, &physical)) {
        return FALSE;
    }
    Pte->page_address = physical;
    Pte->segment = 0u;
    return TRUE;
}

/* DeviceLock must be held. VidMm creates privileged DMA buffers itself, so
 * UPDATE_PAGE_TABLE is documented to carry a NULL hAllocation for them. Do
 * not turn that into a general allocationless-leaf escape: prove that every
 * original PTE names consecutive pages of one live, non-dummy aperture MAP
 * whose allocation handle was also NULL. The durable PFN snapshot is used
 * because the MAP callback's MDL is not owned past BuildPagingBuffer. */
static BOOLEAN AgxwAllocationlessDmaRunMappedLocked(
    PAGXW_ADAPTER Adapter, const struct agxw_dxgk_pte *Ptes,
    uint32_t EntryCount, SIZE_T EntryLength)
{
    SIZE_T pages_per_entry;
    SIZE_T total_pages;
    ULONG mapping_index;

    if (Adapter == NULL || Ptes == NULL || EntryCount == 0u ||
        Adapter->ApertureMappingCount == 0u ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        (EntryLength != (SIZE_T)AGXW_WDDM_PAGE_SIZE &&
         EntryLength != (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE) ||
        (EntryLength & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    pages_per_entry = EntryLength / PAGE_SIZE;
    if ((SIZE_T)EntryCount > MAXSIZE_T / pages_per_entry) {
        return FALSE;
    }
    total_pages = (SIZE_T)EntryCount * pages_per_entry;

    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < total_pages ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            continue;
        }
        for (relative = 0u;
             relative <= mapping->NumberOfPages - total_pages;
             relative++) {
            SIZE_T entry;
            BOOLEAN match = TRUE;

            for (entry = 0u; entry < (SIZE_T)EntryCount && match;
                 entry++) {
                const struct agxw_dxgk_pte *pte = &Ptes[entry];
                SIZE_T subpage;

                if (!pte->valid || pte->zero || pte->large_page ||
                    pte->physical_adapter_index != 0u ||
                    (pte->page_address & (PAGE_SIZE - 1u)) != 0u ||
                    (pte->segment != 0u &&
                     pte->segment != AGXW_SEGMENT_APERTURE)) {
                    match = FALSE;
                    break;
                }
                for (subpage = 0u; subpage < pages_per_entry;
                     subpage++) {
                    SIZE_T aperture_page =
                        mapping->OffsetInPages + relative +
                        entry * pages_per_entry + subpage;
                    PFN_NUMBER snapshot =
                        Adapter->AperturePagePfns[aperture_page];

                    if (snapshot == AGXW_APERTURE_INVALID_PFN) {
                        match = FALSE;
                        break;
                    }
                    if (pte->segment == 0u) {
                        uint64_t expected =
                            pte->page_address +
                            (uint64_t)subpage * PAGE_SIZE;

                        if (expected >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                            (uint64_t)snapshot !=
                                (expected >> PAGE_SHIFT)) {
                            match = FALSE;
                            break;
                        }
                    } else if ((pte->page_address >> PAGE_SHIFT) +
                                   subpage !=
                               (uint64_t)aperture_page) {
                        match = FALSE;
                        break;
                    }
                }
            }
            if (match) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* DeviceLock must be held. Every kernel-owned lightweight SystemContext or
 * InternalContext can receive a scheduler DMA pool. VidMm has mapped these as
 * either sixteen discontiguous 4-KiB PFNs for a 64-KiB allocation or four
 * contiguous PFNs for one native 16-KiB page. Both requests are handleless and
 * can arrive before CreateContext. The portable validator pins their complete
 * geometry and proves the substituted per-process twin group by group. */
static BOOLEAN AgxwPagingDmaTwinUpdateValidLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    UINT Flags, BOOLEAN Repeat, uint64_t *TwinPhysicalAddress)
{
    struct agxw_dxgk_pte entries[
        AGXW_WDDM_LARGE_PAGE_SIZE / AGXW_WDDM_PAGE_SIZE];
    uint64_t twin_physical = 0u;
    uint32_t index;

    if (TwinPhysicalAddress != NULL)
        *TwinPhysicalAddress = 0u;
    if (Adapter == NULL || Update == NULL || Repeat ||
        TwinPhysicalAddress == NULL ||
        (Flags != 0u && Flags != 0x2u) ||
        !AgxwProcessPagingDmaTwinLocked(
            Adapter, Update->hProcess, &twin_physical) ||
        (twin_physical &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        Update->hAllocation != NULL || Update->PageTableLevel != 0u ||
        Update->DriverProtection != 0u ||
        Update->AllocationOffsetInBytes != 0u ||
        (Update->NumPageTableEntries != AGXW_PTE_GROUP_COALESCE_4K &&
         Update->NumPageTableEntries !=
             AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE) ||
        Update->pPageTableEntries == NULL ||
        Update->pPageTableEntries64KB != NULL) {
        return FALSE;
    }
    for (index = 0u; index < Update->NumPageTableEntries; index++) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[index], &entries[index])) {
            return FALSE;
        }
    }
    if (agxw_paging_dma_twin_leaf_span_validate(
            entries, Update->NumPageTableEntries, Update->StartIndex,
            (uint64_t)Update->FirstPteVirtualAddress,
            twin_physical, AGXW_PHYSICAL_ADDRESS_LIMIT) != 0) {
        return FALSE;
    }
    *TwinPhysicalAddress = twin_physical;
    return TRUE;
}

static NTSTATUS AgxwValidateAllocationRange(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    const struct agxw_allocation_plan *Plan,
    BOOLEAN HasPlan,
    uint64_t LogicalPageSize)
{
    uint64_t length;

    if (Update->PageTableLevel != 0u) {
        return STATUS_SUCCESS;
    }
    if (LogicalPageSize != AGXW_WDDM_PAGE_SIZE &&
        LogicalPageSize != AGXW_WDDM_LARGE_PAGE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((uint64_t)Update->NumPageTableEntries >
        UINT64_MAX / LogicalPageSize) {
        return STATUS_INVALID_PARAMETER;
    }
    length = (uint64_t)Update->NumPageTableEntries * LogicalPageSize;
    if (Update->hAllocation == NULL) {
        return STATUS_SUCCESS; /* valid PTEs are rejected during translation */
    }
    if (!HasPlan || Update->AllocationOffsetInBytes > Plan->allocation_size ||
        length > Plan->allocation_size - Update->AllocationOffsetInBytes) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Update->AllocationOffsetInBytes & (LogicalPageSize - 1u)) != 0u ||
        (length & (LogicalPageSize - 1u)) != 0u) {
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwGetLocalLeafDisposition(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount,
    LONG *DirectNativePages,
    LONG *UnexpectedShadowPages,
    LONG *MixedNativePages)
{
    uint32_t direct = 0u;
    uint32_t unexpected = 0u;
    uint32_t mixed = 0u;

    if (DirectNativePages == NULL || UnexpectedShadowPages == NULL ||
        MixedNativePages == NULL)
        return;
    *DirectNativePages = 0;
    *UnexpectedShadowPages = 0;
    *MixedNativePages = 0;
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    AgxwAllocationLeafTransactionRangeDisposition(
        Transaction, SourceGroups, GroupCount,
        Adapter->BackingPoolPartition.vidmm_local_base,
        Adapter->BackingPoolPartition.vidmm_local_size,
        &direct, &unexpected, &mixed);
    *DirectNativePages = (LONG)direct;
    *UnexpectedShadowPages = (LONG)unexpected;
    *MixedNativePages = (LONG)mixed;
}

static NTSTATUS AgxwPrepareLeafEntries64K(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t input_count;
    uint32_t input_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (ZeroCopyDelta != NULL)
        *ZeroCopyDelta = 0;
    if (LocalDirectDelta != NULL)
        *LocalDirectDelta = 0;
    if (LocalUnexpectedDelta != NULL)
        *LocalUnexpectedDelta = 0;
    if (LocalMixedDelta != NULL)
        *LocalMixedDelta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL ||
        OutputCount == 0u ||
        OutputCount % AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
    for (input_index = 0u; input_index < input_count; input_index++) {
        struct agxw_dxgk_pte pte;
        BOOLEAN allocationless_dma;
        uint32_t source_index = Repeat ? 0u : input_index;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            return STATUS_DATA_ERROR;
        }
        allocationless_dma =
            AllowAllocationlessDma &&
            AgxwAllocationlessDmaRunMappedLocked(
                Adapter, &pte, 1u,
                (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
        if (!AgxwNormalizeDxgkPteLocked(
                Adapter, &pte, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE,
                AGXW_RESOLVE_LEAF, Update->hProcess)) {
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if (pte.valid && !HasPlan && !allocationless_dma) {
            return STATUS_INVALID_HANDLE;
        }
        /* CreateAllocation and the resident aperture segment both require
         * VidMm's 64-KiB page format. One normalized source PTE therefore
         * names a physically contiguous 64-KiB run, which the AGX UAT can
         * address directly as four 16-KiB leaves. */
        if (HasPlan) {
            uint32_t native_page;

            for (native_page = 0u;
                 native_page < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
                 native_page++) {
                uint32_t output_index =
                    input_index * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE +
                    native_page;
                uint32_t subpage;

                for (subpage = 0u;
                     subpage < AGXW_PTE_GROUP_COALESCE_4K; subpage++) {
                    struct agxw_dxgk_pte *group_pte =
                        &Adapter->PagingLeafSourceGroups[
                            output_index * AGXW_PTE_GROUP_COALESCE_4K +
                            subpage];

                    *group_pte = pte;
                    if (pte.valid) {
                        group_pte->page_address =
                            pte.page_address +
                            (uint64_t)native_page * AGXW_PAGE_SIZE +
                            (uint64_t)subpage * AGXW_WDDM_PAGE_SIZE;
                    }
                }
            }
        } else if (agxw_pte_expand_64k(
                       &pte, DriverProtection,
                       &Staged[input_index *
                               AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]) != 0) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
        if (pte.valid && (HasPlan || allocationless_dma))
            zero_copy_delta++;
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    uint64_t PagingDmaTwinAddress,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t output_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    *ZeroCopyDelta = 0;
    *LocalDirectDelta = 0;
    *LocalUnexpectedDelta = 0;
    *LocalMixedDelta = 0;

    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte *group =
            &Adapter->PagingLeafSourceGroups[
                output_index * AGXW_PTE_GROUP_COALESCE_4K];
        BOOLEAN allocationless_dma;
        uint32_t group_index;

        /* Preserve original segment/PFN identity until the complete
         * allocationless DMA group has been proven against the MAP ledger. */
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            uint32_t source_index =
                Repeat ? 0u
                       : output_index * AGXW_PTE_GROUP_COALESCE_4K +
                             group_index;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[source_index],
                    &group[group_index])) {
                return STATUS_DATA_ERROR;
            }
        }
        allocationless_dma = PagingDmaTwinAddress != 0u;
        if (PagingDmaTwinAddress != 0u) {
            uint64_t twin =
                PagingDmaTwinAddress +
                (uint64_t)output_index * AGXW_PAGE_SIZE;

            for (group_index = 0;
                 group_index < AGXW_PTE_GROUP_COALESCE_4K;
                 group_index++) {
                group[group_index].page_address =
                    twin + (uint64_t)group_index * PAGE_SIZE;
                group[group_index].segment = 0u;
            }
        } else {
            allocationless_dma =
                AllowAllocationlessDma &&
                AgxwAllocationlessDmaRunMappedLocked(
                    Adapter, group, AGXW_PTE_GROUP_COALESCE_4K,
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE);
        }
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &group[group_index],
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE, AGXW_RESOLVE_LEAF,
                    Update->hProcess)) {
                return STATUS_CONFLICTING_ADDRESSES;
            }
            if (group[group_index].valid) {
                /* DXGK_PTE.CacheCoherent selects the GPU-side UAT memory
                 * attribute; WDDM does not promise it equals the allocation's
                 * CPU caching flag. The portable encoder validates both legal
                 * UAT policies, so only missing allocation ownership is an
                 * error here. */
                if (!HasPlan && !allocationless_dma) {
                    return STATUS_INVALID_HANDLE;
                }
            }
        }
        if (!HasPlan) {
            /* Handleless paging leaves have no allocation-owned native
             * backing.  Keep them fail-closed unless the GDI twin or live
             * aperture proof above made the four source pages representable
             * as one attribute-identical AGX leaf. */
            if (group[0].valid && allocationless_dma)
                zero_copy_delta++;
            if (agxw_pte_group_coalesce(
                    group, AGXW_PTE_GROUP_COALESCE_4K,
                    DriverProtection,
                    &Staged[output_index]) != 0) {
                return STATUS_DATATYPE_MISALIGNMENT;
            }
        }
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        zero_copy_delta = (LONG)
            AgxwAllocationLeafTransactionDirectValidCount(*TransactionOut);
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

/* Boot 2 (C2 round 3): the live twin whose hardware page is Physical, or
 * NULL. DeviceLock held. */
static PAGXW_PAGE_TABLE_SHADOW AgxwTwinAtHardwareLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwarePhysicalAddress.QuadPart > 0 &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart == Physical)
            return shadow;
    }
    return NULL;
}

/* Boot 2 (C2 round 3, rule C's census): the aperture page an unresolved
 * TABLE pointer names is bound to a twin of a process other than Process.
 * For the count only. DeviceLock held. */
static BOOLEAN AgxwApertureTableOtherOwnerLocked(
    PAGXW_ADAPTER Adapter, const struct agxw_dxgk_pte *Pte, HANDLE Process)
{
    SIZE_T page;
    PFN_NUMBER pfn;
    ULONG index;

    if (Pte->segment != AGXW_SEGMENT_APERTURE || Adapter->AperturePagePfns == NULL ||
        Adapter->PageTableShadows == NULL || (Pte->page_address & (PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    page = (SIZE_T)(Pte->page_address / PAGE_SIZE);
    if (page >= Adapter->AperturePageCount)
        return FALSE;
    pfn = Adapter->AperturePagePfns[page];
    if (pfn == AGXW_APERTURE_INVALID_PFN)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->BackingBound && shadow->BackingAperturePage == page &&
            shadow->CanonicalPhysicalAddress == ((uint64_t)pfn << PAGE_SHIFT) &&
            shadow->OwnerProcess != NULL && shadow->OwnerProcess != Process)
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (C2 round 3, rule D): Physical is a page VidMm keeps a table in,
 * the canonical page of a live twin. DeviceLock held. */
static BOOLEAN AgxwPageIsTwinCanonicalLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->CanonicalPhysicalAddress == Physical)
            return TRUE;
    }
    return FALSE;
}

/* C2 round 4 (N-3): TRUE when Physical is the canonical page of a live twin
 * that is actually active as a table (a root, or referenced by a valid entry
 * of another live twin). Stale/freed leaf twins whose canonical page VidMm
 * later reuses for an allocationless aperture DMA mapping return FALSE so they
 * fall through to the ordinary partial-leaf path without marking the process. */
static BOOLEAN AgxwPageIsActiveTableTwinCanonicalLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        uint64_t frame;
        ULONG other;

        if (!shadow->InUse || shadow->CanonicalPhysicalAddress != Physical)
            continue;
        if (shadow->RootOwner != NULL)
            return TRUE;
        if (shadow->HardwarePhysicalAddress.QuadPart <= 0)
            continue;
        frame = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
        for (other = 0u; other < Adapter->PageTableShadowCapacity; other++) {
            PAGXW_PAGE_TABLE_SHADOW parent = &Adapter->PageTableShadows[other];
            const volatile LONG64 *entries;
            ULONG entry;

            if (!parent->InUse || parent == shadow || parent->HardwareCpuAddress == NULL)
                continue;
            if (parent->LevelRecorded && parent->TableLevel == 0u &&
                parent->OwnerProcess != NULL)
                continue;
            entries = (const volatile LONG64 *)parent->HardwareCpuAddress;
            for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
                uint64_t val = (uint64_t)entries[entry];

                if ((val & NTASI_AGX_UAT_PTE_VALID) != 0u && AgxwUatEntryFrame(val) == frame)
                    return TRUE;
            }
        }
    }
    return FALSE;
}

/* Rule B (MEMORY-MODEL.md): an entry whose table page has no twin to be had
 * (the resolver gives a TABLE request no address, or the child's twin cannot
 * be made because the reserve is exhausted) is staged invalid and counted in
 * *InvalidatedOut instead of failing the update; the caller journals and
 * counts it after the commit. The GPU faults below that entry and is never
 * handed VidMm's page. */
static NTSTATUS AgxwPrepareTableEntries(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION TableTransaction,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Repeat,
    uint64_t *Staged,
    uint32_t OutputCount,
    uint32_t *InvalidatedOut)
{
    uint32_t output_index;
    uint32_t invalidated = 0u;

    *InvalidatedOut = 0u;
    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte pte;
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;
        PAGXW_PAGE_TABLE_SHADOW found;
        uint32_t source_index = Repeat ? 0u : output_index;
        NTSTATUS status;
        BOOLEAN made;
        BOOLEAN claimed;
        ULONG reclaim_before;
        LONG detail_before;
        ULONG plan_index;
        ULONG reason;
        UINT recorded_level;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 181);
            return STATUS_INVALID_PARAMETER;
        }

        /* Windows can publish a parent PTE before the child's first UPDATE or
         * MAP callback. Segment 0 then contains only the child's canonical
         * first 4 KiB PFN, which is often not 16 KiB aligned and says nothing
         * about the other three PFNs. Materialize/reuse the process-owned AGX
         * twin before encoding the parent pointer. Later child callbacks bind
         * their CPU/MDL identity to this exact provisional shadow. */
        if (pte.valid && pte.segment == 0u) {
            if (pte.zero) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 182);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.large_page) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 183);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.physical_adapter_index != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 184);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_table_page_size > 1u ||
                (Update->PageTableLevel != 1u &&
                 pte.page_table_page_size != 0u)) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 185);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_address == 0u ||
                (pte.page_address & (PAGE_SIZE - 1u)) != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 186);
                return STATUS_INVALID_PARAMETER;
            }
            /* Boot 2 (C2 round 3, D1): the one admission with create or
             * claim. A root is never a table pointer here, the process's own
             * included (a lookup with no process finds any owner, and for the
             * paging process only a twin recorded as a root is refused, rule
             * E). Checked before the preparation, so nothing is rebound or
             * claimed. For the paging process D1 also re-purposes a child
             * whose recorded level does not match (below), where it adopted
             * it before. */
            found = NULL;
            if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, pte.page_address, Update->hProcess, &found))
                found = NULL;
            if (found != NULL &&
                (Update->hProcess != NULL ? AgxwTwinIsRootLocked(Adapter, found)
                                          : found->RootOwner != NULL)) {
                AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_ROOT);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            claimed = Update->hProcess != NULL && found != NULL &&
                      found->OwnerProcess == NULL ? TRUE : FALSE;
            reclaim_before = TableTransaction->ReclaimCount;
            detail_before = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
            child_shadow = NULL;
            status = AgxwPageTableTransactionPrepareShadowLocked(
                TableTransaction, pte.page_address, NULL,
                Update->hProcess, &child_shadow);
            if (status == STATUS_INSUFFICIENT_RESOURCES) {
                /* Rule B (B5): no twin can be made for the child (nothing
                 * was prepared for it). The entry is written invalid. */
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            if (!NT_SUCCESS(status)) {
                LONG detail = InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0);

                /* C2 round 3 (the coordinator's (d)): another process's twin
                 * the preflight will not reclaim (191), or one found owned
                 * by another process (196), makes this entry invalid,
                 * counted as another owner; the update's other entries are
                 * written. The reclaim list and the detail are as before
                 * this entry. */
                if (Update->hProcess != NULL && (detail == 191 || detail == 196)) {
                    TableTransaction->ReclaimCount = reclaim_before;
                    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail_before);
                    AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_OWNER);
                    Staged[output_index] = 0u;
                    invalidated++;
                    continue;
                }
                if (detail < 191) {
                    (VOID)InterlockedExchange(
                        &Adapter->PagingFailureDetail, 188);
                }
                return status;
            }
            if (child_shadow == NULL ||
                child_shadow->HardwarePhysicalAddress.QuadPart <= 0) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 189);
                return STATUS_INVALID_DEVICE_STATE;
            }
            made = FALSE;
            for (plan_index = 0u; plan_index < TableTransaction->ShadowCount; plan_index++)
                if (TableTransaction->Shadow[plan_index].Shadow == child_shadow &&
                    TableTransaction->Shadow[plan_index].NewShadow)
                    made = TRUE;
            reason = AgxwTableChildAdmitLocked(
                Adapter, Update->hProcess, Update->PageTableLevel, child_shadow, made || claimed);
            if (Update->hProcess == NULL && reason == AGXW_TABLE_ADMIT && !made &&
                AgxwTwinLevelLocked(child_shadow, &recorded_level) &&
                recorded_level + 1u != Update->PageTableLevel)
                reason = AGXW_TABLE_REFUSE_LEVEL;
            if (reason == AGXW_TABLE_REFUSE_LEVEL && Update->PageTableLevel != 0u) {
                /* Part 8 (C1(a)), then C2 round 3 (rule B, M-1): a child of
                 * level L-1 found at another level, or with none recorded,
                 * is re-purposed: un-named everywhere first, zeroed into the
                 * transaction's changed count (so the change ends with the
                 * invalidate, and case A applies), its level recorded. */
                (VOID)AgxwTwinUnnameLocked(Adapter, child_shadow, AGXW_UNNAME_LEVEL);
                TableTransaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
                    Adapter, child_shadow, (LONG)Update->PageTableLevel - 1,
                    &Adapter->PagingTwinReuseZeroedLevel);
                TableTransaction->ChangedOwner = Update->hProcess;
                reason = AGXW_TABLE_ADMIT;
            }
            if (reason != AGXW_TABLE_ADMIT) {
                AgxwTableRefusalNoteLocked(Adapter, reason);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            /* Rule A: a twin this door created or claimed empty is recorded
             * at the level below. */
            if ((made || claimed) && Update->PageTableLevel != 0u) {
                child_shadow->TableLevel = (UCHAR)(Update->PageTableLevel - 1u);
                child_shadow->LevelRecorded = TRUE;
            }
            AgxwTableDoorNoteLocked(made ? &Adapter->PagingDoorSeg0Created : &Adapter->PagingDoorSeg0Found,
                                    Adapter);
            pte.page_address =
                (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
            pte.segment = 0u;
        } else if (pte.valid) {
            const struct agxw_dxgk_pte named = pte;
            PAGXW_PAGE_TABLE_SHADOW child = NULL;
            ULONG reason;

            /* Boot 2 (C2 round 3, D2): an aperture-segment pointer. The TABLE
             * resolve finds the twin bound at that page and generation (the
             * process's own or an unowned one; any for the paging process);
             * the one admission without create or claim decides. */
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &pte, (SIZE_T)AGXW_PAGE_SIZE,
                    AGXW_RESOLVE_TABLE, Update->hProcess)) {
                /* Rule B: the table page has no twin of this process, so the
                 * pointer gets no address. The entry is written invalid; a
                 * twin of another process bound there is counted (rule C). */
                if (Update->hProcess != NULL &&
                    AgxwApertureTableOtherOwnerLocked(Adapter, &named, Update->hProcess))
                    AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_OWNER);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            child = AgxwTwinAtHardwareLocked(Adapter, pte.page_address);
            reason = child != NULL
                         ? AgxwTableChildAdmitLocked(
                               Adapter, Update->hProcess, Update->PageTableLevel, child, FALSE)
                         : AGXW_TABLE_REFUSE_OWNER;
            if (reason != AGXW_TABLE_ADMIT) {
                AgxwTableRefusalNoteLocked(Adapter, reason);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            AgxwTableDoorNoteLocked(&Adapter->PagingDoorApertureFound, Adapter);
        }

        /* DriverProtection is the UMD's leaf-mapping metadata and VidMm
         * propagates it while constructing the intermediate tables for that
         * VA.  AGX non-leaf descriptors carry no leaf permissions or object
         * semantics, so validate the bits once at the request boundary and
         * deliberately encode the parent pointer with zero protection. */
        if (agxw_table_pte_from_dxgk(
                &pte, Update->PageTableLevel, 0u,
                &Staged[output_index]) != 0) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 190);
            return STATUS_INVALID_PARAMETER;
        }
    }
    *InvalidatedOut = invalidated;
    return STATUS_SUCCESS;
}

enum agxw_paging_update_detail {
    AGXW_UPDATE_DETAIL_NONE = 0,
    AGXW_UPDATE_DETAIL_HEADER = 1,
    AGXW_UPDATE_DETAIL_PROCESS = 2,
    AGXW_UPDATE_DETAIL_FLAGS = 3,
    AGXW_UPDATE_DETAIL_64K_LEVEL = 4,
    AGXW_UPDATE_DETAIL_PROTECTION = 5,
    AGXW_UPDATE_DETAIL_PARTIAL_CLEAR = 6,
    AGXW_UPDATE_DETAIL_INITIAL_PTE = 7,
    AGXW_UPDATE_DETAIL_SPAN = 8,
    AGXW_UPDATE_DETAIL_VA = 9,
    AGXW_UPDATE_DETAIL_ALLOCATION = 10,
    AGXW_UPDATE_DETAIL_ALLOCATION_RANGE = 11,
    AGXW_UPDATE_DETAIL_SHADOW = 12,
    AGXW_UPDATE_DETAIL_STAGING = 13,
    AGXW_UPDATE_DETAIL_CHILD_SHADOW = 14,
    AGXW_UPDATE_DETAIL_INITIAL_ENCODE = 15,
    AGXW_UPDATE_DETAIL_LEAF_64K = 16,
    AGXW_UPDATE_DETAIL_LEAF_4K = 17,
    AGXW_UPDATE_DETAIL_TABLE = 18,
    AGXW_UPDATE_DETAIL_PARTIAL_LIVE = 19,
    /* FAILURE-MODES-singlepage.md: a DriverProtection SINGLE_PAGE update the
     * KMD will not map (it is dropped in a client process). */
    AGXW_UPDATE_DETAIL_SP_USE64K = 20,         /* valid Use64KBPages entries */
    AGXW_UPDATE_DETAIL_SP_MIXED = 21,          /* valid and invalid entries */
    AGXW_UPDATE_DETAIL_SP_NOT_REPEATING = 22,  /* a 16 KiB group differs */
    AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS = 23, /* not one 16 KiB page */
    AGXW_UPDATE_DETAIL_SP_WRITABLE = 24,       /* not provably read-only */
    /* Boot 2 (C2 round 3, rule D): a client's one-entry InitialUpdate leaf
     * naming a page VidMm keeps a table in (dropped in a client process). Its
     * number is the rule-detail space's AGXW_RULE_D_DETAIL_TABLE_AS_DATA (41),
     * not the next update detail: 25 is AGXW_RULE_B_DETAIL_TABLE_ENTRY, and
     * both reach the process record and the drop journal (N-5). */
    AGXW_UPDATE_DETAIL_TABLE_AS_DATA = AGXW_RULE_D_DETAIL_TABLE_AS_DATA
};

/* Virtual paging context-resolution refusals. The low nibble carries the
 * agxw_set_root_system_context_class of the SystemContext that issued the
 * operation (0 unknown, 1 companion, 2 adapter-global), so a crash record names
 * the context shape instead of only the fact that resolution failed.
 *
 * These stay below 161 on purpose. AgxwUpdatePageTable preserves an already
 * recorded detail when it reads >= 161/181/191, so a stale virtual-paging code
 * in that range would silently suppress a later page-table refusal detail. */
#define AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS 100
#define AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE 120

static NTSTATUS AgxwUpdateRefuse(
    PAGXW_ADAPTER Adapter, enum agxw_paging_update_detail Detail,
    NTSTATUS Status)
{
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, (LONG)Detail);
    return Status;
}

static VOID AgxwCaptureUpdate(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Refused)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte pte;
    uint64_t first_va = 0u;
    uint64_t allocation_offset = 0u;
    uint64_t allocation_size = 0u;
    uint64_t driver_protection = 0u;
    uint64_t first_pte_flags = 0u;
    uint64_t pte_address = 0u;
    UINT flags = 0u;

    /* The first rejected UPDATE_PAGE_TABLE is the actionable one.  VidMm can
     * issue more recovery paging after the public boundary returns BUSY; do
     * not let a later valid callback erase the exact failing shape/detail. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0) {
        return;
    }
    /* A dropped update (never-fail client paging) latched the first-failure
     * record; only another refusal may replace it. */
    if (!Refused &&
        InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) != 0) {
        return;
    }
    /* Roughly forty-five interlocked full-barrier stores follow, on every
     * UPDATE_PAGE_TABLE, and they are pure telemetry: the capture exists to
     * describe a REJECTED update, and a rejection latches PagingPoisoned above.
     * The driver's own contract is explicit that "level 0 means no telemetry
     * whatsoever, down to the individual InterlockedIncrement"; this site
     * predates that rule. Under a MakeResident burst it is thousands of
     * uncontended-but-serializing RMWs per second inside DeviceLock. */
    /* A refusal is always captured (boot 89: diagnostics off left the
     * refused shape all zero); it keeps the detail the refusal just set. */
    if (!Refused && !AgxwDiagnosticsCountersEnabled(Adapter))
        return;

    if (!Refused)
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateLevel, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateStartIndex, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateEntryCount, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationPresent, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateMode, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePtePageSize, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteValid, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteSegment, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteNoExecute, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteReadOnly, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteZero, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteLargePage, 0);
    if (Update != NULL) {
        flags = AgxwUpdateFlagsValue(&Update->Flags);
        first_va = (uint64_t)Update->FirstPteVirtualAddress;
        allocation_offset = (uint64_t)Update->AllocationOffsetInBytes;
        driver_protection = Update->DriverProtection;
        if (Update->hAllocation != NULL &&
            AgxwGetAllocationPagingPlan(
                Adapter, Update->hAllocation, &plan)) {
            allocation_size = plan.allocation_size;
        }
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateLevel, (LONG)Update->PageTableLevel);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateStartIndex, (LONG)Update->StartIndex);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateEntryCount,
            (LONG)Update->NumPageTableEntries);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateAllocationPresent,
            Update->hAllocation != NULL ? 1 : 0);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateMode, (LONG)Update->UpdateMode);

        RtlZeroMemory(&pte, sizeof(pte));
        if (Update->pPageTableEntries != NULL) {
            first_pte_flags = Update->pPageTableEntries[0].Flags;
        }
        if (Update->pPageTableEntries != NULL &&
            AgxwDxgkPteConvert(&Update->pPageTableEntries[0], &pte)) {
            pte_address = pte.page_address;
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePtePageSize,
                (LONG)pte.page_table_page_size);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteValid, (LONG)pte.valid);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteSegment, (LONG)pte.segment);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteNoExecute,
                (LONG)pte.no_execute);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteReadOnly,
                (LONG)pte.read_only);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteZero, (LONG)pte.zero);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteLargePage,
                (LONG)pte.large_page);
        }
    }
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFlags, (LONG)flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaLow, (LONG)(uint32_t)first_va);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaHigh, (LONG)(uint32_t)(first_va >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetLow,
        (LONG)(uint32_t)allocation_offset);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetHigh,
        (LONG)(uint32_t)(allocation_offset >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressLow, (LONG)(uint32_t)pte_address);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressHigh,
        (LONG)(uint32_t)(pte_address >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsLow,
        (LONG)(uint32_t)first_pte_flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsHigh,
        (LONG)(uint32_t)(first_pte_flags >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeLow,
        (LONG)(uint32_t)allocation_size);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeHigh,
        (LONG)(uint32_t)(allocation_size >> 32));
}

/* DeviceLock is held by BuildPagingBuffer. A non-fixed zero USC decision must
 * be based on a complete same-process inventory: any live/transitional slot
 * that cannot be traced through its VM to a valid KMD device makes the proof
 * incomplete and therefore preserves the raw USC bit. */
static VOID AgxwInspectProcessUscWindowsLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE ProcessHandle,
    uint64_t UpdateBase,
    uint64_t UpdateSize,
    uint32_t *LiveWindowCount,
    BOOLEAN *InventoryComplete,
    BOOLEAN *OverlapsWindow)
{
    uint64_t update_end;
    uint32_t index;

    if (LiveWindowCount == NULL || InventoryComplete == NULL ||
        OverlapsWindow == NULL) {
        return;
    }
    *LiveWindowCount = 0u;
    *InventoryComplete = FALSE;
    *OverlapsWindow = FALSE;
    if (Adapter == NULL || ProcessHandle == NULL || UpdateSize == 0u ||
        (UpdateBase & AGXW_PAGE_MASK) != 0u ||
        (UpdateSize & AGXW_PAGE_MASK) != 0u ||
        UpdateBase > UINT64_MAX - UpdateSize) {
        return;
    }
    update_end = UpdateBase + UpdateSize;
    *InventoryComplete = TRUE;

    for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
        const struct agxw_context_slot *slot =
            &Adapter->ContextTable.slots[index];
        PAGXW_DEVICE device;
        uint32_t vm_id;
        uint64_t usc_base;
        uint64_t usc_end;

        if (slot->state == AGXW_CONTEXT_SLOT_FREE)
            continue;
        if (slot->state != AGXW_CONTEXT_SLOT_LIVE) {
            *InventoryComplete = FALSE;
            continue;
        }
        if ((slot->description.private_flags &
             AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u) {
            /* The VA-interlock context is deliberately queue-less: it is the
             * first same-process owner available while VidMm establishes the
             * user root and therefore is valid only in this exact shape. */
            if (slot->description.private_flags !=
                    AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK ||
                slot->backend_materialized != 0u ||
                slot->backend_cookie != 0u) {
                *InventoryComplete = FALSE;
                continue;
            }
        } else if (slot->backend_materialized == 0u ||
                   slot->backend_cookie == 0u) {
            *InventoryComplete = FALSE;
            continue;
        }

        vm_id = slot->description.vm_id;
        if (vm_id == 0u || vm_id >= AGXW_VM_CONTEXT_COUNT) {
            *InventoryComplete = FALSE;
            continue;
        }
        device = Adapter->UserDevices[vm_id];
        if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter || device->VmId != vm_id ||
            device->KmdProcess == NULL) {
            *InventoryComplete = FALSE;
            continue;
        }
        if (device->KmdProcess != ProcessHandle)
            continue;

        (*LiveWindowCount)++;
        usc_base = slot->description.usc_exec_base;
        if ((usc_base & AGXW_PAGE_MASK) != 0u ||
            !agxw_va_range_is_user(
                usc_base, AGXW_USC_EXEC_WINDOW_SIZE)) {
            *InventoryComplete = FALSE;
            continue;
        }
        usc_end = usc_base + AGXW_USC_EXEC_WINDOW_SIZE;
        if (UpdateBase < usc_end && usc_base < update_end)
            *OverlapsWindow = TRUE;
    }
}

static VOID AgxwCaptureEffectiveUpdateProtection(
    PAGXW_ADAPTER Adapter,
    uint64_t EffectiveDriverProtection,
    uint32_t CanonicalizationReason)
{
    /* Preserve the first poisoned callback exactly like AgxwCaptureUpdate. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PagingFailureLatched, 0, 0) != 0) {
        return;
    }
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)EffectiveDriverProtection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(EffectiveDriverProtection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        (LONG)CanonicalizationReason);
    if (CanonicalizationReason !=
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE) {
        (VOID)InterlockedIncrement(
            &Adapter->PagingUpdateProtectionCanonicalizationCount);
    }
}

/* DeviceLock is held. Resolve the exact process object and decide whether
 * this UPDATE publishes, replays, or merely prepares a replacement root
 * before any table transaction becomes live.  A publish candidate remains
 * stable until commit because process destruction takes the same lock. */
static BOOLEAN AgxwPageTableRootPreflightLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t RootPhysicalAddress, UINT RootEntries,
    BOOLEAN InitialUpdate,
    PAGXW_PROCESS *PublishProcess)
{
    PAGXW_PROCESS process;
    UINT expected_entries = agxw_page_table_entry_count(2u);
    int action;

    if (PublishProcess == NULL)
        return FALSE;
    *PublishProcess = NULL;

    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == ProcessHandle)
            break;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u)
        return FALSE;

    action = agxw_page_table_root_update_action(
        process->RootPhysicalAddress, process->RootEntries,
        RootPhysicalAddress, RootEntries, expected_entries,
        InitialUpdate ? 1u : 0u);
    if (action == AGXW_ROOT_UPDATE_REFUSE)
        return FALSE;
    if (action == AGXW_ROOT_UPDATE_PUBLISH)
        *PublishProcess = process;
    return TRUE;
}

/* Preflight already retained this exact object under DeviceLock. Publish is
 * assignment-only and therefore cannot strand a committed table update. */
static VOID AgxwPageTableRootCommitLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PROCESS Process,
    uint64_t RootPhysicalAddress, UINT RootEntries)
{
    uint32_t matching_vms = 0u;
    uint32_t index;

    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootLow,
        (LONG)(uint32_t)RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootHigh,
        (LONG)(uint32_t)(RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootLow,
        (LONG)(uint32_t)Process->RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootHigh,
        (LONG)(uint32_t)(Process->RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishDeviceReferences,
        (LONG)Process->DeviceReferences);
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];

        if (slot->state != AGXW_VM_SLOT_FREE &&
            slot->description.process_cookie ==
                (uint64_t)(ULONG_PTR)Process)
            matching_vms++;
    }
    (VOID)InterlockedExchange(
        &Adapter->RootPublishMatchingVmCount, (LONG)matching_vms);
    Process->RootPhysicalAddress = RootPhysicalAddress;
    Process->RootEntries = RootEntries;
    (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 0);
}

/* FAILURE-MODES-singlepage.md A: CONTRACT.md SS3.5/SS4.7 SINGLE_PAGE on a
 * level-0 update that names an allocation. Honeykrisp binds its 64 KiB zero
 * BO over 32 MiB this way (hk_descriptor_table.c:136); VidMm splits it per
 * leaf and sends each piece with the allocation's PFNs. The linear
 * allocation-range test cannot describe that, and the per-page allocation
 * leaf transaction (offset + i * 16 KiB) would run past the BO, so neither is
 * used: the source entries are validated as one repeated 16 KiB page and the
 * one read-only AGX PTE the core proves goes into every output entry. No
 * shadow is ever created here. DeviceLock held. */
typedef struct _AGXW_SINGLE_PAGE_APPLY {
    uint64_t Pte;
    uint64_t FirstPhysical;
    uint32_t Verdict; /* enum agxw_g17_single_page_verdict */
} AGXW_SINGLE_PAGE_APPLY;

static NTSTATUS AgxwPrepareSinglePageLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Use64K,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    AGXW_SINGLE_PAGE_APPLY *Apply,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut)
{
    struct agxw_dxgk_pte *groups = Adapter->PagingLeafSourceGroups;
    uint32_t output_index;
    uint32_t group_index;
    uint32_t verdict = 0u;
    uint64_t pte = 0u;
    int result;

    RtlZeroMemory(Apply, sizeof(*Apply));
    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (OutputCount == 0u || OutputCount > AGXW_PAGING_MAX_STAGED_ENTRIES)
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING, STATUS_INVALID_PARAMETER);
    if (Use64K) {
        /* A 64 KiB entry repeated repeats 64 KiB, not the 16 KiB page the
         * UMD asked for (FAILURE-MODES U1). Only an all-invalid update, the
         * unmap or eviction of a fill, is representable. */
        uint32_t input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
        uint32_t input_index;

        for (input_index = 0u; input_index < input_count; input_index++) {
            struct agxw_dxgk_pte entry;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[Repeat ? 0u : input_index],
                    &entry))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_64K, STATUS_DATA_ERROR);
            if (entry.valid)
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_SP_USE64K,
                    STATUS_NOT_SUPPORTED);
            if (entry.zero || entry.large_page ||
                entry.physical_adapter_index != 0u)
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS,
                    STATUS_INVALID_PARAMETER);
        }
        RtlZeroMemory(Staged, (SIZE_T)OutputCount * sizeof(Staged[0]));
        Apply->Verdict = AGXW_G17_SINGLE_PAGE_INVALID;
        return STATUS_SUCCESS;
    }
    for (output_index = 0u; output_index < OutputCount; output_index++) {
        for (group_index = 0u; group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            struct agxw_dxgk_pte *entry =
                &groups[output_index * AGXW_PTE_GROUP_COALESCE_4K +
                        group_index];
            uint32_t source_index =
                Repeat ? 0u
                       : output_index * AGXW_PTE_GROUP_COALESCE_4K +
                             group_index;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[source_index], entry))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_4K, STATUS_DATA_ERROR);
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, entry, (SIZE_T)AGXW_WDDM_PAGE_SIZE,
                    AGXW_RESOLVE_LEAF, Update->hProcess))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_4K,
                    STATUS_CONFLICTING_ADDRESSES);
        }
    }
    result = agxw_single_page_leaf_encode(
        groups, OutputCount, DriverProtection, &pte, &verdict);
    switch (result) {
    case AGXW_SINGLE_PAGE_OK:
        break;
    case AGXW_SINGLE_PAGE_ERR_MIXED:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_MIXED, STATUS_INVALID_PARAMETER);
    case AGXW_SINGLE_PAGE_ERR_NOT_REPEATING:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_NOT_REPEATING,
            STATUS_INVALID_PARAMETER);
    case AGXW_SINGLE_PAGE_ERR_NOT_CONTIGUOUS:
        if (groups[0].valid && AgxwUsesAgx3Backend(Adapter) &&
            Update->hAllocation != NULL && TransactionOut != NULL) {
            uint64_t shadow_pte = 0u;
            uint64_t shadow_pa = 0u;
            struct ntasi_agx_uat_prot got, read_only;
            NTSTATUS shadow_status;

            /* Pure 1-segment UMA RAM fragmentation can back a 64 KiB single-page
             * read-only allocation (e.g. Vulkan sparse zero page) with non-contiguous
             * or non-16 KiB-aligned 4 KiB pages. Materialize one allocation-owned
             * 16 KiB UMA shadow slab via the standard leaf transaction and verify
             * the resulting PTE is strictly read-only before broadcasting it. */
            shadow_status = AgxwPrepareAllocationLeafTransactionLocked(
                Adapter, Update->hAllocation, 0u,
                groups, 1u, DriverProtection, &shadow_pte, TransactionOut);
            if (NT_SUCCESS(shadow_status) && shadow_pte != 0u &&
                ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14,
                                         shadow_pte, &shadow_pa, &got) ==
                    NTASI_AGX_UAT_OK &&
                ntasi_agx_uat_user_protection(true, false, &read_only) ==
                    NTASI_AGX_UAT_OK &&
                got.os == read_only.os && got.ap == read_only.ap &&
                got.uxn == read_only.uxn && got.pxn == read_only.pxn &&
                got.attridx == read_only.attridx && got.sh == read_only.sh &&
                got.ng == read_only.ng) {
                pte = shadow_pte;
                verdict = OutputCount >= 2u ? AGXW_G17_SINGLE_PAGE_REPEATED
                                            : AGXW_G17_SINGLE_PAGE_ONE_GROUP;
                for (output_index = 0u; output_index < OutputCount; output_index++)
                    Staged[output_index] = pte;
                Apply->Pte = pte;
                Apply->FirstPhysical = shadow_pa;
                Apply->Verdict = verdict;
                return STATUS_SUCCESS;
            }
            if (*TransactionOut != NULL) {
                AgxwAbortAllocationLeafTransactionLocked(*TransactionOut);
                *TransactionOut = NULL;
            }
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS,
            STATUS_DATATYPE_MISALIGNMENT);
    case AGXW_SINGLE_PAGE_ERR_WRITABLE:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_WRITABLE, STATUS_INVALID_PARAMETER);
    default:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING, STATUS_INVALID_PARAMETER);
    }
    for (output_index = 0u; output_index < OutputCount; output_index++)
        Staged[output_index] = pte;
    Apply->Pte = pte;
    Apply->FirstPhysical = groups[0].valid ? groups[0].page_address : 0u;
    Apply->Verdict = verdict;
    return STATUS_SUCCESS;
}

/* Telemetry (0.19.17.0): cumulative 16 KiB groups this path encoded, split
 * by whether they map the source pages directly or through a shadow, and by
 * the allocation's CPU cache class as the direct-binding registry resolves it
 * (AgxwGetAllocationBindingIdentityLocked: AGXW_ALLOCATION.Plan.cached).
 * Allocationless updates have no class. The first shadowed group is recorded
 * once and persisted urgently. DeviceLock held. */
static VOID AgxwNoteEncodedGroupsLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    uint32_t Direct, uint32_t Shadowed, uint32_t FirstShadowIndex)
{
    enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    uintptr_t cookie = 0u;
    uint64_t generation = 0u;
    LONG total;

    if (Update->hAllocation == NULL ||
        !AgxwGetAllocationBindingIdentityLocked(
            Adapter, Update->hAllocation, &cookie, &generation,
            &cache_class)) {
        (VOID)InterlockedExchangeAdd(
            &Adapter->PagingGroupsUnknownClass, (LONG)(Direct + Shadowed));
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsDirectWb, (LONG)Direct);
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsShadowWb, (LONG)Shadowed);
    } else {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsDirectWc, (LONG)Direct);
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsShadowWc, (LONG)Shadowed);
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_GROUPS);
    if (Shadowed == 0u)
        return;
    total = InterlockedExchangeAdd(&Adapter->PagingShadowGroups, (LONG)Shadowed) +
            (LONG)Shadowed;
    if (InterlockedCompareExchange(&Adapter->PagingShadowFirstRecorded, 1, 0) == 0) {
        uint64_t va = ((uint64_t)Update->FirstPteVirtualAddress &
                       ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u)) +
                      (uint64_t)(FirstShadowIndex == UINT32_MAX ? 0u : FirstShadowIndex) *
                          NTASI_AGX_UAT_PAGE_SIZE;

        Adapter->PagingShadowFirstVa = (LONG64)va;
        /* K1: identities, never the handles. */
        Adapter->PagingShadowFirstAllocationGeneration = (LONG64)generation;
        Adapter->PagingShadowFirstProcessOrdinal =
            (LONG64)AgxwProcessOrdinalLocked(Adapter, Update->hProcess);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SHADOW);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    } else if (total <= 64 || (total & (total - 1)) == 0) {
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SHADOW);
    }
}

/* After commit, DeviceLock held: the journal line and the persisted summary
 * the next hardware boot reads to confirm VidMm's inferred repeat encoding
 * (FAILURE-MODES E1). */
static VOID AgxwNoteSinglePageApplyLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    UINT Flags, uint64_t LogicalPageSize,
    const AGXW_SINGLE_PAGE_APPLY *Apply)
{
    struct agxw_allocation_plan plan;
    uint64_t allocation_size = 0u;
    uint64_t back = (uint64_t)Update->StartIndex * LogicalPageSize;
    uint64_t first_va = (uint64_t)Update->FirstPteVirtualAddress;
    uint64_t leaf_base = back <= first_va ? first_va - back : 0u;
    uint64_t end_va;
    LONG applies;

    if (AgxwGetAllocationPagingPlan(Adapter, Update->hAllocation, &plan))
        allocation_size = plan.allocation_size;
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_SINGLE_PAGE,
        (LONG)(allocation_size > 0xffffffffu ? 0xffffffffu
                                             : (uint32_t)allocation_size),
        agxw_g17_ddi_single_page_where(
            Update->StartIndex, Update->NumPageTableEntries, Apply->Verdict,
            Flags),
        agxw_g17_ddi_single_page_detail(
            Apply->FirstPhysical, leaf_base,
            (uint64_t)Update->AllocationOffsetInBytes));
    if (Apply->Verdict == AGXW_G17_SINGLE_PAGE_INVALID) {
        (VOID)InterlockedIncrement(&Adapter->PagingSinglePageInvalidApplies);
        (VOID)InterlockedOr(&Adapter->PagingSinglePageVerdict, 0x4);
        return;
    }
    applies = InterlockedIncrement(&Adapter->PagingSinglePageApplies);
    (VOID)InterlockedExchangeAdd(
        &Adapter->PagingSinglePageEntries,
        (LONG)((uint64_t)Update->NumPageTableEntries *
               (LogicalPageSize / AGXW_WDDM_PAGE_SIZE)));
    (VOID)InterlockedOr(
        &Adapter->PagingSinglePageVerdict,
        Apply->Verdict == AGXW_G17_SINGLE_PAGE_REPEATED ? 0x1 : 0x2);
    end_va = first_va +
             (uint64_t)Update->NumPageTableEntries * LogicalPageSize;
    if (applies == 1) {
        Adapter->PagingSinglePageFirstStart = (LONG)Update->StartIndex;
        Adapter->PagingSinglePageFirstCount =
            (LONG)Update->NumPageTableEntries;
        Adapter->PagingSinglePageFirstPfn =
            (LONG64)(Apply->FirstPhysical >> 12);
        Adapter->PagingSinglePageLowVa = (LONG64)first_va;
        Adapter->PagingSinglePageHighVa = (LONG64)end_va;
    } else {
        if (first_va < (uint64_t)Adapter->PagingSinglePageLowVa)
            Adapter->PagingSinglePageLowVa = (LONG64)first_va;
        if (end_va > (uint64_t)Adapter->PagingSinglePageHighVa)
            Adapter->PagingSinglePageHighVa = (LONG64)end_va;
    }
    /* Persisted after DeviceLock (E2): every one of the first 64, then at
     * powers of two; the first four are flushed to the hive. */
    if (applies <= 64 || (applies & (applies - 1)) == 0) {
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SINGLE_PAGE);
        if (applies <= 4)
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
}

/* Rule B, DeviceLock held, after the commit: Count entries of this directory
 * update were written invalid because their table page had no twin
 * (AgxwPrepareTableEntries); Windows got success. The process's VA space now
 * has a hole VidMm does not know about, so it is marked like a dropped update
 * (its devices' submits are refused from here on, FAILURE-MODES-singlepage.md
 * D4), counted with the drops and journalled. */
static VOID AgxwNoteTableEntriesInvalidatedLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, UINT Flags,
    uint32_t Count)
{
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    LONG process_count;
    LONG adapter_count;

    process_count = AgxwProcessNoteDroppedUpdateLocked(
        Adapter, Update->hProcess, va, AGXW_RULE_B_DETAIL_TABLE_ENTRY,
        (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
        Flags);
    adapter_count = InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    if (adapter_count <= 16 || (adapter_count & (adapter_count - 1)) == 0)
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Update->hProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            Flags, AGXW_RULE_B_DETAIL_TABLE_ENTRY, (uint32_t)process_count),
        STATUS_SUCCESS,
        agxw_g17_ddi_drop_detail(
            va, Count, 0u, Update->hAllocation != NULL, 0, 0),
        adapter_count);
}

/* Part 5 (C68): a valid leaf entry names a live twin's 16 KiB page (the
 * paging process's mapping of one of its page tables). DeviceLock held. */
static BOOLEAN AgxwEntryNamesLiveTwinLocked(PAGXW_ADAPTER Adapter, uint64_t Entry)
{
    const uint64_t frame = AgxwUatEntryFrame(Entry);
    ULONG index;

    if ((Entry & NTASI_AGX_UAT_PTE_VALID) == 0u || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        const PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwarePhysicalAddress.QuadPart > 0 &&
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS) == frame)
            return TRUE;
    }
    return FALSE;
}

/* Part 6 (C70; the coordinator's ruling on c13j). Shadow was just built
 * from VidMm's page (A13) for the UPDATE: VidMm moved a table there. Every
 * entry a COPY wrote in the table it moved is written invalid here, before
 * anything can reach the new twin: VidMm's page never received the copy, and
 * after the move neither VidMm's older value nor our copied one is known to
 * be current; a fault is the safe direction. For a leaf the moved table is a
 * marked twin of the same process whose marks were written at the VA this
 * UPDATE's own arguments name (FirstPteVirtualAddress less StartIndex); that
 * twin's marks are then spent, at the commit (C72: an abort leaves them).
 * A directory or root has no such VA in its
 * UPDATE, so every marked twin of that process and level counts. The entries
 * are added to the build's own count, so the commit writes them invalid in
 * VidMm's new page too and marks the process (AgxwPageTableRebuildNoteLocked).
 * Counted and journalled. DeviceLock held. */
static VOID AgxwCopyMarksApplyToRebuildLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PAGXW_PAGE_TABLE_SHADOW Shadow,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, uint64_t LogicalPageSize)
{
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan = NULL;
    volatile LONG64 *twin;
    const volatile LONG64 *vidmm = (const volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
    uint64_t base = UINT64_MAX;
    ULONG invalidated = 0u;
    /* Boot 2 (item 1): copied entries the build itself already wrote
     * invalid (VidMm's page holds a valid entry there that the authority,
     * holding the copy, does not): still a copied index the rebuild wrote
     * invalid, so counted here too, and not twice in the build's count. */
    ULONG already = 0u;
    ULONG index;

    if (InterlockedCompareExchange(&Adapter->PagingCopyMarkedTwins, 0, 0) == 0 ||
        Shadow == NULL || Shadow->HardwareCpuAddress == NULL)
        return;
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        if (Transaction->Shadow[index].Shadow == Shadow && Transaction->Shadow[index].NewShadow &&
            Transaction->Shadow[index].Rebuilt)
            plan = &Transaction->Shadow[index];
    }
    if (plan == NULL)
        return;
    if (Update->PageTableLevel == 0u &&
        (uint64_t)Update->StartIndex * LogicalPageSize <= (uint64_t)Update->FirstPteVirtualAddress)
        base = (uint64_t)Update->FirstPteVirtualAddress -
               (uint64_t)Update->StartIndex * LogicalPageSize;
    twin = (volatile LONG64 *)Shadow->HardwareCpuAddress;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW marked = &Adapter->PageTableShadows[index];
        BOOLEAN exact;
        ULONG word;

        if (!marked->InUse || marked == Shadow || marked->CopyMarkCount == 0u ||
            marked->OwnerProcess != Update->hProcess ||
            marked->TableLevel != (UCHAR)Update->PageTableLevel)
            continue;
        exact = Update->PageTableLevel == 0u && base != UINT64_MAX &&
                marked->CopyMarkBaseVa == base;
        if (Update->PageTableLevel == 0u && !exact && marked->CopyMarkBaseVa != UINT64_MAX)
            continue;
        for (word = 0u; word < RTL_NUMBER_OF(marked->CopyMarks); word++) {
            uint64_t bits = marked->CopyMarks[word];
            ULONG bit;

            for (bit = 0u; bits != 0u && bit < 64u; bit++) {
                if ((bits & (UINT64_C(1) << bit)) == 0u)
                    continue;
                bits &= ~(UINT64_C(1) << bit);
                if (twin[word * 64u + bit] != 0) {
                    twin[word * 64u + bit] = 0;
                    invalidated++;
                } else if (vidmm != NULL &&
                           ((uint64_t)vidmm[word * 64u + bit] & NTASI_AGX_UAT_PTE_VALID) != 0u) {
                    already++;
                }
            }
        }
        /* C72: spent only when the transaction commits. */
        if (invalidated != 0u && AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(Shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        if (exact && Transaction->CopySpentCount < RTL_NUMBER_OF(Transaction->CopySpent))
            Transaction->CopySpent[Transaction->CopySpentCount++] = marked;
    }
    if (invalidated == 0u && already == 0u)
        return;
    plan->RebuildInvalidated += invalidated;
    Transaction->CopyInvalidated += invalidated + already;
    Transaction->CopyLevel = Update->PageTableLevel;
    Transaction->CopyVa = (uint64_t)Update->FirstPteVirtualAddress;
}

static NTSTATUS AgxwUpdatePageTable(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte initial_table_pte;
    struct agxw_dxgk_pte repeated_pte;
    struct agxw_dxgk_pte repeated_group[AGXW_PTE_GROUP_COALESCE_4K];
    PAGXW_ALLOCATION_LEAF_TRANSACTION leaf_transaction = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    PAGXW_PAGE_TABLE_SHADOW table_shadow;
    PAGXW_PROCESS root_process = NULL;
    volatile LONG64 *canonical_destination;
    volatile LONG64 *hardware_destination;
    uint64_t *staged = Adapter->PagingStaging;
    uint32_t destination_index;
    uint32_t group_size;
    uint32_t output_count;
    UINT flags;
    uint64_t logical_page_size = AGXW_WDDM_PAGE_SIZE;
    uint64_t base_va = 0u;
    BOOLEAN base_known = FALSE;
    ULONG changed_valid = 0u;
    uint64_t effective_driver_protection = 0u;
    BOOLEAN has_plan = FALSE;
    BOOLEAN allow_allocationless_dma = FALSE;
    BOOLEAN use_paging_dma_twin = FALSE;
    uint64_t paging_dma_twin_address = 0u;
    BOOLEAN partial_initial_clear = FALSE;
    BOOLEAN g17_partial_leaf = FALSE;
    uint32_t g17_partial_valid = 0u;
    BOOLEAN initial_table_leaf = FALSE;
    BOOLEAN entries_prepared = FALSE;
    BOOLEAN repeat;
    BOOLEAN use64k;
    NTSTATUS status;
    LONG zero_copy_64k_delta = 0;
    LONG zero_copy_4k_delta = 0;
    LONG local_direct_delta = 0;
    LONG local_unexpected_delta = 0;
    LONG local_mixed_delta = 0;
    uint32_t protection_reason =
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE;
    uint32_t index;
    uint32_t g17_skip_first = 0u;
    uint32_t g17_skip_count = 0u;
    uint32_t g17_skip_valid = 0u;
    BOOLEAN single_page = FALSE;
    AGXW_SINGLE_PAGE_APPLY single_page_apply;
    uint32_t encoded_direct = 0u;
    uint32_t encoded_shadowed = 0u;
    uint32_t first_shadow_index = UINT32_MAX;
    uint32_t table_invalidated = 0u;
    BOOLEAN clear_canonical = FALSE;
    BOOLEAN mirror_rebuild = FALSE;
    BOOLEAN new_leaf = FALSE;
    UCHAR leaf_initial_unit = 0u;

    RtlZeroMemory(&single_page_apply, sizeof(single_page_apply));
    AgxwCaptureUpdate(Adapter, Update, FALSE);
    /* Details describe this call only: the drop decision (never-fail client
     * paging) and the >= 161/181/191 hand-offs below must never read a
     * detail left by an earlier callback. */
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);

    if (Update == NULL || Update->PageTableAddress.CpuVirtual == NULL ||
        Update->pPageTableEntries == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        Update->Reserved0 != 0u || Update->pPageTableEntries64KB != NULL) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_HEADER, STATUS_INVALID_PARAMETER);
    }
    if (Update->hProcess != NULL &&
        !AgxwProcessHandleValid(Adapter, Update->hProcess)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROCESS, STATUS_INVALID_HANDLE);
    }

    flags = AgxwUpdateFlagsValue(&Update->Flags);
    /* Repeat, InitialUpdate, NotifyEviction and Use64KBPages are the complete
     * WDDM 2.0 flag set. DualPteSupported=0 means the 64 KiB entries remain in
     * pPageTableEntries; pPageTableEntries64KB stays NULL. */
    if ((flags & ~0xfu) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_FLAGS, STATUS_NOT_SUPPORTED);
    }
    repeat = (flags & 0x1u) != 0u ? TRUE : FALSE;
    use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    /* The privileged DMA-pool allocation is created by VidMm, not by the
     * miniport, so its first GPU mapping has no hAllocation. Keep this
     * exception initial/non-repeated and require leaf preparation to prove
     * every source page against one live allocationless aperture MAP. */
    allow_allocationless_dma =
        Update->hAllocation == NULL && !repeat &&
        (flags == 0x2u || flags == 0xau) &&
        Update->AllocationOffsetInBytes == 0u;
    use_paging_dma_twin = AgxwPagingDmaTwinUpdateValidLocked(
        Adapter, Update, flags, repeat, &paging_dma_twin_address);
    if (use64k) {
        if (Update->PageTableLevel != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_64K_LEVEL,
                STATUS_INVALID_PARAMETER);
        }
        logical_page_size = AGXW_WDDM_LARGE_PAGE_SIZE;
    }
    group_size = Update->PageTableLevel == 0u
                     ? AGXW_PTE_GROUP_COALESCE_4K
                     : AGXW_PTE_GROUP_NATIVE_16K;
    /* DriverProtection is leaf metadata. VidMm propagates the client's
     * bits into the directory updates it makes for that VA, and directory
     * entries are encoded with zero protection (AgxwPrepareTableEntries), so
     * the bits are validated only where they are used: level 0. A client's
     * unknown bit must not fail a level-1/2 write (FAILURE-MODES D15). */
    if (Update->PageTableLevel == 0u &&
        (Update->DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROTECTION,
            STATUS_INVALID_PARAMETER);
    }
    single_page = Update->PageTableLevel == 0u &&
                  Update->hAllocation != NULL &&
                  (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u;

    /* VidMm's paging-process initialization on Windows 11 clears logical leaf
     * indices 1..8191 with one repeated zero PTE. The AGX leaf has 2048
     * physical 16 KiB entries, so this first-time invalid clear must round out
     * to groups 0..2047. Never grant that rounding to a valid PTE or a live
     * update: doing so could unmap or replace neighbouring 4 KiB state. */
    if (!use64k && Update->PageTableLevel == 0u &&
        group_size == AGXW_PTE_GROUP_COALESCE_4K && repeat &&
        (flags & 0x2u) != 0u &&
        ((Update->StartIndex % group_size) != 0u ||
         (Update->NumPageTableEntries % group_size) != 0u)) {
        uint32_t group_index;
        uint64_t encoded = UINT64_MAX;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &repeated_pte) ||
            repeated_pte.valid) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        for (group_index = 0u;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            repeated_group[group_index] = repeated_pte;
        }
        if (agxw_pte_group_coalesce(
                repeated_group, AGXW_PTE_GROUP_COALESCE_4K,
                Update->DriverProtection, &encoded) != 0 || encoded != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        partial_initial_clear = TRUE;
    }

    /* The next paging-process callback maps one VidMm-owned page-table
     * allocation through a logical leaf PTE. It has no KMD allocation handle,
     * and its wire PA is only the canonical first 4 KiB PFN. Admit only the
     * exact captured InitialUpdate shape; the existing hardware-table shadow
     * lookup below must prove and substitute its contiguous 16 KiB AGX twin. */
    RtlZeroMemory(&initial_table_pte, sizeof(initial_table_pte));
    /* Boot 2 (C2 round 3, rule D): the shape is special for the paging
     * process only, whose tree the GPU never walks. For a client it is an
     * ordinary update, never one that maps a table twin as data; one that
     * names a page VidMm keeps a table in (a live twin's canonical page) is
     * refused by the R0 drop. A client's paging DMA twin (its own contiguous
     * allocation) and the pages of one allocationless aperture MAP (the DMA
     * pool's, which hold no table) are never a twin's canonical page, so
     * they keep today's leaf rules below. */
    if (!use64k && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL && Update->hProcess != NULL &&
        Update->NumPageTableEntries == 1u && flags == 0x2u) {
        struct agxw_dxgk_pte shape_pte;
        BOOLEAN is_aperture;

        if (AgxwDxgkPteConvert(&Update->pPageTableEntries[0], &shape_pte) && shape_pte.valid) {
            is_aperture = shape_pte.segment != 0u;
            if (AgxwNormalizeDxgkPteLocked(Adapter, &shape_pte, (SIZE_T)AGXW_WDDM_PAGE_SIZE,
                                           AGXW_RESOLVE_LEAF, Update->hProcess) &&
                (is_aperture
                     ? AgxwPageIsActiveTableTwinCanonicalLocked(Adapter, shape_pte.page_address)
                     : AgxwPageIsTwinCanonicalLocked(Adapter, shape_pte.page_address)))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_TABLE_AS_DATA, STATUS_INVALID_PARAMETER);
        }
    }
    if (!use64k && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL && Update->hProcess == NULL &&
        Update->NumPageTableEntries == 1u && flags == 0x2u) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &initial_table_pte)) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                STATUS_INVALID_PARAMETER);
        }
        if (agxw_initial_table_leaf_span(
                Update->PageTableLevel, Update->StartIndex,
                Update->NumPageTableEntries, 1u, repeat ? 1u : 0u, 1u,
                initial_table_pte.valid, &destination_index,
                &output_count) == 0) {
            if (Update->DriverProtection != 0u ||
                initial_table_pte.zero != 0u ||
                initial_table_pte.large_page != 0u ||
                initial_table_pte.physical_adapter_index != 0u ||
                initial_table_pte.page_table_page_size != 0u) {
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                    STATUS_INVALID_PARAMETER);
            }
            /* Part 8 (U1; the coordinator: "segment 1 is our normal
             * segment, so `segment != 0` is a wrong check, not a refusal
             * to convert. Accept what AgxwNormalizeDxgkPteLocked accepts").
             * The table page named by aperture offset is normalized to its
             * canonical page, as every other PTE is (a segment-0 PTE is
             * unchanged); only a PTE the normalization cannot resolve is
             * refused, and that refusal takes the one exit. */
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &initial_table_pte, (SIZE_T)AGXW_PAGE_SIZE,
                    AGXW_RESOLVE_LEAF, Update->hProcess)) {
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                    STATUS_INVALID_PARAMETER);
            }
            initial_table_leaf = TRUE;
        }
    }
    /* G17 render: a 4 KiB leaf update that is not whole 16 KiB groups
     * (VidMm's own 4 KiB mappings; boot 89 refused one as SPAN and VidMm
     * bugchecked 0x10E/0xB, because BuildPagingBuffer may not fail) cannot
     * be represented on the 16 KiB AGX leaf without granting the neighbouring
     * 4 KiB pages. Invalidate every group it touches instead: the AGX side
     * never gets more access than VidMm asked for, and a GPU access to those
     * pages faults (G17 fault = adapter lost) rather than crashing Windows.
     * Only allocationless (VidMm-internal) updates take this path, so no KMD
     * allocation's leaf bookkeeping is bypassed; client allocations are
     * 64 KiB-aligned and 64 KiB-sized (CreateAllocation) and keep the
     * ordinary refusal. Before the commit every touched group must already be
     * invalid in the AGX twin (PARTIAL_LIVE otherwise), so a live neighbouring
     * mapping is never zeroed. */
    if (AgxwUsesAgx3Backend(Adapter) && !initial_table_leaf && !use64k &&
        !partial_initial_clear && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL &&
        ((Update->StartIndex % group_size) != 0u ||
         (Update->NumPageTableEntries % group_size) != 0u)) {
        struct agxw_dxgk_pte partial_pte;
        uint32_t partial_index;

        g17_partial_leaf = TRUE;
        for (partial_index = 0u;
             partial_index < Update->NumPageTableEntries;
             partial_index++) {
            RtlZeroMemory(&partial_pte, sizeof(partial_pte));
            if (AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[repeat ? 0u : partial_index],
                    &partial_pte) &&
                partial_pte.valid)
                g17_partial_valid++;
        }
    }
    if (!initial_table_leaf) {
        int span_status = use64k
                              ? agxw_update_page_table_span_64k(
                                    Update->StartIndex,
                                    Update->NumPageTableEntries,
                                    &destination_index, &output_count)
                              : agxw_update_page_table_span(
                                    Update->PageTableLevel,
                                    Update->StartIndex,
                                    Update->NumPageTableEntries, group_size,
                                    (partial_initial_clear ||
                                     g17_partial_leaf) ? 1u : 0u,
                                    &destination_index, &output_count);
        if (span_status != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_SPAN,
                STATUS_INVALID_PARAMETER);
        }
    }

    if (Update->PageTableLevel == 0u) {
        /* G17 render: J813 user pages reach 2^42 (USC window at 2^40). */
        if ((AgxwUsesAgx3Backend(Adapter)
                 ? agxw_leaf_update_va_validate_bits(
                       Update->FirstPteVirtualAddress,
                       Update->NumPageTableEntries, logical_page_size,
                       (partial_initial_clear || g17_partial_leaf) ? 1u : 0u,
                       AgxwHardwareProfile(Adapter)->uat.l0_bit)
                 : agxw_leaf_update_va_validate(
                       Update->FirstPteVirtualAddress,
                       Update->NumPageTableEntries,
                       logical_page_size,
                       partial_initial_clear ? 1u : 0u)) != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_VA,
                STATUS_INVALID_PARAMETER);
        }
    }

    RtlZeroMemory(&plan, sizeof(plan));
    if (Update->hAllocation != NULL && !g17_partial_leaf) {
        has_plan = AgxwGetAllocationPagingPlan(
            Adapter, Update->hAllocation, &plan);
        if (!has_plan) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_ALLOCATION,
                STATUS_INVALID_HANDLE);
        }
    }
    /* A SINGLE_PAGE alias may be longer than its allocation by design; its
     * PFNs, not its offset, are validated (AgxwPrepareSinglePageLeafEntries). */
    status = (g17_partial_leaf || single_page)
                 ? STATUS_SUCCESS
                 : AgxwValidateAllocationRange(
                       Update, &plan, has_plan, logical_page_size);
    if (!NT_SUCCESS(status)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_ALLOCATION_RANGE, status);
    }

    effective_driver_protection = Update->DriverProtection;
    if (has_plan && Update->PageTableLevel == 0u) {
        uint64_t update_size =
            (uint64_t)Update->NumPageTableEntries * logical_page_size;
        uint32_t live_window_count;
        BOOLEAN inventory_complete;
        BOOLEAN overlaps_window;

        AgxwInspectProcessUscWindowsLocked(
            Adapter, Update->hProcess,
            (uint64_t)Update->FirstPteVirtualAddress, update_size,
            &live_window_count, &inventory_complete, &overlaps_window);
        effective_driver_protection =
            agxw_update_protection_canonicalize(
                Update->DriverProtection,
                (uint64_t)Update->FirstPteVirtualAddress, update_size,
                live_window_count, inventory_complete ? 1u : 0u,
                overlaps_window ? 1u : 0u, &protection_reason);
        AgxwCaptureEffectiveUpdateProtection(
            Adapter, effective_driver_protection, protection_reason);
    }

    if (output_count > AGXW_PAGING_MAX_STAGED_ENTRIES) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING,
            STATUS_INVALID_PARAMETER);
    }

    /* Prepare the complete leaf transaction before publishing even the page-
     * table twin that will receive it.  This makes late semantic/resource
     * failures incapable of leaving a shadow table or an allocation prefix
     * behind.  The transaction remains private until the final no-fail
     * commit below. */
    if (!initial_table_leaf && Update->PageTableLevel == 0u) {
        if (g17_partial_leaf) {
            /* Invalid hardware PTEs for every touched group; no source is
             * gathered and no allocation leaf transaction is opened. */
            RtlZeroMemory(staged, (SIZE_T)output_count * sizeof(staged[0]));
            status = STATUS_SUCCESS;
        } else if (single_page) {
            status = AgxwPrepareSinglePageLeafEntries(
                Adapter, Update, use64k, repeat,
                effective_driver_protection, staged, output_count,
                &single_page_apply, &leaf_transaction);
            if (!NT_SUCCESS(status))
                return status; /* the detail is already the precise one */
        } else if (use64k) {
            status = AgxwPrepareLeafEntries64K(
                Adapter, Update, has_plan, allow_allocationless_dma,
                repeat, effective_driver_protection, staged, output_count,
                &leaf_transaction,
                &zero_copy_64k_delta, &local_direct_delta,
                &local_unexpected_delta, &local_mixed_delta);
        } else {
            status = AgxwPrepareLeafEntries(
                Adapter, Update, has_plan, allow_allocationless_dma,
                use_paging_dma_twin ? paging_dma_twin_address : 0u,
                repeat, effective_driver_protection,
                staged, output_count,
                &leaf_transaction, &zero_copy_4k_delta,
                &local_direct_delta, &local_unexpected_delta,
                &local_mixed_delta);
        }
        if (!NT_SUCCESS(status)) {
            enum agxw_paging_update_detail detail =
                use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                       : AGXW_UPDATE_DETAIL_LEAF_4K;

            if (!use64k && InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0) >= 161) {
                return status;
            }
            return AgxwUpdateRefuse(Adapter, detail, status);
        }
        entries_prepared = TRUE;
    }
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &table_transaction);
    if (!NT_SUCCESS(status)) {
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }
    base_known = AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
    table_transaction->LeafBaseKnown = base_known;
    table_transaction->LeafBaseVa = base_va;
    if (AgxwUsesAgx3Backend(Adapter) && Update->hProcess != NULL && Update->PageTableLevel == 0u &&
        (flags & 6u) == 2u && base_known && output_count < agxw_page_table_entry_count(0u))
        leaf_initial_unit = use64k ? 2u : 1u;
    table_transaction->LeafInitialUnit = leaf_initial_unit;
    status = AgxwPageTableTransactionPrepareCpuShadowLocked(
        table_transaction, Update->PageTableAddress.CpuVirtual,
        Update->hProcess, (flags & 0x2u) != 0u ? TRUE : FALSE,
        Update->PageTableLevel, &table_shadow);
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        if (InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 191) {
            return status;
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }
    AgxwCopyMarksApplyToRebuildLocked(
        Adapter, table_transaction, table_shadow, Update, logical_page_size);

    if (initial_table_leaf) {
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;

        if (output_count != 1u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                STATUS_INVALID_PARAMETER);
        }
        status = AgxwPageTableTransactionPrepareShadowLocked(
            table_transaction, initial_table_pte.page_address, NULL,
            Update->hProcess, &child_shadow);
        if (!NT_SUCCESS(status) || child_shadow == NULL) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            if (InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0) >= 191) {
                return NT_SUCCESS(status)
                           ? STATUS_INVALID_DEVICE_STATE
                           : status;
            }
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                NT_SUCCESS(status) ? STATUS_INVALID_DEVICE_STATE : status);
        }
        initial_table_pte.page_address =
            (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
        initial_table_pte.segment = 0u;
        if (agxw_pte_group_coalesce(
                &initial_table_pte, AGXW_PTE_GROUP_NATIVE_16K,
                Update->DriverProtection, &staged[0]) != 0 ||
            staged[0] == 0u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_ENCODE,
                STATUS_INVALID_PARAMETER);
        }
        status = STATUS_SUCCESS;
    } else if (entries_prepared) {
        status = STATUS_SUCCESS;
    } else {
        status = AgxwPrepareTableEntries(
            Adapter, table_transaction, Update, repeat, staged,
            output_count, &table_invalidated);
    }
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        enum agxw_paging_update_detail detail =
            use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                   : (Update->PageTableLevel == 0u
                          ? AGXW_UPDATE_DETAIL_LEAF_4K
                          : AGXW_UPDATE_DETAIL_TABLE);
        if (detail == AGXW_UPDATE_DETAIL_TABLE &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 181) {
            return status;
        }
        if (detail == AGXW_UPDATE_DETAIL_LEAF_4K &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 161) {
            return status;
        }
        return AgxwUpdateRefuse(Adapter, detail, status);
    }

    if (Update->PageTableLevel == 2u && Update->hProcess != NULL) {
        if (!AgxwPageTableRootPreflightLocked(
                Adapter, Update->hProcess,
                (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
                agxw_page_table_entry_count(2u),
                (flags & 0x2u) != 0u ? TRUE : FALSE,
                &root_process)) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }

    /* G17 render (security fix 1b): in a guarded process, VidMm's leaf
     * writes never reach the hardware twin inside the driver range. VidMm
     * maps no client page there (the range is reserved per process and the
     * client contract excludes it), so what VidMm writes there is only the
     * invalid entry of a table (re)initialisation; skipping it keeps the
     * driver objects' PTEs instead of erasing them. VidMm's canonical copy is
     * still written exactly as asked, so VidMm's own view is unchanged. A
     * valid entry skipped means VidMm did place a page there: that client
     * access faults instead of overwriting driver memory, and is journaled.
     * Computed here, before the no-fail commit. */
    if (AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel == 0u &&
        output_count != 0u && !initial_table_leaf &&
        AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess)) {
        const struct agxw_hardware_profile *profile =
            AgxwHardwareProfile(Adapter);

        if (AgxwLeafUpdateProfileDriverSpan(
                profile, (uint64_t)Update->FirstPteVirtualAddress,
                Update->StartIndex, logical_page_size, destination_index,
                output_count, &g17_skip_first, &g17_skip_count) != 0) {
            /* Unplaceable leaf in a guarded process: write nothing to the
             * hardware twin rather than risk the driver range. */
            g17_skip_first = 0u;
            g17_skip_count = output_count;
        }
    }

    canonical_destination =
        (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
        destination_index;
    hardware_destination =
        (volatile LONG64 *)table_shadow->HardwareCpuAddress +
        destination_index;

    /* G17 partial leaf: refuse rather than zero a live group. Groups the
     * driver-range guard keeps are not written to the twin and are exempt.
     * Part 5 (C68): so is the exact inverse of the paging process's one-
     * entry table mapping (the construction shape admitted above as
     * initial_table_leaf): one invalid logical entry at a group's start, no
     * InitialUpdate, whose 16 KiB hardware entry names a live twin. That
     * entry is the table's mapping alone; no neighbouring page lives in it. */
    if (g17_partial_leaf) {
        for (index = 0; index < output_count; index++) {
            if (index - g17_skip_first < g17_skip_count)
                continue;
            if ((((uint64_t)hardware_destination[index]) &
                 NTASI_AGX_UAT_PTE_VALID) != 0u &&
                !(output_count == 1u && Update->NumPageTableEntries == 1u &&
                  (Update->StartIndex % group_size) == 0u &&
                  g17_partial_valid == 0u && (flags & 0x2u) == 0u &&
                  AgxwEntryNamesLiveTwinLocked(
                      Adapter, (uint64_t)hardware_destination[index]))) {
                AgxwPageTableTransactionAbortLocked(table_transaction);
                AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_PARTIAL_LIVE,
                    STATUS_INVALID_PARAMETER);
            }
        }
    }

    /* Telemetry (0.19.17.0): what this update encodes, read before the
     * transaction is consumed by commit. */
    if (Update->PageTableLevel == 0u && !initial_table_leaf) {
        if (single_page) {
            if (leaf_transaction != NULL) {
                encoded_shadowed = output_count;
            } else {
                encoded_direct =
                    single_page_apply.Verdict != AGXW_G17_SINGLE_PAGE_INVALID
                        ? output_count : 0u;
            }
        } else if (leaf_transaction != NULL) {
            AgxwAllocationLeafTransactionShadowCounts(
                leaf_transaction, &encoded_direct, &encoded_shadowed,
                &first_shadow_index);
        } else {
            for (index = 0; index < output_count; index++) {
                if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                    encoded_direct++;
            }
        }
    }

    /* All validation, allocation, source gathering, alias creation, table-
     * shadow resolution, and PTE encoding has completed.  Commit cannot fail:
     * dirty old bytes copy through mappings proven during preflight, embedded
     * lookup entries publish under DeviceLock, then the exact staged PTE image
     * becomes canonical and hardware-visible. */
    /* Rule B (B22): a twin made by this InitialUpdate started zeroed, not as
     * a copy of VidMm's page; that page may still hold another process's
     * entries outside the range written here, which a later eviction and
     * restore would copy back into a twin. Read before the commit scrubs the
     * transaction; the page is cleared below. */
    for (index = 0u; index < table_transaction->ShadowCount; index++) {
        const AGXW_PAGE_TABLE_TRANSACTION_SHADOW *plan =
            &table_transaction->Shadow[index];

        if (plan->Shadow != table_shadow || !plan->NewShadow)
            continue;
        new_leaf = base_known;
        if ((flags & 0x2u) != 0u)
            clear_canonical = TRUE;
        /* A13: entries the build wrote invalid are written invalid in
         * VidMm's copy too, below. */
        if (plan->Rebuilt && plan->RebuildInvalidated != 0u)
            mirror_rebuild = TRUE;
    }
    if (leaf_initial_unit != 0u && !table_transaction->ContinuedLeafInitial)
        clear_canonical = TRUE;
    /* Boot 2 (M3): found twins the prepare zeroed, read before the commit
     * scrubs the transaction. */
    changed_valid = table_transaction->ChangedValid;
    AgxwCommitAllocationLeafTransactionLocked(leaf_transaction);
    leaf_transaction = NULL;
    AgxwPageTableTransactionCommitLocked(table_transaction);
    table_transaction = NULL;
    if (new_leaf)
        AgxwG17TraceLeafEdit(Adapter, table_shadow, base_va, agxw_page_table_entry_count(0u),
                             'B', (UCHAR)flags, (const uint64_t *)table_shadow->HardwareCpuAddress, 0u, 0u);
    if (zero_copy_64k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf64KValidCount, zero_copy_64k_delta);
    if (zero_copy_4k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf4KValidCount, zero_copy_4k_delta);
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (local_direct_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentNativeLeafPages,
                (LONG64)local_direct_delta);
        if (local_unexpected_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentUnexpectedShadowPages,
                (LONG64)local_unexpected_delta);
        if (local_mixed_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentMixedNativePages,
                (LONG64)local_mixed_delta);
    }

    /* COPY_PAGE_TABLE_ENTRIES (AgxwCopyPageTableEntriesLocked) is the other
     * way leaves are written: every guard below (the driver range, the
     * direct-binding provenance, the mutation note, the directory re-assert)
     * is kept there too, and one added here is added there.
     *
     * All fallible work is complete. VidMm's allocation is the persisted
     * canonical copy; AGX walks the physically contiguous hardware twin.
     * Mirroring the exact hardware-format bytes makes eviction/remap lossless.
     *
     * PageTableAddress.CpuVirtual is an OS-provided paging alias whose ARM64
     * memory type is not guaranteed to support exclusive accesses. The first
     * live initial update proved that InterlockedExchange64 emits LDAXR/STLXR
     * and traps with STATUS_ILLEGAL_INSTRUCTION on this alias. DeviceLock is
     * the sole paging writer, each destination is naturally 64-bit aligned,
     * and FlushTlb is the visibility boundary, so ordinary volatile 64-bit
     * stores are the required contract here. Publish canonical first, then
     * the live hardware table. */
    if (clear_canonical) {
        volatile LONG64 *canonical_page =
            (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;

        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination_index >= output_count)
                canonical_page[index] = 0;
        }
    }
    if (mirror_rebuild) {
        volatile LONG64 *canonical_page =
            (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
        const volatile LONG64 *twin_page =
            (const volatile LONG64 *)table_shadow->HardwareCpuAddress;

        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination_index >= output_count &&
                twin_page[index] == 0 && canonical_page[index] != 0)
                canonical_page[index] = 0;
        }
    }
    for (index = 0; index < output_count; index++) {
        canonical_destination[index] = (LONG64)staged[index];
        if (index - g17_skip_first < g17_skip_count) {
            if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                g17_skip_valid++;
            continue;
        }
        /* Boot 2 (M3): a valid entry removed or replaced is a change. */
        if (((uint64_t)hardware_destination[index] & NTASI_AGX_UAT_PTE_VALID) != 0u &&
            (uint64_t)hardware_destination[index] != staged[index])
            changed_valid++;
        hardware_destination[index] = (LONG64)staged[index];
        /* Part 6 (C71): VidMm's page and the twin agree here again. */
        AgxwCopyMarkClearLocked(Adapter, table_shadow, destination_index + index);
        /* Rule A: record what the twin's entries now name (the revoke's
         * back-reference). */
        if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
            table_shadow->LeafFrameBloom |=
                AgxwFrameBloomBit(AgxwUatEntryFrame(staged[index]));
    }
    if (output_count != 0u && AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc((const VOID *)hardware_destination,
                           (SIZE_T)output_count * sizeof(uint64_t));
    KeMemoryBarrier();
    if (base_known)
        AgxwG17TraceLeafEdit(Adapter, table_shadow,
                             base_va + destination_index * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                             output_count, 'U', (UCHAR)(flags | (Update->hAllocation != NULL ? 0x10 : 0)),
                             staged, g17_skip_first, g17_skip_count);
    if (g17_skip_count != 0u)
        AgxwG17RenderNoteLeafSkip(
            Adapter, Update->hProcess, g17_skip_count, g17_skip_valid,
            (uint64_t)Update->FirstPteVirtualAddress);
    if (g17_partial_leaf)
        AgxwG17RenderNotePartialLeaf(
            Adapter, Update->StartIndex, Update->NumPageTableEntries,
            g17_partial_valid, (uint64_t)Update->FirstPteVirtualAddress);
    if (table_invalidated != 0u)
        AgxwNoteTableEntriesInvalidatedLocked(
            Adapter, Update, flags, table_invalidated);
    /* G17 submits never query DirectBindingClassifyLocked and all G17 local
     * transfer/fill resolvers walk the driver-owned hardware UAT twins directly.
     * Skipping per-page DirectBinding table updates/rehashes on G17 avoids
     * millions of hash probes and multi-MB rehashes under exclusive DeviceLock
     * during WinUI 3 / DComp resize churn. */
    if (!AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel == 0u &&
        Update->hProcess != NULL && output_count != 0u) {
        uint64_t first_binding_va =
            (uint64_t)Update->FirstPteVirtualAddress &
            ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);

        /* The hardware-format image is now committed and DeviceLock still
         * excludes remap/destroy. Publish the exact cache provenance for
         * direct leaves; shadow and invalid leaves remove any older binding.
         * A SINGLE_PAGE run aliases one page of its allocation everywhere,
         * not the allocation's pages linearly: it is never a direct binding,
         * and any older binding of these VAs goes (FAILURE-MODES S2). */
        if (single_page)
            AgxwDirectBindingRemoveRangeLocked(
                Adapter, Update->hProcess, first_binding_va,
                (SIZE_T)output_count);
        else
            AgxwDirectBindingApplyPageTableUpdateLocked(
                Adapter, Update->hProcess, Update->hAllocation,
                first_binding_va, staged, output_count);
    }
    if (single_page)
        AgxwNoteSinglePageApplyLocked(
            Adapter, Update, flags, logical_page_size, &single_page_apply);
    if (encoded_direct != 0u || encoded_shadowed != 0u)
        AgxwNoteEncodedGroupsLocked(
            Adapter, Update, encoded_direct, encoded_shadowed,
            first_shadow_index);
    /* Part 4: the table's level and index unit, for COPY_PAGE_TABLE_ENTRIES. */
    {
        UCHAR unit = Update->PageTableLevel != 0u ? 3u : (use64k ? 2u : 1u);

        if (table_shadow->TableUnit == 0u) {
            table_shadow->TableLevel = (UCHAR)Update->PageTableLevel;
            table_shadow->TableUnit = unit;
        } else if (table_shadow->TableLevel != (UCHAR)Update->PageTableLevel ||
                   table_shadow->TableUnit != unit) {
            table_shadow->TableUnit = 0xffu;
        }
    }
    table_shadow->LeafInitialUnit = leaf_initial_unit;
    /* Boot 2 (item 1): the GPU VA this leaf table covers (F2-F4). */
    if (Update->PageTableLevel == 0u)
        AgxwLeafTwinBaseNoteLocked(table_shadow, base_known, base_va);
    /* Boot 2 (M3): the change ends with the invalidate; a rebuild that wrote
     * VidMm's entries invalid is ended the same way. */
    if (changed_valid != 0u || mirror_rebuild)
        AgxwPagingChangeEndLocked(
            Adapter, Update->hProcess, AGXW_WALKED_CHANGE_UPDATE,
            changed_valid != 0u ? changed_valid : 1u,
            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            (uint64_t)Update->FirstPteVirtualAddress);
    if (root_process != NULL) {
        AgxwPageTableRootCommitLocked(
            Adapter, root_process,
            (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
            agxw_page_table_entry_count(2u));
        /* Rule B: the published root is recorded on its twin, which is this
         * process's own, so it stays a root of exactly this process and is
         * released only at its DestroyProcess. */
        if (table_shadow->OwnerProcess == (HANDLE)root_process &&
            table_shadow->RootOwner == NULL)
            table_shadow->RootOwner = (HANDLE)root_process;
    }
    /* VidMm owns the process hierarchy and can replace a hardware-table twin
     * while servicing any level of the logical update. That can orphan a
     * descriptor below which the queue mapper installed KMD-only scratch
     * leaves even though the allocation record and root PA are unchanged.
     * Mark every configured generation for this process; the next submit or
     * teardown reconciles the exact owned mappings before using them. */
    AgxwBumpUatMutationGenerationLocked(Adapter);
    if (Update->hProcess != NULL) {
        uint64_t mutation_va = 0u;
        uint64_t mutation_length = 0u;

        /* A leaf callback gives the exact AGX-native span that changed.
         * Upper-level replacement can affect an unknown subtree and therefore
         * passes an unprovable span, forcing conservative invalidation. */
        if (Update->PageTableLevel == 0u && output_count != 0u) {
            mutation_va =
                (uint64_t)Update->FirstPteVirtualAddress &
                ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
            mutation_length =
                (uint64_t)output_count * NTASI_AGX_UAT_PAGE_SIZE;
        }
        AgxwNoteUserUatProcessPageTableMutationLocked(
            Adapter, Update->hProcess, mutation_va, mutation_length);
    }
    /* G17 render (security fix 1c): a non-leaf write may have replaced a PDE
     * above driver leaves; re-assert them now, while the space is idle. */
    if (AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel != 0u &&
        Update->hProcess != NULL)
        AgxwG17RenderPageTableChangedLocked(
            Adapter, Update->hProcess, Update->PageTableLevel);
    return STATUS_SUCCESS;
}

/* Never-fail client paging (FAILURE-MODES-singlepage.md B). dxgmms2
 * 26100.9168 bugchecks 0x10E/0xB on any BuildPagingBuffer status but SUCCESS
 * and a genuine INSUFFICIENT_DMA_BUFFER (HARDWARE-ITERATIONS.md:3942-3945),
 * so a level-0 update the KMD will not apply in a client (guarded) process is
 * dropped instead. These are input refusals and failures to obtain a fallback
 * shadow; in each the leaf transaction was aborted before anything was
 * published. Statuses that say KMD state cannot be trusted, the shadow-writer
 * retry, header/process/twin failures, directory levels and the system
 * process keep the failure (see the kept list in the report). */
static BOOLEAN AgxwUpdateDroppableLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS Status, LONG Detail)
{
    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL ||
        Update->PageTableLevel != 0u || Update->hProcess == NULL ||
        Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        !AgxwProcessHandleValid(Adapter, Update->hProcess) ||
        !AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess))
        return FALSE;
    switch (Status) {
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_HANDLE:
    case STATUS_NOT_SUPPORTED:
    case STATUS_DATATYPE_MISALIGNMENT:
    case STATUS_CONFLICTING_ADDRESSES:
    case STATUS_DATA_ERROR:
    case STATUS_INSUFFICIENT_RESOURCES:
    case STATUS_OBJECT_NAME_COLLISION:
        break;
    default:
        return FALSE;
    }
    switch (Detail) {
    case AGXW_UPDATE_DETAIL_FLAGS:
    case AGXW_UPDATE_DETAIL_PROTECTION:
    case AGXW_UPDATE_DETAIL_PARTIAL_CLEAR:
    case AGXW_UPDATE_DETAIL_SPAN:
    case AGXW_UPDATE_DETAIL_VA:
    case AGXW_UPDATE_DETAIL_ALLOCATION:
    case AGXW_UPDATE_DETAIL_ALLOCATION_RANGE:
    case AGXW_UPDATE_DETAIL_LEAF_64K:
    case AGXW_UPDATE_DETAIL_LEAF_4K:
    case AGXW_UPDATE_DETAIL_PARTIAL_LIVE:
    case AGXW_UPDATE_DETAIL_SP_USE64K:
    case AGXW_UPDATE_DETAIL_SP_MIXED:
    case AGXW_UPDATE_DETAIL_SP_NOT_REPEATING:
    case AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS:
    case AGXW_UPDATE_DETAIL_SP_WRITABLE:
    case AGXW_UPDATE_DETAIL_TABLE_AS_DATA:
    case AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT: /* pure shared PFN refusal */
    case 183: /* PFN alignment */
        return TRUE;
    default:
        /* 161-179: leaf semantics (zero, adapter index, segment, large
         * page, protection, WRITE_ONLY vs ReadOnly, USC vs NoExecute, mixed
         * groups, coalesce). */
        return Detail >= 161 && Detail <= 179;
    }
}

/* Every entry Update touches written invalid, in its twin and in VidMm's
 * page. At level 0 the touched 16 KiB entries are rounded out and clamped
 * to the leaf, so even a refused span has a defined invalidation
 * (FAILURE-MODES D1), and a guarded process's driver range keeps its
 * objects (S4); at a directory level the entries themselves (one to one),
 * clamped to the table. A failure status, with nothing written, when there
 * is no twin to write (D11). *HardwareSkipped: the VA could not be placed,
 * so the hardware twin was left unwritten (D2). DeviceLock held. */
static NTSTATUS AgxwUpdatePageTableInvalidateLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN *HardwareSkipped)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    PAGXW_PAGE_TABLE_SHADOW table_shadow = NULL;
    volatile LONG64 *canonical;
    volatile LONG64 *hardware;
    const UINT level = Update->PageTableLevel;
    UINT flags = AgxwUpdateFlagsValue(&Update->Flags);
    BOOLEAN use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    uint64_t logical_page_size =
        use64k ? AGXW_WDDM_LARGE_PAGE_SIZE : AGXW_WDDM_PAGE_SIZE;
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    uint64_t base_va = 0u;
    BOOLEAN base_known;
    ULONG changed_valid = 0u;
    uint32_t entries = agxw_page_table_entry_count(level);
    uint32_t destination = 0u;
    uint32_t count = 0u;
    uint32_t skip_first = 0u;
    uint32_t skip_count = 0u;
    BOOLEAN mirror_rebuild = FALSE;
    uint32_t index;
    NTSTATUS status;

    *HardwareSkipped = FALSE;
    if (Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) & (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL || entries == 0u)
        return STATUS_INVALID_PARAMETER;
    if (level == 0u) {
        (VOID)agxw_leaf_drop_span(
            Update->StartIndex, Update->NumPageTableEntries, use64k ? 1u : 0u,
            &destination, &count);
    } else if (Update->StartIndex < entries) {
        destination = Update->StartIndex;
        count = Update->NumPageTableEntries < entries - Update->StartIndex
                    ? Update->NumPageTableEntries : entries - Update->StartIndex;
    }
    if (count == 0u)
        return STATUS_SUCCESS;
    status = AgxwPageTableTransactionBeginLocked(Adapter, &table_transaction);
    if (!NT_SUCCESS(status))
        return status;
    base_known = AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
    table_transaction->LeafBaseKnown = base_known;
    table_transaction->LeafBaseVa = base_va;
    if (AgxwUsesAgx3Backend(Adapter) && Update->hProcess != NULL && level == 0u &&
        (flags & 6u) == 2u && base_known && count < entries)
        table_transaction->LeafInitialUnit = use64k ? 2u : 1u;
    status = AgxwPageTableTransactionPrepareCpuShadowLocked(
        table_transaction, Update->PageTableAddress.CpuVirtual,
        Update->hProcess, (flags & 0x2u) != 0u ? TRUE : FALSE,
        level, &table_shadow);
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        return status;
    }
    AgxwCopyMarksApplyToRebuildLocked(
        Adapter, table_transaction, table_shadow, Update, logical_page_size);
    /* The driver range keeps its objects (S4). An unplaceable VA leaves
     * the whole hardware twin unwritten; the submit refusal then carries
     * the safety (D2). */
    if (level == 0u &&
        AgxwLeafUpdateProfileDriverSpan(
            profile, va, Update->StartIndex, logical_page_size, destination,
            count, &skip_first, &skip_count) != 0) {
        skip_first = 0u;
        skip_count = count;
        *HardwareSkipped = TRUE;
    }
    for (index = 0u; index < table_transaction->ShadowCount; index++) {
        if (table_transaction->Shadow[index].Shadow == table_shadow &&
            table_transaction->Shadow[index].NewShadow &&
            table_transaction->Shadow[index].Rebuilt &&
            table_transaction->Shadow[index].RebuildInvalidated != 0u)
            mirror_rebuild = TRUE;
    }
    changed_valid = table_transaction->ChangedValid;
    AgxwPageTableTransactionCommitLocked(table_transaction);
    table_transaction = NULL;
    table_shadow->LeafInitialUnit = 0u;
    if (mirror_rebuild) {
        /* A13: what the build wrote invalid, in VidMm's copy too. */
        canonical = (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
        hardware = (volatile LONG64 *)table_shadow->HardwareCpuAddress;
        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination >= count && hardware[index] == 0 &&
                canonical[index] != 0)
                canonical[index] = 0;
        }
    }
    canonical = (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
                destination;
    hardware = (volatile LONG64 *)table_shadow->HardwareCpuAddress +
               destination;
    for (index = 0; index < count; index++) {
        canonical[index] = 0;
        if (index - skip_first < skip_count)
            continue;
        /* Boot 2 (M3): a valid entry removed is a change. */
        if (((uint64_t)hardware[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
            changed_valid++;
        hardware[index] = 0;
    }
    if (count != 0u && AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc((const VOID *)hardware,
                           (SIZE_T)count * sizeof(uint64_t));
    KeMemoryBarrier();
    if (base_known)
        AgxwG17TraceLeafEdit(Adapter, table_shadow, base_va + destination * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                             count, 'D', (UCHAR)flags, NULL, skip_first, skip_count);
    /* Boot 2 (M3): the drop's change ends with the invalidate. */
    AgxwBumpUatMutationGenerationLocked(Adapter);
    if (changed_valid != 0u || mirror_rebuild)
        AgxwPagingChangeEndLocked(
            Adapter, Update->hProcess, AGXW_WALKED_CHANGE_DROP,
            changed_valid != 0u ? changed_valid : 1u,
            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, level, va);
    if (level != 0u) {
        /* A directory entry's subtree is not a provable span; the driver's
         * own leaves under it are re-asserted (security fix 1c). */
        AgxwNoteUserUatProcessPageTableMutationLocked(Adapter, Update->hProcess, 0u, 0u);
        if (Update->hProcess != NULL)
            AgxwG17RenderPageTableChangedLocked(Adapter, Update->hProcess, level);
        return STATUS_SUCCESS;
    }
    if (skip_count != 0u && !*HardwareSkipped)
        AgxwG17RenderNoteLeafSkip(
            Adapter, Update->hProcess, skip_count, 0u, va);
    if (!AgxwUsesAgx3Backend(Adapter))
        AgxwDirectBindingRemoveRangeLocked(
            Adapter, Update->hProcess,
            (va & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u)), (SIZE_T)count);
    AgxwNoteUserUatProcessPageTableMutationLocked(
        Adapter, Update->hProcess,
        va & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u),
        (uint64_t)count * NTASI_AGX_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
}

/* DeviceLock held, after AgxwUpdatePageTable refused `Update` with
 * InternalStatus. Returns STATUS_SUCCESS when the update was dropped, or
 * InternalStatus when it must stay a failure. */
/* Boot 2 (item 20): the latched record's process, so the next boot says
 * which process a drop or the one exit marked: its owner pid (as
 * AgxwProcessOwnerPidLocked reads it) and its create flags; 0 and
 * 0xffffffff for no process (the paging process, or one not found).
 * DeviceLock held. */
static VOID AgxwPagingLatchProcessLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    PAGXW_PROCESS process;
    LONG pid = 0;
    LONG flags = (LONG)0xffffffffu;

    for (process = Adapter->ProcessList; Process != NULL && process != NULL; process = process->Next) {
        if ((HANDLE)process == Process && process->Magic == AGXW_PROCESS_MAGIC &&
            process->Adapter == Adapter) {
            pid = (LONG)(ULONG)(ULONG_PTR)process->OwnerProcessId;
            flags = (LONG)process->Flags;
            break;
        }
    }
    (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessId, pid);
    (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessFlags, flags);
}

static NTSTATUS AgxwUpdatePageTableDropLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS InternalStatus)
{
    LONG detail = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
    UINT flags = AgxwUpdateFlagsValue(&Update->Flags);
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    BOOLEAN hardware_skipped = FALSE;
    LONG process_count;
    LONG adapter_count;

    if (!AgxwUpdateDroppableLocked(Adapter, Update, InternalStatus, detail))
        return InternalStatus;
    if (!NT_SUCCESS(AgxwUpdatePageTableInvalidateLocked(Adapter, Update, &hardware_skipped))) {
        /* Nowhere to write the invalidation: keep the failure (D11). */
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
        return InternalStatus;
    }
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
    process_count = AgxwProcessNoteDroppedUpdateLocked(
        Adapter, Update->hProcess, va, (ULONG)detail,
        (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags);
    adapter_count = InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    if (InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) == 0) {
        /* The first-failure record: this drop's exact shape (C), and the
         * process it marked (boot 2, item 20). */
        AgxwCaptureUpdate(Adapter, Update, TRUE);
        AgxwPagingLatchProcessLocked(Adapter, Update->hProcess);
        (VOID)InterlockedExchange(&Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation, (LONG)DXGK_OPERATION_UPDATE_PAGE_TABLE);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedDetail, detail);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(&Adapter->PagingRecordPersistPending, 1);
    } else {
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
        if (adapter_count <= 16 || (adapter_count & (adapter_count - 1)) == 0)
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
    if (detail == AGXW_UPDATE_DETAIL_SP_NOT_REPEATING ||
        detail == AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS ||
        detail == AGXW_UPDATE_DETAIL_SP_MIXED ||
        detail == AGXW_UPDATE_DETAIL_SP_USE64K) {
        /* Evidence that VidMm's encoding is not the inferred repeat. */
        (VOID)InterlockedOr(&Adapter->PagingSinglePageVerdict, 0x8);
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SINGLE_PAGE);
    }
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Update->hProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            flags, (uint32_t)detail, (uint32_t)process_count),
        InternalStatus,
        agxw_g17_ddi_drop_detail(
            va, Update->NumPageTableEntries, Update->DriverProtection,
            Update->hAllocation != NULL, hardware_skipped,
            (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u),
        adapter_count);
    return STATUS_SUCCESS;
}

/* Part 8 ((c), (d)): the class of an UPDATE refusal that took the one exit,
 * the index of its counter in PagingNotEstablished. */
#define AGXW_NOT_ESTABLISHED_CLASS_INITIAL_PTE 0u
#define AGXW_NOT_ESTABLISHED_CLASS_SPAN 1u
#define AGXW_NOT_ESTABLISHED_CLASS_VA 2u
#define AGXW_NOT_ESTABLISHED_CLASS_LEAF 3u           /* leaf preparation and semantics */
#define AGXW_NOT_ESTABLISHED_CLASS_TABLE 4u          /* table preparation (18, 180-189) */
#define AGXW_NOT_ESTABLISHED_CLASS_SHADOW 5u         /* no twin, staging */
#define AGXW_NOT_ESTABLISHED_CLASS_CHILD_SHADOW 6u
#define AGXW_NOT_ESTABLISHED_CLASS_INITIAL_ENCODE 7u
#define AGXW_NOT_ESTABLISHED_CLASS_OWNER 8u          /* twin ownership (191-196) */
#define AGXW_NOT_ESTABLISHED_CLASS_PARTIAL 9u        /* PARTIAL_LIVE */
#define AGXW_NOT_ESTABLISHED_CLASS_ALLOCATION 10u
#define AGXW_NOT_ESTABLISHED_CLASS_OTHER 11u

static ULONG AgxwNotEstablishedClass(LONG Detail)
{
    switch (Detail) {
    case AGXW_UPDATE_DETAIL_INITIAL_PTE: return AGXW_NOT_ESTABLISHED_CLASS_INITIAL_PTE;
    case AGXW_UPDATE_DETAIL_SPAN: return AGXW_NOT_ESTABLISHED_CLASS_SPAN;
    case AGXW_UPDATE_DETAIL_VA: return AGXW_NOT_ESTABLISHED_CLASS_VA;
    case AGXW_UPDATE_DETAIL_PROTECTION:
    case AGXW_UPDATE_DETAIL_PARTIAL_CLEAR:
    case AGXW_UPDATE_DETAIL_LEAF_64K:
    case AGXW_UPDATE_DETAIL_LEAF_4K:
    case AGXW_UPDATE_DETAIL_SP_USE64K:
    case AGXW_UPDATE_DETAIL_SP_MIXED:
    case AGXW_UPDATE_DETAIL_SP_NOT_REPEATING:
    case AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS:
    case AGXW_UPDATE_DETAIL_SP_WRITABLE:
    case AGXW_UPDATE_DETAIL_TABLE_AS_DATA:
    case AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT:
    case 183:
        return AGXW_NOT_ESTABLISHED_CLASS_LEAF;
    case AGXW_UPDATE_DETAIL_TABLE: return AGXW_NOT_ESTABLISHED_CLASS_TABLE;
    case AGXW_UPDATE_DETAIL_SHADOW:
    case AGXW_UPDATE_DETAIL_STAGING:
        return AGXW_NOT_ESTABLISHED_CLASS_SHADOW;
    case AGXW_UPDATE_DETAIL_CHILD_SHADOW: return AGXW_NOT_ESTABLISHED_CLASS_CHILD_SHADOW;
    case AGXW_UPDATE_DETAIL_INITIAL_ENCODE: return AGXW_NOT_ESTABLISHED_CLASS_INITIAL_ENCODE;
    case AGXW_UPDATE_DETAIL_PARTIAL_LIVE: return AGXW_NOT_ESTABLISHED_CLASS_PARTIAL;
    case AGXW_UPDATE_DETAIL_ALLOCATION:
    case AGXW_UPDATE_DETAIL_ALLOCATION_RANGE:
        return AGXW_NOT_ESTABLISHED_CLASS_ALLOCATION;
    default:
        if (Detail >= 161 && Detail <= 179)
            return AGXW_NOT_ESTABLISHED_CLASS_LEAF;
        if (Detail >= 180 && Detail <= 189)
            return AGXW_NOT_ESTABLISHED_CLASS_TABLE;
        if (Detail >= 191 && Detail <= 196)
            return AGXW_NOT_ESTABLISHED_CLASS_OWNER;
        return AGXW_NOT_ESTABLISHED_CLASS_OTHER;
    }
}

/* Part 8 ((c), (d); the coordinator's one exit). An UPDATE the driver
 * refused and the drop above keeps (a directory level, the system process,
 * a detail the drop keeps), where the code cannot show the request
 * impossible: the request succeeds; the entries it touches are written
 * invalid in the twin and in VidMm's page where they can be placed
 * (AgxwUpdatePageTableInvalidateLocked), so a later VIRTUAL op finds no
 * leaf there and takes the backing path; the refusal is counted by its
 * class (PagingNotEstablished, PagingNotEstablishedLastDetail), latched as
 * the first-failure record if none is, and journalled (rule C detail 35);
 * and the process that owns the tables is marked. The paging process (the
 * system process, hProcess NULL, or a system-flagged one) stops there when
 * its entries were written invalid, counted in PagingSystemNotEstablished,
 * with no GPU off (the coordinator's ruling 1; where nothing could be
 * placed, the off, as before): the GPU walks no system process's tables, the VIRTUAL op plans
 * from the allocation's own ledger (rows T3-T8 decide when content is at
 * stake), and the one other reader, COPY, takes the off itself when a range
 * finds no twin after such a hole. A process that is gone (our bookkeeping
 * broken) takes the adapter dead by the confirmed-off path; an off not
 * confirmed is the one stop left (198). Kept as refusals, because the code shows them impossible or they
 * are that stop (FAILURE-MODES-178-paging.md U4): HEADER, PROCESS, FLAGS and
 * 64K_LEVEL; the level-2 root preflight (INVALID_DEVICE_STATE with no
 * detail); 198 (the GPU off not confirmed); a device not ready; the shadow-writer retry (DEVICE_BUSY).
 * G17 only: the legacy backend keeps its refusals. DeviceLock held. */
static NTSTATUS AgxwUpdatePageTableNotEstablishedLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS InternalStatus)
{
    LONG detail = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
    BOOLEAN hardware_skipped = FALSE;
    BOOLEAN placed;
    BOOLEAN markable;
    BOOLEAN paging;
    UINT flags;
    ULONG cls;

    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL || NT_SUCCESS(InternalStatus) ||
        InternalStatus == STATUS_DEVICE_BUSY || InternalStatus == STATUS_DEVICE_NOT_READY ||
        detail == AGXW_UPDATE_DETAIL_HEADER || detail == AGXW_UPDATE_DETAIL_PROCESS ||
        detail == AGXW_UPDATE_DETAIL_FLAGS || detail == AGXW_UPDATE_DETAIL_64K_LEVEL ||
        detail == (LONG)AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED ||
        (Update->PageTableLevel == 2u && detail == AGXW_UPDATE_DETAIL_NONE &&
         InternalStatus == STATUS_INVALID_DEVICE_STATE))
        return InternalStatus;
    flags = AgxwUpdateFlagsValue(&Update->Flags);
    cls = AgxwNotEstablishedClass(detail);
    (VOID)InterlockedIncrement(&Adapter->PagingNotEstablished[cls]);
    (VOID)InterlockedExchange(&Adapter->PagingNotEstablishedLastDetail, detail);
    placed = NT_SUCCESS(AgxwUpdatePageTableInvalidateLocked(Adapter, Update, &hardware_skipped));
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
    markable = AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess);
    paging = !markable &&
             (Update->hProcess == NULL || AgxwProcessHandleValid(Adapter, Update->hProcess));
    if (InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) == 0) {
        AgxwCaptureUpdate(Adapter, Update, TRUE);
        AgxwPagingLatchProcessLocked(Adapter, Update->hProcess);
        (VOID)InterlockedExchange(&Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation, (LONG)DXGK_OPERATION_UPDATE_PAGE_TABLE);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedDetail, detail);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(&Adapter->PagingRecordPersistPending, 1);
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, InternalStatus,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags,
            AGXW_RULE_C_DETAIL_UPDATE_NOT_ESTABLISHED,
            cls | (placed ? 0x10u : 0u) | (markable ? 0x20u : 0u) | (paging ? 0x40u : 0u)),
        agxw_g17_ddi_drop_detail(
            (uint64_t)Update->FirstPteVirtualAddress, Update->NumPageTableEntries,
            Update->DriverProtection, Update->hAllocation != NULL, hardware_skipped,
            (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u));
    if (markable) {
        (VOID)AgxwProcessNoteDroppedUpdateLocked(
            Adapter, Update->hProcess, (uint64_t)Update->FirstPteVirtualAddress, (ULONG)detail,
            (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags);
        return STATUS_SUCCESS;
    }
    /* The review of ruling 1: no off only where the entries were written
     * invalid; otherwise the paging process's old entries stay live. */
    if (paging && placed) {
        (VOID)InterlockedIncrement(&Adapter->PagingSystemNotEstablished);
        return STATUS_SUCCESS;
    }
    return AgxwPagingGpuOffLocked(Adapter, (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE);
}

/* Part 4: the GPU off (the coordinator's decision; FAILURE-MODES C59-C66),
 * the forced path for every class A user on the GPU side past its bound, on
 * the G17 backend: the busy owner of a map or unmap (ruling 2) and the
 * shadow-writer gate's GPU work (detail 185). In order:
 *   1. poison: no new GPU work is accepted (PagingPoisoned: every submit is
 *      refused), and the session starts no new mailbox traffic (the first act
 *      of step 2 closes its runtime services);
 *   2. the firmware stopped on both roles, confirmed by the retained stop's
 *      readback (agxw_g17_boot_stop_retained's);
 *   3. GFX, then GPX, OFF, each confirmed by PS_ACTUAL, bounded;
 *   4. the adapter dead until reboot (G17GpuOff): every register, mailbox
 *      and TLB access sits behind it. Only now does the waiting request go
 *      through its normal path.
 * Steps 2-4 are AgxwG17SessionGpuOffLocked. If step 2 or 3 is not confirmed
 * within its bound nothing is applied and the request fails: "could not
 * confirm the GPU off", fatal by design (REFUSALS-FATAL.md), journalled with
 * the step and the last values read. That is the only stop left on this
 * path. STATUS_SUCCESS once the adapter is dead (at once if it was already).
 * DeviceLock held, PASSIVE: every runtime user of the session is held out. */
static NTSTATUS AgxwPagingGpuOffLocked(PAGXW_ADAPTER Adapter, UINT Operation)
{
    ULONG step = 0u;
    ULONG64 last = 0u;
    NTSTATUS status;

    if (AgxwPagingGpuDeadLocked(Adapter))
        return STATUS_SUCCESS;
    /* 1. */
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    KeMemoryBarrier();
    /* 2-4. */
    status = AgxwG17SessionGpuOffLocked(Adapter, &step, &last);
    if (NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(&Adapter->PagingGpuOffs);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedIncrement(&Adapter->PagingGpuOffFailures);
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, (LONG)AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED,
        STATUS_INVALID_DEVICE_STATE,
        agxw_g17_ddi_drop_where(Operation, 0u, step, AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED, 0u),
        last);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return STATUS_INVALID_DEVICE_STATE;
}

/* The shadow-writer gate held past its bound, or its holder still there
 * after the gate's wait: on G17 the GPU off, then the UPDATE through its
 * normal path (the writer check passes on a dead adapter: no GPU work can
 * exist). Other backends keep the refusal (185). DeviceLock held. */
static NTSTATUS AgxwUpdatePageTablePastBoundLocked(
    PAGXW_ADAPTER Adapter, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS Refusal)
{
    NTSTATUS status;

    if (!AgxwUsesAgx3Backend(Adapter))
        return Refusal;
    status = AgxwPagingGpuOffLocked(Adapter, (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE);
    if (!NT_SUCCESS(status))
        return status;
    return AgxwUpdatePageTable(Adapter, Update);
}

/* ---- Part 3, step 3: VIRTUAL_TRANSFER and VIRTUAL_FILL of an aperture
 * allocation, as CPU work through the aperture pages (FAILURE-MODES C32-C37).
 * They are class B users: the whole operation is one DeviceLock critical
 * section with no wait on the GPU or on Windows, and the allocation's revoked
 * mark is looked at before every 16 KiB chunk. ---------------------------- */

/* The walk's reader: a 64-bit word of a live twin, by hardware address, and
 * nothing else (the same authority as the resolver's TABLE answers). The
 * last twins read are kept, since a range walks the same three tables. */
typedef struct _AGXW_TWIN_READER {
    PAGXW_ADAPTER Adapter;
    PAGXW_PAGE_TABLE_SHADOW Recent[3];
    ULONG Next;
} AGXW_TWIN_READER, *PAGXW_TWIN_READER;

static int AgxwTwinRead64(void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_TWIN_READER reader = (PAGXW_TWIN_READER)Context;
    uint64_t base = PhysicalAddress & ~(uint64_t)(AGXW_PAGE_SIZE - 1u);
    uint64_t offset = PhysicalAddress & (AGXW_PAGE_SIZE - 1u);
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    ULONG index;

    if (reader == NULL || Value == NULL || (offset & 7u) != 0u)
        return -1;
    for (index = 0u; index < RTL_NUMBER_OF(reader->Recent); index++) {
        PAGXW_PAGE_TABLE_SHADOW recent = reader->Recent[index];

        if (recent != NULL && recent->InUse &&
            (uint64_t)recent->HardwarePhysicalAddress.QuadPart == base)
            shadow = recent;
    }
    for (index = 0u; shadow == NULL && reader->Adapter->PageTableShadows != NULL &&
                     index < reader->Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW candidate = &reader->Adapter->PageTableShadows[index];

        if (candidate->InUse && candidate->HardwareCpuAddress != NULL &&
            (uint64_t)candidate->HardwarePhysicalAddress.QuadPart == base) {
            shadow = candidate;
            reader->Recent[reader->Next] = shadow;
            reader->Next = (reader->Next + 1u) % RTL_NUMBER_OF(reader->Recent);
        }
    }
    if (shadow == NULL || shadow->HardwareCpuAddress == NULL)
        return -1;
    *Value = (uint64_t)((volatile LONG64 *)shadow->HardwareCpuAddress)[offset / sizeof(uint64_t)];
    return 0;
}

/* The 16 KiB frame the paging process's tables give the page at PageVa,
 * with Permissions; FALSE when they give none. */
static BOOLEAN AgxwVirtualPageFrameLocked(
    PAGXW_ADAPTER Adapter, PAGXW_TWIN_READER Reader, uint64_t Root,
    uint64_t PageVa, uint8_t Permissions, uint64_t *Frame)
{
    uint64_t physical = 0u;
    uint64_t leaf = 0u;

    *Frame = 0u;
    if (ntasi_agx_uat_walk_root(&AgxwHardwareProfile(Adapter)->uat, AgxwTwinRead64, Reader,
                                Root, PageVa, &physical, &leaf) != NTASI_AGX_UAT_OK ||
        physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        (ntasi_agx_uat_perm_gpu(leaf) & Permissions) != Permissions)
        return FALSE;
    *Frame = physical >> NTASI_AGX_UAT_PAGE_BITS;
    return TRUE;
}

/* The operation left the pages alone (the revoked mark, a range under
 * revocation): counted and journalled; Windows gets success (R0). */
static NTSTATUS AgxwVirtualApertureLeftLocked(
    PAGXW_ADAPTER Adapter, UINT Operation, uint64_t Va, uint64_t Size)
{
    LONG count = InterlockedIncrement(&Adapter->PagingVirtualOpsLeft);

    if (count <= 16 || (count & (count - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where(Operation, 0u, 0u, AGXW_RULE_C_DETAIL_VIRTUAL_LEFT, 0u),
            agxw_g17_ddi_drop_detail(Va, (uint32_t)(Size / NTASI_AGX_UAT_PAGE_SIZE), 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return STATUS_SUCCESS;
}

/* ---- Part 8 (b): one aperture VIRTUAL_TRANSFER or VIRTUAL_FILL, in two
 * phases (the coordinator's shape). The table of outcomes, one case per row,
 * is "The VIRTUAL op in two phases" in FAILURE-MODES-178-paging.md.
 *
 * Phase 1 moves no byte. It resolves the whole range into a plan and decides
 * the outcome from the plan alone:
 *   - per 16 KiB page of the op: established (the paging process's tables
 *     give each side a leaf, a write leaf for the destination and a read
 *     leaf for a transfer's source, whose frame's four 4 KiB parts are
 *     mapped now, none under revocation, all by live ledger entries of the
 *     op's own allocation, and the allocation not revoked), or not: no leaf,
 *     not owned, not backed;
 *   - per 4 KiB piece of the allocation in a page that is not established,
 *     looked up only through that allocation's own live ledger entries: live,
 *     not live (not the allocation's now: nothing of it can leak there), or
 *     live but not writable (the allocation does not resolve).
 * The outcomes:
 *   - refused before any byte, both backends, as before: arithmetic
 *     overflow, no destination, a range past the scratch (T11a). On G17 a
 *     range past the allocation's size is planned (T11b), an op out of the
 *     16 KiB phase uses no leaf (T11c), and a transfer through its leaves
 *     whose chunk writes what another chunk reads is zero-and-mark (T11d);
 *     the legacy backend refuses those three as before (T11L);
 *   - the legacy backend keeps its old outcomes, every check made as here:
 *     an allocation that does not resolve, no root and a walk that fails are
 *     refused; any other page not established leaves the op (success, no
 *     byte); every page established is done through the leaves, and a chunk
 *     that fails returns its status (T12-T14);
 *   - G17, zero-and-mark when a piece cannot be written, or a TRANSFER has a
 *     live piece in a page not established: every live piece zero through
 *     the allocation's own backing, and the content's owner marked; with
 *     nobody to mark, the adapter dead by the confirmed-off path (T6-T8);
 *   - G17, otherwise done: established pages through their leaves, a FILL's
 *     live pieces through the backing with its pattern, pieces not live
 *     nothing (T1-T5).
 * Phase 2 executes the plan. On G17 every frame copy and fill maps into a
 * window reserved at adapter start, so a chunk's mapping cannot fail after
 * the first byte. A write that fails anyway is zeroed where it can be,
 * counted, and the op ends marked (T9, T10).
 *
 * DeviceLock is held exclusive throughout, at PASSIVE, with no wait, so the
 * plan cannot change between the phases. The frame scratch is the revoke's. */
typedef enum _AGXW_VIRTUAL_PAGE {
    AgxwVirtualPageEstablished = 0,
    AgxwVirtualPageNoLeaf,
    AgxwVirtualPageNotOwned,
    AgxwVirtualPageNotBacked
} AGXW_VIRTUAL_PAGE;

typedef struct _AGXW_VIRTUAL_OP {
    PAGXW_ADAPTER Adapter;
    HANDLE Allocation;
    uint64_t Stamp;         /* the allocation's stamp now (point 2(a)) */
    BOOLEAN Transfer;
    BOOLEAN Resolved;       /* the allocation's paging plan */
    BOOLEAN Rooted;         /* the paging process's published root */
    uint64_t Root;
    uint64_t Offset;        /* the range in the allocation */
    uint64_t Size;
    uint64_t InPage;        /* Offset within its 16 KiB page */
    uint64_t SourceVa;
    uint64_t DestinationVa;
    AGXW_TWIN_READER Reader;
    uint64_t *Frames;       /* every side's frame: sorted, unique, marked */
    ULONG FrameCount;
} AGXW_VIRTUAL_OP, *PAGXW_VIRTUAL_OP;

/* The plan of the op's page Page: established, with its frames, or why
 * not. */
static AGXW_VIRTUAL_PAGE AgxwVirtualOpPageLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Page, uint64_t *Destination, uint64_t *Source)
{
    ULONG side;

    *Destination = 0u;
    *Source = 0u;
    for (side = 0u; side < (Op->Transfer ? 2u : 1u); side++) {
        uint64_t *frame = side == 0u ? Destination : Source;
        LONG at;

        if (!Op->Rooted ||
            !AgxwVirtualPageFrameLocked(
                Op->Adapter, &Op->Reader, Op->Root,
                (side == 0u ? Op->DestinationVa : Op->SourceVa) - Op->InPage +
                    Page * NTASI_AGX_UAT_PAGE_SIZE,
                side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, frame))
            return AgxwVirtualPageNoLeaf;
        at = AgxwTwinBuildFrameIndex(Op->Frames, Op->FrameCount, *frame);
        if (at < 0 ||
            (Op->Frames[at] & AGXW_TWIN_BUILD_ALL_PARTS) != AGXW_TWIN_BUILD_ALL_PARTS ||
            (Op->Frames[at] & AGXW_TWIN_BUILD_REVOKING) != 0u)
            return AgxwVirtualPageNotBacked;
        if ((Op->Frames[at] & AGXW_TWIN_BUILD_OWNED_PARTS) != AGXW_TWIN_BUILD_OWNED_PARTS)
            return AgxwVirtualPageNotOwned;
    }
    if (AgxwAllocationBackingRevokedLocked(Op->Adapter, Op->Allocation))
        return AgxwVirtualPageNotBacked;
    return AgxwVirtualPageEstablished;
}

/* The allocation's page Piece (bytes [From, To) of it), looked up only
 * through its own live, non-dummy ledger entries, placed by each entry's
 * AllocationPageOffset and never by a search for a frame. TRUE when it is
 * live: an entry maps it now, the PFN is valid, none under the display's
 * revocation, and the allocation not revoked. With Write, every live mapping
 * of it gets Pattern (byte k of the op is Pattern's byte k & 3; 0 for
 * zeros). A write that fails is counted, retried with zeros, and *Failed
 * set. An allocation that does not resolve is never written. */
static BOOLEAN AgxwVirtualOpPieceLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Piece, uint64_t From, uint64_t To,
    BOOLEAN Write, UINT Pattern, BOOLEAN *Failed)
{
    PAGXW_ADAPTER adapter = Op->Adapter;
    const uint64_t phase = Piece * PAGE_SIZE + From - Op->Offset;
    BOOLEAN live = FALSE;
    ULONG index;

    if (Op->Allocation == NULL || AgxwAllocationBackingRevokedLocked(adapter, Op->Allocation))
        return FALSE;
    for (index = 0u; index < adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &adapter->ApertureMappings[index];
        SIZE_T aperture_page;
        PFN_NUMBER pfn;
        uint64_t physical;
        uint64_t frame;

        if (!mapping->InUse || mapping->Dummy ||
            !AgxwMappingIsAllocationLocked(adapter, mapping, Op->Allocation, Op->Stamp) ||
            Piece < (uint64_t)mapping->AllocationPageOffset ||
            Piece - (uint64_t)mapping->AllocationPageOffset >= (uint64_t)mapping->NumberOfPages)
            continue;
        aperture_page = mapping->OffsetInPages + (SIZE_T)(Piece - (uint64_t)mapping->AllocationPageOffset);
        if (aperture_page >= adapter->AperturePageCount ||
            (InterlockedCompareExchange(&adapter->DisplayRevokeActive, 0, 0) != 0 &&
             aperture_page >= adapter->DisplayRevokeFirstPage &&
             aperture_page - adapter->DisplayRevokeFirstPage < adapter->DisplayRevokePages))
            continue;
        pfn = adapter->AperturePagePfns[aperture_page];
        if (pfn == AGXW_APERTURE_INVALID_PFN)
            continue;
        live = TRUE;
        if (!Write || !Op->Resolved)
            continue;
        physical = (uint64_t)pfn << PAGE_SHIFT;
        frame = physical & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
        if (!NT_SUCCESS(AgxwMemoryPagingFrameFillLocked(
                adapter, Op->Allocation, frame, (SIZE_T)(physical - frame + From),
                (SIZE_T)(To - From), Pattern, phase))) {
            (VOID)InterlockedIncrement(&adapter->PagingVirtualWriteFailures);
            *Failed = TRUE;
            (VOID)AgxwMemoryPagingFrameFillLocked(
                adapter, Op->Allocation, frame, (SIZE_T)(physical - frame + From),
                (SIZE_T)(To - From), 0u, 0u);
        }
    }
    return live;
}

/* The pieces of the op's page Page, through AgxwVirtualOpPieceLocked:
 * counted (phase 1) or written (phase 2). */
static VOID AgxwVirtualOpPagePiecesLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Page, BOOLEAN Write, UINT Pattern,
    ULONG *Live, ULONG *NotLive, ULONG *Unwritable, BOOLEAN *Failed)
{
    const uint64_t start = Op->Offset - Op->InPage + Page * NTASI_AGX_UAT_PAGE_SIZE;
    const uint64_t low = start > Op->Offset ? start : Op->Offset;
    const uint64_t high = Op->Offset + Op->Size - start < NTASI_AGX_UAT_PAGE_SIZE
                              ? Op->Offset + Op->Size : start + NTASI_AGX_UAT_PAGE_SIZE;
    uint64_t piece;

    for (piece = low / PAGE_SIZE; piece <= (high - 1u) / PAGE_SIZE; piece++) {
        const uint64_t from = low > piece * PAGE_SIZE ? low - piece * PAGE_SIZE : 0u;
        const uint64_t to = high - piece * PAGE_SIZE < PAGE_SIZE ? high - piece * PAGE_SIZE : PAGE_SIZE;

        if (!AgxwVirtualOpPieceLocked(Op, piece, from, to, Write, Pattern, Failed))
            (*NotLive)++;
        else if (Op->Resolved)
            (*Live)++;
        else
            (*Unwritable)++;
    }
}

/* Part 8 (V1): which 4 KiB parts of the sorted, unique frames the
 * allocation itself maps now: every page of its live, non-dummy ledger
 * entries. DeviceLock held. */
static VOID AgxwApertureFramesMarkOwnedLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, HANDLE Allocation, uint64_t Stamp)
{
    ULONG index;

    for (index = 0u; Allocation != NULL && index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            !AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, Stamp) ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages > Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages; page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(Frames, Count,
                                         ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at >= 0)
                Frames[at] |= UINT64_C(1) << (52u + (uint32_t)(pfn & 3u));
        }
    }
}

/* Part 8 (the coordinator's ruling 2): which of the sorted, unique frames
 * another allocation maps now (some part in a live, non-dummy ledger entry
 * of a different allocation), and which an allocationless mapping does.
 * For the count of T6's premise only. DeviceLock held. */
static VOID AgxwApertureFramesMarkMappersLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, HANDLE Allocation, uint64_t Stamp)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        /* A destroyed allocation's entry with the same handle is another
         * allocation's (point 2(a)). */
        if (!mapping->InUse || mapping->Dummy ||
            AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, Stamp) ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages > Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages; page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(Frames, Count,
                                         ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at >= 0)
                Frames[at] |= mapping->Allocation != NULL ? AGXW_TWIN_BUILD_OTHER_ALLOCATION
                                                          : AGXW_TWIN_BUILD_ALLOCATIONLESS;
        }
    }
}

/* Part 8 (V1-V4): the owner of an allocation's content, its device's
 * process, from a live ledger entry of it; NULL when none names one. N3:
 * the process recorded at MAP, found in the adapter's process list by
 * value, never the device read through its handle (it may be destroyed
 * while the allocation lives). The review of 524c583e: with its ordinal
 * recorded at MAP too (AgxwProcessOrdinalLocked: found by value, then its
 * never-reused DirectBindingGeneration), so a new process created at a
 * destroyed one's address never matches; then there is no live owner. */
static HANDLE AgxwAllocationContentOwnerLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    const uint64_t stamp = AgxwAllocationStampLocked(Adapter, Allocation);
    ULONG index;

    for (index = 0u; Allocation != NULL && index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

        if (mapping->InUse && !mapping->Dummy &&
            AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, stamp) &&
            mapping->OwnerProcess != NULL && mapping->OwnerProcessOrdinal != 0u &&
            AgxwProcessOrdinalLocked(Adapter, mapping->OwnerProcess) == mapping->OwnerProcessOrdinal)
            return mapping->OwnerProcess;
    }
    return NULL;
}

/* Part 8 (the coordinator's ruling 2): for a page not established, each
 * side whose frame is not established for the op's allocation (not mapped
 * now, under revocation, or not all its own), by what maps it: bit
 * side * 3 + kind of *Seen, kind 0 another allocation, 1 an allocationless
 * mapping, 2 nothing live. A side the tables give no leaf is not counted
 * here (PagingVirtualNoLeaf). */
static VOID AgxwVirtualOpPageMappersLocked(PAGXW_VIRTUAL_OP Op, uint64_t Page, ULONG *Seen)
{
    ULONG side;

    for (side = 0u; Op->Rooted && side < (Op->Transfer ? 2u : 1u); side++) {
        uint64_t frame;
        uint64_t marks;
        LONG at;

        if (!AgxwVirtualPageFrameLocked(
                Op->Adapter, &Op->Reader, Op->Root,
                (side == 0u ? Op->DestinationVa : Op->SourceVa) - Op->InPage + Page * NTASI_AGX_UAT_PAGE_SIZE,
                side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, &frame))
            continue;
        at = AgxwTwinBuildFrameIndex(Op->Frames, Op->FrameCount, frame);
        marks = at >= 0 ? Op->Frames[at] : 0u;
        if ((marks & AGXW_TWIN_BUILD_ALL_PARTS) == AGXW_TWIN_BUILD_ALL_PARTS &&
            (marks & AGXW_TWIN_BUILD_REVOKING) == 0u &&
            (marks & AGXW_TWIN_BUILD_OWNED_PARTS) == AGXW_TWIN_BUILD_OWNED_PARTS)
            continue;
        *Seen |= 1u << (side * 3u + ((marks & AGXW_TWIN_BUILD_OTHER_ALLOCATION) != 0u ? 0u
                                     : (marks & AGXW_TWIN_BUILD_ALLOCATIONLESS) != 0u ? 1u : 2u));
    }
}

/* The op (see the head of this part). Process is the paging process, NULL
 * when the request names none; SourceVa is 0 for a FILL. */
static NTSTATUS AgxwVirtualApertureOpLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, HANDLE Allocation, UINT Operation,
    uint64_t Offset, uint64_t Size, uint64_t SourceVa, uint64_t DestinationVa,
    UINT Pattern)
{
    const uint64_t page_size = NTASI_AGX_UAT_PAGE_SIZE;
    const uint64_t capacity = (uint64_t)(Adapter->AperturePageCount / 2u);
    const BOOLEAN g17 = AgxwUsesAgx3Backend(Adapter);
    struct agxw_allocation_plan plan;
    AGXW_VIRTUAL_OP op;
    uint64_t pages;
    uint64_t page;
    uint64_t frame;
    uint64_t destination;
    uint64_t source;
    ULONG count = 0u;
    ULONG established = 0u;
    ULONG no_leaf = 0u;
    ULONG not_owned = 0u;
    ULONG live = 0u;
    ULONG not_live = 0u;
    ULONG unwritable = 0u;
    ULONG mappers = 0u;
    ULONG unused[3];
    BOOLEAN walk_failed = FALSE;
    BOOLEAN zero_and_mark;
    BOOLEAN failed = FALSE;
    BOOLEAN past;
    BOOLEAN out_of_phase;
    BOOLEAN overlap = FALSE;
    HANDLE owner;
    LONG left = 0;
    NTSTATUS status;

    if (Size == 0u)
        return STATUS_SUCCESS;
    RtlZeroMemory(&op, sizeof(op));
    op.Adapter = Adapter;
    op.Allocation = Allocation;
    op.Stamp = AgxwAllocationStampLocked(Adapter, Allocation);
    op.Transfer = SourceVa != 0u ? TRUE : FALSE;
    op.Offset = Offset;
    op.Size = Size;
    op.InPage = Offset & (page_size - 1u);
    op.SourceVa = SourceVa;
    op.DestinationVa = DestinationVa;
    op.Reader.Adapter = Adapter;
    op.Frames = Adapter->ApertureRevokeFrames;

    /* Phase 1a, the request. Refused before any byte, both backends, as
     * before (T11a, T12): arithmetic overflow and no destination (and the
     * scratch, below). An allocation that does not resolve is never walked,
     * so only the range's own bounds apply to it. */
    op.Resolved = AgxwGetAllocationPagingPlan(Adapter, Allocation, &plan);
    if (!op.Resolved && !g17)
        return STATUS_INVALID_HANDLE;
    if (Size > UINT64_MAX - page_size || Offset > UINT64_MAX - Size - page_size ||
        (op.Resolved &&
         (DestinationVa == 0u || DestinationVa > UINT64_MAX - Size - page_size ||
          (op.Transfer && SourceVa > UINT64_MAX - Size - page_size))))
        return STATUS_INVALID_ADDRESS;
    /* The coordinator's point 1. Microsoft's pages bound the op neither by
     * the allocation's size (the Size we report, plan.allocation_size) nor
     * by the 16 KiB phase of its addresses (DXGK_BUILDPAGINGBUFFER_
     * TRANSFERVIRTUAL, _FILLVIRTUAL). The legacy backend refuses both as
     * before (T11L). On G17 a range past the allocation is planned as usual,
     * its pieces past the allocation's entries not live (T11b), and an op
     * out of phase does not use its leaves: the plan works from the backing
     * (T11c). */
    past = op.Resolved && (Offset > plan.allocation_size || Size > plan.allocation_size - Offset);
    out_of_phase = op.Resolved &&
                   ((DestinationVa & (page_size - 1u)) != op.InPage ||
                    (op.Transfer && (SourceVa & (page_size - 1u)) != op.InPage));
    if (!g17 && (past || out_of_phase))
        return STATUS_INVALID_ADDRESS;
    if (past)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualPastAllocation);
    if (out_of_phase)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualPhaseMismatch);
    op.Rooted = op.Resolved && !out_of_phase && AgxwProcessPagingRootLocked(Adapter, Process, &op.Root);
    if (op.Resolved && !op.Rooted && !g17)
        return STATUS_INVALID_DEVICE_STATE;
    pages = (op.InPage + Size + page_size - 1u) / page_size;
    if (op.Frames == NULL || pages > capacity)
        return STATUS_INVALID_PARAMETER;

    /* Phase 1b: every side of every page walked once, and the frames marked
     * (their parts mapped now, under revocation, by this allocation). */
    for (page = 0u; op.Rooted && page < pages; page++) {
        ULONG side;

        for (side = 0u; side < (op.Transfer ? 2u : 1u); side++) {
            if (AgxwVirtualPageFrameLocked(
                    Adapter, &op.Reader, op.Root,
                    (side == 0u ? DestinationVa : SourceVa) - op.InPage + page * page_size,
                    side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, &frame))
                op.Frames[count++] = frame;
            else
                walk_failed = TRUE;
        }
    }
    if (walk_failed && !g17)
        return STATUS_INVALID_ADDRESS;
    op.FrameCount = AgxwFramesSortUnique(op.Frames, count);
    AgxwApertureFramesMarkLocked(Adapter, op.Frames, op.FrameCount);
    AgxwApertureFramesMarkOwnedLocked(Adapter, op.Frames, op.FrameCount, Allocation, op.Stamp);
    AgxwApertureFramesMarkMappersLocked(Adapter, op.Frames, op.FrameCount, Allocation, op.Stamp);

    /* Phase 1c, the plan: an established page needs nothing more (a
     * transfer's source frame is marked for the order check); every other
     * page's pieces are looked up through the backing. */
    for (page = 0u; page < pages; page++) {
        switch (AgxwVirtualOpPageLocked(&op, page, &destination, &source)) {
        case AgxwVirtualPageEstablished: {
            LONG at = AgxwTwinBuildFrameIndex(op.Frames, op.FrameCount, source);

            established++;
            if (op.Transfer && at >= 0)
                op.Frames[at] |= AGXW_TWIN_BUILD_SOURCE;
            continue;
        }
        case AgxwVirtualPageNoLeaf:
            no_leaf++;
            break;
        case AgxwVirtualPageNotOwned:
            not_owned++;
            AgxwVirtualOpPageMappersLocked(&op, page, &mappers);
            break;
        default:
            AgxwVirtualOpPageMappersLocked(&op, page, &mappers);
            break;
        }
        AgxwVirtualOpPagePiecesLocked(&op, page, FALSE, 0u, &live, &not_live, &unwritable, &failed);
    }

    /* Phase 1d, the outcome, from the plan alone. */
    if (!g17 && established != pages)
        return AgxwVirtualApertureLeftLocked(Adapter, Operation, DestinationVa, Size);
    zero_and_mark = unwritable != 0u || (op.Transfer && live != 0u);
    for (page = 0u; op.Transfer && !zero_and_mark && page < pages; page++) {
        LONG at;

        if (AgxwVirtualOpPageLocked(&op, page, &destination, &source) != AgxwVirtualPageEstablished)
            continue;
        at = AgxwTwinBuildFrameIndex(op.Frames, op.FrameCount, destination);
        if (destination != source && at >= 0 && (op.Frames[at] & AGXW_TWIN_BUILD_SOURCE) != 0u) {
            /* The coordinator's point 1 (T11d): on G17 the op is
             * zero-and-mark, counted on its own; the legacy backend keeps
             * its refusal (T11L). */
            if (!g17)
                return STATUS_NOT_SUPPORTED;
            overlap = TRUE;
            zero_and_mark = TRUE;
        }
    }

    /* Phase 2: the plan executed. */
    for (page = 0u; page < pages; page++) {
        const uint64_t first = page == 0u ? op.InPage : 0u;
        const uint64_t end = page + 1u == pages ? op.InPage + Size - page * page_size : page_size;

        /* The revoked mark, looked at before every chunk as before. It
         * cannot change under DeviceLock; if it did, the rest is not the
         * allocation's and gets nothing. */
        if (AgxwAllocationBackingRevokedLocked(Adapter, Allocation)) {
            if (!g17)
                return AgxwVirtualApertureLeftLocked(Adapter, Operation, DestinationVa, Size);
            break;
        }
        if (zero_and_mark ||
            AgxwVirtualOpPageLocked(&op, page, &destination, &source) != AgxwVirtualPageEstablished) {
            if (zero_and_mark || !op.Transfer)
                AgxwVirtualOpPagePiecesLocked(&op, page, TRUE, zero_and_mark ? 0u : Pattern,
                                              &unused[0], &unused[1], &unused[2], &failed);
            continue;
        }
        if (op.Transfer && source == destination)
            continue;
        status = op.Transfer
                     ? AgxwMemoryPagingFrameCopyLocked(
                           Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
                           source << NTASI_AGX_UAT_PAGE_BITS, (SIZE_T)first, (SIZE_T)(end - first))
                     : AgxwMemoryPagingFrameFillLocked(
                           Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
                           (SIZE_T)first, (SIZE_T)(end - first), Pattern,
                           page * page_size + first - op.InPage);
        if (NT_SUCCESS(status))
            continue;
        if (!g17)
            return status;
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualWriteFailures);
        failed = TRUE;
        (VOID)AgxwMemoryPagingFrameFillLocked(
            Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
            (SIZE_T)first, (SIZE_T)(end - first), 0u, 0u);
    }

    /* G17: what the end-of-boot read finds, then the mark. */
    if (established == pages && !failed && !zero_and_mark)
        return STATUS_SUCCESS;
    if (overlap)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualOverlapZeroMarked);
    if (established != pages || zero_and_mark) {
        left = InterlockedIncrement(&Adapter->PagingVirtualOpsLeft);
        if (no_leaf != 0u && !out_of_phase)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualNoLeaf);
        if (not_owned != 0u)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualNotOwned);
        if (!op.Resolved)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualUnresolved);
        (VOID)InterlockedAdd(&Adapter->PagingVirtualNotLive, (LONG)not_live);
        for (ULONG kind = 0u; kind < RTL_NUMBER_OF(Adapter->PagingVirtualNotOwnedBy); kind++) {
            if ((mappers & (1u << kind)) != 0u)
                (VOID)InterlockedIncrement(&Adapter->PagingVirtualNotOwnedBy[kind]);
        }
    }
    zero_and_mark = zero_and_mark || failed;
    owner = zero_and_mark ? AgxwAllocationContentOwnerLocked(Adapter, Allocation) : NULL;
    if (zero_and_mark || left <= 16 || (left & (left - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where(
                Operation, 0u,
                (established != pages ? 1u : 0u) | (zero_and_mark ? 2u : 0u) | (failed ? 4u : 0u) |
                    (overlap ? 8u : 0u),
                AGXW_RULE_C_DETAIL_NOT_ESTABLISHED, owner != NULL ? 1u : 0u),
            agxw_g17_ddi_drop_detail(DestinationVa, (uint32_t)pages, 0u, Allocation != NULL, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    if (!zero_and_mark)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&Adapter->PagingVirtualZeroMarked);
    if (owner != NULL) {
        (VOID)AgxwProcessNoteDroppedUpdateLocked(
            Adapter, owner, DestinationVa, AGXW_RULE_C_DETAIL_NOT_ESTABLISHED, Operation, 0u, 0u);
        return STATUS_SUCCESS;
    }
    return AgxwPagingGpuOffLocked(Adapter, Operation);
}

/* ---- Part 4, step 2: COPY_PAGE_TABLE_ENTRIES, defensively ---------------
 * Microsoft's documentation does not say when it is issued ("This operation
 * is called to copy page table entries from one location to another.
 * Available starting with WDDM 2.0."). Each range's source and destination
 * page tables are named by GPU virtual address (DXGK_BUILDPAGINGBUFFER_
 * COPY_RANGE, d3dkmddi.h 4676-4683): each is walked through the paging
 * process's own tables to the page-table page, whose twin is found by that
 * canonical page. The entries are never copied as raw bits: they are read
 * once from the source twin and re-resolved by the one construction path's
 * resolver (AgxwTwinEntriesResolveLocked), which writes invalid and counts
 * what the UPDATE path would not give. A range that names no twin of ours,
 * or whose geometry is not known and equal on both sides, writes nothing and
 * is counted and journalled. Windows gets success (R0). DeviceLock held. */
static PAGXW_PAGE_TABLE_SHADOW AgxwCopyRangeTwinLocked(
    PAGXW_ADAPTER Adapter, PAGXW_TWIN_READER Reader, uint64_t Root,
    uint64_t PageTableVa, uint8_t Permissions)
{
    PAGXW_PAGE_TABLE_SHADOW twin = NULL;
    uint64_t frame;

    if (PageTableVa == 0u ||
        !AgxwVirtualPageFrameLocked(
            Adapter, Reader, Root,
            PageTableVa & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u), Permissions,
            &frame))
        return NULL;
    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter,
            (frame << NTASI_AGX_UAT_PAGE_BITS) +
                (PageTableVa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)),
            NULL, &twin) ||
        twin == NULL || !twin->InUse || twin->HardwareCpuAddress == NULL)
        return NULL;
    return twin;
}

/* The GPU VA a leaf twin covers, from the current hierarchy (C58): its
 * process's root walked top-down and every directory entry naming the twin
 * found. Exactly one gives the base; none (never confirmed), more than one
 * (aliased), or no root gives none, and the caller writes nothing. Nothing is
 * stored, so nothing can go stale: the answer is the hierarchy's at the
 * moment of the write (DeviceLock held). UPDATE needs none of this: its
 * driver-range guard takes the VA from its own arguments. */
static BOOLEAN AgxwLeafTwinBaseVaLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Leaf, uint64_t *BaseVa)
{
    const struct ntasi_agx_uat_params *u = &AgxwHardwareProfile(Adapter)->uat;
    const uint64_t table = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    const uint64_t leaf = (uint64_t)Leaf->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    const ULONG directory_entries = 1u << NTASI_AGX_UAT_LX_INDEX_BITS;
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    ULONG root_entries = agxw_page_table_entry_count(2u);
    ULONG links = 0u;
    ULONG r;
    ULONG d;

    *BaseVa = 0u;
    if (Leaf->OwnerProcess == NULL || Leaf->HardwarePhysicalAddress.QuadPart <= 0 ||
        u->l0_bit <= NTASI_AGX_UAT_L1_BIT || u->l0_bit >= 64u ||
        !AgxwProcessPagingRootLocked(Adapter, Leaf->OwnerProcess, &root))
        return FALSE;
    if (root_entries > (1u << (u->l0_bit - NTASI_AGX_UAT_L1_BIT)))
        root_entries = 1u << (u->l0_bit - NTASI_AGX_UAT_L1_BIT);
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (r = 0u; r < root_entries; r++) {
        uint64_t entry;
        uint64_t directory;

        if (AgxwTwinRead64(&reader, root + (uint64_t)r * sizeof(uint64_t), &entry) != 0)
            return FALSE;                       /* the root is no live twin */
        if ((entry & table) != table)
            continue;
        directory = AgxwUatEntryFrame(entry) << NTASI_AGX_UAT_PAGE_BITS;
        for (d = 0u; d < directory_entries; d++) {
            if (AgxwTwinRead64(&reader, directory + (uint64_t)d * sizeof(uint64_t), &entry) != 0)
                break;                          /* no twin: nothing of ours below */
            if ((entry & table) != table || AgxwUatEntryFrame(entry) != leaf)
                continue;
            if (++links > 1u)
                return FALSE;
            *BaseVa = ((uint64_t)r << NTASI_AGX_UAT_L1_BIT) | ((uint64_t)d << NTASI_AGX_UAT_L2_BIT);
        }
    }
    return links == 1u;
}

static VOID AgxwCopyRangeSkippedLocked(PAGXW_ADAPTER Adapter, uint64_t Va)
{
    LONG count = InterlockedIncrement(&Adapter->PagingCopyRangesSkipped);

    if (count <= 16 || (count & (count - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, 0u, 0u,
                                    AGXW_RULE_C_DETAIL_COPY_SKIPPED, 0u),
            agxw_g17_ddi_drop_detail(Va, 0u, 0u, 0, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
}

static NTSTATUS AgxwCopyPageTableEntriesLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process,
    const DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES *Copy)
{
    const ULONG table_entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    BOOLEAN has_root;
    UINT range;

    if (Copy->NumRanges == 0u)
        return STATUS_SUCCESS;
    if (Copy->pRanges == NULL)
        return STATUS_INVALID_PARAMETER;
    has_root = Process != NULL && AgxwProcessPagingRootLocked(Adapter, Process, &root);
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (range = 0u; range < Copy->NumRanges; range++) {
        const DXGK_BUILDPAGINGBUFFER_COPY_RANGE *r = &Copy->pRanges[range];
        PAGXW_PAGE_TABLE_SHADOW source;
        PAGXW_PAGE_TABLE_SHADOW destination;
        volatile LONG64 *to;
        uint64_t *staged = Adapter->PagingStaging;
        uint64_t first_source;
        uint64_t first_destination;
        uint64_t count;
        uint64_t first_va = 0u;
        uint64_t copy_base = UINT64_MAX;
        uint32_t skip_first = 0u;
        uint32_t skip_count = 0u;
        ULONG changed_valid = 0u;
        ULONG skip_valid = 0u;
        HANDLE owner;
        ULONG invalidated;
        ULONG index;

        if (r->NumPageTableEntries == 0u)
            continue;
        source = has_root ? AgxwCopyRangeTwinLocked(
                                Adapter, &reader, root, (uint64_t)r->SrcPageTableAddress,
                                NTASI_AGX_UAT_PERM_R)
                          : NULL;
        destination = has_root ? AgxwCopyRangeTwinLocked(
                                     Adapter, &reader, root, (uint64_t)r->DstPageTableAddress,
                                     NTASI_AGX_UAT_PERM_W)
                               : NULL;
        /* The geometry: both twins known, of one level and one index unit,
         * of one process; whole 16 KiB entries; inside both tables. */
        if (source == NULL || destination == NULL ||
            source->OwnerProcess != destination->OwnerProcess ||
            source->TableUnit == 0u || source->TableUnit == 0xffu ||
            source->TableUnit != destination->TableUnit ||
            source->TableLevel != destination->TableLevel) {
            AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
            /* Part 8 (the coordinator's ruling 1): a range that finds no
             * twin after the paging process's one exit wrote a hole in its
             * tables may leave a client's table stale; COPY is the reader of
             * those leaves that is not the VIRTUAL plan, so the GPU off is
             * taken here, counted on its own. */
            if ((source == NULL || destination == NULL) && AgxwUsesAgx3Backend(Adapter) &&
                InterlockedCompareExchange(&Adapter->PagingSystemNotEstablished, 0, 0) != 0 &&
                !AgxwPagingGpuDeadLocked(Adapter)) {
                NTSTATUS off = AgxwPagingGpuOffLocked(
                    Adapter, (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES);

                if (!NT_SUCCESS(off))
                    return off;
                (VOID)InterlockedIncrement(&Adapter->PagingCopyHoleGpuOffs);
            }
            continue;
        }
        if (source->TableUnit == 1u) {
            if ((r->SrcStartPteIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
                (r->DstStartPteIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
                (r->NumPageTableEntries % AGXW_PTE_GROUP_COALESCE_4K) != 0u) {
                AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
                continue;
            }
            first_source = r->SrcStartPteIndex / AGXW_PTE_GROUP_COALESCE_4K;
            first_destination = r->DstStartPteIndex / AGXW_PTE_GROUP_COALESCE_4K;
            count = r->NumPageTableEntries / AGXW_PTE_GROUP_COALESCE_4K;
        } else if (source->TableUnit == 2u) {
            first_source = (uint64_t)r->SrcStartPteIndex * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
            first_destination = (uint64_t)r->DstStartPteIndex * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
            count = (uint64_t)r->NumPageTableEntries * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
        } else {
            first_source = r->SrcStartPteIndex;
            first_destination = r->DstStartPteIndex;
            count = r->NumPageTableEntries;
        }
        if (count > table_entries || first_source > table_entries - count ||
            first_destination > table_entries - count) {
            AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
            continue;
        }
        owner = destination->OwnerProcess;
        /* COPY keeps every guard UPDATE keeps (the security review of
         * 6560f99). A leaf's guards are placed by the VA it covers, from the
         * current hierarchy (C58): without one the range is not written
         * (C55). */
        if (source->TableLevel == 0u) {
            uint64_t base_va;

            if (!AgxwLeafTwinBaseVaLocked(Adapter, destination, &base_va)) {
                AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
                continue;
            }
            first_va = base_va + first_destination * NTASI_AGX_UAT_PAGE_SIZE;
            copy_base = base_va;
            /* UPDATE's driver-range guard, by UPDATE's own helper: in a
             * guarded process the entries inside the driver range are not
             * written; an unplaceable span writes none (C54). */
            if (AgxwUsesAgx3Backend(Adapter) && AgxwG17RenderGuardedProcessLocked(Adapter, owner)) {
                const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);

                if (AgxwLeafUpdateProfileDriverSpan(
                        profile, base_va, 0u, AGXW_WDDM_PAGE_SIZE,
                        (uint32_t)first_destination, (uint32_t)count,
                        &skip_first, &skip_count) != 0) {
                    skip_first = 0u;
                    skip_count = (uint32_t)count;
                }
            }
        }
        /* Every source entry read once, before any destination entry is
         * written (a copy within one table may overlap), then re-resolved. */
        for (index = 0u; index < (ULONG)count; index++)
            staged[index] = (uint64_t)((volatile LONG64 *)source->HardwareCpuAddress)[first_source + index];
        invalidated = AgxwTwinEntriesResolveLocked(
            Adapter, (volatile LONG64 *)staged, (ULONG)count, source->TableLevel,
            destination->OwnerProcess, FALSE, NULL);
        to = (volatile LONG64 *)destination->HardwareCpuAddress + first_destination;
        /* Part 6 (C70): the entries written here are not in VidMm's page.
         * A leaf's marks remember the VA it covered (UINT64_MAX once two
         * COPYs into it disagree); a directory's or root's take no VA. */
        if (destination->CopyMarkCount == 0u)
            destination->CopyMarkBaseVa = copy_base;
        else if (destination->CopyMarkBaseVa != copy_base)
            destination->CopyMarkBaseVa = UINT64_MAX;
        for (index = 0u; index < (ULONG)count; index++) {
            if (index - skip_first < skip_count) {
                if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                    skip_valid++;
                continue;
            }
            /* Boot 2 (M3): a valid entry removed or replaced is a change. */
            if (((uint64_t)to[index] & NTASI_AGX_UAT_PTE_VALID) != 0u &&
                (uint64_t)to[index] != staged[index])
                changed_valid++;
            to[index] = (LONG64)staged[index];
            AgxwCopyMarkSetLocked(Adapter, destination, (ULONG)first_destination + index);
            /* Rule A, and boot 2's M4: what the twin's entries now name, at
             * every level (a directory COPY's table pointers included), as
             * UPDATE's commit records them. */
            if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                destination->LeafFrameBloom |= AgxwFrameBloomBit(AgxwUatEntryFrame(staged[index]));
        }
        destination->LeafInitialUnit = 0u;
        if (count != 0u && AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc((const VOID *)to,
                               (SIZE_T)count * sizeof(uint64_t));
        KeMemoryBarrier();
        if (source->TableLevel == 0u)
            AgxwG17TraceLeafEdit(Adapter, destination, first_va, (ULONG)count,
                                 'C', 0u, staged, skip_first, skip_count);
        /* Boot 2 (M3): the COPY's change ends with the invalidate. */
        AgxwBumpUatMutationGenerationLocked(Adapter);
        AgxwPagingChangeEndLocked(
            Adapter, destination->OwnerProcess, AGXW_WALKED_CHANGE_COPY, changed_valid,
            (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel,
            (uint64_t)r->DstPageTableAddress);
        if (skip_count != 0u)
            AgxwG17RenderNoteLeafSkip(Adapter, owner, skip_count, skip_valid, first_va);
        if (owner != NULL) {
            /* The destination's direct-binding records go (C56): what they
             * name is no longer what those entries map, and COPY has no
             * allocation to record a new binding for. */
            if (!AgxwUsesAgx3Backend(Adapter) && source->TableLevel == 0u)
                AgxwDirectBindingRemoveRangeLocked(Adapter, owner, first_va, (SIZE_T)count);
            /* The queue mapper reconciles the span (a directory's is
             * unprovable), and a directory write re-asserts the driver
             * leaves below it, as UPDATE (C57). */
            AgxwNoteUserUatProcessPageTableMutationLocked(
                Adapter, owner, source->TableLevel == 0u ? first_va : 0u,
                source->TableLevel == 0u ? count * NTASI_AGX_UAT_PAGE_SIZE : 0u);
            if (AgxwUsesAgx3Backend(Adapter) && source->TableLevel != 0u)
                AgxwG17RenderPageTableChangedLocked(Adapter, owner, source->TableLevel);
        }
        (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyEntries, (LONG)(count - skip_count));
        if (invalidated != 0u) {
            /* The process's VA space now has holes VidMm does not know about. */
            (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyEntriesInvalidated, (LONG)invalidated);
            AgxwG17RenderNoteDroppedLocked(
                Adapter, destination->OwnerProcess,
                agxw_g17_ddi_drop_where(
                    (uint32_t)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel, 0u,
                    AGXW_RULE_C_DETAIL_COPY_INVALIDATED,
                    (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                        Adapter, destination->OwnerProcess, (uint64_t)r->DstPageTableAddress,
                        AGXW_RULE_C_DETAIL_COPY_INVALIDATED,
                        (ULONG)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel, 0u)),
                STATUS_SUCCESS,
                agxw_g17_ddi_drop_detail((uint64_t)r->DstPageTableAddress, invalidated, 0u, 0, 0, 0),
                InterlockedIncrement(&Adapter->PagingDroppedUpdates));
        }
    }
    return STATUS_SUCCESS;
}

/* PASSIVE, no lock held: the evidence the paging path latched under
 * DeviceLock reaches the registry here (FAILURE-MODES E2, D3). */
static VOID AgxwPagingPersistEvidence(PAGXW_ADAPTER Adapter)
{
    LONG what;
    LONG flush;
    ULONGLONG now;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedExchange(&Adapter->PagingRecordPersistPending, 0) != 0) {
        /* The whole record, flushed (the counter is part of it). */
        (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(Adapter, AGXW_DIAG_PERSIST_FAILURE);
    }
    what = InterlockedExchange(&Adapter->PagingEvidencePending, 0);
    if (what == 0)
        return;
    flush = InterlockedExchange(&Adapter->PagingEvidenceFlush, 0);
    /* Group counters, the census, and part-8 counters are written at most once
     * a second unless an explicit flush or drop counter accompanies them. */
    now = KeQueryInterruptTime();
    if ((what & ~(AGXW_PAGING_EVIDENCE_GROUPS | AGXW_PAGING_EVIDENCE_CENSUS |
                  AGXW_PAGING_EVIDENCE_PART8)) == 0 && flush == 0 &&
        now - (ULONGLONG)Adapter->PagingEvidenceLastPersist < 10000000u) {
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, what);
        return;
    }
    Adapter->PagingEvidenceLastPersist = (LONG64)now;
    AgxwWritePagingEvidence(Adapter, (ULONG)(what | AGXW_PAGING_EVIDENCE_GROUPS),
                            flush != 0 ? TRUE : FALSE);
}

static NTSTATUS AgxwFlushTlb(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_FLUSHTLB *Flush)
{
    uint32_t index;
    uint32_t observed_live = 0u;
    uint32_t invalidated = 0u;
    uint64_t targets = 0u;
    uint64_t root_physical = 0u;
    BOOLEAN conservative_all = FALSE;

    if (Flush == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (AgxwUsesAgx3Backend(Adapter)) {
        /* Avoid redundant global TLBI VMALLE1OS when RootPageTableAddress
         * matches a known published VM whose ASID was already flushed by
         * AgxwPagingChangeEndLocked since the last valid PTE change. Fall back
         * conservatively to global invalidation for any unknown/ambiguous root
         * or pending UMA slab retirement; after GPU off, touch nothing. */
        if (!AgxwPagingGpuDeadLocked(Adapter)) {
            if (Flush->hProcess != NULL &&
                AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) &&
                AgxwProcessHandleValid(Adapter, Flush->hProcess) &&
                AgxwResolveGpuPhysicalAddressLocked(
                    Adapter, &Flush->RootPageTableAddress,
                    (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess, AGXW_RESOLVE_ROOT,
                    &root_physical) &&
                root_physical != 0u &&
                (root_physical & (AGXW_PAGE_SIZE - 1u)) == 0u) {
                AgxwG17RenderFlushTlbForRootLocked(
                    Adapter, Flush->hProcess, root_physical);
            } else {
                AgxwG17RenderNoteFlushTlb(Adapter);
            }
        }
        return STATUS_SUCCESS;
    }
    if (Adapter->UserUat.live_count == 0u) {
        BOOLEAN tables_empty =
            Adapter->VmTable.live_count == 0u ? TRUE : FALSE;

        for (index = 0u;
             tables_empty && index < AGXW_VM_MAX_USER_CONTEXTS;
             index++) {
            if (Adapter->VmTable.slots[index].state !=
                    AGXW_VM_SLOT_FREE ||
                Adapter->UserUat.contexts[index].state !=
                    AGXW_UAT_CONTEXT_FREE) {
                tables_empty = FALSE;
            }
        }
        /* Paging-process tables are initialized before a user ASID exists.
         * There is no hardware translation to invalidate yet, and returning
         * success avoids turning harmless initialization into a paging
         * dependency cycle.  A mismatched zero counter is instead treated as
         * an identity ambiguity and falls through to all-ASID invalidation. */
        if (tables_empty) {
            KeMemoryBarrier();
            return STATUS_SUCCESS;
        }
        conservative_all = TRUE;
    }
    if (Adapter->UserUat.ops.tlbi_asid == NULL ||
        !Adapter->HardwarePrepared) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Adapter->FirmwareBooted) {
        /* A terminal completion/protocol fault closes every submission
         * producer before it clears FirmwareBooted.  VidMm must still be able
         * to retire CPU page-table updates while dxgkrnl transitions into
         * ResetFromTimeout, but there is no legal GPU consumer to invalidate
         * in that interval.  Treat this FLUSH as the CPU visibility barrier;
         * the later physical stop/reset owns hardware cache destruction. */
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }

    /* A full-ASID invalidation does not depend on the range or root hint.
     * Treat malformed/stale callback identity as a request to invalidate more,
     * never as a semantic paging failure which dxgmms2 cannot repair. */
    if (!conservative_all &&
        (!AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) ||
        Flush->StartVirtualAddress > Flush->EndVirtualAddress ||
        Flush->StartVirtualAddress > AGXW_VA_LIMIT ||
        Flush->EndVirtualAddress > AGXW_VA_LIMIT ||
        (Flush->StartVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->EndVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->hProcess != NULL &&
         !AgxwProcessHandleValid(Adapter, Flush->hProcess)))) {
        conservative_all = TRUE;
    }
    if (!conservative_all &&
        !AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &Flush->RootPageTableAddress,
            (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess, AGXW_RESOLVE_ROOT,
            &root_physical)) {
        /* Rule B: the root is no root twin of hProcess, so the targeted
         * flush has nothing it may aim at: invalidate every ASID. Give the
         * root a fresh empty twin of hProcess for a later SetRoot or, when
         * none can be had (reserve exhausted, or the page already has a twin
         * that is not this process's root), put hProcess's devices in error.
         * Never a raw page, never a failure. The paging process (no
         * hProcess) gets no twin. */
        if (Flush->hProcess != NULL)
            (VOID)AgxwRootWithoutTwinLocked(
                Adapter, &Flush->RootPageTableAddress, Flush->hProcess,
                (ULONG)DXGK_OPERATION_FLUSH_TLB, &root_physical);
        conservative_all = TRUE;
    }
    if (!conservative_all &&
        (root_physical == 0u ||
         (root_physical & (AGXW_PAGE_SIZE - 1u)) != 0u)) {
        conservative_all = TRUE;
    }

    /* CreateDevice can precede CreateContext/SetRootPageTable. Such a VM still
     * owns its temporary driver root and cannot cache translations from
     * VidMm's root, so it is intentionally skipped. This lets MapGpuVA finish
     * without invalidating unrelated ASIDs or introducing a paging cycle. */
    KeMemoryBarrier();
    if (!conservative_all) {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];
            struct agxw_uat_context context;
            uint32_t vm_id = index + 1u;
            int backend_result;
            int action;

            RtlZeroMemory(&context, sizeof(context));
            backend_result = agxw_uat_backend_context_lookup(
                &Adapter->UserUat, vm_id, &context);
            action = agxw_flush_tlb_slot_action(
                slot->state == AGXW_VM_SLOT_FREE ? 1u : 0u,
                slot->state == AGXW_VM_SLOT_LIVE ? 1u : 0u,
                slot->vm_id, vm_id,
                backend_result == AGXW_UAT_BACKEND_OK ? 1u : 0u,
                Flush->hProcess != NULL ? 1u : 0u,
                slot->description.process_cookie ==
                        (uint64_t)(ULONG_PTR)Flush->hProcess
                    ? 1u
                    : 0u,
                context.root_owned, context.root.physical_address,
                root_physical);
            if (action == AGXW_FLUSH_SLOT_FALLBACK_ALL) {
                conservative_all = TRUE;
                break;
            }
            if (slot->state == AGXW_VM_SLOT_LIVE)
                observed_live++;
            if (action == AGXW_FLUSH_SLOT_TARGET)
                targets |= UINT64_C(1) << index;
        }
        if (observed_live != Adapter->VmTable.live_count ||
            observed_live != Adapter->UserUat.live_count) {
            conservative_all = TRUE;
        }
    }

    if (conservative_all) {
        /* A stale table identity or half-transitioned VM makes filtering less
         * trustworthy, not the invalidation itself.  Invalidating all 63 user
         * ASIDs is bounded, allocation-free, and cannot expose memory. */
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    } else {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            if ((targets & (UINT64_C(1) << index)) == 0u)
                continue;
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    }
    /* Zero targets is valid: page-table initialization and MapGpuVA commonly
     * happen before a context binds this VidMm root to any hardware ASID. */
    AGXW_UNUSED(invalidated);
    return STATUS_SUCCESS;
}

/* Live SystemContext registry: the robust replacement for the per-buffer
 * address heuristics that preceded it.  DXGKARG_BUILDPAGINGBUFFER.hSystemContext
 * (d3dkmddi.h, base struct, present at every DDI version) is the driver's own
 * PAGXW_CONTEXT for the paging stream whose DMA buffer is being built.  The two
 * streams dxgmms2 drives are distinct contexts on distinct device classes:
 *
 *  - UpdateGpuVirtualAddress companion: a SystemContext admitted on an ORDINARY
 *    user device (SystemContext && !Device->SystemDevice).  Its packet
 *    completion is what advances the caller's monitored fence, so EVERY op must
 *    emit a token -- a byte-free op lets dxgmms2 skip SubmitCommand and strands
 *    the fence at N forever (the Honeykrisp device-open / vkcompute hang).
 *
 *  - Adapter-global paging context: a SystemContext on the SYSTEM paging device
 *    (SystemContext && Device->SystemDevice).  dxgkrnl completes its byte-free
 *    packets inline on the CPU and waits synchronously on that immediate
 *    completion (CreateSynchronizationObject fence-storage residency); forcing
 *    those through the scheduler wedged 0.1.162.  Keep the 0.1.161-proven
 *    aligned-packet-start rule: only a fresh 4-KiB-aligned start tokens.
 *
 * All three routines run under DeviceLock (Create/DestroyContext via
 * AgxwContextLock; BuildPagingBuffer via AgxwPagingLock -- the same push lock),
 * so the set is never observed mid-mutation and a classified pointer is never
 * dereferenced (classification is stored at register time). */
/* DeviceLock must be held. */
_Use_decl_annotations_
UINT AgxwPagingClassifySystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Context == NULL) {
        return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            return Adapter->PagingCtxReg[index].IsCompanion
                       ? AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION
                       : AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
        }
    }
    return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * only the ordinary companion device carried by a still-registered paging
 * context. Virtual paging aliases live in that device's process UAT; the
 * adapter-global paging context deliberately has no process VM. */
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context != Context)
            continue;
        if (!Adapter->PagingCtxReg[index].IsCompanion ||
            context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Adapter != Adapter || !context->SystemContext ||
            context->Device == NULL ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->Adapter != Adapter ||
            context->Device->SystemDevice ||
            context->Device->KmdProcess == NULL ||
            context->Device->VmId == 0u ||
            context->Device->VmId >= AGXW_VM_CONTEXT_COUNT ||
            Adapter->UserDevices[context->Device->VmId] != context->Device)
            return NULL;
        return context->Device;
    }
    return NULL;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * the KMD process of ANY still-registered paging SystemContext, companion or
 * adapter-global.
 *
 * VIRTUAL_FILL needs a process handle and nothing else: it resolves every leaf
 * through the direct-binding registry keyed by (process, allocation), never
 * through a UAT root.  VidMm issues those fills from its own worker thread
 * (ProcessDeferredCommand -> PageInOneAllocation -> CommitResource ->
 * TransferToSegment -> FillAllocation), which runs on the adapter-global paging
 * context -- the one that is deliberately rootless.  Requiring a companion
 * device there refused a fill dxgmms2 treats as must-succeed and bugchecked
 * 0.1.845 with 0x10E/0xB.  Keep this predicate exactly as permissive as the
 * hardware-proven 0.1.844 shape. */
static HANDLE AgxwPagingProcessFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context != Context)
            continue;
        if (context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Adapter != Adapter || !context->SystemContext ||
            context->Device == NULL ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->Adapter != Adapter)
            return NULL;
        return context->Device->KmdProcess;
    }
    return NULL;
}

_Use_decl_annotations_
VOID AgxwPagingRegisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context, BOOLEAN IsCompanion)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            Adapter->PagingCtxReg[index].IsCompanion = IsCompanion;
            return;
        }
    }
    if (Adapter->PagingCtxRegCount < AGXW_PAGING_CTX_REG_CAP) {
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].Context = Context;
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].IsCompanion =
            IsCompanion;
        Adapter->PagingCtxRegCount++;
    }
    /* Overflow (>AGXW_PAGING_CTX_REG_CAP live SystemContexts) leaves the newest
     * unclassified; classify then returns UNKNOWN -> the aligned-start rule,
     * the safe conservative default. */
}

_Use_decl_annotations_
VOID AgxwPagingUnregisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            Adapter->PagingCtxReg[index] =
                Adapter->PagingCtxReg[Adapter->PagingCtxRegCount - 1u];
            Adapter->PagingCtxRegCount--;
            return;
        }
    }
}

static NTSTATUS AgxwPagingFailClosed(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_BUILDPAGINGBUFFER *Args,
    NTSTATUS InternalStatus,
    BOOLEAN ProcessLatched)
{
    BOOLEAN poison = FALSE;

    if (Adapter != NULL) {
        /* A kept failure replaces any dropped-update record: it is the
         * event that ends this boot. Boot 2 (L2): its process too. An
         * UPDATE's was latched under DeviceLock by BuildPagingBuffer before
         * the lock was released (ProcessLatched); otherwise, and for any
         * other operation, the record names no process (0, 0xffffffff): not
         * every caller holds DeviceLock, so the process list is not read
         * here. */
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureLatchedDetail,
            InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0));
        if (!ProcessLatched) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessId, 0);
            (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessFlags, (LONG)0xffffffffu);
        }
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation,
            Args != NULL ? (LONG)Args->Operation : -1);
        (VOID)InterlockedIncrement(&Adapter->PagingFailureCount);
        /* Malformed or unrepresentable mapping input is refused before live
         * state changes and must not permanently disable an otherwise healthy
         * adapter.  Poison only statuses that prove retained driver state or
         * the hardware contract itself is no longer trustworthy. */
        poison = InternalStatus == STATUS_INVALID_DEVICE_STATE ||
                 InternalStatus == STATUS_DEVICE_NOT_READY ||
                 InternalStatus == STATUS_DEVICE_REMOVED ||
                 InternalStatus == STATUS_IO_TIMEOUT ||
                 InternalStatus == STATUS_DATA_ERROR ||
                 InternalStatus == STATUS_INTERNAL_ERROR;
        if (poison)
            (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
        /* This path is exceptional, not frame telemetry. Persist the exact
         * already-captured shape once while still at PASSIVE_LEVEL so a
         * watchdog reset cannot erase the first refusal. */
        (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            Adapter, AGXW_DIAG_PERSIST_FAILURE);
    }

    /* NOT legal on this path. dxgmms2 26100.9168 accepts only SUCCESS and a
     * genuine INSUFFICIENT_DMA_BUFFER from BuildPagingBuffer; every other
     * status, ALLOCATION_BUSY included, bugchecks 0x10E/0xB
     * (HARDWARE-ITERATIONS.md:3942-3945; boot 105 is this return). There is
     * no failure status VidMm tolerates, so client-process refusals are
     * dropped before reaching here (AgxwUpdatePageTableDropLocked) and only
     * the kept failures arrive. ALLOCATION_BUSY is kept as the least
     * misleading code; InternalStatus stays in the persisted record. */
    return STATUS_GRAPHICS_ALLOCATION_BUSY;
}

/* 0.51.0.0: On ARMv8 / Apple UAT, invalid (valid == 0) PTEs are never cached
 * in the TLB. When a Level-0 UPDATE_PAGE_TABLE writes only into currently
 * invalid hardware PTE slots (or creates a brand-new zeroed InitialUpdate leaf
 * twin with no shadow reclaim/zeroing of valid entries), waiting for a walked
 * process's in-flight GPU work to drain is unnecessary. Any Level != 0 update,
 * eviction, twin owner/level transition, or target slot that currently holds a
 * valid PTE returns FALSE and keeps the full AgxwPagingWalkedIdleWaitLocked.
 * DeviceLock held. */
static BOOLEAN AgxwUpdatePageTableCanSkipWalkedWaitLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    UINT flags;
    BOOLEAN use64k;
    BOOLEAN initial_update;
    uint64_t logical_page_size;
    uint32_t destination_index = 0u;
    uint32_t output_count = 0u;
    PHYSICAL_ADDRESS canonical;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    uint32_t index;

    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL ||
        Update->PageTableLevel != 0u || Update->hProcess == NULL ||
        Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        Update->Reserved0 != 0u || Update->pPageTableEntries == NULL ||
        Update->pPageTableEntries64KB != NULL)
        return FALSE;

    flags = AgxwUpdateFlagsValue(&Update->Flags);
    if ((flags & ~0xfu) != 0u || (flags & 0x4u) != 0u)
        return FALSE;
    initial_update = (flags & 0x2u) != 0u ? TRUE : FALSE;
    use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    logical_page_size =
        use64k ? AGXW_WDDM_LARGE_PAGE_SIZE : AGXW_WDDM_PAGE_SIZE;

    if (!use64k &&
        ((Update->StartIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
         (Update->NumPageTableEntries % AGXW_PTE_GROUP_COALESCE_4K) != 0u))
        return FALSE;

    if ((use64k
             ? agxw_update_page_table_span_64k(
                   Update->StartIndex, Update->NumPageTableEntries,
                   &destination_index, &output_count)
             : agxw_update_page_table_span(
                   0u, Update->StartIndex, Update->NumPageTableEntries,
                   AGXW_PTE_GROUP_COALESCE_4K, 0u,
                   &destination_index, &output_count)) != 0 ||
        output_count == 0u ||
        destination_index > agxw_page_table_entry_count(0u) ||
        output_count > agxw_page_table_entry_count(0u) - destination_index)
        return FALSE;

    canonical = MmGetPhysicalAddress(Update->PageTableAddress.CpuVirtual);
    if (canonical.QuadPart <= 0)
        return FALSE;

    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter, (uint64_t)canonical.QuadPart, Update->hProcess, &shadow))
        return FALSE;

    if (shadow == NULL) {
        if (!initial_update || Adapter->PageTableShadows == NULL)
            return FALSE;
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            if (Adapter->PageTableShadows[index].InUse &&
                Adapter->PageTableShadows[index].CanonicalPhysicalAddress ==
                    (uint64_t)canonical.QuadPart)
                return FALSE;
        }
        return TRUE;
    }

    if (!AgxwPageTableShadowLiveValid(shadow) ||
        shadow->HardwareCpuAddress == NULL ||
        shadow->OwnerProcess != Update->hProcess)
        return FALSE;

    {
        UINT recorded_level = 0u;
        BOOLEAN recorded = AgxwTwinLevelLocked(shadow, &recorded_level);

        if (recorded && recorded_level != 0u)
            return FALSE;

        if (initial_update) {
            uint64_t base_va = 0u;
            BOOLEAN base_known =
                AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
            UCHAR leaf_initial_unit =
                ((flags & 6u) == 2u && base_known &&
                 output_count < agxw_page_table_entry_count(0u))
                    ? (use64k ? 2u : 1u)
                    : 0u;
            BOOLEAN continued_initial =
                leaf_initial_unit != 0u &&
                shadow->LeafInitialUnit == leaf_initial_unit &&
                recorded && shadow->TableUnit == leaf_initial_unit &&
                shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN &&
                shadow->LeafBaseVa == base_va;

            if (!continued_initial) {
                const volatile LONG64 *all =
                    (const volatile LONG64 *)shadow->HardwareCpuAddress;
                const uint32_t total = agxw_page_table_entry_count(0u);
                for (index = 0u; index < total; index++) {
                    if (((uint64_t)all[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                        return FALSE;
                }
                return TRUE;
            }
        }
    }

    {
        const volatile LONG64 *hw =
            (const volatile LONG64 *)shadow->HardwareCpuAddress +
            destination_index;
        for (index = 0u; index < output_count; index++) {
            if (((uint64_t)hw[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                return FALSE;
        }
    }
    return TRUE;
}

/* 0.51.0.0: Inspect COPY_PAGE_TABLE_ENTRIES ranges under DeviceLock to narrow
 * the walked-process idle wait to a single known destination->OwnerProcess
 * when every range targets the same owner; fall back to AnyProcess = TRUE on
 * any unknown or multi-owner copy. */
static BOOLEAN AgxwCopyPageTableSingleOwnerLocked(
    PAGXW_ADAPTER Adapter, HANDLE SystemProcess,
    const DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES *Copy,
    HANDLE *OwnerOut, BOOLEAN *HasWorkOut)
{
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    HANDLE owner = NULL;
    BOOLEAN has_work = FALSE;
    UINT range;

    *OwnerOut = NULL;
    *HasWorkOut = FALSE;
    if (Copy == NULL || Copy->NumRanges == 0u)
        return TRUE;
    if (Copy->pRanges == NULL || SystemProcess == NULL ||
        !AgxwProcessPagingRootLocked(Adapter, SystemProcess, &root))
        return FALSE;
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (range = 0u; range < Copy->NumRanges; range++) {
        const DXGK_BUILDPAGINGBUFFER_COPY_RANGE *r = &Copy->pRanges[range];
        PAGXW_PAGE_TABLE_SHADOW destination;

        if (r->NumPageTableEntries == 0u)
            continue;
        has_work = TRUE;
        destination = AgxwCopyRangeTwinLocked(
            Adapter, &reader, root, (uint64_t)r->DstPageTableAddress,
            NTASI_AGX_UAT_PERM_W);
        if (destination == NULL || destination->OwnerProcess == NULL)
            return FALSE;
        if (owner == NULL)
            owner = destination->OwnerProcess;
        else if (owner != destination->OwnerProcess)
            return FALSE;
    }
    *OwnerOut = owner;
    *HasWorkOut = has_work;
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwBuildPagingBuffer(
    CONST HANDLE hAdapter,
    DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    struct agxw_paging_dma_token token;
    BOOLEAN emit_token;
    BOOLEAN packet_token_required = FALSE;
    BOOLEAN paging_lock_held = FALSE;
    BOOLEAN shadow_gate_acquired = FALSE;
    BOOLEAN process_latched = FALSE;
    UINT pctx = AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    NTSTATUS status;

    if (adapter == NULL || pBuildPagingBuffer == NULL) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER, FALSE);
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return AgxwPagingFailClosed(
            adapter, NULL, STATUS_INVALID_DEVICE_STATE, FALSE);
    }

    /* Per-operation census (IRQL-safe increments).  Runs BEFORE any FailClosed
     * or the switch so a rejected operation is still recorded.  UPDATE_PAGE_
     * TABLE / FLUSH_TLB are counted in the success path; MAP/UNMAP and any
     * unexpected operation code are counted here so the exact operation mix
     * dxgmms2 sends for the interlock is visible. */
    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpMapCount);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpUnmapCount);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_FLUSH_TLB:
        break; /* counted in the success path below */
    /* Part 8: the VIRTUAL ops by their own operation, so the other codes'
     * last code stays readable; all three are paging evidence (PART8 group,
     * throttled like GROUPS). */
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpVirtualTransferCount);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        break;
    case DXGK_OPERATION_VIRTUAL_FILL:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpVirtualFillCount);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        break;
    default:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpOtherCount);
        (VOID)InterlockedExchange(
            &adapter->VaDiagOpOtherLastCode,
            (LONG)pBuildPagingBuffer->Operation);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        break;
    }

    /* Ordinary CPU-virtual work needs a non-empty scheduler packet. With zero
     * emitted bytes dxgmms2 can skip SubmitCommand and strand the monitored
     * paging fence. Microsoft separately requires paging-process table
     * initialization to arrive with pDmaBuffer == NULL and be applied
     * immediately, so that exact CPU UPDATE shape intentionally emits no
     * token and has no scheduler fence to acknowledge. */
    emit_token = pBuildPagingBuffer->pDmaBuffer != NULL ? TRUE : FALSE;
    if (!emit_token &&
        (pBuildPagingBuffer->Operation != DXGK_OPERATION_UPDATE_PAGE_TABLE ||
         pBuildPagingBuffer->UpdatePageTable.UpdateMode !=
             DXGK_PAGETABLEUPDATE_CPU_VIRTUAL)) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER, FALSE);
    }
    AgxwPagingLock(adapter);
    paging_lock_held = TRUE;
    if (!AgxwPagingAdapterReady(adapter)) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_DEVICE_NOT_READY, FALSE);
    }
    if (emit_token) {
        BOOLEAN aligned =
            (((ULONG_PTR)pBuildPagingBuffer->pDmaBuffer) &
             (PAGE_SIZE - 1u)) == 0u;

        /* Classify the paging stream by its own context handle (the semantic
         * bit, not an address heuristic).  The UpdateGpuVirtualAddress
         * companion (SystemContext on an ordinary user device) must token
         * EVERY op so its packet submits and the monitored fence advances; a
         * byte-free companion op strands the fence at N forever (the device-
         * open / vkcompute hang).  The adapter-global paging context
         * (SystemContext on the system paging device) keeps the 0.1.161-proven
         * aligned-packet-start rule -- dxgkrnl completes its byte-free packets
         * inline and waits on them synchronously, so forcing them through the
         * scheduler wedged CreateSynchronizationObject (0.1.162).  An unknown
         * handle falls back to the conservative aligned-start rule. */
        pctx = AgxwPagingClassifySystemContextLocked(
            adapter, pBuildPagingBuffer->hSystemContext);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            /* 0.19.18.0 K1: no longer records the handle's low word. */
            (VOID)InterlockedIncrement(&adapter->VaDiagClsCompanionCount);
        } else if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsGlobalCount);
        } else {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsUnknownCount);
        }

        packet_token_required =
            (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) ? TRUE : aligned;

        if (packet_token_required &&
            pBuildPagingBuffer->DmaSize <
                (UINT)sizeof(struct agxw_paging_dma_token)) {
            if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION || aligned) {
                /* Never strand a companion, and keep the aligned-start
                 * retriable path: ask dxgmms2 for a larger buffer. */
                AgxwPagingUnlock(adapter);
                paging_lock_held = FALSE;
                return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            }
            /* Unaligned continuation on a non-companion stream with no room:
             * degrade to byte-free rather than looping on
             * INSUFFICIENT_DMA_BUFFER (the 0.1.162 spin). */
            packet_token_required = FALSE;
        }
    }

    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        /* Rulings 2 and 3: waited for, bounded, never refused for a busy
         * owner or the display's hold (AgxwApertureRequestLocked). */
        status = AgxwApertureRequestLocked(
            adapter, pBuildPagingBuffer, &paging_lock_held);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE: {
        BOOLEAN skipped_walked_wait =
            AgxwUpdatePageTableCanSkipWalkedWaitLocked(
                adapter, &pBuildPagingBuffer->UpdatePageTable);
        if (!skipped_walked_wait) {
            /* Boot 2 (M3, case B): nothing of a walked process's tables changes
             * while its work is in flight. */
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held);
            if (!NT_SUCCESS(status)) {
                AgxwCaptureUpdate(adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
                break;
            }
        }
        status = AgxwUpdatePageTable(
            adapter, &pBuildPagingBuffer->UpdatePageTable);
        if (status == STATUS_DEVICE_BUSY &&
            InterlockedCompareExchange(
                &adapter->PagingFailureDetail, 0, 0) ==
                AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE) {
            /* The exact fallback leaf is retained by GPU work.  UPDATE has
             * published nothing, and BuildPagingBuffer is PASSIVE, so wait
             * outside DeviceLock for completion's ownership gate.  Reacquire
             * the lock and rebuild the entire transaction from the original
             * callback arguments; generation/source validation is repeated
             * by AgxwUpdatePageTable before anything can commit. Boot 2 (M1):
             * the bound runs from here. */
            const ULONGLONG writer_since = KeQueryInterruptTime();

            AgxwPagingUnlock(adapter);
            paging_lock_held = FALSE;
            status = AgxwAcquireAllocationShadowSubmission(adapter);
            if (NT_SUCCESS(status)) {
                shadow_gate_acquired = TRUE;
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                if (!AgxwPagingAdapterReady(adapter)) {
                    status = STATUS_DEVICE_NOT_READY;
                } else if (!NT_SUCCESS(status = AgxwPagingWalkedIdleWaitLocked(
                               adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                               (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held))) {
                    /* Boot 2 (M3): the lock was released; the walked check
                     * again, and an off not confirmed stands. */
                } else {
                    skipped_walked_wait = FALSE;
                    status = AgxwUpdatePageTable(
                        adapter,
                        &pBuildPagingBuffer->UpdatePageTable);
                    /* Boot 2 (M1; the independent review's M1): the gate is
                     * free while a read reference holds the binding (it takes
                     * no gate), so the bound is waited out here: the UPDATE is
                     * re-run after each 10 ms wait outside DeviceLock, from its
                     * arguments, until the writer clears or the bound (the
                     * firmware's job timeout, from the first 185) has really
                     * elapsed. The M3 walked check is made again after each
                     * release of the lock. */
                    while (status == STATUS_DEVICE_BUSY &&
                           InterlockedCompareExchange(
                               &adapter->PagingFailureDetail, 0, 0) ==
                               AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE &&
                           KeQueryInterruptTime() - writer_since <
                               (ULONGLONG)AGXW_PAGING_OWNER_WAIT_MS * 10000u) {
                        LARGE_INTEGER interval;

                        interval.QuadPart = -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
                        AgxwPagingUnlock(adapter);
                        paging_lock_held = FALSE;
                        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
                        AgxwPagingLock(adapter);
                        paging_lock_held = TRUE;
                        if (!AgxwPagingAdapterReady(adapter)) {
                            status = STATUS_DEVICE_NOT_READY;
                            break;
                        }
                        status = AgxwPagingWalkedIdleWaitLocked(
                            adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held);
                        if (!NT_SUCCESS(status))
                            break;
                        status = AgxwUpdatePageTable(
                            adapter, &pBuildPagingBuffer->UpdatePageTable);
                    }
                    /* Part 4: GPU work still writes the binding after the
                     * gate's wait: the same holder past the same bound. */
                    if (status == STATUS_DEVICE_BUSY &&
                        InterlockedCompareExchange(
                            &adapter->PagingFailureDetail, 0, 0) ==
                            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE)
                        status = AgxwUpdatePageTablePastBoundLocked(
                            adapter, &pBuildPagingBuffer->UpdatePageTable,
                            status);
                }
            } else if (status == STATUS_IO_TIMEOUT &&
                       AgxwUsesAgx3Backend(adapter)) {
                /* Part 4: the gate held past its bound by GPU work (class
                 * A): the GPU off, then the UPDATE, not a failure. */
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                status = AgxwPagingAdapterReady(adapter)
                             ? AgxwUpdatePageTablePastBoundLocked(
                                   adapter,
                                   &pBuildPagingBuffer->UpdatePageTable,
                                   status)
                             : STATUS_DEVICE_NOT_READY;
            }
        }
        if (!NT_SUCCESS(status) && status != STATUS_DEVICE_BUSY) {
            /* Never-fail client paging: a droppable refusal becomes an
             * invalidation, a process mark and SUCCESS. The shadow-writer
             * retry above (DEVICE_BUSY) is never dropped. */
            if ((!paging_lock_held && !shadow_gate_acquired) || skipped_walked_wait) {
                NTSTATUS walked;

                if (!paging_lock_held) {
                    AgxwPagingLock(adapter);
                    paging_lock_held = TRUE;
                }
                /* Boot 2 (M3): the drop changes entries; ensure walked idle wait
                 * ran if the lock was released or the fast path skipped it. */
                walked = AgxwPagingAdapterReady(adapter)
                             ? AgxwPagingWalkedIdleWaitLocked(
                                   adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                                   (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held)
                             : STATUS_SUCCESS;
                if (!NT_SUCCESS(walked)) {
                    AgxwCaptureUpdate(adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
                    status = walked;
                    break;
                }
            }
            if (paging_lock_held && AgxwPagingAdapterReady(adapter))
                status = AgxwUpdatePageTableDropLocked(
                    adapter, &pBuildPagingBuffer->UpdatePageTable, status);
            /* Part 8 ((c), (d)): what the drop keeps takes the one exit. */
            if (!NT_SUCCESS(status) && paging_lock_held && AgxwPagingAdapterReady(adapter))
                status = AgxwUpdatePageTableNotEstablishedLocked(
                    adapter, &pBuildPagingBuffer->UpdatePageTable, status);
        }
        if (!NT_SUCCESS(status))
            AgxwCaptureUpdate(
                adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
        break;
    }
    case DXGK_OPERATION_FLUSH_TLB:
        status = AgxwFlushTlb(adapter, &pBuildPagingBuffer->FlushTlb);
        break;
    case DXGK_OPERATION_TRANSFER:
        /* Stage 5 / Option A: the CPU performs the move and no DMA bytes are
         * consumed; see AgxwMemoryPagingTransferLocked. DeviceLock is held. */
        status = AgxwMemoryPagingTransferLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_FILL:
        /* Option A: real CPU fill of Local Segment 2 (32-bit pattern, WC +
         * write-buffer flush). DeviceLock is already held. */
        status = AgxwMemoryPagingFillLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    {
        /* 0.1.846 measured this exactly: every virtual paging operation on this
         * hardware arrives on the adapter-global paging context, which is
         * rootless, so a companion device's VmId is never on offer.  Take the
         * process the fill path already proves works, and pass the user VM only
         * when a companion really did carry the request; VmId 0 tells the
         * transfer to resolve through the allocation instead of a UAT root. */
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);
        PAGXW_DEVICE paging_device =
            AgxwPagingDeviceFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL && !AgxwUsesAgx3Backend(adapter)) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            struct agxw_allocation_plan virtual_plan;
            const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *t =
                &pBuildPagingBuffer->TransferVirtual;
            BOOLEAN has_plan =
                AgxwGetAllocationPagingPlan(adapter, t->hAllocation, &virtual_plan);
            BOOLEAN is_local =
                has_plan && virtual_plan.native_local != 0u &&
                (virtual_plan.supported_segment_set & AGXW_LOCAL_SEGMENT_SET) != 0u;
            BOOLEAN use_aperture =
                (AgxwUsesAgx3Backend(adapter) &&
                 (!AgxwG17LocalPoolReady(adapter) || !is_local || paging_process == NULL)) ||
                (!AgxwUsesAgx3Backend(adapter) && has_plan && !is_local);

            /* Part 3 / Option A: aperture allocations (and all 16-resource G17
             * allocations) use the two-phase aperture op; G17 Local Segment 2
             * allocations (when the 1 GiB pool is ready) and G14 AGBP local
             * allocations use the real local-segment VIRTUAL_TRANSFER path. */
            if (!use_aperture) {
                status = AgxwMemoryPagingTransferVirtualLocked(
                    adapter, paging_process,
                    paging_device != NULL ? paging_device->VmId : 0u,
                    &pBuildPagingBuffer->TransferVirtual);
                /* Option A dual-segment (LOCAL | APERTURE) allocations can
                 * spill or evict to Aperture Segment 1; TransferVirtualLocked
                 * validates all pages before copying any byte, so fall back
                 * cleanly to the G17 aperture path when the pages are not in
                 * Local Segment 2. */
                if (AgxwUsesAgx3Backend(adapter) &&
                    (status == STATUS_INVALID_ADDRESS ||
                     status == STATUS_NOT_FOUND ||
                     status == STATUS_INVALID_DEVICE_STATE)) {
                    use_aperture = TRUE;
                }
            }
            if (use_aperture)
                status = t->Flags.Reserved != 0u ||
                                 (UINT)t->TransferDirection > (UINT)DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL
                             ? STATUS_INVALID_PARAMETER
                         : t->SourceVirtualAddress == 0u && t->TransferSizeInBytes != 0u
                             ? STATUS_INVALID_ADDRESS
                             : AgxwVirtualApertureOpLocked(
                                   adapter, paging_process, t->hAllocation,
                                   (UINT)DXGK_OPERATION_VIRTUAL_TRANSFER,
                                   t->AllocationOffsetInBytes, t->TransferSizeInBytes,
                                   t->SourceVirtualAddress, t->DestinationVirtualAddress, 0u);
        }
        break;
    }
    case DXGK_OPERATION_VIRTUAL_FILL:
    {
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL && !AgxwUsesAgx3Backend(adapter)) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            struct agxw_allocation_plan virtual_plan;
            const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *f =
                &pBuildPagingBuffer->FillVirtual;
            BOOLEAN has_plan =
                AgxwGetAllocationPagingPlan(adapter, f->hAllocation, &virtual_plan);
            BOOLEAN is_local =
                has_plan && virtual_plan.native_local != 0u &&
                (virtual_plan.supported_segment_set & AGXW_LOCAL_SEGMENT_SET) != 0u;
            BOOLEAN use_aperture =
                (AgxwUsesAgx3Backend(adapter) &&
                 (!AgxwG17LocalPoolReady(adapter) || !is_local || paging_process == NULL)) ||
                (!AgxwUsesAgx3Backend(adapter) && has_plan && !is_local);

            /* Part 3 / Option A: aperture allocations use the aperture op; G17
             * Local Segment 2 allocations use the real local VIRTUAL_FILL. */
            if (!use_aperture) {
                status = AgxwMemoryPagingFillVirtualLocked(
                    adapter, paging_process,
                    &pBuildPagingBuffer->FillVirtual);
                /* Option A dual-segment (LOCAL | APERTURE) allocations can
                 * spill or evict to Aperture Segment 1 (Boot 198 0x10e/0xb
                 * STATUS_INVALID_ADDRESS on Op 9). FillVirtualLocked validates
                 * all pages before writing any byte, so fall back cleanly to
                 * the G17 aperture path when the pages live in Aperture. */
                if (AgxwUsesAgx3Backend(adapter) &&
                    (status == STATUS_INVALID_ADDRESS ||
                     status == STATUS_NOT_FOUND ||
                     status == STATUS_INVALID_DEVICE_STATE)) {
                    use_aperture = TRUE;
                }
            }
            if (use_aperture)
                status = AgxwVirtualApertureOpLocked(
                    adapter, paging_process, f->hAllocation,
                    (UINT)DXGK_OPERATION_VIRTUAL_FILL, f->AllocationOffsetInBytes,
                    f->FillSizeInBytes, 0u, f->DestinationVirtualAddress,
                    f->FillPattern);
        }
        break;
    }
    case DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES: {
        HANDLE copy_system_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);
        HANDLE copy_owner = NULL;
        BOOLEAN copy_has_work = FALSE;
        BOOLEAN single_owner =
            AgxwCopyPageTableSingleOwnerLocked(
                adapter, copy_system_process,
                &pBuildPagingBuffer->CopyPageTableEntries,
                &copy_owner, &copy_has_work);

        if (single_owner && !copy_has_work) {
            status = STATUS_SUCCESS;
        } else if (single_owner && copy_owner != NULL) {
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, copy_owner, FALSE,
                (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, &paging_lock_held);
            if (NT_SUCCESS(status)) {
                /* Re-verify destination owner if the wait released DeviceLock. */
                HANDLE verify_owner = NULL;
                BOOLEAN verify_has_work = FALSE;
                if (!AgxwCopyPageTableSingleOwnerLocked(
                        adapter, copy_system_process,
                        &pBuildPagingBuffer->CopyPageTableEntries,
                        &verify_owner, &verify_has_work) ||
                    (verify_has_work && verify_owner != copy_owner)) {
                    status = AgxwPagingWalkedIdleWaitLocked(
                        adapter, NULL, TRUE,
                        (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES,
                        &paging_lock_held);
                }
            }
        } else {
            /* Boot 2 (M3, case B): fallback to AnyProcess when destination
             * owners span multiple processes or cannot be resolved upfront. */
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, NULL, TRUE,
                (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, &paging_lock_held);
        }
        if (!NT_SUCCESS(status))
            break;
        /* Part 4: defensively (AgxwCopyPageTableEntriesLocked). */
        status = AgxwCopyPageTableEntriesLocked(
            adapter, copy_system_process,
            &pBuildPagingBuffer->CopyPageTableEntries);
        break;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
        /* Option A: validate local/aperture discard target, drop dirty state,
         * and issue memory barrier. Safe for NULL hAllocation. */
        status = AgxwMemoryPagingDiscardContentLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        /* Nothing is cached outside the allocation's own pages, so there is
         * no driver state to drop or update.  Reporting success is truthful
         * here and lets VidMm proceed with eviction; refusing would strand the
         * allocation resident forever, which is the state Stage 5 exists to
         * end. */
        status = STATUS_SUCCESS;
        break;
    default:
        /* Anything still unimplemented is refused rather than reported as a
         * move that did not happen. */
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    /* Boot 2 (L2): a kept UPDATE failure's process, latched while DeviceLock
     * still makes the process list readable. */
    if (!NT_SUCCESS(status) && paging_lock_held &&
        pBuildPagingBuffer->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE) {
        AgxwPagingLatchProcessLocked(adapter, pBuildPagingBuffer->UpdatePageTable.hProcess);
        process_latched = TRUE;
    }
    if (paging_lock_held) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
    }
    if (shadow_gate_acquired) {
        AgxwReleaseAllocationShadowSubmission(adapter);
        shadow_gate_acquired = FALSE;
    }
    AgxwPagingPersistEvidence(adapter);
    if (!NT_SUCCESS(status)) {
        return AgxwPagingFailClosed(adapter, pBuildPagingBuffer, status, process_latched);
    }

    /* The first token can already be scheduler-visible while dxgmms2 keeps
     * issuing byte-free CPU operations for this VA transaction.  Extend the
     * retained terminal to a quiet interval after this successful operation;
     * no hardware, allocation, or fallible paging work is introduced here. */
    AgxwCompletionNotePagingActivity(adapter);

    /* VA-interlock triage census (successful operations only).  The zero
     * page anchor at 1ull<<32 is the FIRST bind of every Honeykrisp device
     * open, so an UPDATE_PAGE_TABLE covering it proves dxgkrnl executed the
     * deferred UpdateGpuVirtualAddress ops; its absence proves the op was
     * parked upstream.  Token-vs-byte-free counts expose the "zero emitted
     * bytes lets dxgmms2 skip SubmitCommand and strand the monitored
     * fence" hazard documented above. */
    (VOID)InterlockedExchange(
        &adapter->VaDiagLastDmaSize, (LONG)pBuildPagingBuffer->DmaSize);
    if (pBuildPagingBuffer->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE) {
        uint64_t first_va = (uint64_t)
            pBuildPagingBuffer->UpdatePageTable.FirstPteVirtualAddress;

        UINT upt_flags = *(const UINT *)
            (const void *)&pBuildPagingBuffer->UpdatePageTable.Flags;
        LONG upt_info =
            ((LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel << 24) |
            ((LONG)pBuildPagingBuffer->UpdatePageTable.UpdateMode << 16) |
            (pBuildPagingBuffer->UpdatePageTable.hAllocation != NULL
                 ? 0x100 : 0) |
            (pBuildPagingBuffer->UpdatePageTable.hProcess != NULL ? 0x1 : 0);

        (VOID)InterlockedIncrement(&adapter->VaDiagUptCount);
        /* Capture the distinguisher fields split by the token decision.  The
         * companion's stranded op lands in the byte-free slot; the residency
         * op that must stay byte-free lands there too -- comparing their VA /
         * flags / level / mode / alloc / process reveals a robust rule to
         * replace the fragile alignment heuristic. */
        if (emit_token && packet_token_required) {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptInfo, upt_info);
        } else {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptInfo, upt_info);
        }
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        if (first_va >= AGXW_HONEYKRISP_ZERO_PAGE_BASE &&
            first_va < AGXW_HONEYKRISP_ZERO_PAGE_BASE +
                       AGXW_HONEYKRISP_ZERO_PAGE_SPAN) {
            (VOID)InterlockedIncrement(&adapter->VaDiagUptZeroPageCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagUptZeroPageLevel,
                (LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel);
            (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        }
    } else if (pBuildPagingBuffer->Operation == DXGK_OPERATION_FLUSH_TLB) {
        (VOID)InterlockedIncrement(&adapter->VaDiagFlushTlbCount);
    }

    if (!emit_token || !packet_token_required) {
        (VOID)InterlockedIncrement(&adapter->VaDiagByteFreeCount);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            /* Should stay at ~0 once the rule holds: a byte-free companion op
             * strands its monitored fence. */
            (VOID)InterlockedIncrement(&adapter->VaDiagCompanionBfCount);
        }
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        return STATUS_SUCCESS;
    }
    if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
        (VOID)InterlockedIncrement(&adapter->VaDiagCompanionTokCount);
    }

    /* The operation itself is complete in the CPU aliases. Emit one durable
     * no-op token solely to force the paging SubmitCommand boundary; that
     * DDI reports DMA_COMPLETED and lets dxgkrnl advance the monitored
     * UpdateGpuVirtualAddress fence. The cursor is advanced by eight bytes so
     * dxgmms2 accounts the emitted bytes. Token emission is per PACKET, not
     * per operation: aligned packet starts and each packet on a tracked
     * (UpdateGpuVirtualAddress companion) buffer get exactly one token, so no
     * interlock bind slips through byte-free, while all other operations stay
     * byte-free and keep VidMm's immediate CPU completion. */
    token.magic = AGXW_PAGING_DMA_TOKEN_MAGIC;
    token.version = AGXW_PAGING_DMA_TOKEN_VERSION;
    token.operation = (uint16_t)pBuildPagingBuffer->Operation;
    RtlCopyMemory(pBuildPagingBuffer->pDmaBuffer, &token, sizeof(token));
    pBuildPagingBuffer->pDmaBuffer =
        (UCHAR *)pBuildPagingBuffer->pDmaBuffer + sizeof(token);
    (VOID)InterlockedIncrement(&adapter->VaDiagTokenCount);
    AgxwVaDiagFlushIfDirty(
        adapter, AGXW_DIAG_PERSIST_SUCCESS);
    /* DmaSize is the input capacity, not an output cursor.  The WDDM paging
     * ABI records consumption solely by advancing pDmaBuffer; Microsoft's
     * render-only and compute-only samples both preserve DmaSize.  Mutating
     * both fields corrupts dxgmms2's packet accounting on a reused paging
     * buffer. */
    return STATUS_SUCCESS;
}
