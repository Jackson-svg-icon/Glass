/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT8142.c -- Apple M5 (T8142 / J813) ISP17a + Sony IMX958 backend.
 *
 * Register layouts, power sequence, 3-level DART v2.4 + DAPF setup, H17
 * 0x290-byte boot handshake, H17 CISP commands, and 33.3 ms capture watchdog
 * follow Linux origin/main drivers/media/platform/apple/isp/ and
 * arch/arm64/boot/dts/apple/t8142-j813-isp.dtsi.
 */

#include "AppleIsp.h"

/*
 * Optional IMX958 ISP calibration setfile extracted from the user's own macOS
 * installation (not redistributed in source control). Search order prefers
 * Aurora's canonical staged vendorfw tree before manual fallback paths:
 *   1. C:\Windows\System32\drivers\aurora-firmware\apple\isp_2224_01XX.dat
 *   2. C:\Windows\System32\drivers\apple\isp_2224_01XX.dat
 *   3. C:\Windows\System32\drivers\apple-isp-imx958-setfile.bin
 *
 * Raw aurora-installer/macOS setfiles (magic 0x22240106 BE) receive the
 * idempotent clean-room H17 lens-shading stride fixup in-driver before
 * CH_SET_FILE_LOAD.
 */
static const PCWSTR g_T8142Imx958SetfilePaths[3] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

static NTSTATUS
AppleIspT8142ReadSetfileFromDisk(
    _In_ PNTASI_ISP_DEVICE Device,
    _Out_ ULONG *OutSize
    )
{
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    ULONG i;

    *OutSize = 0u;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->DataSurface.Virtual ||
        Device->DataSurface.Size < NTASI_ISP_SETFILE_MIN_SIZE)
        return STATUS_INVALID_DEVICE_STATE;

    for (i = 0u; i < RTL_NUMBER_OF(g_T8142Imx958SetfilePaths); i++) {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        FILE_STANDARD_INFORMATION fsi;
        HANDLE hFile = NULL;
        NTSTATUS st;
        ULONG fileBytes;

        RtlInitUnicodeString(&path, g_T8142Imx958SetfilePaths[i]);
        InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

        st = ZwCreateFile(&hFile,
                          GENERIC_READ | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                          NULL,
                          0u);
        if (!NT_SUCCESS(st)) {
            lastStatus = st;
            continue;
        }

        RtlZeroMemory(&fsi, sizeof(fsi));
        st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
        if (!NT_SUCCESS(st)) {
            ZwClose(hFile);
            lastStatus = st;
            continue;
        }

        if (fsi.EndOfFile.QuadPart < (LONGLONG)NTASI_ISP_SETFILE_MIN_SIZE ||
            (ULONGLONG)fsi.EndOfFile.QuadPart > (ULONGLONG)Device->DataSurface.Size) {
            ZwClose(hFile);
            lastStatus = STATUS_INVALID_BUFFER_SIZE;
            continue;
        }

        fileBytes = (ULONG)fsi.EndOfFile.QuadPart;
        RtlZeroMemory(Device->DataSurface.Virtual, Device->DataSurface.Size);
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb,
                        Device->DataSurface.Virtual, fileBytes, NULL, NULL);
        ZwClose(hFile);
        if (!NT_SUCCESS(st) || iosb.Information != fileBytes) {
            lastStatus = NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
            continue;
        }

        if (!ntasi_isp_setfile_is_imx958((const uint8_t *)Device->DataSurface.Virtual, fileBytes)) {
            NTASI_ISP_ERR("T8142 setfile candidate %lu rejected (bad IMX958 magic)", i);
            lastStatus = STATUS_INVALID_IMAGE_FORMAT;
            continue;
        }

        (VOID)ntasi_isp_setfile_fixup_h17((uint8_t *)Device->DataSurface.Virtual, fileBytes);
        *OutSize = fileBytes;
        return STATUS_SUCCESS;
    }

    return lastStatus;
}

/* ----------------------------------------------------- Hardware Definitions */

/* PMGR offsets within 0x380700000 */
#define T8142_PS_ISP_SYS       0x2f8u
#define T8142_PS_ISP_CPU       0x4000u
#define T8142_PS_ISP_CPU_CORE0 0x4008u
#define T8142_PS_ISP_FE        0x4018u
#define T8142_PS_ISP_DPRX      0x4020u
#define T8142_PS_ISP_STS0      0x4030u
#define T8142_PS_ISP_BE        0x4048u
#define T8142_PS_ISP_CLR       0x4050u

static const ULONG g_T8142SubDomains[] = {
    T8142_PS_ISP_CPU,
    T8142_PS_ISP_CPU_CORE0,
    T8142_PS_ISP_FE,
    T8142_PS_ISP_DPRX,
    T8142_PS_ISP_STS0,
    T8142_PS_ISP_BE,
    T8142_PS_ISP_CLR,
};

/* Coprocessor registers within 0x4a0000000 (size 0x1801000) */
#define T8142_COPROC_FABRIC_0      0x748u
#define T8142_COPROC_FABRIC_1      0x848u
#define T8142_COPROC_FABRIC_2      0x948u
#define T8142_COPROC_FABRIC_3      0xa50u
#define T8142_COPROC_EDPRCR        0x1010310u
#define T8142_COPROC_RVBAR         0x1050000u
#define T8142_COPROC_QUIESCE       0x1600040u
#define T8142_COPROC_CONTROL       0x1600044u
#define T8142_COPROC_STATUS        0x1600048u
#define T8142_COPROC_RESET_ACK_0   0x1600818u
#define T8142_COPROC_RESET_ACK_1   0x160081cu
#define T8142_COPROC_IRQ_MASK_0    0x1600a00u
#define T8142_COPROC_IRQ_MASK_1    0x1600a04u
#define T8142_COPROC_IRQ_MASK_2    0x1600a08u
#define T8142_COPROC_IRQ_MASK_3    0x1600a0cu
#define T8142_COPROC_QUIESCED      (1u << 25)
#define T8142_COPROC_START         0x10u
#define T8142_COPROC_IN_WFI        0x3u

/* Mbox registers within 0x4a2920000 */
#define T8142_MBOX_IRQ_INT         0x00u
#define T8142_MBOX_IRQ_ENABLE      0x08u
#define T8142_MBOX_IRQ_ENABLE1     0x18u
#define T8142_MBOX_IRQ_ENABLE2     0x38u
#define T8142_MBOX_IRQ_ROUTE       0x73cu
#define T8142_MBOX_IRQ_ENABLE1_VAL 0x70000000u
#define T8142_MBOX_IRQ_ENABLE2_VAL 0x00700000u
#define T8142_MBOX_IRQ_ROUTE_VAL   0x8u
#define T8142_MBOX2_DOORBELL       0x00u
#define T8142_MBOX2_ACK            0x0cu

/* Capture watchdog within 0x4e3b10000 */
#define T8142_WDT_KICK             0x00u
#define T8142_WDT_RELOAD           0x08u
#define T8142_WDT_CLEAR            0x0cu
#define T8142_WDT_RELOAD_VAL       0x244140u

/* DART v2.4 (T8110 layout) registers */
#define T8142_DART_PARAMS2         0x04u
#define T8142_DART_PARAMS2_CTC     (1u << 4)
#define T8142_DART_TLB_CMD         0x80u
#define T8142_DART_TLB_CMD_BUSY    (1u << 31)
#define T8142_DART_TLB_CMD_V2_SID  ((1u << 31) | (1u << 2))
#define T8142_DART_CTC_FLUSH       0x600u
#define T8142_DART_ENABLE_STREAMS  0xc00u
#define T8142_DART_DISABLE_STREAMS 0xc20u
#define T8142_DART_TCR_BASE        0x1000u
#define T8142_DART_TTBR_BASE       0x1400u
#define T8142_DART_ERR_SID_BASE    0x8000u
#define T8142_DART_TCR_TRANSLATE   (1u << 0)
#define T8142_DART_TCR_REMAP_EN    (1u << 7)
#define T8142_DART_TTBR_VALID      (1u << 0)

/* Host-owned streams on dart-isp: SID 0 + remapped {1,2,3,6,7,10,11} -> 0 */
static const ULONG g_T8142RemapSids[] = { 1u, 2u, 3u, 6u, 7u, 10u, 11u };
#define T8142_DART_HOST_SID_MASK   0x0ccfu

/* DAPF slice layout at 0x4a28d0000 */
#define T8142_DAPF_STRIDE          0x40u
#define T8142_DAPF_CTRL0           0x00u
#define T8142_DAPF_CTRL1           0x04u
#define T8142_DAPF_START           0x08u
#define T8142_DAPF_END             0x10u
#define T8142_DAPF_CTRL2           0x20u
#define T8142_DAPF_CTRL0_ISP       0x31u
#define T8142_DAPF_CTRL2_DEFAULT   0xcc3u

/* Fallback T8142 fw_mmio windows (16 KiB aligned, cacheable 1:1) */
typedef struct _T8142_MMIO_WIN {
    ULONGLONG Base;
    ULONGLONG Size;
} T8142_MMIO_WIN;

static const T8142_MMIO_WIN g_T8142FwMmio[] = {
    { 0x220104000ULL, 0x14000ULL },
    { 0x3803c0000ULL, 0x28000ULL },
    { 0x380704000ULL, 0x4000ULL  },
    { 0x380730000ULL, 0x4000ULL  },
    { 0x380e3c000ULL, 0x4000ULL  },
    { 0x382724000ULL, 0x4000ULL  },
    { 0x39062c000ULL, 0x30000ULL },
    { 0x3a1340000ULL, 0x4000ULL  },
    { 0x3a1358000ULL, 0xc000ULL  },
    { 0x421660000ULL, 0x4000ULL  },
};

/* H17 CISP payload constants */
#define T8142_DSID_CLR_BASE0       0x220116000ULL
#define T8142_DSID_CLR_RANGE0      0x2fcu
#define T8142_CLOCK_SCRATCH        0x3803d0ca0ULL
#define T8142_BANDWIDTH_SCRATCH    0x382724000ULL

/* H17 CISP opcodes */
#define H17_CMD_SET_DSID_MULTI_BC  0x3206u
#define H17_CMD_LOCAL_RAW_ENABLE   0x0125u
#define H17_CMD_MASTER_SLAVE_SYNC  0x0138u
#define H17_CMD_AE_FLICKER_FREQ    0x8212u
#define H17_CMD_TNR_BAND0_MOD      0xc11cu
#define H17_CMD_TNR_BAND0_THRESH   0xc11du
#define H17_CMD_TNR_HIGH_STRENGTH  0xc120u

#define H17_POOL_META              0x0u
#define H17_POOL_META_CAPTURE      0x8u
#define H17_POOL_RENDERED_SCL1     0x9u
#define H17_BUFLIST_POOL_CAPMETA   0x2u

#define H17_BOOTARGS_SIZE          0x290u
#define H17_CH_INFO_SIZE           0x190u

/* ----------------------------------------------------- Little-endian helpers */

static __forceinline void T8142Put16(_Out_writes_bytes_(2) PUCHAR P, _In_ USHORT V)
{
    P[0] = (UCHAR)(V & 0xffu);
    P[1] = (UCHAR)((V >> 8) & 0xffu);
}

static __forceinline void T8142Put32(_Out_writes_bytes_(4) PUCHAR P, _In_ ULONG V)
{
    P[0] = (UCHAR)(V & 0xffu);
    P[1] = (UCHAR)((V >> 8) & 0xffu);
    P[2] = (UCHAR)((V >> 16) & 0xffu);
    P[3] = (UCHAR)((V >> 24) & 0xffu);
}

static __forceinline void T8142Put64(_Out_writes_bytes_(8) PUCHAR P, _In_ ULONGLONG V)
{
    T8142Put32(P, (ULONG)(V & 0xffffffffULL));
    T8142Put32(P + 4, (ULONG)(V >> 32));
}

static __forceinline ULONG T8142Rd32(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline VOID T8142Wr32(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T8142Rd64(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off));
}

static __forceinline VOID T8142Wr64(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONGLONG Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T8142FwIova(_In_ ULONGLONG Raw)
{
    return Raw & NTASI_ISP_T8142_FW_IOVA_MASK;
}

static __forceinline ULONGLONG T8142AlignUp(_In_ ULONGLONG Val, _In_ ULONGLONG Align)
{
    return (Val + Align - 1ULL) & ~(Align - 1ULL);
}

static VOID T8142AppendLog(_Inout_ APPLE_ISP_T8142_STATE *S,
                           _In_reads_bytes_(Len) const CHAR *Text,
                           _In_ ULONG Len)
{
    if (!Text || Len == 0u)
        return;
    for (ULONG i = 0; i < Len; ++i) {
        CHAR c = Text[i];
        if (c == '\0')
            continue;
        if (S->FwLogLen + 1u >= NTASI_ISP_T8142_FWLOG_MAX) {
            /* Keep the newest half as a rolling tail window */
            const ULONG keep = NTASI_ISP_T8142_FWLOG_MAX / 2u;
            RtlMoveMemory(S->FwLog, S->FwLog + (S->FwLogLen - keep), keep);
            S->FwLogLen = keep;
        }
        S->FwLog[S->FwLogLen++] = c;
    }
    S->FwLog[S->FwLogLen] = '\0';
}

static VOID T8142LogStr(_Inout_ APPLE_ISP_T8142_STATE *S, _In_z_ const CHAR *Str)
{
    ULONG len = 0;
    while (Str && Str[len])
        len++;
    T8142AppendLog(S, Str, len);
}

static VOID T8142LogHex(_Inout_ APPLE_ISP_T8142_STATE *S, _In_ ULONGLONG Val)
{
    static const CHAR hex[] = "0123456789abcdef";
    CHAR buf[20], rev[20];
    ULONG n = 0;
    do {
        buf[n++] = hex[Val & 0xfULL];
        Val >>= 4;
    } while (Val);
    for (ULONG i = 0; i < n; ++i)
        rev[i] = buf[n - 1u - i];
    T8142AppendLog(S, rev, n);
}

VOID AppleIspT8142LogTagHex(_Inout_ PNTASI_ISP_DEVICE Device,
                            _In_z_ const CHAR *Tag,
                            _In_ ULONGLONG Val)
{
    if (!Device)
        return;
    T8142LogStr(&Device->T8142, Tag);
    T8142LogHex(&Device->T8142, Val);
}

/* ----------------------------------------------------- Detection & Mapping */

BOOLEAN AppleIspT8142Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return TRUE; /* ROOT\AURORA_ISP self-maps T8142 MMIO */

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    ULONG memCount = 0;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            if (memCount == 0u &&
                (ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T8142_COPROC_PA) {
                return TRUE;
            }
            memCount++;
        }
    }
    return (memCount == 0u) ? TRUE : FALSE;
}

static PUCHAR T8142MapPhys(_In_ ULONGLONG Phys, _In_ SIZE_T Len)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Phys;
    return (PUCHAR)MmMapIoSpaceEx(pa, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

NTSTATUS AppleIspT8142MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    if (Translated != NULL && Translated->Count > 0u) {
        PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
        for (ULONG i = 0; i < partial->Count; ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
            if (d->Type == CmResourceTypeInterrupt && Device->Gsiv == 0u) {
                Device->Gsiv = d->u.Interrupt.Vector;
                Device->InterruptLevel = (KIRQL)d->u.Interrupt.Level;
                Device->InterruptAffinity = d->u.Interrupt.Affinity;
                Device->InterruptLatched = (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
                Device->Telemetry.Gsiv = Device->Gsiv;
            }
        }
    }

    s->Coproc  = T8142MapPhys(NTASI_ISP_T8142_COPROC_PA, NTASI_ISP_T8142_COPROC_LEN);
    s->Mbox    = T8142MapPhys(NTASI_ISP_T8142_MBOX_PA,   NTASI_ISP_T8142_MBOX_LEN);
    s->Gpio    = T8142MapPhys(NTASI_ISP_T8142_GPIO_PA,   NTASI_ISP_T8142_GPIO_LEN);
    s->Wdt     = T8142MapPhys(NTASI_ISP_T8142_WDT_PA,    NTASI_ISP_T8142_WDT_LEN);
    s->Pmgr    = T8142MapPhys(NTASI_ISP_T8142_PMGR_PA,   NTASI_ISP_T8142_PMGR_LEN);
    s->Dart[0] = T8142MapPhys(NTASI_ISP_T8142_DART0_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dart[1] = T8142MapPhys(NTASI_ISP_T8142_DART1_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dart[2] = T8142MapPhys(NTASI_ISP_T8142_DART2_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dapf    = T8142MapPhys(NTASI_ISP_T8142_DAPF_PA,   NTASI_ISP_T8142_DAPF_LEN);

    if (!s->Coproc || !s->Mbox || !s->Gpio || !s->Wdt || !s->Pmgr ||
        !s->Dart[0] || !s->Dart[1] || !s->Dart[2] || !s->Dapf) {
        AppleIspT8142UnmapResources(Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    s->Mbox2 = s->Mbox + NTASI_ISP_T8142_MBOX2_OFF;
    s->ResourcesMapped = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleIspT8142UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    if (s->Coproc)  { MmUnmapIoSpace(s->Coproc,  NTASI_ISP_T8142_COPROC_LEN); s->Coproc = NULL; }
    if (s->Mbox)    { MmUnmapIoSpace(s->Mbox,    NTASI_ISP_T8142_MBOX_LEN);   s->Mbox = NULL; s->Mbox2 = NULL; }
    if (s->Gpio)    { MmUnmapIoSpace(s->Gpio,    NTASI_ISP_T8142_GPIO_LEN);   s->Gpio = NULL; }
    if (s->Wdt)     { MmUnmapIoSpace(s->Wdt,     NTASI_ISP_T8142_WDT_LEN);    s->Wdt = NULL; }
    if (s->Pmgr)    { MmUnmapIoSpace(s->Pmgr,    NTASI_ISP_T8142_PMGR_LEN);   s->Pmgr = NULL; }
    if (s->Dart[0]) { MmUnmapIoSpace(s->Dart[0], NTASI_ISP_T8142_DART_LEN);   s->Dart[0] = NULL; }
    if (s->Dart[1]) { MmUnmapIoSpace(s->Dart[1], NTASI_ISP_T8142_DART_LEN);   s->Dart[1] = NULL; }
    if (s->Dart[2]) { MmUnmapIoSpace(s->Dart[2], NTASI_ISP_T8142_DART_LEN);   s->Dart[2] = NULL; }
    if (s->Dapf)    { MmUnmapIoSpace(s->Dapf,    NTASI_ISP_T8142_DAPF_LEN);   s->Dapf = NULL; }
    if (s->FwDataMap) {
        MmUnmapIoSpace(s->FwDataMap, s->FwDataMapSize);
        s->FwDataMap = NULL;
        s->FwDataMapSize = 0;
    }
    if (s->PristineData) {
        ExFreePoolWithTag(s->PristineData, NTASI_ISP_POOL_TAG);
        s->PristineData = NULL;
        s->PristineDataSize = 0;
    }
    s->ResourcesMapped = FALSE;
}

/* ----------------------------------------------------- WDT & ISR Helpers */

VOID AppleIspT8142WdtKick(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR wdt = Device->T8142.Wdt;
    if (wdt == NULL)
        return;
    T8142Wr32(wdt, T8142_WDT_CLEAR, 0u);
    T8142Wr32(wdt, T8142_WDT_RELOAD, T8142_WDT_RELOAD_VAL);
    T8142Wr32(wdt, T8142_WDT_KICK, 1u);
}

BOOLEAN AppleIspT8142IsrAck(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;
    if (!s->Mbox || !s->Mbox2 || !s->PmgrSubUp)
        return FALSE;
    ULONG pending = T8142Rd32(s->Mbox, T8142_MBOX_IRQ_INT);
    if (pending == 0u)
        return FALSE;
    T8142Wr32(s->Mbox2, T8142_MBOX2_ACK, pending);
    KeInsertQueueDpc(&Device->Dpc, NULL, NULL);
    return TRUE;
}

/* ----------------------------------------------------- PMGR Power Helpers */

static NTSTATUS T8142PmgrSet(_In_ PUCHAR Pmgr, _In_ ULONG Offset, _In_ ULONG Target)
{
    ULONG val = T8142Rd32(Pmgr, Offset);
    val = (val & ~0x0fu) | (Target & 0x0fu);
    T8142Wr32(Pmgr, Offset, val);

    for (ULONG i = 0; i < 2000u; ++i) {
        val = T8142Rd32(Pmgr, Offset);
        if (((val >> 4) & 0x0fu) == (Target & 0x0fu))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(10);
    }
    NTASI_ISP_ERR("T8142 PMGR+%04lx failed target %lu (reg=%08lx)", Offset, Target, val);
    return STATUS_DEVICE_POWER_FAILURE;
}

/* ----------------------------------------------------- Live ADT Discovery */

static NTSTATUS T8142LoadAdtAndSnapshot(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;
    PHYSICAL_ADDRESS adtPa;

    if (s->Adt.Valid && s->Adt.IspFound && s->PristineData != NULL)
        return STATUS_SUCCESS;

    adtPa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    PUCHAR adtMap = (PUCHAR)MmMapIoSpaceEx(adtPa, APPLE_ADT_MAP_BYTES_DEFAULT, PAGE_READONLY);
    if (adtMap == NULL) {
        NTASI_ISP_ERR("T8142: failed to map Aura EL2 ADT at 0x%I64x", APPLE_ADT_AURA_EL2_PA);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(&s->Adt, sizeof(s->Adt));
    int ok = AppleAdtParseBuffer(adtMap, APPLE_ADT_MAP_BYTES_DEFAULT, APPLE_ADT_AURA_EL2_PA, &s->Adt);
    MmUnmapIoSpace(adtMap, APPLE_ADT_MAP_BYTES_DEFAULT);

    if (!ok || !s->Adt.Valid || !s->Adt.IspFound) {
        NTASI_ISP_ERR("T8142: live ADT missing /arm-io/isp segment-ranges");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (s->Adt.IspPlatformId == 0u)
        s->Adt.IspPlatformId = NTASI_ISP_T8142_PLATFORM_ID;

    Device->Telemetry.FirmwareMappingChecked = 1u;
    Device->Telemetry.ExpectedIova0Physical = s->Adt.IspText.Phys;
    Device->Telemetry.InheritedIova0Physical = s->Adt.IspText.Phys;
    Device->Telemetry.FirmwareMappingIntact = 1u;

    /* Map and snapshot pristine __DATA so repeated boots always start cleanly */
    if (s->FwDataMap == NULL) {
        PHYSICAL_ADDRESS dataPa;
        dataPa.QuadPart = (LONGLONG)s->Adt.IspData.Phys;
        s->FwDataMapSize = (SIZE_T)s->Adt.IspData.Size;
        s->FwDataMap = (PUCHAR)MmMapIoSpaceEx(dataPa, s->FwDataMapSize,
                                              PAGE_READWRITE | PAGE_NOCACHE);
        if (s->FwDataMap == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (s->PristineData == NULL) {
        s->PristineDataSize = s->FwDataMapSize;
        s->PristineData = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  s->PristineDataSize,
                                                  NTASI_ISP_POOL_TAG);
        if (s->PristineData == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(s->PristineData, s->FwDataMap, s->PristineDataSize);
    }

    NTASI_ISP_INFO("T8142 ADT: plat=0x%x TEXT=%I64x(+%x) DATA=%I64x(+%x) dapf=%u",
                   s->Adt.IspPlatformId,
                   s->Adt.IspText.Phys, s->Adt.IspText.Size,
                   s->Adt.IspData.Phys, s->Adt.IspData.Size,
                   s->Adt.IspDapfCount);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- 3-Level DART v2.4 & DAPF */

static VOID T8142DartFlushSid0(_Inout_ APPLE_ISP_T8142_STATE *S)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = S->Dart[d];
        if (!dart)
            continue;
        T8142Wr32(dart, T8142_DART_TLB_CMD, T8142_DART_TLB_CMD_V2_SID);
        for (ULONG tries = 0; tries < 2000u; ++tries) {
            if ((T8142Rd32(dart, T8142_DART_TLB_CMD) & T8142_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(5);
        }
        if (S->DartHasCtc[d])
            T8142Wr32(dart, T8142_DART_CTC_FLUSH, 0u);
    }
    __dsb(_ARM64_BARRIER_SY);
}

static VOID T8142DartCaptureErrors(_Inout_ APPLE_ISP_T8142_STATE *S)
{
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        ULONG err = T8142Rd32(S->Dart[d], T8142_DART_ERR_SID_BASE);
        S->DartErr[d] = err;
        if (err != 0u) {
            ULONG lo = T8142Rd32(S->Dart[d], T8142_DART_ERR_SID_BASE + 8u);
            ULONG hi = T8142Rd32(S->Dart[d], T8142_DART_ERR_SID_BASE + 12u);
            NTASI_ISP_ERR("T8142 DART%lu FAULT sid0 status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
    }
}

static NTSTATUS T8142DartAllocTable(_Out_ PVOID *OutAlloc,
                                    _Out_ volatile ULONGLONG **OutTable,
                                    _Out_ PULONGLONG OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    boundary.QuadPart = NTASI_ISP_DART_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        NTASI_ISP_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(mem, NTASI_ISP_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    *OutAlloc = mem;
    *OutTable = (volatile ULONGLONG *)mem;
    *OutPhys = (ULONGLONG)pa.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS T8142DartGetL2(_Inout_ APPLE_ISP_T8142_STATE *S,
                               _In_ ULONG L1Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL2)
{
    *OutL2 = NULL;
    if (L1Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].L1Index == L1Idx) {
            *OutL2 = S->L2[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L2Count >= NTASI_ISP_T8142_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    NTSTATUS st = T8142DartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L2[S->L2Count].Allocation = alloc;
    S->L2[S->L2Count].Table = tbl;
    S->L2[S->L2Count].L1Index = L1Idx;
    S->L2Count++;

    KeMemoryBarrier();
    S->L1[L1Idx] = desc;
    KeMemoryBarrier();
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T8142DartMapRange(_Inout_ APPLE_ISP_T8142_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ uint64_t ExtraFlags)
{
    Iova = T8142FwIova(Iova);
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T8142DartGetL2(S, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    if (S->DartActive)
        T8142DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T8142DartUnmapRange(_Inout_ APPLE_ISP_T8142_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L1 || Size == 0ULL)
        return;
    Iova = T8142FwIova(Iova);
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T8142DartGetL2(S, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }
    if (S->DartActive)
        T8142DartFlushSid0(S);
}

static VOID T8142ProgramDapf(_Inout_ APPLE_ISP_T8142_STATE *S)
{
    if (!S->Dapf)
        return;

    if (S->Adt.IspDapfCount > 0u) {
        for (ULONG i = 0; i < S->Adt.IspDapfCount && i < 16u; ++i) {
            ULONG off = i * T8142_DAPF_STRIDE;
            ULONG r20 = S->Adt.IspDapf[i].R20 ? S->Adt.IspDapf[i].R20 : T8142_DAPF_CTRL2_DEFAULT;
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL0, T8142_DAPF_CTRL0_ISP);
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL1, 0u);
            T8142Wr64(S->Dapf, off + T8142_DAPF_START, S->Adt.IspDapf[i].Start);
            T8142Wr64(S->Dapf, off + T8142_DAPF_END,   S->Adt.IspDapf[i].End);
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL2, r20);
        }
    } else {
        for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8142FwMmio); ++i) {
            ULONG off = i * T8142_DAPF_STRIDE;
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL0, T8142_DAPF_CTRL0_ISP);
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL1, 0u);
            T8142Wr64(S->Dapf, off + T8142_DAPF_START, g_T8142FwMmio[i].Base);
            T8142Wr64(S->Dapf, off + T8142_DAPF_END,
                      g_T8142FwMmio[i].Base + g_T8142FwMmio[i].Size - 1ULL);
            T8142Wr32(S->Dapf, off + T8142_DAPF_CTRL2, T8142_DAPF_CTRL2_DEFAULT);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS T8142DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;
    NTSTATUS st;

    if (!s->L1) {
        st = T8142DartAllocTable(&s->L1Alloc, &s->L1, &s->L1Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }

    /* Map preloaded __TEXT (RO) and __DATA (RW) at their 36-bit IOVAs (0x0 / 0xe50000) */
    st = T8142DartMapRange(s, s->Adt.IspText.Iova, s->Adt.IspText.Phys,
                           T8142AlignUp(s->Adt.IspText.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    st = T8142DartMapRange(s, s->Adt.IspData.Iova, s->Adt.IspData.Phys,
                           T8142AlignUp(s->Adt.IspData.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    /* Allocate & map isp-heap tail [data_top, HEAP_TOP) = [0x16ec000, 0x1800000) */
    ULONGLONG dataTop = T8142AlignUp(s->Adt.IspData.Iova + s->Adt.IspData.Size,
                                     NTASI_ISP_DART_PAGE_SIZE);
    if (dataTop < NTASI_ISP_T8142_HEAP_TOP) {
        ULONGLONG tailSize = NTASI_ISP_T8142_HEAP_TOP - dataTop;
        if (!s->MainTailAlloc) {
            PHYSICAL_ADDRESS low, high, bound;
            low.QuadPart = 0;
            high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
            bound.QuadPart = 0;
            SIZE_T allocSz = (SIZE_T)tailSize + NTASI_ISP_DART_PAGE_SIZE;
            PVOID raw = MmAllocateContiguousMemorySpecifyCache(
                allocSz, low, high, bound, MmCached);
            if (!raw)
                return STATUS_INSUFFICIENT_RESOURCES;
            PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
            ULONGLONG alignedPa = T8142AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
            SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
            s->MainTailAlloc = raw;
            s->MainTailVirt = (PUCHAR)raw + delta;
            s->MainTailPhys.QuadPart = (LONGLONG)alignedPa;
            s->MainTailIova = dataTop;
            s->MainTailSize = tailSize;
        }
        RtlZeroMemory(s->MainTailVirt, (SIZE_T)s->MainTailSize);
        __dsb(_ARM64_BARRIER_SY);
        st = T8142DartMapRange(s, s->MainTailIova, (ULONGLONG)s->MainTailPhys.QuadPart,
                               s->MainTailSize, 0ULL);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Map all 10 fw_mmio windows 1:1 CACHEABLE (NO_CACHE=0 avoids PMP SError!) */
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8142FwMmio); ++i) {
        st = T8142DartMapRange(s, g_T8142FwMmio[i].Base, g_T8142FwMmio[i].Base,
                               g_T8142FwMmio[i].Size, 0ULL);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Program all three isp_dart instances (SID 0 + remaps 1,2,3,6,7,10,11 -> 0) */
    ULONG ttbrVal = (ULONG)(((s->L1Phys >> 14) << 2) | T8142_DART_TTBR_VALID);
    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = s->Dart[d];
        s->DartHasCtc[d] = (T8142Rd32(dart, T8142_DART_PARAMS2) & T8142_DART_PARAMS2_CTC) != 0u;

        /* Disable SID 0 before rewriting TTBR/TCR */
        T8142Wr32(dart, T8142_DART_TCR_BASE + 0u, 0u);
        T8142Wr32(dart, T8142_DART_TTBR_BASE + 0u, 0u);

        /* Remap secondary ISP streams {1,2,3,6,7,10,11} -> SID 0 */
        for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8142RemapSids); ++r) {
            ULONG sid = g_T8142RemapSids[r];
            T8142Wr32(dart, T8142_DART_TTBR_BASE + sid * 4u, 0u);
            T8142Wr32(dart, T8142_DART_TCR_BASE + sid * 4u, T8142_DART_TCR_REMAP_EN);
        }

        /* Install SID 0 3-level L1 root table and enable translation */
        T8142Wr32(dart, T8142_DART_TTBR_BASE + 0u, ttbrVal);
        T8142Wr32(dart, T8142_DART_TCR_BASE + 0u, T8142_DART_TCR_TRANSLATE);

        /* RMW ENABLE_STREAMS so exclave SIDs 4/5/8/9 and bypass SID 15 stay intact */
        ULONG en = T8142Rd32(dart, T8142_DART_ENABLE_STREAMS);
        T8142Wr32(dart, T8142_DART_ENABLE_STREAMS, en | T8142_DART_HOST_SID_MASK);
    }

    s->DartActive = TRUE;
    T8142DartFlushSid0(s);
    T8142ProgramDapf(s);

    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T8142DartDeactivateAndFree(_Inout_ APPLE_ISP_T8142_STATE *S)
{
    if (S->DartActive && S->PmgrSysUp) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            T8142Wr32(dart, T8142_DART_DISABLE_STREAMS, T8142_DART_HOST_SID_MASK);
            T8142Wr32(dart, T8142_DART_TCR_BASE, 0u);
            T8142Wr32(dart, T8142_DART_TTBR_BASE, 0u);
            for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8142RemapSids); ++r) {
                ULONG sid = g_T8142RemapSids[r];
                T8142Wr32(dart, T8142_DART_TCR_BASE + sid * 4u, 0u);
            }
        }
        T8142DartFlushSid0(S);
        S->DartActive = FALSE;
    }

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L2[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L2, sizeof(S->L2));
    S->L2Count = 0;

    if (S->L1Alloc) {
        MmFreeContiguousMemorySpecifyCache(S->L1Alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        S->L1Alloc = NULL;
        S->L1 = NULL;
        S->L1Phys = 0;
    }

    if (S->MainTailAlloc) {
        MmFreeContiguousMemorySpecifyCache(
            S->MainTailAlloc, (SIZE_T)S->MainTailSize + NTASI_ISP_DART_PAGE_SIZE, MmCached);
        S->MainTailAlloc = NULL;
        S->MainTailVirt = NULL;
        S->MainTailSize = 0;
    }
}

/* ----------------------------------------------------- Surface Allocation */

static VOID T8142FreeChunkList(_Inout_ APPLE_ISP_T8142_CHUNK_LIST *List)
{
    if (List->Alloc) {
        for (ULONG i = 0; i < List->Count; ++i) {
            if (List->Alloc[i]) {
                MmFreeContiguousMemorySpecifyCache(List->Alloc[i],
                                                   List->AllocSize[i],
                                                   MmCached);
            }
        }
        ExFreePoolWithTag(List->Alloc, NTASI_ISP_POOL_TAG);
    }
    if (List->AllocSize)
        ExFreePoolWithTag(List->AllocSize, NTASI_ISP_POOL_TAG);
    RtlZeroMemory(List, sizeof(*List));
}

static NTSTATUS T8142SurfaceCreateChunked(_Inout_ PNTASI_ISP_DEVICE Device,
                                          _In_ ULONGLONG Size,
                                          _Out_ PNTASI_ISP_SURFACE Surface,
                                          _Inout_ APPLE_ISP_T8142_CHUNK_LIST *Chunks)
{
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = T8142AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;

    RtlZeroMemory(Surface, sizeof(*Surface));
    RtlZeroMemory(Chunks, sizeof(*Chunks));
    if (alignedSize == 0ULL)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    const ULONGLONG maxChunk = 256ULL * 1024ULL;
    ULONG maxChunks = (ULONG)((alignedSize + NTASI_ISP_DART_PAGE_SIZE - 1ULL) /
                              NTASI_ISP_DART_PAGE_SIZE);
    if (maxChunks > NTASI_ISP_T8142_MAX_CHUNKS)
        maxChunks = NTASI_ISP_T8142_MAX_CHUNKS;

    Chunks->Alloc = (PVOID *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             maxChunks * sizeof(PVOID),
                                             NTASI_ISP_POOL_TAG);
    Chunks->AllocSize = (SIZE_T *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  maxChunks * sizeof(SIZE_T),
                                                  NTASI_ISP_POOL_TAG);
    if (!Chunks->Alloc || !Chunks->AllocSize) {
        T8142FreeChunkList(Chunks);
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    BOOLEAN prevActive = Device->T8142.DartActive;
    Device->T8142.DartActive = FALSE; /* Batch TLB flush once at the end */

    ULONGLONG mapped = 0;
    NTSTATUS st = STATUS_SUCCESS;
    while (mapped < alignedSize) {
        if (Chunks->Count >= maxChunks) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        ULONGLONG rem = alignedSize - mapped;
        ULONGLONG want = (rem > maxChunk) ? maxChunk : rem;
        PVOID raw = NULL;
        SIZE_T allocSz = 0;

        while (want >= NTASI_ISP_DART_PAGE_SIZE) {
            allocSz = (SIZE_T)want + NTASI_ISP_DART_PAGE_SIZE;
            raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
            if (raw)
                break;
            want >>= 1;
            want &= ~(ULONGLONG)(NTASI_ISP_DART_PAGE_SIZE - 1ULL);
        }
        if (!raw) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        ULONGLONG alignedPa = T8142AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
        SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
        RtlZeroMemory((PUCHAR)raw + delta, (SIZE_T)want);

        st = T8142DartMapRange(&Device->T8142, iova + mapped, alignedPa, want, 0ULL);
        if (!NT_SUCCESS(st)) {
            MmFreeContiguousMemorySpecifyCache(raw, allocSz, MmCached);
            break;
        }

        Chunks->Alloc[Chunks->Count] = raw;
        Chunks->AllocSize[Chunks->Count] = allocSz;
        Chunks->Count++;
        mapped += want;
    }

    __dsb(_ARM64_BARRIER_SY);
    Device->T8142.DartActive = prevActive;
    if (!NT_SUCCESS(st)) {
        if (mapped > 0ULL)
            T8142DartUnmapRange(&Device->T8142, iova, mapped);
        T8142FreeChunkList(Chunks);
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        return st;
    }

    if (prevActive)
        T8142DartFlushSid0(&Device->T8142);

    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS T8142SurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ ULONGLONG Size,
                                   _Out_ PNTASI_ISP_SURFACE Surface)
{
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = T8142AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;
    NTSTATUS st;

    RtlZeroMemory(Surface, sizeof(*Surface));
    if (alignedSize == 0ULL)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    SIZE_T allocSz = (SIZE_T)alignedSize + NTASI_ISP_DART_PAGE_SIZE;
    PVOID raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
    if (!raw) {
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    ULONGLONG alignedPa = T8142AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
    SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
    PVOID virt = (PUCHAR)raw + delta;
    RtlZeroMemory(virt, (SIZE_T)alignedSize);
    __dsb(_ARM64_BARRIER_SY);

    st = T8142DartMapRange(&Device->T8142, iova, alignedPa, alignedSize, 0ULL);
    if (!NT_SUCCESS(st)) {
        MmFreeContiguousMemorySpecifyCache(raw, allocSz, MmCached);
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        return st;
    }

    Surface->Allocation = raw;
    Surface->AllocationSize = allocSz;
    Surface->Virtual = virt;
    Surface->Physical.QuadPart = (LONGLONG)alignedPa;
    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID T8142SurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                                _Inout_ PNTASI_ISP_SURFACE Surface)
{
    if (Surface->Mapped) {
        T8142DartUnmapRange(&Device->T8142, Surface->Iova, Surface->Size);
        (VOID)ntasi_isp_iova_free(&Device->Iova, Surface->Iova);
    }
    if (Surface->Allocation) {
        MmFreeContiguousMemorySpecifyCache(Surface->Allocation,
                                           Surface->AllocationSize,
                                           MmCached);
    }
    RtlZeroMemory(Surface, sizeof(*Surface));
}

/* ----------------------------------------------------- IPC Ring Helpers */

static PUCHAR T8142RingSlot(_In_ PNTASI_ISP_DEVICE Device,
                            _In_ const struct ntasi_isp_channel *Ch,
                            _In_ ULONG Idx)
{
    return (PUCHAR)Device->IpcSurface.Virtual +
           ntasi_isp_channel_message_offset(Ch, Idx);
}

static VOID T8142RingDoorbell(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ const struct ntasi_isp_channel *Ch)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    T8142Wr32(Device->T8142.Mbox2, T8142_MBOX2_DOORBELL, Ch->doorbell);
}

static VOID T8142ReadMsg(_In_ PNTASI_ISP_DEVICE Device,
                         _In_ const struct ntasi_isp_channel *Ch,
                         _In_ ULONG Idx,
                         _Out_ struct ntasi_isp_message *Msg)
{
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_decode(T8142RingSlot(Device, Ch, Idx), Msg);
}

static VOID T8142WriteMsg(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Ch,
                          _In_ ULONG Idx,
                          _In_ const struct ntasi_isp_message *Msg)
{
    PUCHAR slot = T8142RingSlot(Device, Ch, Idx);
    ntasi_isp_message_encode_tail(slot, Msg);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_encode_arg0(slot, Msg->arg[0]);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
}

static BOOLEAN T8142TxAcked(_In_ ULONGLONG SentArg0, _In_ ULONGLONG RspArg0)
{
    return T8142FwIova(RspArg0) == T8142FwIova(SentArg0 | NTASI_ISP_IPC_FLAG_ACK);
}

static PVOID T8142ResolveIova(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ ULONGLONG RawIova,
                              _In_ ULONGLONG Size)
{
    ULONGLONG iova = T8142FwIova(RawIova);
    const NTASI_ISP_SURFACE *surfs[5] = {
        &Device->IpcSurface, &Device->DataSurface, &Device->ExtraSurface,
        &Device->MetaSurface, &Device->CapMetaSurface
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(surfs); ++i) {
        if (surfs[i]->Virtual && iova >= surfs[i]->Iova &&
            iova - surfs[i]->Iova < surfs[i]->Size &&
            Size <= surfs[i]->Size - (iova - surfs[i]->Iova))
            return (PUCHAR)surfs[i]->Virtual + (iova - surfs[i]->Iova);
    }
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &Device->SharedSurface[i];
        if (sf->Virtual && iova >= sf->Iova &&
            iova - sf->Iova < sf->Size &&
            Size <= sf->Size - (iova - sf->Iova))
            return (PUCHAR)sf->Virtual + (iova - sf->Iova);
    }
    return NULL;
}

static VOID T8142HandleSharedMalloc(_Inout_ PNTASI_ISP_DEVICE Device,
                                    _In_ const struct ntasi_isp_message *Req,
                                    _Out_ struct ntasi_isp_message *Rsp)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    if (Req->arg[0] != 0ULL) {
        /* Free notification: acknowledge without unmapping until teardown */
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    ULONGLONG reqSize = Req->arg[1];
    ULONGLONG reqType = Req->arg[2];

    if (reqSize == 0ULL || reqSize > (512ULL * 1024ULL * 1024ULL) ||
        Device->SharedSurfaceCount >= NTASI_ISP_SHARED_SURFACES_MAX) {
        T8142LogStr(s, "SM_REFUSE t=0x"); T8142LogHex(s, reqType);
        T8142LogStr(s, " sz=0x"); T8142LogHex(s, reqSize);
        T8142LogStr(s, " cnt=0x"); T8142LogHex(s, Device->SharedSurfaceCount);
        T8142LogStr(s, "\n");
        NTASI_ISP_ERR("T8142 SHAREDMALLOC refused size=0x%I64x count=%lu",
                      reqSize, Device->SharedSurfaceCount);
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    ULONG idx = Device->SharedSurfaceCount;
    NTASI_ISP_SURFACE surf;
    NTSTATUS st;
    BOOLEAN needsCpuVa = (reqType == 0x4c4f47ULL) ||
                         (reqType == 0x4d495343ULL && reqSize <= 0x100000ULL) ||
                         (reqSize <= 0x100000ULL);
    if (needsCpuVa)
        st = T8142SurfaceCreate(Device, reqSize, &surf);
    else
        st = T8142SurfaceCreateChunked(Device, reqSize, &surf, &s->SharedChunks[idx]);
    if (!NT_SUCCESS(st)) {
        T8142LogStr(s, "SM_FAIL t=0x"); T8142LogHex(s, reqType);
        T8142LogStr(s, " sz=0x"); T8142LogHex(s, reqSize);
        T8142LogStr(s, " st=0x"); T8142LogHex(s, (ULONG)st);
        T8142LogStr(s, "\n");
        NTASI_ISP_ERR("T8142 SHAREDMALLOC alloc 0x%I64x failed 0x%08lx", reqSize, st);
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    Device->SharedSurface[idx] = surf;
    Device->SharedSurfaceCount++;
    if (reqType == 0x4c4f47ULL) { /* "LOG" */
        s->LogVirt = surf.Virtual;
        s->LogIova = surf.Iova;
        s->LogSize = surf.Size;
    } else if (reqType == 0x4d495343ULL && surf.Size == 0xc000ULL) { /* "MISC" 0xc000 */
        s->BtVirt = surf.Virtual;
        s->BtIova = surf.Iova;
        s->BtSize = surf.Size;
    }

    ntasi_isp_sm_reply_allocated(Rsp, surf.Iova);
    T8142LogStr(s, "SM t=0x"); T8142LogHex(s, reqType);
    T8142LogStr(s, " sz=0x"); T8142LogHex(s, surf.Size);
    T8142LogStr(s, " -> 0x"); T8142LogHex(s, surf.Iova);
    T8142LogStr(s, "\n");
    NTASI_ISP_INFO("T8142 SHAREDMALLOC type=0x%I64x sz=0x%I64x -> iova=0x%I64x",
                   reqType, surf.Size, surf.Iova);
}

static VOID T8142HandleBufReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ const struct ntasi_isp_message *Req,
                                 _Out_ struct ntasi_isp_message *Rsp)
{
    ntasi_isp_stream_bt_reply(Rsp, Req->arg[0]);

    if (!Device->SurfacesAllocated)
        return;

    ULONGLONG declared = Req->arg[1];
    const uint8_t *list = (const uint8_t *)T8142ResolveIova(Device, Req->arg[0], declared);
    if (!list) {
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    uint64_t type = 0, count = 0;
    if (!ntasi_isp_buflist_read_header(list, (size_t)declared, &type, &count) ||
        !ntasi_isp_buflist_return_is_sane(declared, count, declared)) {
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseFirstBufferReturned);
    BOOLEAN rendered = ntasi_isp_stream_return_is_rendered(Req->arg[2]) ? TRUE : FALSE;
    if (rendered)
        AppleIspAdvancePhase(Device, NtasiIspPhaseFirstFrameRendered);

    BOOLEAN woke = FALSE;
    KIRQL irql;
    for (uint64_t i = 0; i < count; ++i) {
        struct ntasi_isp_buflist_entry entry;
        if (!ntasi_isp_buflist_read_entry(list, (size_t)declared, (uint32_t)i, &entry))
            break;

        Device->Telemetry.BuffersReturned++;

        if (entry.pool_type == H17_POOL_META) {
            uint32_t idx = ntasi_isp_stream_find_slot(Device->MetaSlot,
                                                      NTASI_ISP_META_BUFFERS,
                                                      entry.iova[0]);
            if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                Device->Telemetry.ReturnsUnmatched++;
                continue;
            }
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->MetaSlot[idx].submitted = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            woke = TRUE;
            continue;
        }

        if (entry.pool_type == H17_BUFLIST_POOL_CAPMETA) {
            uint32_t idx = ntasi_isp_stream_find_slot(Device->CapMetaSlot,
                                                      NTASI_ISP_T8142_CAPMETA_BUFFERS,
                                                      entry.iova[0]);
            if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                Device->Telemetry.ReturnsUnmatched++;
                continue;
            }
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->CapMetaSlot[idx].submitted = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            woke = TRUE;
            continue;
        }

        /* Rendered frame buffer */
        uint32_t idx = ntasi_isp_stream_find_slot(Device->FrameSlot,
                                                  NTASI_ISP_FRAME_BUFFERS,
                                                  entry.iova[0]);
        if (idx == NTASI_ISP_STREAM_NO_SLOT) {
            Device->Telemetry.ReturnsUnmatched++;
            continue;
        }

        if (!rendered) {
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->FrameSlot[idx].submitted = false;
            Device->FrameSlot[idx].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            Device->Telemetry.FramesDropped++;
            woke = TRUE;
            continue;
        }

        Device->Telemetry.FramesRendered++;

        /* Sample Y-plane luma stats */
        if (Device->Frame[idx].Virtual) {
            struct ntasi_isp_luma_stats stats;
            if (ntasi_isp_frame_luma_stats((const uint8_t *)Device->Frame[idx].Virtual,
                                           (size_t)Device->Frame[idx].Size,
                                           Device->Geometry.width,
                                           Device->Geometry.height,
                                           Device->Geometry.stride[0],
                                           16u, &stats)) {
                Device->Telemetry.LumaValid = 1u;
                Device->Telemetry.LumaMean = stats.mean;
                Device->Telemetry.LumaMin = stats.min;
                Device->Telemetry.LumaMax = stats.max;
            }
        }

        KeAcquireSpinLock(&Device->StateLock, &irql);
        Device->FrameSlot[idx].submitted = false;
        if (Device->ReadyCount < NTASI_ISP_FRAME_BUFFERS) {
            Device->FrameSlot[idx].held = true;
            Device->ReadyQueue[(Device->ReadyHead + Device->ReadyCount) %
                               NTASI_ISP_FRAME_BUFFERS] = idx;
            Device->ReadyCount++;
            KeReleaseSpinLock(&Device->StateLock, irql);
        } else {
            Device->FrameSlot[idx].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            Device->Telemetry.FramesDropped++;
        }
        woke = TRUE;
    }

    if (declared >= NTASI_ISP_BUFEXC_STAT_SIZE) {
        struct ntasi_isp_bufexc_stat stat;
        if (ntasi_isp_bufexc_stat_decode(list, (size_t)declared, &stat)) {
            Device->Telemetry.BesWidth = stat.bes_width;
            Device->Telemetry.BesHeight = stat.bes_height;
        }
    }

    if (woke) {
        InterlockedExchange(&Device->ResubmitPending, 1);
        if (Device->CapturePin != NULL)
            (VOID)KsPinAttemptProcessing(Device->CapturePin, TRUE);
    }
}

static BOOLEAN T8142DrainChannel(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ enum ntasi_isp_chan_role Role)
{
    ULONG idx = Device->Channels.role_index[Role];
    if (idx >= Device->Channels.count)
        return FALSE;

    struct ntasi_isp_channel *ch = &Device->Channels.channels[idx];
    BOOLEAN handledAny = FALSE;

    for (ULONG guard = 0; guard < ch->num; ++guard) {
        struct ntasi_isp_message req, rsp;
        T8142ReadMsg(Device, ch, ch->cursor, &req);
        if (ntasi_isp_message_rx_done(req.arg[0]))
            break;

        RtlZeroMemory(&rsp, sizeof(rsp));
        switch (Role) {
        case NTASI_ISP_CHAN_TERMINAL: {
            ULONGLONG logIova = T8142FwIova(req.arg[0] & ~0x3ULL);
            ULONGLONG logLen = req.arg[1];
            if (logLen > 512ULL)
                logLen = 512ULL;
            if (logIova && logLen) {
                const CHAR *line = (const CHAR *)T8142ResolveIova(Device, logIova, logLen);
                if (line)
                    T8142AppendLog(&Device->T8142, line, (ULONG)logLen);
            }
            ntasi_isp_tm_reply(&rsp);
            break;
        }
        case NTASI_ISP_CHAN_SHAREDMALLOC:
            T8142HandleSharedMalloc(Device, &req, &rsp);
            break;
        case NTASI_ISP_CHAN_BUF_T2H:
            T8142HandleBufReturn(Device, &req, &rsp);
            break;
        default:
            ntasi_isp_sm_reply_ack(&rsp, req.arg[0]);
            break;
        }

        T8142WriteMsg(Device, ch, ch->cursor, &rsp);
        T8142RingDoorbell(Device, ch);
        ch->cursor = ntasi_isp_channel_next_cursor(ch->cursor, ch->num);
        handledAny = TRUE;
    }

    return handledAny;
}

VOID AppleIspT8142ServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    PAGED_CODE();

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    /* Acknowledge any pending mailbox interrupt in polled mode (matches apple_isp_isr) */
    if (s->Mbox && s->Mbox2) {
        ULONG pending = T8142Rd32(s->Mbox, T8142_MBOX_IRQ_INT);
        if (pending != 0u)
            T8142Wr32(s->Mbox2, T8142_MBOX2_ACK, pending);
    }

    /* Service SHAREDMALLOC, TERMINAL, BUF_T2H by role regardless of chan->type */
    for (ULONG pass = 0; pass < 4u; ++pass) {
        BOOLEAN more = FALSE;
        more |= T8142DrainChannel(Device, NTASI_ISP_CHAN_SHAREDMALLOC);
        more |= T8142DrainChannel(Device, NTASI_ISP_CHAN_TERMINAL);
        more |= T8142DrainChannel(Device, NTASI_ISP_CHAN_BUF_T2H);
        if (!more)
            break;
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspT8142CommandSend(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_ ULONG InSize,
                                  _In_ ULONG OutSize)
{
    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO);
    if (!chan)
        return STATUS_DEVICE_NOT_READY;
    if (InSize == 0u || InSize > Device->Layout.cmd_space || OutSize > Device->Layout.cmd_space)
        return STATUS_INVALID_PARAMETER;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_channel *mut =
        &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
    ULONG slot = mut->cursor;

    /* Record opcode for failure diagnostics */
    if (InSize >= 8u && Device->CommandBlock) {
        ULONG hi = (ULONG)Device->CommandBlock[4] |
                   ((ULONG)Device->CommandBlock[5] << 8) |
                   ((ULONG)Device->CommandBlock[6] << 16) |
                   ((ULONG)Device->CommandBlock[7] << 24);
        Device->T8142.LastCispOpcode = hi;
    }

    struct ntasi_isp_message req, rsp;
    ntasi_isp_cisp_request(&req, Device->CommandIova, InSize, OutSize);
    T8142WriteMsg(Device, mut, slot, &req);
    T8142RingDoorbell(Device, mut);

    NTSTATUS status = STATUS_IO_TIMEOUT;
    ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG deadline100ns = start100ns + (ULONGLONG)NTASI_ISP_CISP_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0;
    for (;;) {
        T8142ReadMsg(Device, mut, slot, &rsp);
        if (T8142TxAcked(req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        AppleIspT8142ServiceChannels(Device);
        if (Device->T8142.LastCispOpcode == NTASI_ISP_CMD_CH_START)
            AppleIspT8142WdtKick(Device);
        if (KeQueryInterruptTime() >= deadline100ns)
            break;
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    if (NT_SUCCESS(status)) {
        mut->cursor = ntasi_isp_channel_next_cursor(mut->cursor, mut->num);
    } else {
        APPLE_ISP_T8142_STATE *s = &Device->T8142;
        Device->Telemetry.CommandTimeouts++;
        T8142DartCaptureErrors(s);
        T8142LogStr(s, "CISP_TO op=0x"); T8142LogHex(s, s->LastCispOpcode);
        T8142LogStr(s, " req0=0x"); T8142LogHex(s, req.arg[0]);
        T8142LogStr(s, " rsp0=0x"); T8142LogHex(s, rsp.arg[0]);
        T8142LogStr(s, " db=0x"); T8142LogHex(s, mut->doorbell);
        T8142LogStr(s, " mbox=0x"); T8142LogHex(s, T8142Rd32(s->Mbox, T8142_MBOX_IRQ_INT));
        T8142LogStr(s, " st=0x"); T8142LogHex(s, T8142Rd32(s->Coproc, T8142_COPROC_STATUS));
        T8142LogStr(s, " derr=0x"); T8142LogHex(s, s->DartErr[0]);
        T8142LogStr(s, "/0x"); T8142LogHex(s, s->DartErr[1]);
        T8142LogStr(s, "/0x"); T8142LogHex(s, s->DartErr[2]);
        T8142LogStr(s, "\n");
        NTASI_ISP_ERR("T8142 CISP cmd 0x%04lx timed out (in=%lu out=%lu)",
                      s->LastCispOpcode, InSize, OutSize);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ----------------------------------------------------- 3-Stage H17 Boot */

static NTSTATUS T8142PollGpio(_In_ PUCHAR Gpio, _In_ ULONG Idx, _In_ ULONG Want, _In_ ULONG Ms)
{
    for (ULONG i = 0; i < Ms; ++i) {
        if (T8142Rd32(Gpio, Idx * 4u) == Want)
            return STATUS_SUCCESS;
        AppleIspDelayMs(1);
    }
    NTASI_ISP_ERR("T8142 gpio[%lu]=0x%08lx want=0x%08lx", Idx, T8142Rd32(Gpio, Idx * 4u), Want);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS T8142ResetAndStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;
    NTSTATUS st;

    /* 1. Raise isp_sys first (DART lives inside isp_sys) */
    st = T8142PmgrSet(s->Pmgr, T8142_PS_ISP_SYS, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSysUp = TRUE;

    /* 2. Init 3-level DART + map firmware/heap/10 cacheable fw_mmio + DAPF */
    st = T8142DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. Raise remaining 7 T8142 ISP PMGR domains in parent-first order */
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8142SubDomains); ++i) {
        st = T8142PmgrSet(s->Pmgr, g_T8142SubDomains[i], NTASI_ISP_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(st))
            return st;
    }
    s->PmgrSubUp = TRUE;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    /* Re-apply DAPF after power-up (t8142 apple,restore-on-power-up) */
    T8142ProgramDapf(s);

    /* 4. ISP17a coprocessor reset (Linux isp_reset_coproc_t8140) */
    T8142Wr32(s->Coproc, T8142_COPROC_EDPRCR, 2u);
    BOOLEAN cleared = FALSE;
    for (ULONG i = 0; i < 100u; ++i) {
        if ((T8142Rd32(s->Coproc, T8142_COPROC_EDPRCR) & 2u) == 0u) {
            cleared = TRUE;
            break;
        }
        AppleIspDelayMs(1);
    }
    if (!cleared) {
        NTASI_ISP_ERR("T8142 EDPRCR did not clear");
        return STATUS_IO_TIMEOUT;
    }
    AppleIspDelayMs(50);

    T8142Wr32(s->Coproc, T8142_COPROC_FABRIC_0, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_FABRIC_1, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_FABRIC_2, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_FABRIC_3, 0xffffffffu);

    T8142Wr32(s->Coproc, T8142_COPROC_IRQ_MASK_0, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_IRQ_MASK_1, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_IRQ_MASK_2, 0xffffffffu);
    T8142Wr32(s->Coproc, T8142_COPROC_IRQ_MASK_3, 0xffffffffu);

    for (ULONG i = 0; i < 8u; ++i) {
        (VOID)T8142Rd32(s->Coproc, T8142_COPROC_RESET_ACK_0);
        (VOID)T8142Rd32(s->Coproc, T8142_COPROC_RESET_ACK_1);
    }
    AppleIspDelayMs(50);
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* Preserve/restore RVBAR across cold restarts */
    ULONGLONG rvbar = T8142Rd64(s->Coproc, T8142_COPROC_RVBAR);
    if (s->SavedRvbar == 0ULL) {
        s->SavedRvbar = rvbar & ~1ULL;
        if (s->SavedRvbar == 0ULL)
            s->SavedRvbar = s->Adt.IspText.Remap;
    }
    if ((rvbar & 1ULL) == 0ULL && s->SavedRvbar != 0ULL) {
        T8142Wr64(s->Coproc, T8142_COPROC_RVBAR, s->SavedRvbar | 1ULL);
    }

    /* 5. Scratch handshake (boot_mode = 1 in GPIO[6], mbox[0x08] = 0, CONTROL = 0 -> 0x10) */
    for (ULONG i = 0; i < 8u; ++i)
        T8142Wr32(s->Gpio, i * 4u, (i == 6u) ? 1u : 0u);
    T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE, 0u);

    T8142Wr32(s->Coproc, T8142_COPROC_CONTROL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    T8142Wr32(s->Coproc, T8142_COPROC_CONTROL, T8142_COPROC_START);
    s->CoprocStarted = TRUE;

    st = T8142PollGpio(s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        return st;
    }

    Device->Telemetry.Stage1Magic = NTASI_ISP_FW_MAGIC_ALIVE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

static NTSTATUS T8142Stage2(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;
    NTSTATUS st;

    ULONG numChans   = T8142Rd32(s->Gpio, 0u * 4u);
    ULONG argsOffset = T8142Rd32(s->Gpio, 1u * 4u);
    ULONG descFlags  = T8142Rd32(s->Gpio, 2u * 4u);
    ULONG extraSize  = T8142Rd32(s->Gpio, 3u * 4u);

    Device->Telemetry.ChannelCount = numChans;
    Device->Telemetry.ChannelCountExpected = (numChans == 7u) ? 1u : 0u;
    Device->Telemetry.ExtraHeapSize = extraSize;

    if (numChans == 0u || numChans > NTASI_ISP_IPC_MAX_CHANNELS ||
        (descFlags & 2u) == 0u || extraSize == 0u || extraSize > (512u * 1024u * 1024u)) {
        NTASI_ISP_ERR("T8142 Stage2 invalid: chans=%lu argsOff=0x%lx flags=0x%lx extra=0x%lx",
                      numChans, argsOffset, descFlags, extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    st = T8142SurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE, &Device->IpcSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = T8142SurfaceCreate(Device, NTASI_ISP_FIRMWARE_DATA_SIZE, &Device->DataSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = T8142SurfaceCreateChunked(Device, extraSize, &Device->ExtraSurface, &s->ExtraChunks);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    /* Layout inside IPC surface for H17 0x290-byte bootargs */
    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + 0x40ULL;
    ULONGLONG cmdOffInSurf  = argsOffInSurf + H17_BOOTARGS_SIZE + 0x40ULL;
    /* Command area needs room for 16 META + 8 CAPMETA + 16 RENDER = 40 * 0x40 + 0x10 = 0xa10 */
    if (cmdOffInSurf + 0xb00ULL > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T8142 Stage2 argsOffset=0x%lx does not fit IPC surface", argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = Device->IpcSurface.Iova + argsOffInSurf;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = Device->IpcSurface.Iova + cmdOffInSurf;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    /* Populate struct isp_firmware_bootargs_h16 (0x290 bytes, Linux isp-fw.c:663) */
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;
    RtlZeroMemory(ba, H17_BOOTARGS_SIZE);
    T8142Put64(ba + 0x08u, Device->IpcSurface.Iova);
    T8142Put64(ba + 0x10u, NTASI_ISP_T8142_HEAP_TOP & 0xffffffffULL);
    T8142Put64(ba + 0x18u, NTASI_ISP_T8142_SHARED_SIZE);
    T8142Put64(ba + 0x20u, Device->ExtraSurface.Iova);
    T8142Put64(ba + 0x28u, Device->ExtraSurface.Size);
    T8142Put32(ba + 0x30u, s->Adt.IspPlatformId);
    T8142Put64(ba + 0x50u, (ULONGLONG)argsOffset + 1ULL); /* ipc_queue_size */
    T8142Put32(ba + 0x68u, 0x40u);                        /* unk_68 */
    ba[0x70u + 0xb0u] = 1u;                               /* no_optical_card_id */
    __dsb(_ARM64_BARRIER_SY);

    T8142Wr32(s->Gpio, 0u * 4u, (ULONG)(Device->Layout.args_iova & 0xffffffffULL));
    T8142Wr32(s->Gpio, 1u * 4u, (ULONG)(Device->Layout.args_iova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    T8142Wr32(s->Gpio, 7u * 4u, NTASI_ISP_FW_MAGIC_REQUEST);

    st = T8142PollGpio(s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        return st;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

static NTSTATUS T8142Stage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    ULONGLONG rawTable = (ULONGLONG)T8142Rd32(s->Gpio, 0u * 4u) |
                         ((ULONGLONG)T8142Rd32(s->Gpio, 1u * 4u) << 32);
    ULONGLONG tableIova = T8142FwIova(rawTable);
    ULONGLONG tableSize = (ULONGLONG)Device->Telemetry.ChannelCount * NTASI_ISP_CHAN_DESC_SIZE;

    if (tableIova < Device->IpcSurface.Iova ||
        tableIova - Device->IpcSurface.Iova + tableSize > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T8142 Stage3 channel table 0x%I64x outside IPC", tableIova);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* Mask firmware's 36-bit IOVAs in a local copy before parsing */
    ULONGLONG tableOff = tableIova - Device->IpcSurface.Iova;
    UCHAR localTable[NTASI_ISP_IPC_MAX_CHANNELS * NTASI_ISP_CHAN_DESC_SIZE];
    if (tableSize > sizeof(localTable))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(localTable, (PUCHAR)Device->IpcSurface.Virtual + tableOff, (SIZE_T)tableSize);

    for (ULONG i = 0; i < Device->Telemetry.ChannelCount; ++i) {
        PUCHAR desc = localTable + i * NTASI_ISP_CHAN_DESC_SIZE;
        ULONGLONG ciova = (ULONGLONG)desc[0x50] | ((ULONGLONG)desc[0x51] << 8) |
                          ((ULONGLONG)desc[0x52] << 16) | ((ULONGLONG)desc[0x53] << 24) |
                          ((ULONGLONG)desc[0x54] << 32) | ((ULONGLONG)desc[0x55] << 40) |
                          ((ULONGLONG)desc[0x56] << 48) | ((ULONGLONG)desc[0x57] << 56);
        T8142Put64(desc + 0x50u, T8142FwIova(ciova));
    }

    int parsed = ntasi_isp_channel_table_parse(
        localTable, (size_t)tableSize,
        Device->Telemetry.ChannelCount,
        Device->IpcSurface.Iova, Device->IpcSurface.Size,
        &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("T8142 Stage3 channel table parse failed (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* Log resolved channels for diagnostics */
    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        const struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        T8142LogStr(s, "CH "); T8142LogStr(s, ch->name);
        T8142LogStr(s, " t="); T8142LogHex(s, ch->type);
        T8142LogStr(s, " s="); T8142LogHex(s, ch->src);
        T8142LogStr(s, " n="); T8142LogHex(s, ch->num);
        T8142LogStr(s, " iova=0x"); T8142LogHex(s, ch->iova);
        T8142LogStr(s, "\n");
    }

    /* Pre-ACK every slot of every COMMAND ring */
    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        if (ch->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;
        for (ULONG j = 0; j < ch->num; ++j) {
            PUCHAR slot = T8142RingSlot(Device, ch, j);
            RtlZeroMemory(slot, NTASI_ISP_IPC_MESSAGE_SIZE);
            ntasi_isp_message_encode_arg0(slot, NTASI_ISP_IPC_FLAG_ACK);
        }
    }
    __dsb(_ARM64_BARRIER_SY);

    T8142Wr32(s->Gpio, 3u * 4u, NTASI_ISP_FW_MAGIC_ALIVE);
    NTSTATUS st = T8142PollGpio(s->Gpio, 3u, 0u, 2000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        T8142AppendLog(s, "STAGE3_TIMEOUT\n", 15u);
        return st;
    }

    /* Enable T8142 mailbox IRQ routing */
    T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE,  0xfu);
    T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE1, T8142_MBOX_IRQ_ENABLE1_VAL);
    T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE2, T8142_MBOX_IRQ_ENABLE2_VAL);
    T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ROUTE,   T8142_MBOX_IRQ_ROUTE_VAL);

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- H17 CISP Startup & Sensor ID */

static NTSTATUS T8142StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    /* 1. PRINT_ENABLE(1) (INOUT 0xc) */
    len = ntasi_isp_cmd_print_enable(blk, spc, 1u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. SET_DSID_CLR_MULTI_BC (0x3206): count=1, range=0x2fc, base=0x220116000 */
    RtlZeroMemory(blk, 0x18u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_SET_DSID_MULTI_BC));
    blk[0x08u] = 1u;
    T8142Put32(blk + 0x0cu, T8142_DSID_CLR_RANGE0);
    T8142Put64(blk + 0x10u, T8142_DSID_CLR_BASE0);
    st = AppleIspT8142CommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. PMP_CTRL_SET */
    len = ntasi_isp_cmd_pmp_ctrl_set(blk, spc,
                                     T8142_CLOCK_SCRATCH, 0ULL, 0u, 8u,
                                     T8142_BANDWIDTH_SCRATCH, 0ULL, 0u, 8u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. START(0) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 5. CONFIG_GET */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;
    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
    }

    /* 6. CH_INFO_GET (H17 0x190-byte form) */
    RtlZeroMemory(blk, H17_CH_INFO_SIZE);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_INFO_GET));
    T8142Put32(blk + 0x08u, 0u);
    st = AppleIspT8142CommandSend(Device, H17_CH_INFO_SIZE, H17_CH_INFO_SIZE);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    NTASI_ISP_INFO("T8142 sensor version=0x%04lx presets=%lu sn='%s'",
                   info.version, info.num_presets, info.module_sn);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

NTSTATUS AppleIspT8142Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    st = T8142LoadAdtAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    if (ntasi_isp_iova_init(&Device->Iova, NTASI_ISP_T8142_HEAP_TOP,
                            NTASI_ISP_T8142_DART_VM_SIZE) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    st = T8142ResetAndStage1(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142Stage2(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142Stage3(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    return st;
}

/* ----------------------------------------------------- H17 IMX958 Capture Config */

NTSTATUS AppleIspT8142ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                       _In_ ULONG ModeIndex)
{
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geo;
    PUCHAR blk;
    size_t spc;
    NTSTATUS st;
    size_t len;

    if (!ntasi_isp_mode_geometry(ModeIndex, &geo))
        return STATUS_INVALID_PARAMETER;

    /*
     * H17 ISP firmware accumulates SHAREDMALLOC buffers across streams without
     * releasing them until cold shutdown (matching Linux fw_restart = true).
     * Cleanly cold-restart the coprocessor when shared allocations grow high or
     * after any command timeout so repeated open/close cycles never exhaust the
     * pool or hit CImageFlowH17.cpp hithOutputBuffer != 0.
     */
    if (Device->SharedSurfaceCount > 120u || Device->Telemetry.CommandTimeouts > 0u) {
        PKSPIN savedPin = Device->CapturePin;
        KIRQL irql;
        AppleIspT8142Teardown(Device);
        KeAcquireSpinLock(&Device->StateLock, &irql);
        Device->CapturePin = savedPin;
        KeReleaseSpinLock(&Device->StateLock, irql);
        Device->Telemetry.Phase = (ULONG)NtasiIspPhaseResourcesMapped;
        Device->Telemetry.FailureStatus = STATUS_SUCCESS;
        Device->Telemetry.CommandTimeouts = 0u;
        st = AppleIspT8142Bring(Device);
        if (!NT_SUCCESS(st))
            return st;
    }

    blk = Device->CommandBlock;
    spc = (size_t)Device->Layout.cmd_space;

    /* Select IMX958 config 8 (1520x1440) crop matching aspect ratio (t8142-j813-isp.dtsi) */
    ULONG cropX, cropY, cropW, cropH;
    if ((ULONGLONG)mode->output_width * 9ULL == (ULONGLONG)mode->output_height * 16ULL) {
        /* 16:9 (1280x720, 1920x1080) -> preset0 / preset3 */
        cropX = 0u;  cropY = 292u; cropW = 1520u; cropH = 856u;
    } else {
        /* 4:3 (1920x1440, 1280x960, 640x480) -> preset1 */
        cropX = 40u; cropY = 180u; cropW = 1440u; cropH = 1080u;
    }

    /* 1. FLICKER_SENSOR_SET(0) (INOUT 0xc on H17 NV12) */
    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);

    /* 2. Load optional user-extracted IMX958 setfile from disk (INOUT on H17) */
    if (Device->Telemetry.SensorVersion == NTASI_ISP_T8142_SENSOR_IMX958 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        st = AppleIspT8142ReadSetfileFromDisk(Device, &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, 0x18u);
            T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            T8142Put32(blk + 0x08u, 0u);
            T8142Put64(blk + 0x0cu, Device->DataSurface.Iova);
            T8142Put32(blk + 0x14u, setfileSize);
            st = AppleIspT8142CommandSend(Device, 0x18u, 0x18u);
            if (NT_SUCCESS(st))
                Device->Telemetry.CalibrationLoaded = 1u;
            else
                NTASI_ISP_ERR("T8142 setfile load failed 0x%08lx (continuing)", st);
        } else {
            NTASI_ISP_ERR("T8142 optional setfile not loaded (0x%08lx); run tools\\stage-aurora-vendorfw.ps1 to stage aurora-firmware\\apple\\isp_2224_01XX.dat for full color calibration", st);
        }
    }

    /* 3. LPDP HS receiver tuning (1, 15) */
    len = ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(blk, spc, 0u, 1u, 15u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. Power-line flicker frequency (60 Hz in 16.16 fixed point) */
    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_AE_FLICKER_FREQ));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 60u << 16);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 5. SBS_ENABLE(1) */
    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CAMERA_CONFIG_SELECT(8) (IMX958 binned 1520x1440) */
    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, NTASI_ISP_T8142_CONFIG_INDEX);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    /* 7. Buffer recycle mode + start */
    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 8. CH_CROP_SCL1_SET (x, y, width, height — NOT x+w, y+h!) */
    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u, cropX, cropY, cropW, cropH);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 9. CH_OUTPUT_CONFIG_SCL1_SET (NV12 2-plane Rec709) */
    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 10. H17 BEFORE PREVIEW_STREAM_SET: frame rates, 3 buffer pools, LOCAL_RAW_BUFFER_ENABLE */
    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 0: META (16 x 0x4d00, INOUT 0x9c) */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T8142_META_SIZE);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 1: META_CAPTURE (8 x 0x29fc0, INOUT 0x9c) */
    /* Note: Linux passes count = isp_num_meta(isp) (16) or 8; use 16 matching isp-cmd.c:579 */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META_CAPTURE,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T8142_CAPMETA_SIZE);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 2: RENDERED_SCL1 (H17 plane geometry form, 0x9c INOUT) */
    RtlZeroMemory(blk, 0x9cu);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put16(blk + 0x0cu, H17_POOL_RENDERED_SCL1);
    T8142Put16(blk + 0x0eu, (USHORT)NTASI_ISP_FRAME_BUFFERS);
    T8142Put32(blk + 0x10u, geo.plane_size[0]);
    T8142Put32(blk + 0x14u, geo.stride[0]);
    T8142Put32(blk + 0x30u, geo.plane_size[1]);
    T8142Put32(blk + 0x34u, geo.stride[1]);
    T8142Put32(blk + 0x94u, 2u); /* data_blocks = 2 */
    T8142Put32(blk + 0x98u, 0u); /* compress = 0 */
    st = AppleIspT8142CommandSend(Device, 0x9cu, 0x9cu);
    if (!NT_SUCCESS(st))
        return st;

    /* LOCAL_RAW_BUFFER_ENABLE(1) */
    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_LOCAL_RAW_ENABLE));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put16(blk + 0x0cu, 1u);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 11. PREVIEW_STREAM_SET(1), CNR, MBNR, AE (skip AE_FD_SCENE_METERING on H17!) */
    len = ntasi_isp_cmd_ch_preview_stream_set(blk, spc, 0u, 1u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_cnr_start(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_mbnr_enable(blk, spc, 0u, 0u, NTASI_ISP_MBNR_MODE_ENABLE, 1u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_ae_metering_mode_set(blk, spc, 0u, NTASI_ISP_AE_METERING_MODE);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_set(blk, spc, 0u, NTASI_ISP_AE_STABILITY);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_to_stable_set(blk, spc, 0u,
                                                      NTASI_ISP_AE_STABILITY_TO_STABLE);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sif_pixel_format_set(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 12. H17 Band0 TNR (IMX958) */
    RtlZeroMemory(blk, 0x18u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 1u);
    st = AppleIspT8142CommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_HIGH_STRENGTH));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 0u);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_MOD));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 0u);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x14u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_THRESH));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 120u << 8);
    T8142Put32(blk + 0x10u, 100u << 8);
    st = AppleIspT8142CommandSend(Device, 0x14u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_motion_history_start(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_temporal_filter_enable(blk, spc, 0u);
    st = AppleIspT8142CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 13. MASTER_SLAVE_SYNC_MODE_SET(0) */
    RtlZeroMemory(blk, 0x10u);
    T8142Put64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_MASTER_SLAVE_SYNC));
    T8142Put32(blk + 0x08u, 0u);
    T8142Put32(blk + 0x0cu, 0u);
    st = AppleIspT8142CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Stream Pools & Submit */

NTSTATUS AppleIspT8142StreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ const struct ntasi_isp_frame_geometry *Geometry)
{
    NTSTATUS st;

    if (Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;

    Device->Geometry = *Geometry;

    st = T8142SurfaceCreate(Device,
                            (ULONGLONG)NTASI_ISP_META_BUFFERS * NTASI_ISP_T8142_META_STRIDE,
                            &Device->MetaSurface);
    if (!NT_SUCCESS(st))
        goto fail;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        Device->MetaSlot[i].iova = Device->MetaSurface.Iova +
                                   (ULONGLONG)i * NTASI_ISP_T8142_META_STRIDE;
        Device->MetaSlot[i].submitted = false;
        Device->MetaSlot[i].held = false;
    }

    st = T8142SurfaceCreate(Device,
                            (ULONGLONG)NTASI_ISP_T8142_CAPMETA_BUFFERS *
                                NTASI_ISP_T8142_CAPMETA_STRIDE,
                            &Device->CapMetaSurface);
    if (!NT_SUCCESS(st))
        goto fail;

    for (ULONG i = 0; i < NTASI_ISP_T8142_CAPMETA_BUFFERS; ++i) {
        Device->CapMetaSlot[i].iova = Device->CapMetaSurface.Iova +
                                      (ULONGLONG)i * NTASI_ISP_T8142_CAPMETA_STRIDE;
        Device->CapMetaSlot[i].submitted = false;
        Device->CapMetaSlot[i].held = false;
    }

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
        st = T8142SurfaceCreate(Device, Geometry->total_size, &Device->Frame[i]);
        if (!NT_SUCCESS(st))
            goto fail;
        Device->FrameSlot[i].iova = Device->Frame[i].Iova;
        Device->FrameSlot[i].submitted = false;
        Device->FrameSlot[i].held = false;
    }

    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = TRUE;
    return STATUS_SUCCESS;

fail:
    AppleIspT8142StreamRelease(Device);
    return st;
}

VOID AppleIspT8142StreamRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    KIRQL irql;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlZeroMemory(Device->MetaSlot, sizeof(Device->MetaSlot));
    RtlZeroMemory(Device->CapMetaSlot, sizeof(Device->CapMetaSlot));
    RtlZeroMemory(Device->FrameSlot, sizeof(Device->FrameSlot));
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = FALSE;
    Device->CapturePin = NULL;
    KeReleaseSpinLock(&Device->StateLock, irql);

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        T8142SurfaceDestroy(Device, &Device->Frame[i]);
    T8142SurfaceDestroy(Device, &Device->CapMetaSurface);
    T8142SurfaceDestroy(Device, &Device->MetaSurface);
    RtlZeroMemory(&Device->Geometry, sizeof(Device->Geometry));

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspT8142StreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ BOOLEAN PreStart)
{
    if (!Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;

    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_BUF_H2T);
    if (!chan)
        return STATUS_DEVICE_NOT_READY;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_stream_slot meta[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot capmeta[NTASI_ISP_T8142_CAPMETA_BUFFERS];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_FRAME_BUFFERS];
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlCopyMemory(meta, Device->MetaSlot, sizeof(meta));
    RtlCopyMemory(capmeta, Device->CapMetaSlot, sizeof(capmeta));
    RtlCopyMemory(frames, Device->FrameSlot, sizeof(frames));
    KeReleaseSpinLock(&Device->StateLock, irql);

    PUCHAR raw = Device->CommandBlock;
    size_t rawLen = (size_t)Device->Layout.cmd_space;
    ULONG maxEntries = NTASI_ISP_META_BUFFERS + NTASI_ISP_T8142_CAPMETA_BUFFERS +
                       NTASI_ISP_FRAME_BUFFERS;
    size_t areaClear = NTASI_ISP_BUFLIST_HEADER_SIZE +
                       (size_t)maxEntries * NTASI_ISP_BUFLIST_ENTRY_SIZE;
    if (areaClear > rawLen)
        areaClear = rawLen;
    RtlZeroMemory(raw, areaClear);

    ULONG metaIdx[NTASI_ISP_META_BUFFERS];
    ULONG capIdx[NTASI_ISP_T8142_CAPMETA_BUFFERS];
    ULONG frameIdx[NTASI_ISP_FRAME_BUFFERS];
    ULONG nMeta = 0, nCap = 0, nFrame = 0, written = 0;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        if (meta[i].submitted || meta[i].iova == 0ULL)
            continue;
        struct ntasi_isp_buflist_entry e;
        RtlZeroMemory(&e, sizeof(e));
        e.iova[0] = meta[i].iova;
        e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        e.num_planes = 1u;
        e.pool_type = H17_POOL_META;
        ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
        metaIdx[nMeta++] = i;
    }

    if (!PreStart) {
        for (ULONG i = 0; i < NTASI_ISP_T8142_CAPMETA_BUFFERS; ++i) {
            if (capmeta[i].submitted || capmeta[i].iova == 0ULL)
                continue;
            struct ntasi_isp_buflist_entry e;
            RtlZeroMemory(&e, sizeof(e));
            e.iova[0] = capmeta[i].iova;
            e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
            e.num_planes = 1u;
            e.pool_type = H17_BUFLIST_POOL_CAPMETA;
            ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
            capIdx[nCap++] = i;
        }

        for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
            if (frames[i].submitted || frames[i].held || frames[i].iova == 0ULL)
                continue;
            struct ntasi_isp_buflist_entry e;
            RtlZeroMemory(&e, sizeof(e));
            for (ULONG p = 0; p < Device->Geometry.plane_count; ++p) {
                e.iova[p] = frames[i].iova + Device->Geometry.plane_offset[p];
                e.flags[p] = NTASI_ISP_BUFLIST_PLANE_FLAG;
            }
            e.num_planes = Device->Geometry.plane_count;
            e.pool_type = H17_POOL_RENDERED_SCL1;
            ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
            frameIdx[nFrame++] = i;
        }
    }

    NTSTATUS status = STATUS_SUCCESS;
    if (written == 0u)
        goto done;

    ntasi_isp_buflist_write_header(raw, rawLen, written);
    uint64_t reqLen = ntasi_isp_buflist_request_length(written);

    /* Commit before doorbell (firmware can return before ACKing submit) */
    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (ULONG i = 0; i < nMeta; ++i)  Device->MetaSlot[metaIdx[i]].submitted = true;
    for (ULONG i = 0; i < nCap; ++i)   Device->CapMetaSlot[capIdx[i]].submitted = true;
    for (ULONG i = 0; i < nFrame; ++i) Device->FrameSlot[frameIdx[i]].submitted = true;
    KeReleaseSpinLock(&Device->StateLock, irql);

    struct ntasi_isp_channel *mut =
        &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_BUF_H2T]];
    ULONG slot = mut->cursor;

    struct ntasi_isp_message req, rsp;
    ntasi_isp_stream_submit_request(&req, Device->CommandIova, reqLen);
    T8142WriteMsg(Device, mut, slot, &req);
    T8142RingDoorbell(Device, mut);

    status = STATUS_IO_TIMEOUT;
    ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG deadline100ns = start100ns + (ULONGLONG)NTASI_ISP_BUFFER_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0;
    for (;;) {
        T8142ReadMsg(Device, mut, slot, &rsp);
        if (T8142TxAcked(req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        AppleIspT8142ServiceChannels(Device);
        if (!PreStart)
            AppleIspT8142WdtKick(Device);
        if (KeQueryInterruptTime() >= deadline100ns)
            break;
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    if (NT_SUCCESS(status)) {
        mut->cursor = ntasi_isp_channel_next_cursor(mut->cursor, mut->num);
        Device->Telemetry.BuffersSubmitted += written;
    } else {
        Device->Telemetry.SubmitFailures++;
        T8142DartCaptureErrors(&Device->T8142);
    }

done:
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

VOID AppleIspT8142StreamHalt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    AppleIspPollStop(Device);
    if (!Device->Streaming)
        return;
    Device->Streaming = FALSE;

    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    size_t len = ntasi_isp_cmd_ch_stop(blk, spc, 0u);
    if (len)
        (VOID)AppleIspT8142CommandSend(Device, (ULONG)len, 0u);

    len = ntasi_isp_cmd_ch_buffer_return(blk, spc, 0u);
    if (len)
        (VOID)AppleIspT8142CommandSend(Device, (ULONG)len, 0u);

    for (ULONG w = 0; w < 100u; ++w) {
        ULONG out = 0;
        KIRQL irql;
        AppleIspT8142ServiceChannels(Device);
        KeAcquireSpinLock(&Device->StateLock, &irql);
        for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
            out += Device->FrameSlot[i].submitted ? 1u : 0u;
        for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i)
            out += Device->MetaSlot[i].submitted ? 1u : 0u;
        for (ULONG i = 0; i < NTASI_ISP_T8142_CAPMETA_BUFFERS; ++i)
            out += Device->CapMetaSlot[i].submitted ? 1u : 0u;
        KeReleaseSpinLock(&Device->StateLock, irql);
        if (out == 0u)
            break;
        AppleIspDelayMs(1);
    }
}

/* ----------------------------------------------------- Cold Stop & Teardown */

VOID AppleIspT8142Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8142_STATE *s = &Device->T8142;

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive &&
        Device->CommandBlock && s->Gpio) {
        size_t len = ntasi_isp_cmd_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
        if (len)
            (VOID)AppleIspT8142CommandSend(Device, (ULONG)len, (ULONG)len);

        /* POWER_DOWN is posted (CISP_POST_INOUT) and answered in GPIO[0] == 0x8042006 */
        T8142Wr32(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_REQUEST);
        len = ntasi_isp_cmd_power_down(Device->CommandBlock, (size_t)Device->Layout.cmd_space);
        if (len && ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO)) {
            struct ntasi_isp_channel *mut =
                &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
            struct ntasi_isp_message req;
            ntasi_isp_cisp_request(&req, Device->CommandIova, (ULONG)len, (ULONG)len);
            T8142WriteMsg(Device, mut, mut->cursor, &req);
            T8142RingDoorbell(Device, mut);
        }
        (VOID)T8142PollGpio(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    }

    if (s->Mbox) {
        T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE,  0u);
        T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE1, 0u);
        T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ENABLE2, 0u);
        T8142Wr32(s->Mbox, T8142_MBOX_IRQ_ROUTE,   0u);
    }
    if (s->Gpio)
        T8142Wr32(s->Gpio, 4u, NTASI_ISP_FW_MARKER_IRQ_TEARDOWN);

    if (s->CoprocStarted && s->Coproc) {
        for (ULONG i = 0; i < 200u; ++i) {
            if ((T8142Rd32(s->Coproc, T8142_COPROC_STATUS) & T8142_COPROC_IN_WFI) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        /* Quiesce coprocessor before powering off domains (ISP17a requirement) */
        T8142Wr32(s->Coproc, T8142_COPROC_QUIESCE, T8142_COPROC_QUIESCED);
        for (ULONG i = 0; i < 50u; ++i) {
            if ((T8142Rd32(s->Coproc, T8142_COPROC_QUIESCE) & T8142_COPROC_QUIESCED) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        s->CoprocStarted = FALSE;
    }

    if (s->PmgrSubUp && s->Pmgr) {
        for (ULONG i = RTL_NUMBER_OF(g_T8142SubDomains); i > 0u; --i)
            (VOID)T8142PmgrSet(s->Pmgr, g_T8142SubDomains[i - 1u], NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSubUp = FALSE;
    }

    /* Release stream, shared, and boot surfaces while DART/isp_sys still valid */
    AppleIspT8142StreamRelease(Device);
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        T8142SurfaceDestroy(Device, &Device->SharedSurface[i]);
        T8142FreeChunkList(&s->SharedChunks[i]);
    }
    Device->SharedSurfaceCount = 0;
    T8142SurfaceDestroy(Device, &Device->ExtraSurface);
    T8142FreeChunkList(&s->ExtraChunks);
    T8142SurfaceDestroy(Device, &Device->DataSurface);
    T8142SurfaceDestroy(Device, &Device->IpcSurface);
    Device->CommandBlock = NULL;
    Device->CommandIova = 0;

    T8142DartDeactivateAndFree(s);

    if (s->PmgrSysUp && s->Pmgr) {
        (VOID)T8142PmgrSet(s->Pmgr, T8142_PS_ISP_SYS, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSysUp = FALSE;
    }

    /* Restore pristine __DATA so a subsequent reload/reboot finds clean firmware */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }
}
