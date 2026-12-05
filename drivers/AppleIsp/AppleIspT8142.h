/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_T8142_H
#define NTASI_APPLE_ISP_T8142_H

/*
 * AppleIspT8142 -- Apple M5 (T8142 / J813) ISP17a + Sony IMX958 backend.
 *
 * Implements the T8142 / H17 ISP hardware bring-up and streaming path:
 *   - Live ADT discovery at Aura's non-KASLR Stage-2 alias (0x5300000000ULL)
 *   - 3-level T8142 DART v2.4 across isp_dart0..2 (0x4a28c0000/e0000/4a2900000)
 *     with SID remapping (1,2,3,6,7,10,11 -> 0), CTC flush, 10 DAPF slices,
 *     and 10 cacheable 1:1 fw_mmio windows
 *   - T8142 PMGR 8-domain power sequence (skipping write-ignored slots)
 *   - ISP17a coprocessor reset, quiesce, RVBAR preservation, and H17 0x290-byte
 *     3-stage firmware handshake
 *   - H17 CISP command set (SET_DSID_CLR_MULTI_BC, PMP_CTRL_SET, 0x190-byte
 *     CH_INFO_GET, IMX958 0x958 setfile 2224_01XX, config 8 1520x1440, SCL1,
 *     3 buffer pools including META_CAPTURE 8x0x29fc0, LOCAL_RAW_BUFFER_ENABLE,
 *     Band0 TNR)
 *   - 33.3 ms capture watchdog kicker at 0x4e3b10000
 */

#include <ntddk.h>
#include <stdint.h>

#include "../AppleAne/AppleAdtCore.h"

struct _NTASI_ISP_DEVICE;
struct ntasi_isp_frame_geometry;

/* ----------------------------------------------------- T8142 MMIO constants */

#define NTASI_ISP_T8142_COPROC_PA     0x4a0000000ULL
#define NTASI_ISP_T8142_COPROC_LEN    0x1801000u /* MUST NOT touch >= +0x1804000 */
#define NTASI_ISP_T8142_MBOX_PA       0x4a2920000ULL
#define NTASI_ISP_T8142_MBOX_LEN      0x1000u
#define NTASI_ISP_T8142_MBOX2_OFF     0x410u
#define NTASI_ISP_T8142_GPIO_PA       0x4a2921000ULL
#define NTASI_ISP_T8142_GPIO_LEN      0x100u
#define NTASI_ISP_T8142_WDT_PA        0x4e3b10000ULL
#define NTASI_ISP_T8142_WDT_LEN       0x8000u
#define NTASI_ISP_T8142_PMGR_PA       0x380700000ULL
#define NTASI_ISP_T8142_PMGR_LEN      0x5000u
#define NTASI_ISP_T8142_DART0_PA      0x4a28c0000ULL
#define NTASI_ISP_T8142_DART1_PA      0x4a28e0000ULL
#define NTASI_ISP_T8142_DART2_PA      0x4a2900000ULL
#define NTASI_ISP_T8142_DART_LEN      0xc000u
#define NTASI_ISP_T8142_DAPF_PA       0x4a28d0000ULL
#define NTASI_ISP_T8142_DAPF_LEN      0x4000u

#define NTASI_ISP_T8142_DART_VM_SIZE      0xe0000000ULL
#define NTASI_ISP_T8142_FW_IOVA_MASK      0xfffffffffULL /* 36-bit */
#define NTASI_ISP_T8142_SEG_END           0x16ec000ULL
#define NTASI_ISP_T8142_HEAP_TOP          0x1800000ULL
#define NTASI_ISP_T8142_SHARED_SIZE       0xee000000ULL
#define NTASI_ISP_T8142_PLATFORM_ID       0x71u

#define NTASI_ISP_T8142_META_SIZE         0x4d00u
#define NTASI_ISP_T8142_META_STRIDE       0x8000u
#define NTASI_ISP_T8142_CAPMETA_BUFFERS   8u
#define NTASI_ISP_T8142_CAPMETA_SIZE      0x29fc0u
#define NTASI_ISP_T8142_CAPMETA_STRIDE    0x2c000u
#define NTASI_ISP_T8142_SENSOR_IMX958     0x958u
#define NTASI_ISP_T8142_CONFIG_INDEX      8u

#define NTASI_ISP_T8142_L2_MAX            128u
#define NTASI_ISP_T8142_SHARED_MAX        256u
#define NTASI_ISP_T8142_FWLOG_MAX         32768u
#define NTASI_ISP_T8142_MAX_CHUNKS        4096u

/* Private telemetry property IDs on NTASI_ISP_PROPSETID_Telemetry */
#define NTASI_ISP_PROPERTY_FWLOG          1u

typedef struct _APPLE_ISP_T8142_L2 {
    PVOID Allocation;
    volatile ULONGLONG *Table;
    ULONG L1Index;
} APPLE_ISP_T8142_L2;

typedef struct _APPLE_ISP_T8142_CHUNK_LIST {
    ULONG Count;
    PVOID *Alloc;
    SIZE_T *AllocSize;
} APPLE_ISP_T8142_CHUNK_LIST;

typedef struct _APPLE_ISP_T8142_STATE {
    PUCHAR Coproc;
    PUCHAR Mbox;
    PUCHAR Mbox2;
    PUCHAR Gpio;
    PUCHAR Wdt;
    PUCHAR Pmgr;
    PUCHAR Dart[3];
    PUCHAR Dapf;

    APPLE_ADT_INFO Adt;
    BOOLEAN ResourcesMapped;
    BOOLEAN PmgrSysUp;
    BOOLEAN PmgrSubUp;
    BOOLEAN DartActive;
    BOOLEAN CoprocStarted;
    ULONGLONG SavedRvbar;

    /* 3-level DART (TTBR -> L1 -> L2, 36-bit IOVA) */
    PVOID L1Alloc;
    volatile ULONGLONG *L1;
    ULONGLONG L1Phys;
    APPLE_ISP_T8142_L2 L2[NTASI_ISP_T8142_L2_MAX];
    ULONG L2Count;
    BOOLEAN DartHasCtc[3];
    ULONG DartErr[3];

    /* Pristine __DATA snapshot for clean restart + main heap tail */
    PUCHAR FwDataMap;
    SIZE_T FwDataMapSize;
    PUCHAR PristineData;
    SIZE_T PristineDataSize;

    PVOID MainTailAlloc;
    PVOID MainTailVirt;
    PHYSICAL_ADDRESS MainTailPhys;
    ULONGLONG MainTailIova;
    ULONGLONG MainTailSize;

    /* Ring/log tracking */
    PVOID LogVirt;
    ULONGLONG LogIova;
    ULONGLONG LogSize;
    PVOID BtVirt;
    ULONGLONG BtIova;
    ULONGLONG BtSize;

    /* Diagnostic ring buffer of recent ISPASC TERMINAL messages */
    CHAR FwLog[NTASI_ISP_T8142_FWLOG_MAX];
    ULONG FwLogLen;
    ULONG LastCispOpcode;
    ULONG LastCispStep;

    /* Chunk lists for large (>2 MiB) non-contiguous DMA surfaces (e.g. 141 MiB ExtraSurface) */
    APPLE_ISP_T8142_CHUNK_LIST ExtraChunks;
    APPLE_ISP_T8142_CHUNK_LIST SharedChunks[NTASI_ISP_T8142_SHARED_MAX];
} APPLE_ISP_T8142_STATE;

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN AppleIspT8142Detect(_In_opt_ PCM_RESOURCE_LIST Translated);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142MapResources(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT8142UnmapResources(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142Bring(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT8142Teardown(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142ConfigureCapture(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                       _In_ ULONG ModeIndex);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142StreamAllocate(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                     _In_ const struct ntasi_isp_frame_geometry *Geometry);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT8142StreamRelease(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142StreamSubmit(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                   _In_ BOOLEAN PreStart);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspT8142CommandSend(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                  _In_ ULONG InSize,
                                  _In_ ULONG OutSize);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT8142ServiceChannels(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspT8142StreamHalt(_Inout_ struct _NTASI_ISP_DEVICE *Device);

/* Safe at DISPATCH_LEVEL (called from 4 ms PollDpc and CH_START). */
VOID AppleIspT8142WdtKick(_Inout_ struct _NTASI_ISP_DEVICE *Device);

/* Called from ISR at DIRQL. */
BOOLEAN AppleIspT8142IsrAck(_Inout_ struct _NTASI_ISP_DEVICE *Device);

/* Diagnostic helper for appending a short tag + hex value to FwLog. */
VOID AppleIspT8142LogTagHex(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                            _In_z_ const CHAR *Tag,
                            _In_ ULONGLONG Val);

#endif /* NTASI_APPLE_ISP_T8142_H */
