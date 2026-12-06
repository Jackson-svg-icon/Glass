/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_T6031_H
#define NTASI_APPLE_ISP_T6031_H

/*
 * AppleIspT6031 -- Apple M3 Max (T6031 / J516c) ISP15 + Sony IMX558 backend.
 *
 * Implements the T6031 / H15 ISP hardware bring-up and streaming path:
 *   - Live ADT discovery at Aura's non-KASLR Stage-2 alias (0x5300000000ULL,
 *     0x98000 bytes) for /arm-io/isp0 segment-ranges, sensor-type (9), and
 *     /arm-io/dart-isp0 dapf-instance-0
 *   - 4-level (3-table: L0 -> L1 -> L2) T8110 DART across dart-isp0..2
 *     (0x38e4a8000 / 0x38e4b4000 / 0x38e4bc000) in IOVA window
 *     [0x100_0000_0000, 0x100_a000_0000), SID 0, plus 9-slice DAPF at
 *     0x38e4ac000 preserving per-slice r0/r4/r20
 *   - T6031 PMGR power sequence (ps_ispsens0, ps_isp_sys, then 6 sub-domains:
 *     cpu, fe, dprx, secure, be, clr)
 *   - ISP15 legacy coprocessor reset, GPIO_CLOCK_EN, and 0x180-byte 3-stage
 *     firmware handshake (boot_mode = 0, platform_id = 9, mbox_irq_enable +0x08)
 *   - Legacy CISP command set (PRINT_ENABLE, SET_ISP_PMU_BASE 0x292284008,
 *     SET_DSID_CLR_REG_BASE 0x200f14000/0x1000, START, CONFIG_GET, 0x118-byte
 *     CH_INFO_GET -> IMX558 0x558, setfile apple/isp_1921_01XX.dat BE magic
 *     0x19210106 via 64-bit IN-only CH_SET_FILE_LOAD, config 0 pinned, SCL1
 *     NV12, TNR OFF, META 0x4a40 + META_CAPTURE 0x4a40 pools)
 */

#include <ntddk.h>
#include <stdint.h>

#include "../AppleAne/AppleAdtCore.h"

struct _NTASI_ISP_DEVICE;
struct ntasi_isp_frame_geometry;

/* ----------------------------------------------------- T6031 MMIO constants */

#define NTASI_ISP_T6031_COPROC_PA         0x38c000000ULL
#define NTASI_ISP_T6031_COPROC_LEN        0x02000000u
#define NTASI_ISP_T6031_MBOX_PAGE_PA      0x38e4c4000ULL
#define NTASI_ISP_T6031_MBOX_PAGE_LEN     0x1000u
#define NTASI_ISP_T6031_GPIO_OFF          0x1d0u
#define NTASI_ISP_T6031_MBOX2_OFF         0x458u
#define NTASI_ISP_T6031_DART0_PA          0x38e4a8000ULL
#define NTASI_ISP_T6031_DART1_PA          0x38e4b4000ULL
#define NTASI_ISP_T6031_DART2_PA          0x38e4bc000ULL
#define NTASI_ISP_T6031_DART_LEN          0x4000u
#define NTASI_ISP_T6031_DAPF_PA           0x38e4ac000ULL
#define NTASI_ISP_T6031_DAPF_LEN          0x4000u

#define NTASI_ISP_T6031_PMU_BASE          0x292284008ULL
#define NTASI_ISP_T6031_DSID_CLR_BASE0    0x200f14000ULL
#define NTASI_ISP_T6031_DSID_CLR_RANGE0   0x1000u

#define NTASI_ISP_T6031_IOVA_BASE         0x10000000000ULL /* BIT(40) */
#define NTASI_ISP_T6031_DART_VM_SIZE      0x000a0000000ULL
#define NTASI_ISP_T6031_HEAP_TOP          0x00001000000ULL
#define NTASI_ISP_T6031_PLATFORM_ID       9u

#define NTASI_ISP_T6031_META_SIZE         0x4a40u
#define NTASI_ISP_T6031_META_STRIDE       0x8000u
#define NTASI_ISP_T6031_SETFILE_MAGIC_BE  0x19210106u

#define NTASI_ISP_T6031_L1_MAX            8u
#define NTASI_ISP_T6031_L2_MAX            128u
#define NTASI_ISP_T6031_SHARED_MAX        256u
#define NTASI_ISP_T6031_FWLOG_MAX         32768u
#define NTASI_ISP_T6031_MAX_CHUNKS        4096u

typedef struct _APPLE_ISP_T6031_L1 {
    PVOID Allocation;
    volatile ULONGLONG *Table;
    ULONG L0Index;
} APPLE_ISP_T6031_L1;

typedef struct _APPLE_ISP_T6031_L2 {
    PVOID Allocation;
    volatile ULONGLONG *Table;
    ULONG L0Index;
    ULONG L1Index;
} APPLE_ISP_T6031_L2;

typedef struct _APPLE_ISP_T6031_CHUNK_LIST {
    ULONG Count;
    PVOID *Alloc;
    SIZE_T *AllocSize;
} APPLE_ISP_T6031_CHUNK_LIST;

typedef struct _APPLE_ISP_T6031_STATE {
    PUCHAR Coproc;
    SIZE_T CoprocLen;
    PUCHAR MboxPage;
    SIZE_T MboxPageLen;
    PUCHAR Mbox;
    PUCHAR Gpio;
    PUCHAR Mbox2;
    PUCHAR Dart[3];
    SIZE_T DartLen[3];
    PUCHAR Dapf;
    SIZE_T DapfLen;
    PUCHAR PmgrSys;
    SIZE_T PmgrSysLen;
    PUCHAR PmgrSub;
    SIZE_T PmgrSubLen;
    PUCHAR PmgrSens;
    SIZE_T PmgrSensLen;

    APPLE_ADT_INFO Adt;
    BOOLEAN ResourcesMapped;
    BOOLEAN PmgrSensUp;
    BOOLEAN PmgrSysUp;
    BOOLEAN PmgrSubUp;
    BOOLEAN DartActive;
    BOOLEAN CoprocStarted;

    /* 4-level T8110 DART (TTBR -> L0 -> L1 -> L2, 42-bit IOVA) */
    PVOID L0Alloc;
    volatile ULONGLONG *L0;
    ULONGLONG L0Phys;
    APPLE_ISP_T6031_L1 L1[NTASI_ISP_T6031_L1_MAX];
    ULONG L1Count;
    APPLE_ISP_T6031_L2 L2[NTASI_ISP_T6031_L2_MAX];
    ULONG L2Count;
    ULONG DartErr[3];

    /* Pristine __DATA snapshot for clean restart + chunked main heap tail */
    PUCHAR FwDataMap;
    SIZE_T FwDataMapSize;
    PUCHAR PristineData;
    SIZE_T PristineDataSize;

    ULONGLONG MainTailIova;
    ULONGLONG MainTailSize;
    APPLE_ISP_T6031_CHUNK_LIST MainTailChunks;

    /* Ring/log tracking */
    PVOID LogVirt;
    ULONGLONG LogIova;
    ULONGLONG LogSize;
    PVOID BtVirt;
    ULONGLONG BtIova;
    ULONGLONG BtSize;

    /* Diagnostic ring buffer exposed via NTASI_ISP_PROPERTY_FWLOG */
    CHAR FwLog[NTASI_ISP_T6031_FWLOG_MAX];
    ULONG FwLogLen;
    ULONG LastCispOpcode;

    /* Chunk lists for large (>2 MiB) non-contiguous DMA surfaces */
    APPLE_ISP_T6031_CHUNK_LIST ExtraChunks;
    APPLE_ISP_T6031_CHUNK_LIST SharedChunks[NTASI_ISP_T6031_SHARED_MAX];
} APPLE_ISP_T6031_STATE;

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN AppleIspT6031Detect(_In_opt_ PCM_RESOURCE_LIST Translated);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031MapResources(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT6031UnmapResources(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031Bring(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT6031Teardown(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031ConfigureCapture(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                       _In_ ULONG ModeIndex);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031StreamAllocate(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                     _In_ const struct ntasi_isp_frame_geometry *Geometry);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT6031StreamRelease(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031StreamSubmit(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT6031CommandSend(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                  _In_ ULONG InSize,
                                  _In_ ULONG OutSize);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT6031ServiceChannels(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT6031StreamHalt(_Inout_ struct _NTASI_ISP_DEVICE *Device);

/* Called from ISR at DIRQL. */
BOOLEAN AppleIspT6031IsrAck(_Inout_ struct _NTASI_ISP_DEVICE *Device);

#endif /* NTASI_APPLE_ISP_T6031_H */
