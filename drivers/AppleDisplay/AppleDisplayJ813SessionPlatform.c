/* SPDX-License-Identifier: MIT */
#include "AppleDisplayJ813SessionPlatform.h"
#include "AppleDisplayJ813SessionCore.h"
#include "AppleDisplayJ813ScanoutCore.h"
#include "../AppleDart/AppleDartT8110HandoffMmioCore.h"

/*
 * Numbers in comments ("item N") refer to tests/J813-GATE-FAILURE-MODEL.md.
 */

#define J813S_TAG 'S31J'
#define J813S_PAGE 0x4000u
/* Spin pump: one stall per empty poll. 100000 polls of >= 10 us bound each
 * RTKit wait to about a second; dcpep waits also have wall-clock deadlines
 * (item 8). */
#define J813S_STALL_US 10u
#define J813S_POLL_LIMIT 100000u
#define J813S_UNIX_EPOCH_100NS 116444736000000000LL

typedef struct _J813S_ALLOCATION {
    PVOID RawVa;
    SIZE_T PageCount;
    uint64_t PhysicalPages[ANYSIZE_ARRAY];
} J813S_ALLOCATION, *PJ813S_ALLOCATION;

typedef struct _J813S_DART_WINDOW {
    PUCHAR Base;
    ULONG Length;
} J813S_DART_WINDOW, *PJ813S_DART_WINDOW;

typedef struct _J813S_CONTEXT {
    const struct asi_dcp_board_config *Board;
    PUCHAR Asc;      /* read only (item 7) */
    PUCHAR Mailbox;
    J813S_DART_WINDOW DcpDart;
    J813S_DART_WINDOW Disp0Dart;
    struct ntasi_dart_t8110_handoff_mmio_io DcpDartIo;
    struct ntasi_dart_t8110_handoff_mmio_io Disp0DartIo;
    PUCHAR Roots[ASI_J813_STREAM_COUNT];
    PPHYSICAL_MEMORY_RANGE Ram;
    uint64_t HighestPhysical;
    struct asi_j813_gate *Gate;
} J813S_CONTEXT, *PJ813S_CONTEXT;

/* ---- Registers ---- */

static uint32_t J813sCpuRead32(void *Opaque, uint32_t Offset)
{
    PJ813S_CONTEXT C = Opaque;

    if ((Offset & 3u) != 0 || Offset > J813S_PAGE - sizeof(ULONG))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(C->Asc + Offset));
}

static uint32_t J813sMailboxRead32(void *Opaque, uint32_t Offset)
{
    PJ813S_CONTEXT C = Opaque;

    if ((Offset & 3u) != 0 || Offset > J813S_PAGE - sizeof(ULONG))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(C->Mailbox + Offset));
}

static uint64_t J813sMailboxRead64(void *Opaque, uint32_t Offset)
{
    PJ813S_CONTEXT C = Opaque;

    if ((Offset & 7u) != 0 || Offset > J813S_PAGE - sizeof(ULONG64))
        return 0;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + Offset));
}

static void J813sMailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PJ813S_CONTEXT C = Opaque;

    if ((Offset & 7u) != 0 || Offset > J813S_PAGE - sizeof(ULONG64))
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + Offset), Value);
}

static void J813sBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static int J813sDartRead32(void *Context, uint32_t Offset, uint32_t *Value)
{
    PJ813S_DART_WINDOW W = Context;

    if (W == NULL || Value == NULL || (Offset & 3u) != 0 ||
        Offset > W->Length - sizeof(ULONG))
        return -1;
    *Value = READ_REGISTER_ULONG((volatile ULONG *)(W->Base + Offset));
    return 0;
}

static int J813sDartWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    PJ813S_DART_WINDOW W = Context;

    if (W == NULL || (Offset & 3u) != 0 || Offset > W->Length - sizeof(ULONG))
        return -1;
    WRITE_REGISTER_ULONG((volatile ULONG *)(W->Base + Offset), Value);
    return 0;
}

/* Range build, ruling 6: each TLB_CMD poll of the range form waits 1 us
 * first, so J813S_RANGE_POLLS bounds it by time as Linux does
 * (read_poll_timeout_atomic, 1 us steps, 2000 us). */
#define J813S_RANGE_POLLS 2000u
static int J813sDartReadStalled(void *Context, uint32_t Offset,
                                uint32_t *Value)
{
    KeStallExecutionProcessor(1);
    return J813sDartRead32(Context, Offset, Value);
}

static int J813sDartBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
    return 0;
}

/* ---- Memory (item 5): contiguous, 16-KiB aligned, non-cached ---- */

static PVOID J813sContiguous(PJ813S_CONTEXT C, SIZE_T Size,
                             uint64_t *AlignedPhysical, SIZE_T *Offset)
{
    PHYSICAL_ADDRESS Lowest, Highest, Boundary, Physical;
    PVOID Raw;
    SIZE_T Skip;

    Lowest.QuadPart = 0;
    Highest.QuadPart = (LONGLONG)C->HighestPhysical;
    Boundary.QuadPart = 0;
    Raw = MmAllocateContiguousMemorySpecifyCache(Size + J813S_PAGE - 1u,
                                                 Lowest, Highest, Boundary,
                                                 MmNonCached);
    if (Raw == NULL)
        return NULL;
    Physical = MmGetPhysicalAddress(Raw);
    Skip = (SIZE_T)((J813S_PAGE - ((uint64_t)Physical.QuadPart &
                                   (J813S_PAGE - 1u))) &
                    (J813S_PAGE - 1u));
    if (Physical.QuadPart <= 0 ||
        (uint64_t)Physical.QuadPart + Skip + Size - 1u > C->HighestPhysical) {
        MmFreeContiguousMemory(Raw);
        return NULL;
    }
    *AlignedPhysical = (uint64_t)Physical.QuadPart + Skip;
    *Offset = Skip;
    return Raw;
}

static int J813sAllocatePages(void *Opaque, size_t Size,
                              struct asi_j813_pages *Pages)
{
    PJ813S_CONTEXT C = Opaque;
    PJ813S_ALLOCATION A;
    SIZE_T Count, CookieSize, Offset = 0, Index;
    uint64_t Physical = 0;
    PVOID Raw;

    if (Pages == NULL || Size == 0 || (Size & (J813S_PAGE - 1u)) != 0)
        return -1;
    Count = Size / J813S_PAGE;
    CookieSize = FIELD_OFFSET(J813S_ALLOCATION, PhysicalPages) +
                 Count * sizeof(uint64_t);
    A = ExAllocatePool2(POOL_FLAG_NON_PAGED, CookieSize, J813S_TAG);
    if (A == NULL)
        return -1;
    Raw = J813sContiguous(C, Size, &Physical, &Offset);
    if (Raw == NULL) {
        ExFreePoolWithTag(A, J813S_TAG);
        return -1;
    }
    A->RawVa = Raw;
    A->PageCount = Count;
    for (Index = 0; Index < Count; Index++)
        A->PhysicalPages[Index] = Physical + (uint64_t)Index * J813S_PAGE;
    Pages->cpu_address = (uint8_t *)Raw + Offset;
    Pages->size = Size;
    Pages->physical_pages = A->PhysicalPages;
    Pages->page_count = Count;
    Pages->cookie = A;
    RtlZeroMemory(Pages->cpu_address, Size);
    C->Gate->allocations++;
    C->Gate->allocated_bytes += Size;
    return 0;
}

/* The core calls this only for memory the DCP never saw or released. */
static void J813sReleasePages(void *Opaque, struct asi_j813_pages *Pages)
{
    PJ813S_CONTEXT C = Opaque;
    PJ813S_ALLOCATION A;

    if (Pages == NULL || Pages->cookie == NULL)
        return;
    A = Pages->cookie;
    MmFreeContiguousMemory(A->RawVa);
    ExFreePoolWithTag(A, J813S_TAG);
    C->Gate->allocations--;
    C->Gate->allocated_bytes -= Pages->size;
}

static int J813sAllocateTable(void *Opaque, uint64_t **CpuAddress,
                              uint64_t *PhysicalAddress)
{
    PJ813S_CONTEXT C = Opaque;
    SIZE_T Offset = 0;
    uint64_t Physical = 0;
    PVOID Raw;

    if (CpuAddress == NULL || PhysicalAddress == NULL)
        return -1;
    /* One 16-KiB-aligned page carved from a slightly larger allocation. */
    Raw = J813sContiguous(C, J813S_PAGE, &Physical, &Offset);
    if (Raw == NULL)
        return -1;
    RtlZeroMemory((PUCHAR)Raw + Offset, J813S_PAGE);
    *CpuAddress = (uint64_t *)((PUCHAR)Raw + Offset);
    *PhysicalAddress = Physical;
    C->Gate->tables++;
    return 0;
}

static void J813sReleaseTable(void *Opaque, uint64_t *CpuAddress,
                              uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(CpuAddress);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    /* Called only for a table the DART never saw. It is kept anyway: the
     * aligned address does not give back the raw allocation, and leaking
     * one page in a one-shot gate is harmless. */
}

/* Item 6: DCP sid on the DCP DART, scanout and PIODMA sids on disp0's. */
static int J813sInvalidate(void *Opaque, uint32_t Sid)
{
    PJ813S_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    const struct ntasi_dart_t8110_handoff_mmio_io *Io;
    uint32_t Reads = 0;
    unsigned Stream;
    int Status;

    if (Sid == Board->sid_dcp) {
        Io = &C->DcpDartIo;
        Stream = ASI_J813_STREAM_DCP;
    } else if (Sid == Board->sid_piodma) {
        Io = &C->Disp0DartIo;
        Stream = ASI_J813_STREAM_PIODMA;
    } else if (Sid == Board->sid_scanout) {
        Io = &C->Disp0DartIo;
        Stream = ASI_J813_STREAM_SCANOUT;
    } else {
        return -1;
    }
    {
        /* Ruling E: every poll bounded by time, 1 us steps (Linux). */
        struct ntasi_dart_t8110_handoff_mmio_io Timed = *Io;

        Timed.read32 = J813sDartReadStalled;
        Status = ntasi_dart_t8110_handoff_invalidate(
            &Timed, Sid, J813S_RANGE_POLLS, &Reads);
    }
    C->Gate->streams[Stream].invalidations++;
    if (Status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        C->Gate->streams[Stream].invalidate_failures++;
        return Status == NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT
                   ? ASI_J813_INVALIDATE_TIMEOUT
                   : -1;
    }
    return 0;
}

/* Range build, R1/R5/R8: the scanout stream's range form on disp0's DART,
 * only on a v2.2+ DART (both J813 DARTs are v2.4); never a whole-stream
 * fallback. */
static int J813sInvalidateRange(void *Opaque, uint32_t Sid, uint64_t First,
                                uint64_t Last)
{
    PJ813S_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    struct asi_j813_gate_stream *G = &C->Gate->streams[ASI_J813_STREAM_SCANOUT];
    uint32_t Params3 = 0, Reads = 0;
    int Status;

    if (Sid != Board->sid_scanout || !Board->require_range_inv ||
        J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_PARAMS3, &Params3) != 0 ||
        (Params3 & 0xffffu) < 0x0202u)
        return -1;
    {
        struct ntasi_dart_t8110_handoff_mmio_io Io = C->Disp0DartIo;

        Io.read32 = J813sDartReadStalled;
        Status = ntasi_dart_t8110_handoff_invalidate_range(
            &Io, Sid, First, Last, J813S_RANGE_POLLS, &Reads);
    }
    G->invalidations++;
    if (Status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        G->invalidate_failures++;
        return Status == NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT
                   ? ASI_J813_INVALIDATE_TIMEOUT
                   : -1;
    }
    return 0;
}

/* Range build, D1/D2: read-only fault state through the session's own
 * windows (nothing is written; the bitmap and BLOCK_ERROR clear on write).
 * On < v2.2 DARTs (e.g. T6031, 0x4000 MMIO window), reads legacy ERROR and
 * ERROR_ADDR_LO/HI within 0x4000 without touching +0x4000/+0x8000. */
static int J813sDartErrors(void *Opaque, struct asi_j813_dart_snapshot *Snap)
{
    PJ813S_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    uint32_t Disp0Params3 = 0, DcpParams3 = 0;

    if (J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_PARAMS3, &Disp0Params3) != 0 ||
        J813sDartRead32(&C->DcpDart, ASI_J813_DART_PARAMS3, &DcpParams3) != 0)
        return ASI_J813_ERR_MAP;

    if ((Disp0Params3 & 0xffffu) >= 0x0202u &&
        C->Disp0Dart.Length >= 0x9000u) {
        const uint32_t S0 = ASI_J813_DART_ERR_SID(Board->sid_scanout);
        const uint32_t S16 = ASI_J813_DART_ERR_SID(Board->sid_piodma);

        if (J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_EXCEPTION,
                            &Snap->disp0_bitmap) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_BLOCK_ERROR,
                            &Snap->disp0_block) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_J813_DART_ERR_SID_STATUS,
                            &Snap->sid0_status) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_J813_DART_ERR_SID_ADDR_LO,
                            &Snap->sid0_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_J813_DART_ERR_SID_ADDR_HI,
                            &Snap->sid0_hi) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_J813_DART_ERR_SID_STATUS,
                            &Snap->sid16_status) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_J813_DART_ERR_SID_ADDR_LO,
                            &Snap->sid16_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_J813_DART_ERR_SID_ADDR_HI,
                            &Snap->sid16_hi) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_DIAG_LOCK,
                            &Snap->disp0_diag) != 0)
            return ASI_J813_ERR_MAP;
    } else {
        if (J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_ERROR,
                            &Snap->disp0_block) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_ERROR_ADDR_LO,
                            &Snap->sid0_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_J813_DART_ERROR_ADDR_HI,
                            &Snap->sid0_hi) != 0)
            return ASI_J813_ERR_MAP;
        Snap->disp0_bitmap =
            Snap->disp0_block != 0 ? (UINT32_C(1) << Board->sid_scanout) : 0u;
    }

    if ((DcpParams3 & 0xffffu) >= 0x0202u &&
        C->DcpDart.Length >= 0x9000u) {
        const uint32_t S23 = ASI_J813_DART_ERR_SID(Board->sid_dcp);

        if (J813sDartRead32(&C->DcpDart, ASI_J813_DART_EXCEPTION,
                            &Snap->dcp_bitmap) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_J813_DART_BLOCK_ERROR,
                            &Snap->dcp_block) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_J813_DART_ERR_SID_STATUS,
                            &Snap->sid23_status) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_J813_DART_ERR_SID_ADDR_LO,
                            &Snap->sid23_lo) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_J813_DART_ERR_SID_ADDR_HI,
                            &Snap->sid23_hi) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_J813_DART_DIAG_LOCK,
                            &Snap->dcp_diag) != 0)
            return ASI_J813_ERR_MAP;
    } else {
        if (J813sDartRead32(&C->DcpDart, ASI_J813_DART_ERROR,
                            &Snap->dcp_block) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_J813_DART_ERROR_ADDR_LO,
                            &Snap->sid23_lo) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_J813_DART_ERROR_ADDR_HI,
                            &Snap->sid23_hi) != 0)
            return ASI_J813_ERR_MAP;
        Snap->dcp_bitmap =
            Snap->dcp_block != 0 ? (UINT32_C(1) << Board->sid_dcp) : 0u;
    }
    return 0;
}

/* ---- Time, properties, crash ---- */

static int J813sPump(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(J813S_STALL_US);
    return 0;
}

static uint64_t J813sNowUs(void *Opaque)
{
    ULONG64 Qpc;

    UNREFERENCED_PARAMETER(Opaque);
    return (uint64_t)KeQueryInterruptTimePrecise(&Qpc) / 10u;
}

/* D209: Unix epoch milliseconds (item 14). */
static uint64_t J813sWallClockMs(void *Opaque)
{
    LARGE_INTEGER Now;

    UNREFERENCED_PARAMETER(Opaque);
    KeQuerySystemTime(&Now);
    if (Now.QuadPart < J813S_UNIX_EPOCH_100NS)
        return 0;
    return (uint64_t)(Now.QuadPart - J813S_UNIX_EPOCH_100NS) / 10000u;
}

static int J813sPropAlloc(void *Opaque, size_t Size, void **Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer == NULL || Size == 0)
        return -1;
    *Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, J813S_TAG);
    return *Buffer != NULL ? 0 : -1;
}

static void J813sPropFree(void *Opaque, void *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer != NULL)
        ExFreePoolWithTag(Buffer, J813S_TAG);
}

static VOID J813sCrashPending(PJ813S_CONTEXT C);

static void J813sCrashed(void *Opaque,
                         const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    /* Item 75: the owner's service thread copies the crashlog (PASSIVE,
     * outside the owner lock); this may run under that lock. */
    J813sCrashPending(Opaque);
    /* A firmware-placed crashlog has no CPU mapping (cpu_address NULL). */
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplay: J813 DCP crashed (crashlog iova %llx)\n",
               Crashlog != NULL ? (unsigned long long)Crashlog->device_address
                                : 0ull);
}

/* Unshifted hardware continuous counter scaled to DCP firmware 27.x's 24 MHz
 * timebase (Linux dcp_swap_time()). On T6031 (M3 Max) CNTFRQ_EL0 is 1 GHz and
 * CNTVCT_EL0 is shifted by stolen time, so read CNTPCT_EL0 and scale to 24 MHz
 * without 64-bit overflow. */
static uint64_t J813sNowTicks24Mhz(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
#if defined(_M_ARM64)
    {
        uint64_t Ticks =
            (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 1));
        uint64_t Freq =
            (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));

        if (Freq != 0u && Freq != UINT64_C(24000000)) {
            return (Ticks / Freq) * UINT64_C(24000000) +
                   ((Ticks % Freq) * UINT64_C(24000000)) / Freq;
        }
        return Ticks;
    }
#else
    return 0u;
#endif
}

static const struct asi_j813_session_ops J813sOps = {
    .cpu_read32 = J813sCpuRead32,
    .mailbox_read32 = J813sMailboxRead32,
    .mailbox_read64 = J813sMailboxRead64,
    .mailbox_write64 = J813sMailboxWrite64,
    .dma_read_barrier = J813sBarrier,
    .dma_write_barrier = J813sBarrier,
    .allocate_pages = J813sAllocatePages,
    .release_pages = J813sReleasePages,
    .allocate_table = J813sAllocateTable,
    .release_table = J813sReleaseTable,
    .publish_barrier = J813sBarrier,
    .invalidate = J813sInvalidate,
    .invalidate_range = J813sInvalidateRange,
    .dart_errors = J813sDartErrors,
    .pump = J813sPump,
    .now_us = J813sNowUs,
    .wall_clock_ms = J813sWallClockMs,
    .prop_alloc = J813sPropAlloc,
    .prop_free = J813sPropFree,
    .crashed = J813sCrashed,
    .now_ticks_24mhz = J813sNowTicks24Mhz,
};

/* ---- Mappings ---- */

/* Device memory, never executable: read-only for the ASC page (item 7),
 * read-write for the mailbox, both DARTs and the inherited roots. */
static PUCHAR J813sMap(uint64_t Physical, SIZE_T Length, BOOLEAN Writable)
{
    PHYSICAL_ADDRESS Pa;

    Pa.QuadPart = (LONGLONG)Physical;
    if (Writable)
        return MmMapIoSpaceEx(Pa, Length, PAGE_READWRITE | PAGE_NOCACHE);
    return MmMapIoSpaceEx(Pa, Length, PAGE_READONLY | PAGE_NOCACHE);
}

static BOOLEAN J813sInOsRam(PJ813S_CONTEXT C, uint64_t Physical,
                            uint64_t Length)
{
    PPHYSICAL_MEMORY_RANGE Range;

    if (C->Ram == NULL)
        return TRUE;
    for (Range = C->Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (Physical < End && Physical + Length > Start)
            return TRUE;
    }
    return FALSE;
}

static VOID J813sUnmapAll(PJ813S_CONTEXT C)
{
    unsigned i;

    /* CPU mappings only; the hardware keeps using the physical tables. */
    for (i = 0; i < ASI_J813_STREAM_COUNT; i++) {
        if (C->Roots[i] != NULL)
            MmUnmapIoSpace(C->Roots[i], J813S_PAGE);
    }
    if (C->Asc != NULL)
        MmUnmapIoSpace(C->Asc, J813S_PAGE);
    if (C->Mailbox != NULL)
        MmUnmapIoSpace(C->Mailbox, J813S_PAGE);
    if (C->DcpDart.Base != NULL)
        MmUnmapIoSpace(C->DcpDart.Base, C->DcpDart.Length);
    if (C->Disp0Dart.Base != NULL)
        MmUnmapIoSpace(C->Disp0Dart.Base, C->Disp0Dart.Length);
    if (C->Ram != NULL)
        ExFreePool(C->Ram);
}

/* Items 3, 4: attach each stream again, compare with the probe, refuse a
 * root in OS RAM, then map the root read-write. */
static int J813sAttachStreams(PJ813S_CONTEXT C,
                              const uint64_t ProbeRoot[ASI_J813_STREAM_COUNT])
{
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    const uint32_t Sid[ASI_J813_STREAM_COUNT] = {
        Board->sid_dcp, Board->sid_piodma, Board->sid_scanout};
    unsigned i;

    C->HighestPhysical = UINT64_MAX >> 1;
    for (i = 0; i < ASI_J813_STREAM_COUNT; i++) {
        struct asi_j813_gate_stream *G = &C->Gate->streams[i];
        struct ntasi_dart_t8110_handoff_snapshot Snap;
        const struct ntasi_dart_t8110_handoff_mmio_io *Io =
            i == ASI_J813_STREAM_DCP ? &C->DcpDartIo : &C->Disp0DartIo;

        RtlZeroMemory(&Snap, sizeof(Snap));
        G->attach_status = ntasi_dart_t8110_handoff_attach(&Snap, Io, Sid[i]);
        G->tcr = Snap.tcr;
        G->ttbr = Snap.ttbr;
        G->pa_width = Snap.pa_width;
        G->root_physical = Snap.root_physical;
        if (G->attach_status != NTASI_DART_T8110_HANDOFF_MMIO_OK ||
            Snap.valid == 0)
            return ASI_J813_GATE_ERR_ATTACH;
        if (Snap.root_physical != ProbeRoot[i])
            return ASI_J813_GATE_ERR_ROOT_MOVED;
        if (J813sInOsRam(C, Snap.root_physical, J813S_PAGE))
            return ASI_J813_GATE_ERR_OS_RAM;
        /* Memory must be reachable through every stream it may enter. */
        if (Snap.pa_width < 63u &&
            (UINT64_C(1) << Snap.pa_width) - 1u < C->HighestPhysical)
            C->HighestPhysical = (UINT64_C(1) << Snap.pa_width) - 1u;
        C->Roots[i] = J813sMap(Snap.root_physical, J813S_PAGE, TRUE);
        if (C->Roots[i] == NULL)
            return ASI_J813_GATE_ERR_MAP;
    }
    return ASI_J813_GATE_OK;
}

/* Flush: every event write flushes the key; only the service thread's
 * period-only write does not (0.20.3.0 U3: ZwFlushKey flushes the whole hive,
 * and the D590 service thread waited on it every ten seconds). */
static NTSTATUS J813sWriteRecord(PDEVICE_OBJECT Pdo, PCWSTR ValueName,
                                 const UCHAR *Record, ULONG Size,
                                 BOOLEAN Flush)
{
    UNICODE_STRING Name;
    HANDLE Key = NULL;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE,
                                     KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status))
        return Status;
    RtlInitUnicodeString(&Name, ValueName);
    Status = ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Record, Size);
    if (NT_SUCCESS(Status) && Flush)
        Status = ZwFlushKey(Key);
    ZwClose(Key);
    return Status;
}

/* ---- One run: everything a gate or the owner holds ---- */

typedef struct _J813S_RUN {
    J813S_CONTEXT C;            /* the session ops' opaque: must not move */
    struct asi_j813_gate *Gate;
    struct asi_j813_session *Session;
    UCHAR *Record;
    PDEVICE_OBJECT Pdo;
    ULONG Arm;
    int Platform;
    BOOLEAN SessionUsed;
    uint64_t StartUs;
    /* Gate 6 owner (items 26-36). */
    struct asi_j813_owner Owner;
    UCHAR OwnerRecord[ASI_J813_OWNER_RECORD_SIZE];
    KMUTEX Lock;
    KMUTEX CallbackLock; /* never held by the session while waiting for DCP */
    struct asi_j813_external External;
    volatile LONG ExternalOwned;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK ExternalCallback;
    PVOID ExternalCallbackContext;
    KEVENT StopEvent;
    KEVENT ServiceWakeEvent;
    PEX_TIMER ServiceTimer;
    volatile LONG PendingSwap;
    uint64_t LastVBlankUs;
    WORK_QUEUE_ITEM RecordWorkItem;
    volatile LONG RecordWorkBusy;
    KEVENT RecordWorkDoneEvent;
    UCHAR *RecordWriteBuf;
    UCHAR OwnerWriteBuf[ASI_J813_OWNER_RECORD_SIZE];
    SIZE_T RecordWriteSize;
    BOOLEAN RecordWriteFlush;
    PKTHREAD Thread;
    volatile LONG Dirty;
    uint64_t LastServiceUs;
    BOOLEAN Stopped;            /* under Lock: no more session calls */
    BOOLEAN Quiescing;          /* close mutation, retain service/Unmap */
    /* Item 75: this start's probe (the sid-23 runs), and the crash. */
    struct asi_j813_probe_result *Probe;
    volatile LONG CrashPending;
    BOOLEAN CrashlogWritten;
    /* Items 88-95: the last syslog lines and ep 0x20 records, built under
     * the lock at the crash (inside the run: no allocation then). */
    UCHAR CrashTail[ASI_J813_CRASHLOG_TAIL_SIZE];
    UCHAR BurstRecord[ASI_J813_OWNER_RECORD_SIZE]; /* item 6, B7 */
} J813S_RUN, *PJ813S_RUN;

static VOID J813sCrashPending(PJ813S_CONTEXT C)
{
    PJ813S_RUN Run = CONTAINING_RECORD(C, J813S_RUN, C);

    InterlockedExchange(&Run->CrashPending, 1);
    InterlockedExchange(&Run->Dirty, 1);
}

/* ---- Items 74, 75: the DCP crashlog, read-only ---- */

#define J813S_CRASHLOG_RECORD_MAX \
    (ASI_J813_CRASHLOG_HEADER + ASI_J813_CRASHLOG_MAX + \
     ASI_J813_CRASHLOG_TAIL_SIZE)

static BOOLEAN J813sRamOverlaps(PPHYSICAL_MEMORY_RANGE Ram, uint64_t Physical,
                                uint64_t Length)
{
    PPHYSICAL_MEMORY_RANGE Range;

    for (Range = Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (Physical < End && Physical + Length > Start)
            return TRUE;
    }
    return FALSE;
}

/* Item 86: the DART registers read below all lie under +0x9000 (the sid-23
 * record ends at +0x85d0); both windows are longer (0xc000, 0x20000). */
#define J813S_DART_ERROR_MAP 0x9000u

static ULONG J813sRead(PUCHAR Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

/* Item 86, PASSIVE_LEVEL: the display DARTs' error state. Each DART's first
 * 0x9000 bytes are mapped read-only non-cached on their own (the probe's and
 * the session's views may be gone), read with aligned 32-bit loads, and
 * unmapped. PARAMS3 picks the layout: v2.2 and later latch faults in the
 * exception bitmap and per-sid records, older ones in ERROR/ERROR_ADDR.
 * Nothing is written: the bitmap, ERROR and BLOCK_ERROR are cleared by
 * writes. */
static VOID J813sReadDartErrors(
    const struct asi_dcp_board_config *Board,
    struct asi_j813_crashlog_dart Dart[ASI_J813_CRASHLOG_DARTS])
{
    const uint64_t Base[ASI_J813_CRASHLOG_DARTS] = {
        Board->windows[ASI_J813_DISP0_DART].start,
        Board->windows[ASI_J813_DCP_DART].start};
    const uint64_t Len[ASI_J813_CRASHLOG_DARTS] = {
        Board->windows[ASI_J813_DISP0_DART].length,
        Board->windows[ASI_J813_DCP_DART].length};
    const uint32_t Sids[ASI_J813_CRASHLOG_DARTS]
                       [ASI_J813_CRASHLOG_DART_SIDS] = {
        {Board->sid_scanout, Board->sid_piodma},
        {Board->sid_dcp, ASI_J813_DART_NO_SID}};
    unsigned i, j;

    for (i = 0; i < ASI_J813_CRASHLOG_DARTS; i++) {
        PHYSICAL_ADDRESS Pa;
        PUCHAR Regs;
        SIZE_T MapLen;
        uint32_t Version;

        RtlZeroMemory(&Dart[i], sizeof(Dart[i]));
        for (j = 0; j < ASI_J813_CRASHLOG_DART_SIDS; j++)
            Dart[i].sid[j].sid = ASI_J813_DART_NO_SID;
        MapLen = Len[i] < J813S_DART_ERROR_MAP ? (SIZE_T)Len[i]
                                               : J813S_DART_ERROR_MAP;
        Pa.QuadPart = (LONGLONG)Base[i];
        Regs = MmMapIoSpaceEx(Pa, MapLen, PAGE_READONLY | PAGE_NOCACHE);
        if (Regs == NULL) {
            Dart[i].status = ASI_J813_ERR_MAP;
            continue;
        }
        Dart[i].params3 = J813sRead(Regs, ASI_J813_DART_PARAMS3);
        Version = Dart[i].params3 & 0xffffu;
        Dart[i].error = J813sRead(Regs, ASI_J813_DART_ERROR);
        Dart[i].error_mask = J813sRead(Regs, ASI_J813_DART_ERROR_MASK);
        Dart[i].streams = J813sRead(Regs, ASI_J813_DART_ERROR_STREAMS);
        if (Version >= 0x0202u && MapLen >= J813S_DART_ERROR_MAP) {
            Dart[i].exceptions = J813sRead(Regs, ASI_J813_DART_EXCEPTION);
            if (Version >= 0x0203u)
                Dart[i].block_error =
                    J813sRead(Regs, ASI_J813_DART_BLOCK_ERROR);
            for (j = 0; j < ASI_J813_CRASHLOG_DART_SIDS; j++) {
                ULONG Record;

                if (Sids[i][j] == ASI_J813_DART_NO_SID)
                    continue;
                Record = ASI_J813_DART_ERR_SID(Sids[i][j]);
                Dart[i].sid[j].sid = Sids[i][j];
                Dart[i].sid[j].status =
                    J813sRead(Regs, Record + ASI_J813_DART_ERR_SID_STATUS);
                Dart[i].sid[j].addr_lo =
                    J813sRead(Regs, Record + ASI_J813_DART_ERR_SID_ADDR_LO);
                Dart[i].sid[j].addr_hi =
                    J813sRead(Regs, Record + ASI_J813_DART_ERR_SID_ADDR_HI);
            }
        } else {
            Dart[i].addr_lo = J813sRead(Regs, ASI_J813_DART_ERROR_ADDR_LO);
            Dart[i].addr_hi = J813sRead(Regs, ASI_J813_DART_ERROR_ADDR_HI);
        }
        MmUnmapIoSpace(Regs, MapLen);
        Dart[i].status = ASI_J813_OK;
    }
}

/* PASSIVE_LEVEL. Reads the display DARTs' error registers (item 86),
 * locates the range in Probe's DCP sid runs, re-checks it against OS RAM,
 * maps it read-only non-cached, copies it with aligned 32-bit loads (Device
 * memory), reads it a second time and counts the words that changed (item
 * 84), unmaps, and writes the record (also when nothing could be read: the
 * status says why). Tail: the owner's syslog/ring tail (items 88-95), or
 * NULL (a dump has no session). */
static NTSTATUS J813sCaptureCrashlog(PDEVICE_OBJECT Pdo,
                                     const struct asi_dcp_board_config *Board,
                                     const struct asi_j813_probe_result *Probe,
                                     uint64_t Iova, uint64_t Size,
                                     uint32_t Source, uint32_t CrashMs,
                                     const UCHAR *Tail)
{
    struct asi_j813_crashlog_where Where;
    struct asi_j813_crashlog_extra Extra;
    PPHYSICAL_MEMORY_RANGE Ram;
    PHYSICAL_ADDRESS Pa;
    PUCHAR Map = NULL;
    UCHAR *Data, *Record;
    uint32_t Read = 0;
    SIZE_T Bytes, RecordSize;
    NTSTATUS Status;
    int Located;

    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Pdo == NULL || Probe == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, ASI_J813_CRASHLOG_MAX,
                           J813S_TAG);
    Record = ExAllocatePool2(POOL_FLAG_NON_PAGED, J813S_CRASHLOG_RECORD_MAX,
                             J813S_TAG);
    if (Data == NULL || Record == NULL) {
        if (Data != NULL)
            ExFreePoolWithTag(Data, J813S_TAG);
        if (Record != NULL)
            ExFreePoolWithTag(Record, J813S_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(&Extra, sizeof(Extra));
    J813sReadDartErrors(Board, Extra.dart);
    Extra.tail = Tail;
    Extra.tail_size = Tail != NULL ? ASI_J813_CRASHLOG_TAIL_SIZE : 0u;
    Located = asi_j813_crashlog_locate_ex(Board, Probe, Iova, Size, &Where);
    if (Located == ASI_J813_OK) {
        Ram = MmGetPhysicalMemoryRanges();
        if (Ram == NULL) {
            Located = ASI_J813_ERR_MEMORY;
        } else {
            if (J813sRamOverlaps(Ram, Where.physical, Where.size))
                Located = ASI_J813_ERR_TABLE_IN_OS_RAM;
            ExFreePool(Ram);
        }
    }
    if (Located == ASI_J813_OK) {
        if (Where.physical > (uint64_t)MAXLONGLONG) {
            Located = ASI_J813_ERR_ARGUMENT;
        } else {
            SIZE_T MapBytes = (SIZE_T)Where.size;

            Pa.QuadPart = (LONGLONG)Where.physical;
            Map = MmMapIoSpaceEx(Pa, MapBytes, PAGE_READONLY | PAGE_NOCACHE);
            if (Map == NULL)
                Located = ASI_J813_ERR_MAP;
        }
    }
    if (Map != NULL) {
        for (Bytes = 0; Bytes < (SIZE_T)Where.size; Bytes += sizeof(ULONG)) {
            ULONG Value = READ_REGISTER_ULONG((volatile ULONG *)(Map + Bytes));

            RtlCopyMemory(Data + Bytes, &Value, sizeof(Value));
        }
        /* Item 84: a second full pass; Data keeps the first. */
        for (Bytes = 0; Bytes < (SIZE_T)Where.size; Bytes += sizeof(ULONG)) {
            ULONG Value = READ_REGISTER_ULONG((volatile ULONG *)(Map + Bytes));
            ULONG First;

            RtlCopyMemory(&First, Data + Bytes, sizeof(First));
            if (Value != First) {
                if (Extra.mismatches == 0)
                    Extra.first_mismatch = (uint32_t)Bytes;
                Extra.mismatches++;
            }
        }
        Extra.compared = (uint32_t)Where.size;
        MmUnmapIoSpace(Map, (SIZE_T)Where.size);
        Read = (uint32_t)Where.size;
    }
    RecordSize = asi_j813_crashlog_record(Located, Source, &Where, CrashMs,
                                          Data, Read, &Extra, Record,
                                          J813S_CRASHLOG_RECORD_MAX);
    Status = RecordSize != 0
                 ? J813sWriteRecord(Pdo, L"AppleDisplayJ813CrashlogV1", Record,
                                    (ULONG)RecordSize, TRUE)
                 : STATUS_BUFFER_TOO_SMALL;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 crashlog source=%u iova %llx locate=%d "
               "read=%u changed=%u layout=%u dart %d/%x %d/%x record=%x\n",
               Source, (unsigned long long)Iova, Located, Read,
               Extra.mismatches, RecordSize != 0 ? Record[0x70] : 0u,
               Extra.dart[0].status, Extra.dart[0].exceptions,
               Extra.dart[1].status, Extra.dart[1].exceptions, Status);
    ExFreePoolWithTag(Data, J813S_TAG);
    ExFreePoolWithTag(Record, J813S_TAG);
    return Status;
}

NTSTATUS AppleDisplayJ813CrashlogDumpEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board,
    _In_ const struct asi_j813_probe_result *Probe)
{
    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    return J813sCaptureCrashlog(PhysicalDeviceObject, Board, Probe,
                                Board->crashlog_iova, Board->crashlog_size,
                                ASI_J813_CRASHLOG_SOURCE_DUMP, 0, NULL);
}

NTSTATUS AppleDisplayJ813CrashlogDump(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_j813_probe_result *Probe)
{
    return AppleDisplayJ813CrashlogDumpEx(PhysicalDeviceObject,
                                          &asi_dcp_board_j813, Probe);
}

/* Item 75, owner only: once per run, after the crash notice. */
static VOID J813sCaptureAfterCrash(struct _J813S_RUN *Run);

static PJ813S_RUN J813sOwner; /* the one AURA8180 owner of this boot */
#if APPLE_DISPLAY_J813_BURST
static BOOLEAN J813sBurstArmed; /* J813DcpBurstEnable consumed at this start */
#endif

static VOID J813sClose(PJ813S_RUN Run)
{
    J813sUnmapAll(&Run->C);
    /* Item 9: page allocations and DART tables handed to the DCP stay
     * allocated for the boot. The session bookkeeping is not DMA memory. */
    if (Run->ServiceTimer != NULL) {
        (VOID)ExDeleteTimer(Run->ServiceTimer, TRUE, TRUE, NULL);
        Run->ServiceTimer = NULL;
    }
    if (Run->Session != NULL)
        ExFreePoolWithTag(Run->Session, J813S_TAG);
    if (Run->RecordWriteBuf != NULL)
        ExFreePoolWithTag(Run->RecordWriteBuf, J813S_TAG);
    if (Run->Record != NULL)
        ExFreePoolWithTag(Run->Record, J813S_TAG);
    if (Run->Gate != NULL)
        ExFreePoolWithTag(Run->Gate, J813S_TAG);
    if (Run->Probe != NULL)
        ExFreePoolWithTag(Run->Probe, J813S_TAG);
    ExFreePoolWithTag(Run, J813S_TAG);
}

/* Probe check, mappings, attach, session init and start. NULL only when
 * the run's own pool cannot be allocated; otherwise Run->Platform and
 * Gate->start_status say how far it got. */
static PJ813S_RUN J813sOpen(PDEVICE_OBJECT Pdo,
                            const struct asi_dcp_board_config *Board,
                            ULONG Arm,
                            const struct asi_j813_probe_result *Probe)
{
    struct asi_j813_session_config Config;
    uint64_t ProbeRoot[ASI_J813_STREAM_COUNT] = {0};
    PJ813S_RUN Run;
    PJ813S_CONTEXT C;
    struct asi_j813_gate *Gate;
    int Platform;

    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    Run = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run), J813S_TAG);
    if (Run == NULL)
        return NULL;
    Run->Gate = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run->Gate),
                                J813S_TAG);
    Run->Record = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                  ASI_J813_GATE_RECORD_MAX, J813S_TAG);
    Run->RecordWriteBuf = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                          ASI_J813_GATE_RECORD_MAX, J813S_TAG);
    if (Run->Gate == NULL || Run->Record == NULL) {
        J813sClose(Run);
        return NULL;
    }
    Run->Pdo = Pdo;
    Run->Arm = Arm;
    Run->StartUs = J813sNowUs(NULL);
    /* Item 75: kept for a crashlog capture later; none means no capture. */
    Run->Probe = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run->Probe),
                                 J813S_TAG);
    if (Run->Probe != NULL)
        RtlCopyMemory(Run->Probe, Probe, sizeof(*Run->Probe));
    C = &Run->C;
    C->Board = Board;
    Gate = Run->Gate;
    C->Gate = Gate;
    Gate->arm = Arm;
    Gate->probe_status = Probe->status;
    Gate->probe_cpu_control = Probe->asc_cpu_control;
    Gate->probe_i2a_control = Probe->mbox_i2a_control;
    Gate->probe_a2i_control = Probe->mbox_a2i_control;

    /* Item 2: this boot's probe must be clean before any write. */
    Platform = asi_j813_gate_check_probe_ex(Board, Probe, ProbeRoot);
    if (Platform == ASI_J813_GATE_OK) {
        C->Ram = MmGetPhysicalMemoryRanges();
        C->Asc = J813sMap(
            Board->windows[ASI_J813_DISP_3].start + Board->asc_offset,
            J813S_PAGE, FALSE);
        C->Mailbox = J813sMap(
            Board->windows[ASI_J813_DISP_3].start + Board->mailbox_offset,
            J813S_PAGE, TRUE);
        C->DcpDart.Length = (ULONG)Board->windows[ASI_J813_DCP_DART].length;
        C->DcpDart.Base = J813sMap(Board->windows[ASI_J813_DCP_DART].start,
                                   C->DcpDart.Length, TRUE);
        C->Disp0Dart.Length = (ULONG)Board->windows[ASI_J813_DISP0_DART].length;
        C->Disp0Dart.Base = J813sMap(Board->windows[ASI_J813_DISP0_DART].start,
                                     C->Disp0Dart.Length, TRUE);
        C->DcpDartIo.context = &C->DcpDart;
        C->DcpDartIo.read32 = J813sDartRead32;
        C->DcpDartIo.write32 = J813sDartWrite32;
        C->DcpDartIo.barrier = J813sDartBarrier;
        C->Disp0DartIo = C->DcpDartIo;
        C->Disp0DartIo.context = &C->Disp0Dart;
        if (C->Ram == NULL || C->Asc == NULL || C->Mailbox == NULL ||
            C->DcpDart.Base == NULL || C->Disp0Dart.Base == NULL)
            Platform = ASI_J813_GATE_ERR_MAP;
    }
    if (Platform == ASI_J813_GATE_OK)
        Platform = J813sAttachStreams(C, ProbeRoot);
    if (Platform == ASI_J813_GATE_OK) {
        Run->Session = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                       sizeof(*Run->Session), J813S_TAG);
        if (Run->Session == NULL)
            Platform = ASI_J813_GATE_ERR_MEMORY;
    }
    if (Platform == ASI_J813_GATE_OK) {
        unsigned i;

        RtlZeroMemory(&Config, sizeof(Config));
        Config.board = Board;
        for (i = 0; i < ASI_J813_STREAM_COUNT; i++)
            Config.roots[i] = (uint64_t *)C->Roots[i];
        RtlCopyMemory(Config.regs, asi_j813_dcp_registers,
                      sizeof(Config.regs));
        for (i = 0; i < Board->d411_reg_count &&
                    i < ASI_DCP_H17G_REGISTER_WINDOWS;
             i++) {
            Config.regs[i].base = Board->d411_regs[i].start;
            Config.regs[i].length = Board->d411_regs[i].length;
        }
        Config.clock_hz = (Board->clock_count > 0 && Board->clocks_hz[0] != 0)
                              ? Board->clocks_hz[0]
                              : 24000000u;
        Config.dfb_region_size =
            (Probe->fb_status == ASI_J813_OK && Probe->fb_length != 0)
                ? Probe->fb_length
                : (uint64_t)Board->panel_stride * Board->panel_height;
        Config.poll_limit = J813S_POLL_LIMIT;
        Config.last_step = Arm == ASI_J813_GATE_ARM_B ? ASI_J813_STEP_POWER : 0;
        if (asi_j813_session_init(Run->Session, &J813sOps, C, &Config) !=
            ASI_J813_SESSION_OK)
            Platform = ASI_J813_GATE_ERR_INIT;
    }
    Gate->platform_status = Platform;
    Run->Platform = Platform;
    if (Platform == ASI_J813_GATE_OK) {
        Run->SessionUsed = TRUE;
        Gate->start_status = asi_j813_session_start(Run->Session);
        if (Board->board_id == ASI_DCP_BOARD_J516C && Run->Pdo != NULL) {
            HANDLE RegKey = NULL;
            if (NT_SUCCESS(IoOpenDeviceRegistryKey(
                    Run->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE,
                    &RegKey)) &&
                RegKey != NULL) {
                static const PCWSTR Names[7] = {
                    L"J516cTimingModesSeen",  L"J516cTimingComplete",
                    L"J516cActiveRefreshHz",  L"J516cModeSwitchStatus",
                    L"J516cModeSwitchRet",    L"J516cTimingModeId",
                    L"J516cColorModeId"
                };
                ULONG Vals[7] = {
                    Run->Session->client.timings.modes_seen,
                    Run->Session->client.timings.complete,
                    Run->Session->active_refresh_hz,
                    (ULONG)Run->Session->client.mode_switch_status,
                    Run->Session->client.mode_switch_ret,
                    Run->Session->client.active_timing_mode_id,
                    Run->Session->client.active_color_mode_id
                };
                for (ULONG vi = 0; vi < 7u; vi++) {
                    UNICODE_STRING VName;
                    RtlInitUnicodeString(&VName, Names[vi]);
                    (VOID)ZwSetValueKey(RegKey, &VName, 0, REG_DWORD,
                                        &Vals[vi], sizeof(Vals[vi]));
                }
                (VOID)ZwClose(RegKey);
            }
        }
    }
    return Run;
}

/* iBoot's scanout: this boot's probe gives the run shared by streams 0 and
 * 23, the DCP its size; the core refuses a surface that does not fit. */
static VOID J813sScanout(const struct asi_j813_probe_result *Probe,
                         const struct asi_j813_session *Session,
                         struct asi_j813_scanout *Scanout)
{
    RtlZeroMemory(Scanout, sizeof(*Scanout));
    if (Probe->fb_status != ASI_J813_OK)
        return;
    Scanout->iova = Probe->fb_iova;
    Scanout->length = Probe->fb_length;
    Scanout->width = Session->client.dfb_width;
    Scanout->height = Session->client.dfb_height;
    Scanout->stride = (Scanout->width * 4u + 63u) & ~63u;
}

/* Gates 6-8 keep an owner; gates 7 and 8 attach Windows' framebuffer. */
#define J813S_OWNER_ARM(a) \
    ((a) == ASI_J813_GATE_ARM_G || (a) == ASI_J813_GATE_ARM_H || \
     (a) == ASI_J813_GATE_ARM_I)
#define J813S_SURFACE_ARM(a) \
    ((a) == ASI_J813_GATE_ARM_H || (a) == ASI_J813_GATE_ARM_I)

/* Serialize the records into the run's buffers. Caller holds the lock if
 * the service thread runs. Returns the gate record size (0 = failed). */
static SIZE_T J813sSerialize(PJ813S_RUN Run)
{
    if (Run->SessionUsed)
        asi_j813_gate_snapshot_syslog(Run->Gate, Run->Session);
    Run->Gate->gate_us = J813sNowUs(NULL) - Run->StartUs;
    if (J813S_OWNER_ARM(Run->Arm))
        (VOID)asi_j813_owner_record(&Run->Owner, Run->Gate,
                                    Run->SessionUsed ? Run->Session : NULL,
                                    Run->OwnerRecord,
                                    sizeof(Run->OwnerRecord));
    return asi_j813_gate_record(Run->Gate,
                                Run->SessionUsed ? Run->Session : NULL,
                                Run->Record, ASI_J813_GATE_RECORD_MAX);
}

/* PASSIVE_LEVEL only (item 29). */
static NTSTATUS J813sWriteRecords(PJ813S_RUN Run, SIZE_T Size, BOOLEAN Flush)
{
    NTSTATUS Status;

    Status = Size != 0 ? J813sWriteRecord(Run->Pdo,
                                          L"AppleDisplayJ813SessionV1",
                                          Run->Record, (ULONG)Size, Flush)
                       : STATUS_BUFFER_TOO_SMALL;
    if (J813S_OWNER_ARM(Run->Arm))
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayJ813OwnerV1",
                               Run->OwnerRecord, sizeof(Run->OwnerRecord),
                               Flush);
    return Status;
}

/* ---- The one-shot gates (5b, 5c, 5d) ---- */

NTSTATUS AppleDisplayJ813SessionGateRunEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe)
{
    PJ813S_RUN Run;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Probe == NULL ||
        (Arm != ASI_J813_GATE_ARM_B && Arm != ASI_J813_GATE_ARM_C &&
         Arm != ASI_J813_GATE_ARM_D))
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* item 11 */
    Run = J813sOpen(PhysicalDeviceObject, Board, Arm, Probe);
    if (Run == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Run->SessionUsed) {
        if (Arm == ASI_J813_GATE_ARM_D &&
            Run->Gate->start_status == ASI_J813_SESSION_OK) {
            struct asi_j813_scanout Scanout;

            J813sScanout(Probe, Run->Session, &Scanout);
            (VOID)asi_j813_gate_screen_sleep(Run->Session, Run->Gate,
                                             &Scanout);
        } else if (Run->Session->serviceable) {
            /* Watch the mailbox for 2 s: echoes, callbacks, AFK reports. */
            (VOID)asi_j813_gate_observe(Run->Session, Run->Gate,
                                        ASI_J813_GATE_WATCH_US);
        }
    }
    Status = J813sWriteRecords(Run, J813sSerialize(Run), TRUE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 DCP gate %08x platform=%d start=%d "
               "step=%u status=%d record=%x\n",
               Arm, Run->Platform, Run->Gate->start_status,
               Run->SessionUsed ? Run->Session->step : 0u,
               Run->SessionUsed ? Run->Session->status : 0, Status);
    J813sClose(Run);
    /* Item 13: always fail; BasicDisplay keeps the panel. */
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS AppleDisplayJ813SessionGateRun(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe)
{
    return AppleDisplayJ813SessionGateRunEx(PhysicalDeviceObject,
                                            &asi_dcp_board_j813, Arm, Probe);
}

/* ---- Gate 6: the panel owner ---- */

#define J813S_SERVICE_PERIOD_US UINT64_C(8000)  /* 8 ms idle (active swaps wake immediately via ServiceWakeEvent) */
#define J813S_SERVICE_ACTIVE_APPROACH_US UINT64_C(1000)
#define J813S_SERVICE_ACTIVE_WINDOW_US UINT64_C(250)
#define J813S_VBLANK_WINDOW_START_US UINT64_C(12500)
#define J813S_SERVICE_PERIOD_100NS (-80000LL)   /* 8 ms fallback */
#define J813S_RECORD_PERIOD_US UINT64_C(10000000)

static VOID J813sServiceTimerCallback(PEX_TIMER Timer, PVOID Context)
{
    PJ813S_RUN Run = Context;

    UNREFERENCED_PARAMETER(Timer);
    if (Run != NULL)
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
}

static VOID J813sLock(PJ813S_RUN Run)
{
    (VOID)KeWaitForSingleObject(&Run->Lock, Executive, KernelMode, FALSE,
                                NULL);
}

static VOID J813sUnlock(PJ813S_RUN Run)
{
    (VOID)KeReleaseMutex(&Run->Lock, FALSE);
}

static VOID J813sDeliver(PJ813S_RUN Run)
{
    struct apple_display_present_completion Event;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback = NULL;
    PVOID Context = NULL;
    /* This mutex serializes delivery and synchronous unregister. The
     * interface forbids callback reentry, so it is never held by an RPC. */
    (VOID)KeWaitForSingleObject(&Run->CallbackLock, Executive, KernelMode,
                                FALSE, NULL);
    J813sLock(Run);
    if (asi_j813_external_event(&Run->External, &Event) && !Run->Stopped) {
        Callback = Run->ExternalCallback;
        Context = Run->ExternalCallbackContext;
    }
    InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
    J813sUnlock(Run);
    if (Callback != NULL) Callback(Context, &Event);
    (VOID)KeReleaseMutex(&Run->CallbackLock, FALSE);
}

static uint32_t J813sClampUs(uint64_t Us)
{
    return Us > MAXULONG ? MAXULONG : (uint32_t)Us;
}

static VOID J813sRecordWriteWorker(PVOID Context)
{
    PJ813S_RUN Run = Context;
    uint64_t Wrote = J813sNowUs(NULL);
    SIZE_T Size = Run->RecordWriteSize;
    BOOLEAN Flush = Run->RecordWriteFlush;

    if (Size != 0 && Run->RecordWriteBuf != NULL)
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayJ813SessionV1",
                               Run->RecordWriteBuf, (ULONG)Size, Flush);
    if (J813S_OWNER_ARM(Run->Arm))
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayJ813OwnerV1",
                               Run->OwnerWriteBuf,
                               sizeof(Run->OwnerWriteBuf), Flush);
    Wrote = J813sNowUs(NULL) - Wrote;
    J813sLock(Run);
    Run->Owner.record_writes++;
    Run->Owner.record_write_total_us += Wrote;
    if (Wrote > Run->Owner.max_record_write_us)
        Run->Owner.max_record_write_us = J813sClampUs(Wrote);
    J813sUnlock(Run);
    (VOID)InterlockedExchange(&Run->RecordWorkBusy, 0);
    (VOID)KeSetEvent(&Run->RecordWorkDoneEvent, IO_NO_INCREMENT, FALSE);
}

static VOID J813sServiceThread(PVOID Context)
{
    PJ813S_RUN Run = Context;
    LARGE_INTEGER Period;
    PVOID WaitObjects[2];
    uint64_t LastRecord = J813sNowUs(NULL);
    uint32_t PriorServiceUs = 0, PriorRecordUs = 0;

    /* Run at LOW_REALTIME_PRIORITY (16) alongside GPU completion so D590
     * swap completions reach DWM before the next 60 Hz VBlank deadline. */
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    WaitObjects[0] = &Run->StopEvent;
    WaitObjects[1] = &Run->ServiceWakeEvent;
    Period.QuadPart = J813S_SERVICE_PERIOD_100NS;
    for (;;) {
        uint64_t Slept = J813sNowUs(NULL), Woke, Wrote;
        uint64_t TargetUs = J813S_SERVICE_PERIOD_US;
        NTSTATUS Wait;
        uint32_t Handled = 0;
        uint32_t FrameDoneBefore;
        uint64_t Now;
        SIZE_T Size = 0;
        BOOLEAN Write, Dirty, QueuedAsync = FALSE;

        if (InterlockedCompareExchange(&Run->PendingSwap, 0, 0) != 0) {
            uint64_t LastVb = Run->LastVBlankUs;
            uint32_t ActiveHz =
                (Run->Session != NULL && Run->Session->active_refresh_hz == 120u)
                    ? 120u
                    : 60u;
            uint64_t VBlankWindowStartUs =
                (ActiveHz == 120u) ? UINT64_C(6250) : J813S_VBLANK_WINDOW_START_US;
            if (LastVb != 0 && Slept >= LastVb &&
                Slept - LastVb < VBlankWindowStartUs) {
                uint64_t UntilWindow =
                    VBlankWindowStartUs - (Slept - LastVb);
                TargetUs = UntilWindow > J813S_SERVICE_ACTIVE_APPROACH_US
                               ? J813S_SERVICE_ACTIVE_APPROACH_US
                               : (UntilWindow > J813S_SERVICE_ACTIVE_WINDOW_US
                                      ? UntilWindow
                                      : J813S_SERVICE_ACTIVE_WINDOW_US);
            } else {
                TargetUs = J813S_SERVICE_ACTIVE_WINDOW_US;
            }
        }

        if (Run->ServiceTimer != NULL) {
            EXT_SET_PARAMETERS TimerParams;

            ExInitializeSetTimerParameters(&TimerParams);
            TimerParams.NoWakeTolerance = 0;
            /* EX_TIMER_HIGH_RESOLUTION with zero wake tolerance honours
             * sub-ms intervals without coalescing or 15.6 ms quantization. */
            (VOID)ExSetTimer(Run->ServiceTimer,
                             -(LONGLONG)TargetUs * 10LL, 0, &TimerParams);
            Wait = KeWaitForMultipleObjects(2, WaitObjects, WaitAny,
                                            Executive, KernelMode, FALSE,
                                            NULL, NULL);
            (VOID)ExCancelTimer(Run->ServiceTimer, NULL);
            if (Wait == STATUS_WAIT_0)
                break;
        } else {
            Wait = KeWaitForSingleObject(&Run->StopEvent, Executive,
                                         KernelMode, FALSE, &Period);
            if (Wait == STATUS_SUCCESS)
                break;
        }
        Woke = J813sNowUs(NULL);
        J813sLock(Run);
        if (Run->Stopped) {
            J813sUnlock(Run);
            break;
        }
        Now = J813sNowUs(NULL);
        /* Item 79: the gap is scheduling lateness (woke after the target
         * period) plus waiting for the owner lock (a swap holding it). */
        if (Woke - Slept > TargetUs &&
            Woke - Slept - TargetUs > Run->Owner.max_sched_late_us)
            Run->Owner.max_sched_late_us =
                J813sClampUs(Woke - Slept - TargetUs);
        if (Now - Woke > Run->Owner.max_lock_wait_us)
            Run->Owner.max_lock_wait_us =
                J813sClampUs(Now - Woke);
        if (Run->LastServiceUs != 0 &&
            Now - Run->LastServiceUs > Run->Owner.max_service_gap_us) {
            Run->Owner.max_service_gap_us = Now - Run->LastServiceUs;
            Run->Owner.gap_at_us = Now - Run->Session->start_us;
            Run->Owner.gap_prior_service_us = PriorServiceUs;
            Run->Owner.gap_prior_record_us = PriorRecordUs;
            Run->Owner.gap_sched_late_us = J813sClampUs(
                Woke - Slept > TargetUs ? Woke - Slept - TargetUs : 0u);
            Run->Owner.gap_lock_wait_us = J813sClampUs(Now - Woke);
        }
        Run->LastServiceUs = Now;
        FrameDoneBefore = Run->Session->frame_done_count;
        Run->Gate->service_status =
            asi_j813_session_service(Run->Session, 64, &Handled);
        Run->Gate->service_rounds++;
        Run->Gate->service_messages += Handled;
        /* Track real hardware D590 VBlank phase only; D300 nits reports arrive
         * ~3 ms after D590 and would shift the tight VBlank approach window
         * past the next D590 deadline. */
        if (Run->Session->frame_done_count != FrameDoneBefore)
            Run->LastVBlankUs = Now;
        (VOID)InterlockedExchange(
            &Run->PendingSwap,
            (Run->External.pending || Run->Owner.flip.in_flight) ? 1 : 0);
        Dirty = InterlockedExchange(&Run->Dirty, 0) != 0;
        Write = Dirty || Now - LastRecord >= J813S_RECORD_PERIOD_US;
        if (Write) {
            Size = J813sSerialize(Run);
            if (!Dirty && Run->RecordWriteBuf != NULL &&
                InterlockedCompareExchange(&Run->RecordWorkBusy, 1, 0) == 0) {
                if (Size != 0)
                    RtlCopyMemory(Run->RecordWriteBuf, Run->Record, Size);
                RtlCopyMemory(Run->OwnerWriteBuf, Run->OwnerRecord,
                              sizeof(Run->OwnerWriteBuf));
                Run->RecordWriteSize = Size;
                Run->RecordWriteFlush = FALSE;
                (VOID)KeClearEvent(&Run->RecordWorkDoneEvent);
                QueuedAsync = TRUE;
                LastRecord = Now;
            }
        }
        PriorServiceUs = J813sClampUs(J813sNowUs(NULL) - Now);
        J813sUnlock(Run);
        J813sDeliver(Run);
        PriorRecordUs = 0;
        if (QueuedAsync) {
            /* Offload periodic registry persistence to DelayedWorkQueue so
             * the realtime D590 service thread never stalls ~20 ms on disk. */
            ExQueueWorkItem(&Run->RecordWorkItem, DelayedWorkQueue);
        } else if (Write && Dirty) {
            /* Rare dirty event (power/brightness/error): flush now. */
            Wrote = J813sNowUs(NULL);
            (VOID)J813sWriteRecords(Run, Size, TRUE);
            LastRecord = Now;
            Wrote = J813sNowUs(NULL) - Wrote;
            PriorRecordUs = J813sClampUs(Wrote);
            J813sLock(Run);
            Run->Owner.record_writes++;
            Run->Owner.record_write_total_us += Wrote;
            if (Wrote > Run->Owner.max_record_write_us)
                Run->Owner.max_record_write_us =
                    J813sClampUs(Wrote);
            J813sUnlock(Run);
        }
        J813sCaptureAfterCrash(Run);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID J813sCaptureAfterCrash(PJ813S_RUN Run)
{
    uint64_t Iova, Size, CrashUs;
    SIZE_T TailSize;

    if (Run->CrashlogWritten || Run->Probe == NULL ||
        InterlockedCompareExchange(&Run->CrashPending, 0, 0) == 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Run->CrashlogWritten = TRUE;
    J813sLock(Run);
    Iova = Run->Session->rtkit.rtkit.crashlog.device_address;
    Size = Run->Session->rtkit.rtkit.crashlog.size;
    CrashUs = Run->Session->crash_us;
    /* Items 88-95: our own buffers, copied while nothing else uses the
     * session. */
    TailSize = asi_j813_crashlog_tail(Run->Session, Run->CrashTail,
                                      sizeof(Run->CrashTail));
    J813sUnlock(Run);
    /* Not under the owner lock: mapping and the registry take time. */
    (VOID)J813sCaptureCrashlog(Run->Pdo, Run->C.Board, Run->Probe, Iova, Size,
                               ASI_J813_CRASHLOG_SOURCE_CRASH,
                               (uint32_t)(CrashUs / 1000u),
                               TailSize != 0 ? Run->CrashTail : NULL);
}

NTSTATUS AppleDisplayJ813OwnerStartEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe)
{
    struct asi_j813_scanout Scanout;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Thread = NULL;
    PJ813S_RUN Run;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Probe == NULL ||
        J813sOwner != NULL ||
        !J813S_OWNER_ARM(Arm))
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* items 11, 36 */
    Run = J813sOpen(PhysicalDeviceObject, Board, Arm, Probe);
    if (Run == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Run->SessionUsed && Run->Gate->start_status == ASI_J813_SESSION_OK) {
        J813sScanout(Probe, Run->Session, &Scanout);
        if (asi_j813_owner_init(&Run->Owner, Run->Session, Run->Gate,
                                &Scanout) == ASI_J813_SESSION_OK)
            Status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(Status)) {
        KeInitializeMutex(&Run->Lock, 0);
        KeInitializeMutex(&Run->CallbackLock, 0);
        asi_j813_external_init(&Run->External);
        KeInitializeEvent(&Run->StopEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&Run->ServiceWakeEvent, SynchronizationEvent, FALSE);
        KeInitializeEvent(&Run->RecordWorkDoneEvent, NotificationEvent, TRUE);
        ExInitializeWorkItem(&Run->RecordWorkItem, J813sRecordWriteWorker, Run);
        Run->ServiceTimer = ExAllocateTimer(J813sServiceTimerCallback, Run,
                                            EX_TIMER_HIGH_RESOLUTION);
        InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL,
                                   NULL);
        Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Attributes,
                                      NULL, NULL, J813sServiceThread, Run);
        if (NT_SUCCESS(Status)) {
            Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, NULL,
                                               KernelMode,
                                               (PVOID *)&Run->Thread, NULL);
            ZwClose(Thread);
            if (!NT_SUCCESS(Status)) {
                /* Without a reference the thread cannot be waited for: tell
                 * it to stop and leave the run allocated, never freed under
                 * a thread that may still read it. */
                KeSetEvent(&Run->StopEvent, IO_NO_INCREMENT, FALSE);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }
    (VOID)J813sWriteRecords(Run, J813sSerialize(Run), TRUE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 panel owner platform=%d start=%d "
               "step=%u status=%x\n",
               Run->Platform, Run->Gate->start_status,
               Run->SessionUsed ? Run->Session->step : 0u, Status);
    if (!NT_SUCCESS(Status)) {
        J813sClose(Run);
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* item 26 */
    }
#if APPLE_DISPLAY_J813_BURST
    Run->Owner.burst_enabled = J813sBurstArmed ? 1u : 0u;
    J813sBurstArmed = FALSE;
#endif
    J813sOwner = Run;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayJ813OwnerStart(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe)
{
    return AppleDisplayJ813OwnerStartEx(PhysicalDeviceObject,
                                        &asi_dcp_board_j813, Arm, Probe);
}

/* ntifs.h only; exported by ntoskrnl. */
NTKERNELAPI BOOLEAN SeTokenIsAdmin(_In_ PACCESS_TOKEN Token);

#if APPLE_DISPLAY_J813_BURST
VOID AppleDisplayJ813SetBurstArmed(_In_ BOOLEAN Armed)
{
    J813sBurstArmed = Armed;
}
#endif

/* B2: the standard kernel check on the caller's own token, as a value the
 * core judges (fail closed). Nothing else about tokens. */
static uint32_t J813sCallerCheck(VOID)
{
    SECURITY_SUBJECT_CONTEXT Subject;
    PACCESS_TOKEN Token;
    uint32_t Caller;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return ASI_J813_CALLER_ERROR;
    SeCaptureSubjectContext(&Subject);
    SeLockSubjectContext(&Subject);
    Token = Subject.ClientToken != NULL ? Subject.ClientToken
                                        : Subject.PrimaryToken;
    /* An impersonation token below SecurityImpersonation (identification,
     * anonymous) is refused, as the kernel's own access check does. */
    if (Token == NULL)
        Caller = ASI_J813_CALLER_NO_TOKEN;
    else if (Subject.ClientToken != NULL &&
             Subject.ImpersonationLevel < SecurityImpersonation)
        Caller = ASI_J813_CALLER_LOW_LEVEL;
    else
        Caller = SeTokenIsAdmin(Token) ? ASI_J813_CALLER_ADMIN
                                       : ASI_J813_CALLER_NOT_ADMIN;
    SeUnlockSubjectContext(&Subject);
    SeReleaseSubjectContext(&Subject);
    return Caller;
}

/* Read-only collection survives the retirement of the burst experiment.
 * The old fixed request format is accepted only for COLLECT; no arm,
 * mailbox service, swap, unmap, or invalidate is reachable here. */
VOID AppleDisplayJ813OwnerCollect(_Inout_updates_bytes_(Size) PUCHAR Io,
                                  _In_ ULONG Size)
{
    PJ813S_RUN Run = J813sOwner;
    LONG Result = ASI_J813_BURST_ERR_INPUT;
    ULONG Sequence = 0;

    if (Io == NULL || Size != ASI_J813_BURST_IO_SIZE)
        return;
    if (*(UNALIGNED ULONG *)(Io + 0) != ASI_J813_BURST_MAGIC ||
        *(UNALIGNED ULONG *)(Io + 4) != ASI_J813_BURST_VERSION ||
        *(UNALIGNED ULONG *)(Io + 8) != 0u ||
        *(UNALIGNED ULONG *)(Io + 12) != ASI_J813_BURST_MODE_COLLECT)
        goto out;
    if (J813sCallerCheck() != ASI_J813_CALLER_ADMIN) {
        Result = ASI_J813_BURST_ERR_ADMIN;
        goto out;
    }
    Result = ASI_J813_BURST_ERR_OFF;
    if (Run == NULL)
        goto out;
    J813sLock(Run);
    if (!Run->Stopped && Run->SessionUsed) {
        asi_j813_session_dart_snapshot(Run->Session,
            &Run->Session->dart_collect, 5u, 0u);
        Sequence = ++Run->Owner.collect_sequence;
        if (Run->Session->dart_collect.status == 0 &&
            asi_j813_owner_record(&Run->Owner, Run->Gate, Run->Session,
                Run->BurstRecord, sizeof(Run->BurstRecord)) != 0 &&
            NT_SUCCESS(J813sWriteRecord(Run->Pdo, L"AppleDisplayJ813OwnerV1",
                Run->BurstRecord, sizeof(Run->BurstRecord), TRUE)))
            Result = 0;
        else
            Result = ASI_J813_BURST_ERR_INPUT;
    }
    J813sUnlock(Run);
out:
    RtlZeroMemory(Io + 0x10, ASI_J813_BURST_IO_SIZE - 0x10);
    *(UNALIGNED LONG *)(Io + 0x10) = Result;
    *(UNALIGNED ULONG *)(Io + 0x20) = Sequence;
}

#if APPLE_DISPLAY_J813_BURST
VOID AppleDisplayJ813OwnerBurst(_Inout_updates_bytes_(Size) PUCHAR Io,
                                _In_ ULONG Size)
{
    PJ813S_RUN Run = J813sOwner;
    uint32_t Caller;

    if (Io == NULL || Size != ASI_J813_BURST_IO_SIZE)
        return;
    Caller = J813sCallerCheck(); /* judged and counted by the core */
    if (Run == NULL) {
        RtlZeroMemory(Io + 0x10, ASI_J813_BURST_IO_SIZE - 0x10);
        *(UNALIGNED LONG *)(Io + 0x10) = ASI_J813_BURST_ERR_OFF;
        return;
    }
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing || !Run->SessionUsed) {
        J813sUnlock(Run);
        RtlZeroMemory(Io + 0x10, ASI_J813_BURST_IO_SIZE - 0x10);
        *(UNALIGNED LONG *)(Io + 0x10) = ASI_J813_BURST_ERR_OFF;
        return;
    }
    (VOID)asi_j813_owner_burst(&Run->Owner, Run->Session, Caller, Io, Size);
    /* B7: the step is in the flushed owner record before the caller sees
     * its result. A private copy: the service thread's buffer may be in a
     * registry write outside the lock. */
    if (asi_j813_owner_record(&Run->Owner, Run->Gate, Run->Session,
                              Run->BurstRecord, sizeof(Run->BurstRecord)) != 0)
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayJ813OwnerV1",
                               Run->BurstRecord, sizeof(Run->BurstRecord),
                               TRUE);
    J813sUnlock(Run);
}
#endif

BOOLEAN AppleDisplayJ813OwnerActive(VOID)
{
    PJ813S_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped;
}

const struct asi_dcp_board_config *AppleDisplayJ813OwnerBoard(VOID)
{
    PJ813S_RUN Run = J813sOwner;

    return (Run != NULL && !Run->Stopped) ? Run->C.Board : NULL;
}

/* IRQL <= APC_LEVEL: AppleDisplay calls this under its fast mutex. */
NTSTATUS AppleDisplayJ813OwnerSetPanelPower(_In_ BOOLEAN On)
{
    PJ813S_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL)
        return STATUS_SUCCESS;
    J813sLock(Run);
    if (Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_BUSY;
    }
    if (Run->Stopped) {
        J813sUnlock(Run);
        return STATUS_SUCCESS;
    }
    if (Run->External.active) {
        Status = asi_j813_external_panel_power(&Run->External, &Run->Owner,
                                               Run->Gate, On ? 1 : 0);
        if (!Run->External.pending)
            (VOID)InterlockedExchange(&Run->PendingSwap, 0);
    } else {
        Status = asi_j813_owner_panel_power(&Run->Owner, Run->Session,
                                            Run->Gate, On ? 1 : 0);
    }
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 panel %s status=%d (ext=%u)\n",
               On ? "on" : "off", Status, Run->External.active ? 1u : 0u);
    /* A failed swap leaves the panel as it was (item 32); dxgkrnl gets
     * success either way, the record has the failure. */
    return STATUS_SUCCESS;
}

BOOLEAN AppleDisplayJ813OwnerPanelOn(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    BOOLEAN On;

    if (Run == NULL || Run->Stopped)
        return FALSE;
    J813sLock(Run);
    On = (!Run->Stopped && Run->Owner.panel_on != 0) ? TRUE : FALSE;
    J813sUnlock(Run);
    return On;
}

VOID AppleDisplayJ813OwnerDeliverPending(VOID)
{
    PJ813S_RUN Run = J813sOwner;

    if (Run == NULL || Run->Stopped || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sDeliver(Run);
}

BOOLEAN AppleDisplayJ813OwnerBrightnessEnabled(VOID)
{
    PJ813S_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped && !Run->Quiescing &&
           J813S_SURFACE_ARM(Run->Arm);
}

ULONG AppleDisplayJ813OwnerGetBrightness(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    ULONG Nits = 0;

    if (Run == NULL || Run->Stopped)
        return 0;
    J813sLock(Run);
    if (!Run->Stopped)
        Nits = Run->Owner.saved_nits;
    J813sUnlock(Run);
    return Nits;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held (gate 7 item 37). */
NTSTATUS AppleDisplayJ813OwnerAttachSurface(_In_ PHYSICAL_ADDRESS Physical,
                                            _In_ ULONG Width,
                                            _In_ ULONG Height,
                                            _In_ ULONG Pitch)
{
    PJ813S_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL || !J813S_SURFACE_ARM(Run->Arm) ||
        Physical.QuadPart <= 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    J813sLock(Run);
    if (Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_BUSY;
    }
    if (Run->Stopped) {
        J813sUnlock(Run);
        return STATUS_SUCCESS;
    }
    Status = asi_j813_owner_attach_surface(&Run->Owner, Run->Session,
                                           Run->Gate,
                                           (uint64_t)Physical.QuadPart, Width,
                                           Height, Pitch);
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 surface %llx %lux%lu/%lu attach=%d\n",
               (unsigned long long)Physical.QuadPart, Width, Height, Pitch,
               Status);
    return Status == ASI_J813_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held (items 61, 69, 70). */
NTSTATUS AppleDisplayJ813OwnerAttachSurfaces(_In_ PHYSICAL_ADDRESS Physical,
                                             _In_ PHYSICAL_ADDRESS BackPhysical,
                                             _In_ ULONG64 BackLength,
                                             _In_ ULONG Width, _In_ ULONG Height,
                                             _In_ ULONG Pitch,
                                             _Out_ BOOLEAN *FlipsEnabled,
                                             _Out_ BOOLEAN *BackMapped)
{
    PJ813S_RUN Run = J813sOwner;
    int Status;

    if (FlipsEnabled == NULL || BackMapped == NULL)
        return STATUS_INVALID_PARAMETER;
    *FlipsEnabled = FALSE;
    *BackMapped = FALSE;
    if (Run == NULL || Run->Arm != ASI_J813_GATE_ARM_I ||
        Physical.QuadPart <= 0 || BackPhysical.QuadPart <= 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    Status = asi_j813_owner_attach_surfaces(
        &Run->Owner, Run->Session, Run->Gate, (uint64_t)Physical.QuadPart,
        (uint64_t)BackPhysical.QuadPart, (uint64_t)BackLength, Width, Height,
        Pitch);
    *FlipsEnabled = Run->Owner.flip.enabled ? TRUE : FALSE;
    *BackMapped = Run->Owner.flip.physical[1] != 0 ? TRUE : FALSE;
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 attach %llx back %llx attach=%d flips=%u "
               "enable=%d\n",
               (unsigned long long)Physical.QuadPart,
               (unsigned long long)BackPhysical.QuadPart, Status,
               (unsigned)*FlipsEnabled, (int)Run->Owner.flip.enable_status);
    return Status == ASI_J813_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* IRQL <= APC_LEVEL: AppleDisplay calls this under its fast mutex. */
NTSTATUS AppleDisplayJ813OwnerSetBrightness(_In_ ULONG Nits)
{
    PJ813S_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL || !J813S_SURFACE_ARM(Run->Arm))
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Run->External.active) {
        Status = asi_j813_external_set_brightness(&Run->External, &Run->Owner,
                                                  Nits);
        if (!Run->External.pending)
            (VOID)InterlockedExchange(&Run->PendingSwap, 0);
    } else {
        Status = asi_j813_owner_set_brightness(&Run->Owner, Run->Session,
                                               Run->Gate, Nits);
    }
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    return Status == ASI_J813_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* ---- Gate 8: flips ---- */

BOOLEAN AppleDisplayJ813OwnerFlipArmed(VOID)
{
    PJ813S_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped && !Run->Quiescing &&
           Run->Arm == ASI_J813_GATE_ARM_I;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held. Returns with the owner lock
 * held on success (items 59, 60: no swap can come between the draw and its
 * flip). */
NTSTATUS AppleDisplayJ813OwnerFlipBegin(_In_opt_ const LONG *Damage,
                                        _Out_ ULONG *Index, _Out_ LONG *Copy,
                                        _Out_ BOOLEAN *CopyValid)
{
    PJ813S_RUN Run = J813sOwner;
    struct asi_j813_rect D, C;
    uint32_t I = 0;
    int Valid = 0;
    int Status;

    if (Index == NULL || Copy == NULL || CopyValid == NULL)
        return STATUS_INVALID_PARAMETER;
    *Index = 0;
    *CopyValid = FALSE;
    if (Run == NULL || Run->Arm != ASI_J813_GATE_ARM_I ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing || !Run->Owner.flip.enabled) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Damage != NULL) {
        D.left = Damage[0];
        D.top = Damage[1];
        D.right = Damage[2];
        D.bottom = Damage[3];
    }
    Status = asi_j813_owner_flip_begin(&Run->Owner, Run->Session,
                                       Damage != NULL ? &D : NULL, &I, &C,
                                       &Valid);
    if (Status != ASI_J813_SESSION_OK) {
        InterlockedExchange(&Run->Dirty, 1);
        J813sUnlock(Run);
        return Status == ASI_J813_SESSION_ERR_BUSY ? STATUS_DEVICE_BUSY
                                                    : STATUS_DEVICE_HARDWARE_ERROR;
    }
    *Index = I;
    Copy[0] = C.left;
    Copy[1] = C.top;
    Copy[2] = C.right;
    Copy[3] = C.bottom;
    *CopyValid = Valid ? TRUE : FALSE;
    return STATUS_SUCCESS; /* owner lock held until FlipCommit */
}

/* Only after a successful FlipBegin, on the same thread. */
VOID AppleDisplayJ813OwnerFlipCommit(_In_ BOOLEAN Drawn)
{
    PJ813S_RUN Run = J813sOwner;
    int Status;

    Status = asi_j813_owner_flip_commit(&Run->Owner, Run->Session,
                                        Drawn ? 1 : 0);
    /* A normal frame must not make the mailbox service thread flush the
     * registry at frame rate. Periodic persistence and explicit COLLECT
     * retain counters; exceptional/fallback paths still request a write.
     * A copy failure returns OK from the core, hence the separate Drawn. */
    if (Status != ASI_J813_SESSION_OK || !Drawn ||
        Run->Owner.flip.draw_front || Run->Owner.flip.degraded)
        InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
}

/* PASSIVE_LEVEL, no display lock held. Existing holders cannot create new
 * work after Quiescing; service, callbacks, Retired and Unmap remain alive.
 * A retry is a poll of one retained restore transaction, not a new present. */
NTSTATUS AppleDisplayJ813OwnerQuiesce(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    int Core;
    ULONG Attempt;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Run == NULL) return STATUS_SUCCESS;
    for (Attempt = 0; Attempt < 2; Attempt++) {
        J813sLock(Run);
        Run->Quiescing = TRUE;
        Core = Run->Stopped
            ? (Run->External.restore_complete ? 0 : ASI_J813_SESSION_ERR_BUSY)
            : asi_j813_external_quiesce(&Run->External, Run->Session,
                                       &Run->Owner);
        InterlockedExchange(&Run->Dirty, 1);
        J813sUnlock(Run);
        /* Callback delivery is outside the owner mutex. Its consumption can
         * release an otherwise empty external lease; check once afterward. */
        J813sDeliver(Run);
        if (Core == 0) return STATUS_SUCCESS;
    }
    return STATUS_DEVICE_BUSY;
}

NTSTATUS AppleDisplayJ813OwnerTryStop(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    int Core;
    NTSTATUS Status = AppleDisplayJ813OwnerQuiesce();
    if (!NT_SUCCESS(Status)) return Status;
    if (Run != NULL) {
        J813sLock(Run);
        Core = asi_j813_external_stop_ready(&Run->External, &Run->Owner);
        J813sUnlock(Run);
        if (Core != 0) return STATUS_DEVICE_BUSY;
    }
    AppleDisplayJ813OwnerStop();
    return STATUS_SUCCESS;
}

/* PASSIVE_LEVEL: forced final shutdown/unload, or successful TryStop.
 * RemoveDevice, Unload (item 27). The DCP stays adopted until reboot, and
 * so does the run: it is marked stopped under the lock and never freed or
 * unmapped, so a power call that raced the stop finds it intact and does
 * nothing. One owner per boot (item 36). */
static volatile LONG J813sHvFbPaused;

static VOID J813sHvFbShadowCtl(ULONG64 Action)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONG64 x0 __asm__("x0") = 0x4155524146424354ULL; /* HV_FB_SHADOW_CTL_MAGIC */
    register ULONG64 x1 __asm__("x1") = Action;
    __asm__ __volatile__("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
    (VOID)x0;
#else
    UNREFERENCED_PARAMETER(Action);
#endif
}

VOID AppleDisplayJ813OwnerStop(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    SIZE_T Size;

    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sLock(Run);
    if (Run->Stopped) {
        J813sUnlock(Run);
        return;
    }
    Run->Stopped = TRUE;
    J813sUnlock(Run);
    if (Run->Thread != NULL) {
        KeSetEvent(&Run->StopEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(Run->Thread, Executive, KernelMode, FALSE,
                                    NULL);
        ObDereferenceObject(Run->Thread);
        Run->Thread = NULL;
    }
    (VOID)KeWaitForSingleObject(&Run->RecordWorkDoneEvent, Executive,
                                KernelMode, FALSE, NULL);
    if (Run->ServiceTimer != NULL) {
        (VOID)ExDeleteTimer(Run->ServiceTimer, TRUE, TRUE, NULL);
        Run->ServiceTimer = NULL;
    }
    J813sLock(Run);
    /* Item 66: the POST framebuffer back on the panel before BasicDisplay
     * draws into it again. */
    if (!Run->External.active)
        (VOID)asi_j813_owner_flip_disable(&Run->Owner, Run->Session);
    if (InterlockedExchange(&J813sHvFbPaused, 0) != 0)
        J813sHvFbShadowCtl(0ULL);
    /* External pages remain retained: Stop is not a scanout barrier. */
    Size = J813sSerialize(Run);
    J813sUnlock(Run);
    (VOID)J813sWriteRecords(Run, Size, TRUE);
    (VOID)AppleDisplayJ813ScanoutRegister(NULL, NULL);
    J813sCaptureAfterCrash(Run);
}

/* J813 v3 backend. The retained Run is the sole mailbox/DART owner. */
BOOLEAN AppleDisplayJ813ScanoutSelected(VOID)
{
    return J813sOwner != NULL;
}
BOOLEAN AppleDisplayJ813ScanoutExclusive(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    return Run != NULL && InterlockedCompareExchange(&Run->ExternalOwned, 0, 0);
}
static NTSTATUS J813sExternalStatus(int Status)
{
    if (Status == 0) return STATUS_SUCCESS;
    if (Status == ASI_J813_SESSION_ERR_ARGUMENT) return STATUS_INVALID_PARAMETER;
    if (Status == ASI_J813_SESSION_ERR_BUSY) return STATUS_DEVICE_BUSY;
    if (Status == ASI_J813_SESSION_ERR_OCCLUDED) return STATUS_GRAPHICS_PRESENT_OCCLUDED;
    return STATUS_DEVICE_NOT_READY;
}
NTSTATUS AppleDisplayJ813ScanoutCaps(struct apple_display_scanout_caps_v3 *Caps)
{
    PJ813S_RUN Run = J813sOwner;
    if (Run == NULL || Caps == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Caps, sizeof(*Caps));
    J813sLock(Run);
    if (Run->Stopped || !Run->Owner.panel_on ||
        !Run->Owner.surface_attached || !Run->Owner.attach.completed ||
        Run->Owner.first_failure_kind != 0 || Run->External.closed ||
        Run->Session->crashed || Run->Session->dart_stopped) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    Caps->version = 3;
    Caps->width = Run->Owner.surface.width;
    Caps->height = Run->Owner.surface.height;
    Caps->stride = Run->Owner.surface.stride;
    Caps->format = APPLE_DISPLAY_FMT_BGRA8888;
    Caps->dart_page_size = J813S_PAGE;
    Caps->supports_surface_switch = 1;
    Caps->completion_source =
        (Run->C.Board != NULL && Run->C.Board->proto == ASI_DCP_PROTO_V27_2)
            ? APPLE_DISPLAY_COMPLETION_V27_D594_POLLED
            : APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED;
    Caps->retirement_model = APPLE_DISPLAY_RETIREMENT_EXACT_SWAP;
    Caps->completion_max_irql = PASSIVE_LEVEL;
    Caps->max_outstanding_presents = 1;
    /* No periodic or timestamp/refresh claim from D590/D594. */
    Caps->dva_window_base =
        Run->C.Board != NULL ? Run->C.Board->arena_base : ASI_J813_ARENA_BASE;
    Caps->dva_window_size = Run->C.Board != NULL ? Run->C.Board->arena_length
                                                 : ASI_J813_ARENA_LENGTH;
    J813sUnlock(Run);
    return STATUS_SUCCESS;
}
NTSTATUS AppleDisplayJ813ScanoutRegister(
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback, PVOID Context)
{
    PJ813S_RUN Run = J813sOwner;
    NTSTATUS Status = STATUS_SUCCESS;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    (VOID)KeWaitForSingleObject(&Run->CallbackLock, Executive, KernelMode,
                                FALSE, NULL);
    J813sLock(Run);
    if (Callback != NULL && (Run->Stopped || Run->Quiescing ||
        (Run->ExternalCallback != NULL &&
         (Callback != Run->ExternalCallback ||
          Context != Run->ExternalCallbackContext)))) {
        Status = STATUS_DEVICE_BUSY;
    } else {
        Run->ExternalCallback = Callback;
        Run->ExternalCallbackContext = Callback != NULL ? Context : NULL;
    }
    J813sUnlock(Run);
    (VOID)KeReleaseMutex(&Run->CallbackLock, FALSE);
    return Status;
}
/* Full containment in OS RAM, not merely an overlapping physical range. */
static BOOLEAN J813sExternalRam(PJ813S_CONTEXT C, uint64_t Pa)
{
    PPHYSICAL_MEMORY_RANGE R;
    if (C->Ram == NULL || Pa == 0 || (Pa & (J813S_PAGE - 1u)) != 0 ||
        Pa > MAXULONGLONG - J813S_PAGE)
        return FALSE;
    for (R = C->Ram; R->BaseAddress.QuadPart || R->NumberOfBytes.QuadPart; R++) {
        uint64_t Base = (uint64_t)R->BaseAddress.QuadPart;
        uint64_t Size = (uint64_t)R->NumberOfBytes.QuadPart;
        if (Pa >= Base && Size >= J813S_PAGE && Pa - Base <= Size - J813S_PAGE)
            return TRUE;
    }
    return FALSE;
}
NTSTATUS AppleDisplayJ813ScanoutMap(const uint64_t *Pages, uint32_t Count,
    uint32_t Width, uint32_t Height, uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *Handle, uint64_t *Dva)
{
    PJ813S_RUN Run = J813sOwner;
    uint64_t *Copy, Token = 0;
    uint32_t I;
    int Core;
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    if (Run == NULL || Handle == NULL || Dva == NULL || Pages == NULL ||
        Count == 0 || Count > NTASI_DART_HANDOFF_TABLE_ENTRIES ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return Status;
    *Handle = NULL; *Dva = 0;
    Copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, Count * sizeof(*Copy), J813S_TAG);
    if (Copy == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    __try { RtlCopyMemory(Copy, Pages, Count * sizeof(*Copy)); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(Copy, J813S_TAG);
        return GetExceptionCode();
    }
    for (I = 0; I < Count; I++)
        if (!J813sExternalRam(&Run->C, Copy[I])) goto Done;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        Core = asi_j813_external_acquire(&Run->External, Run->Session,
                                         &Run->Owner);
        if (Core == 0)
            Core = asi_j813_external_map(&Run->External, Copy, Count, Width,
                Height, Stride, Format, &Token, Dva);
        InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
        *Handle = (APPLE_DISPLAY_SCANOUT_HANDLE)(ULONG_PTR)Token;
        Status = J813sExternalStatus(Core);
    }
    J813sUnlock(Run);
Done:
    ExFreePoolWithTag(Copy, J813S_TAG);
    return Status;
}
NTSTATUS AppleDisplayJ813ScanoutPresent(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *SwapId)
{
    PJ813S_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || SwapId == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *SwapId = 0;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (!Run->Owner.panel_on) {
        /* Child D3 deliberately keeps external mappings intact; return
         * OCCLUDED so the GPU flip worker retires cleanly without waking the
         * panel against Windows' display power policy. */
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
    } else {
        uint32_t FrameDoneBefore =
            Run->Session != NULL ? Run->Session->frame_done_count : 0u;
        Status = J813sExternalStatus(asi_j813_external_present(&Run->External,
            (uint64_t)(ULONG_PTR)Handle, Run->Owner.saved_nits, SwapId));
        if (Run->Session != NULL &&
            Run->Session->frame_done_count != FrameDoneBefore)
            Run->LastVBlankUs = J813sNowUs(NULL);
        if (NT_SUCCESS(Status) && InterlockedCompareExchange(&J813sHvFbPaused, 1, 0) == 0)
            J813sHvFbShadowCtl(1ULL);
    }
    if (Run->External.pending) {
        (VOID)InterlockedExchange(&Run->PendingSwap, 1);
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    }
    J813sUnlock(Run);
    J813sDeliver(Run);
    return Status;
}
NTSTATUS AppleDisplayJ813ScanoutRetired(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *Retired)
{
    PJ813S_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || Retired == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *Retired = 0;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_j813_external_retired(&Run->External,
            (uint64_t)(ULONG_PTR)Handle, Retired));
    J813sUnlock(Run);
    return Status;
}
NTSTATUS AppleDisplayJ813ScanoutUnmap(APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PJ813S_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_j813_external_unmap(&Run->External,
            (uint64_t)(ULONG_PTR)Handle));
    InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
    J813sUnlock(Run);
    return Status;
}

uint32_t AppleDisplayJ813OwnerRefreshHz(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    if (Run == NULL || Run->Stopped || Run->Session == NULL)
        return 60u;
    return Run->Session->active_refresh_hz == 120u ? 120u : 60u;
}

uint32_t AppleDisplayJ813OwnerTimingFps16_16(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    if (Run == NULL || Run->Stopped || Run->Session == NULL)
        return 0u;
    return Run->Session->client.active_timing_fps_16_16;
}

BOOLEAN AppleDisplayJ813OwnerHdrCapable(VOID)
{
    PJ813S_RUN Run = J813sOwner;
    return Run != NULL && !Run->Stopped && Run->C.Board != NULL &&
           Run->C.Board->board_id == ASI_DCP_BOARD_J516C &&
           Run->C.Board->panel_peak_nits > Run->C.Board->panel_max_nits;
}

NTSTATUS AppleDisplayJ813ScanoutSetColor(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint8_t Colorspace, uint8_t XferFunc, uint32_t EdrHeadroomX1000)
{
    PJ813S_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_j813_external_set_surface_color(
            &Run->External, (uint64_t)(ULONG_PTR)Handle,
            Colorspace, XferFunc, EdrHeadroomX1000));
    J813sUnlock(Run);
    return Status;
}
