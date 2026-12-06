/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT6031.c -- Apple M3 Max (T6031 / J516c) ISP15 + Sony IMX558 backend.
 *
 * Register layouts, PMGR power sequence, 4-level T8110 DART + DAPF setup,
 * legacy 0x180-byte 3-stage boot handshake, and legacy CISP command order
 * follow Linux drivers/media/platform/apple/isp/ (apple_isp_hw_t6031) and
 * arch/arm64/boot/dts/apple/t6031-die0.dtsi.
 */

#include "AppleIsp.h"

/*
 * Optional IMX558 ISP calibration setfile extracted from the user's own macOS
 * installation (not redistributed in source control).
 */
static const PCWSTR g_T6031Imx558SetfilePaths[3] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_1921_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_1921_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx558-setfile.bin",
};

/* ----------------------------------------------------- Hardware Definitions */

/* PMGR sub-domain offsets relative to PmgrSub (PA 0x292284008, length 0x4c) */
#define T6031_PS_SUB_CPU           0x00u /* +0x4008 ps_isp_cpu */
#define T6031_PS_SUB_FE            0x28u /* +0x4030 ps_isp_fe */
#define T6031_PS_SUB_DPRX          0x30u /* +0x4038 ps_dprx */
#define T6031_PS_SUB_SECURE        0x38u /* +0x4040 ps_isp_secure */
#define T6031_PS_SUB_BE            0x40u /* +0x4048 ps_isp_be */
#define T6031_PS_SUB_CLR           0x48u /* +0x4050 ps_isp_clr */

static const ULONG g_T6031SubDomains[] = {
    T6031_PS_SUB_CPU,
    T6031_PS_SUB_FE,
    T6031_PS_SUB_DPRX,
    T6031_PS_SUB_SECURE,
    T6031_PS_SUB_BE,
    T6031_PS_SUB_CLR,
};

/* ISP15 legacy coprocessor registers within 0x38c000000 (length 0x2000000) */
#define T6031_COPROC_FABRIC_0      0x0000738u
#define T6031_COPROC_FABRIC_1      0x0000798u
#define T6031_COPROC_FABRIC_2      0x00007f8u
#define T6031_COPROC_FABRIC_3      0x0000858u
#define T6031_COPROC_DRAIN_0       0x0000818u
#define T6031_COPROC_DRAIN_1       0x000081cu
#define T6031_COPROC_EDPRCR        0x1010310u
#define T6031_COPROC_CONTROL       0x1400044u
#define T6031_COPROC_STATUS        0x1400048u
#define T6031_COPROC_IRQ_MASK_0    0x1400a00u
#define T6031_COPROC_IRQ_MASK_1    0x1400a04u
#define T6031_COPROC_IRQ_MASK_2    0x1400a08u
#define T6031_COPROC_IRQ_MASK_3    0x1400a0cu
#define T6031_COPROC_IRQ_MASK_4    0x1400a10u
#define T6031_COPROC_IRQ_MASK_5    0x1400a14u
#define T6031_COPROC_START         0x10u
#define T6031_COPROC_IN_WFI        0x3u

/* Mbox / GPIO / Mbox2 registers inside combined 4 KiB page 0x38e4c4000 */
#define T6031_MBOX_IRQ_INT         0x00u
#define T6031_MBOX_IRQ_ENABLE      0x08u /* ISP_MBOX_IRQ_ENABLE_T6031 */
#define T6031_GPIO_CLOCK_EN        0x20u
#define T6031_MBOX2_DOORBELL       0x00u
#define T6031_MBOX2_ACK            0x0cu

/* T8110 DART registers (dart,t8110, 4-level page tables) */
#define T6031_DART_PARAMS3         0x08u
#define T6031_DART_TLB_CMD         0x80u
#define T6031_DART_TLB_CMD_BUSY    (1u << 31)
#define T6031_DART_TLB_OP_SID      (1u << 8)
#define T6031_DART_ERROR           0x100u
#define T6031_DART_ERROR_ADDR_LO   0x170u
#define T6031_DART_ERROR_ADDR_HI   0x174u
#define T6031_DART_PROTECT         0x200u
#define T6031_DART_ENABLE_STREAMS  0xc00u
#define T6031_DART_DISABLE_STREAMS 0xc20u
#define T6031_DART_TCR_BASE        0x1000u
#define T6031_DART_TTBR_BASE       0x1400u
#define T6031_DART_TCR_TRANSLATE   (1u << 0)
#define T6031_DART_TCR_FOUR_LEVEL  (1u << 3)
#define T6031_DART_TTBR_VALID      (1u << 0)

/* DAPF slice layout at 0x38e4ac000 */
#define T6031_DAPF_STRIDE          0x40u
#define T6031_DAPF_CTRL0           0x00u
#define T6031_DAPF_CTRL1           0x04u
#define T6031_DAPF_START           0x08u
#define T6031_DAPF_END             0x10u
#define T6031_DAPF_CTRL2           0x20u

/* Legacy CISP opcodes not defined in AppleIspCmdCore.h */
#define T6031_CMD_TNR_STOP         0xc101u
#define T6031_CMD_MOTION_HIST_STOP 0xc103u
#define T6031_CMD_TNR_DISABLE      0xc114u

#define T6031_POOL_META            0x0u
#define T6031_POOL_META_CAPTURE    0x8u
#define T6031_POOL_RENDERED_SCL1   0x9u

#define T6031_BOOTARGS_SIZE        0x180u
#define T6031_SHARED_CEILING       0x10000000ULL

/* ----------------------------------------------------- Little-endian helpers */

static __forceinline void T6031Put32(_Out_writes_bytes_(4) PUCHAR P, _In_ ULONG V)
{
    P[0] = (UCHAR)(V & 0xffu);
    P[1] = (UCHAR)((V >> 8) & 0xffu);
    P[2] = (UCHAR)((V >> 16) & 0xffu);
    P[3] = (UCHAR)((V >> 24) & 0xffu);
}

static __forceinline void T6031Put64(_Out_writes_bytes_(8) PUCHAR P, _In_ ULONGLONG V)
{
    T6031Put32(P, (ULONG)(V & 0xffffffffULL));
    T6031Put32(P + 4, (ULONG)(V >> 32));
}

static __forceinline ULONG T6031Rd32(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline VOID T6031Wr32(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T6031Rd64(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off));
}

static __forceinline VOID T6031Wr64(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONGLONG Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T6031AlignUp(_In_ ULONGLONG Val, _In_ ULONGLONG Align)
{
    return (Val + Align - 1ULL) & ~(Align - 1ULL);
}

static VOID T6031AppendLog(_Inout_ APPLE_ISP_T6031_STATE *S,
                           _In_reads_bytes_(Len) const CHAR *Text,
                           _In_ ULONG Len)
{
    if (!Text || Len == 0u)
        return;
    for (ULONG i = 0; i < Len; ++i) {
        CHAR c = Text[i];
        if (c == '\0')
            continue;
        if (S->FwLogLen + 1u >= NTASI_ISP_T6031_FWLOG_MAX) {
            const ULONG keep = NTASI_ISP_T6031_FWLOG_MAX / 2u;
            RtlMoveMemory(S->FwLog, S->FwLog + (S->FwLogLen - keep), keep);
            S->FwLogLen = keep;
        }
        S->FwLog[S->FwLogLen++] = c;
    }
    S->FwLog[S->FwLogLen] = '\0';
}

static VOID T6031LogStr(_Inout_ APPLE_ISP_T6031_STATE *S, _In_z_ const CHAR *Str)
{
    ULONG len = 0;
    while (Str && Str[len])
        len++;
    T6031AppendLog(S, Str, len);
}

static VOID T6031LogHex(_Inout_ APPLE_ISP_T6031_STATE *S, _In_ ULONGLONG Val)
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
    T6031AppendLog(S, rev, n);
}

/* ----------------------------------------------------- Setfile Disk Loader */

static BOOLEAN T6031SetfileIsImx558(_In_reads_bytes_(Len) const uint8_t *Buf,
                                    _In_ ULONG Len)
{
    if (!Buf || Len < NTASI_ISP_SETFILE_MIN_SIZE)
        return FALSE;
    ULONG beMagic = ((ULONG)Buf[0] << 24) |
                    ((ULONG)Buf[1] << 16) |
                    ((ULONG)Buf[2] << 8) |
                    (ULONG)Buf[3];
    return (beMagic == NTASI_ISP_T6031_SETFILE_MAGIC_BE) ? TRUE : FALSE;
}

static NTSTATUS T6031ReadSetfileFromDisk(_In_ PNTASI_ISP_DEVICE Device,
                                         _Out_ ULONG *OutSize)
{
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    *OutSize = 0u;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->DataSurface.Virtual ||
        Device->DataSurface.Size < NTASI_ISP_SETFILE_MIN_SIZE)
        return STATUS_INVALID_DEVICE_STATE;

    for (ULONG i = 0u; i < RTL_NUMBER_OF(g_T6031Imx558SetfilePaths); ++i) {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        FILE_STANDARD_INFORMATION fsi;
        HANDLE hFile = NULL;
        NTSTATUS st;
        ULONG fileBytes;

        RtlInitUnicodeString(&path, g_T6031Imx558SetfilePaths[i]);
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
        RtlZeroMemory(Device->DataSurface.Virtual, (SIZE_T)Device->DataSurface.Size);
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb,
                        Device->DataSurface.Virtual, fileBytes, NULL, NULL);
        ZwClose(hFile);
        if (!NT_SUCCESS(st) || iosb.Information != fileBytes) {
            lastStatus = NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
            continue;
        }

        if (!T6031SetfileIsImx558((const uint8_t *)Device->DataSurface.Virtual, fileBytes)) {
            NTASI_ISP_ERR("T6031 setfile candidate %lu rejected (bad IMX558 magic)", i);
            lastStatus = STATUS_INVALID_IMAGE_FORMAT;
            continue;
        }

        /* Legacy ISP15 setfile takes NO H17 lens-shading stride fixup */
        *OutSize = fileBytes;
        return STATUS_SUCCESS;
    }

    return lastStatus;
}

/* ----------------------------------------------------- Detection & Mapping */

BOOLEAN AppleIspT6031Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return FALSE;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            return ((ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T6031_COPROC_PA)
                       ? TRUE
                       : FALSE;
        }
    }
    return FALSE;
}

static PUCHAR T6031MapPa(_In_ PHYSICAL_ADDRESS Pa, _In_ SIZE_T Len)
{
    return (PUCHAR)MmMapIoSpaceEx(Pa, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

NTSTATUS AppleIspT6031MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    PHYSICAL_ADDRESS memPa[9];
    SIZE_T memLen[9];
    ULONG memCount = 0;

    if (Translated == NULL || Translated->Count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(memPa, sizeof(memPa));
    RtlZeroMemory(memLen, sizeof(memLen));

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            if (memCount < 9u) {
                memPa[memCount] = d->u.Memory.Start;
                memLen[memCount] = (SIZE_T)d->u.Memory.Length;
            }
            memCount++;
        } else if (d->Type == CmResourceTypeInterrupt && Device->Gsiv == 0u) {
            Device->Gsiv = d->u.Interrupt.Vector;
            Device->InterruptLevel = (KIRQL)d->u.Interrupt.Level;
            Device->InterruptAffinity = d->u.Interrupt.Affinity;
            Device->InterruptLatched = (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
            Device->Telemetry.Gsiv = Device->Gsiv;
        }
    }

    if (memCount < 9u) {
        NTASI_ISP_ERR("T6031: expected 9 memory windows in _CRS, got %lu", memCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (memLen[0] < 0x1400b00u || memLen[1] < 0x500u ||
        memLen[2] < 0x2000u || memLen[3] < 0x2000u || memLen[4] < 0x2000u ||
        memLen[5] < 0x400u || memLen[6] < 4u || memLen[7] < 0x4cu || memLen[8] < 4u) {
        NTASI_ISP_ERR("T6031: _CRS window length too small");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    s->Coproc     = T6031MapPa(memPa[0], memLen[0]); s->CoprocLen   = memLen[0];
    s->MboxPage   = T6031MapPa(memPa[1], memLen[1]); s->MboxPageLen = memLen[1];
    s->Dart[0]    = T6031MapPa(memPa[2], memLen[2]); s->DartLen[0]  = memLen[2];
    s->Dart[1]    = T6031MapPa(memPa[3], memLen[3]); s->DartLen[1]  = memLen[3];
    s->Dart[2]    = T6031MapPa(memPa[4], memLen[4]); s->DartLen[2]  = memLen[4];
    s->Dapf       = T6031MapPa(memPa[5], memLen[5]); s->DapfLen     = memLen[5];
    s->PmgrSys    = T6031MapPa(memPa[6], memLen[6]); s->PmgrSysLen  = memLen[6];
    s->PmgrSub    = T6031MapPa(memPa[7], memLen[7]); s->PmgrSubLen  = memLen[7];
    s->PmgrSens   = T6031MapPa(memPa[8], memLen[8]); s->PmgrSensLen = memLen[8];

    if (!s->Coproc || !s->MboxPage || !s->Dart[0] || !s->Dart[1] || !s->Dart[2] ||
        !s->Dapf || !s->PmgrSys || !s->PmgrSub || !s->PmgrSens) {
        AppleIspT6031UnmapResources(Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    s->Mbox  = s->MboxPage;
    s->Gpio  = s->MboxPage + NTASI_ISP_T6031_GPIO_OFF;
    s->Mbox2 = s->MboxPage + NTASI_ISP_T6031_MBOX2_OFF;
    s->ResourcesMapped = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleIspT6031UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;

    if (s->Coproc)   { MmUnmapIoSpace(s->Coproc,   s->CoprocLen);   s->Coproc = NULL; }
    if (s->MboxPage) { MmUnmapIoSpace(s->MboxPage, s->MboxPageLen); s->MboxPage = NULL; s->Mbox = NULL; s->Gpio = NULL; s->Mbox2 = NULL; }
    for (ULONG i = 0; i < 3u; ++i) {
        if (s->Dart[i]) { MmUnmapIoSpace(s->Dart[i], s->DartLen[i]); s->Dart[i] = NULL; }
    }
    if (s->Dapf)     { MmUnmapIoSpace(s->Dapf,     s->DapfLen);     s->Dapf = NULL; }
    if (s->PmgrSys)  { MmUnmapIoSpace(s->PmgrSys,  s->PmgrSysLen);  s->PmgrSys = NULL; }
    if (s->PmgrSub)  { MmUnmapIoSpace(s->PmgrSub,  s->PmgrSubLen);  s->PmgrSub = NULL; }
    if (s->PmgrSens) { MmUnmapIoSpace(s->PmgrSens, s->PmgrSensLen); s->PmgrSens = NULL; }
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

/* ----------------------------------------------------- ISR & PMGR Helpers */

BOOLEAN AppleIspT6031IsrAck(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    if (!s->Mbox || !s->Mbox2 || !s->PmgrSubUp)
        return FALSE;
    ULONG pending = T6031Rd32(s->Mbox, T6031_MBOX_IRQ_INT);
    if (pending == 0u)
        return FALSE;
    T6031Wr32(s->Mbox2, T6031_MBOX2_ACK, pending);
    KeInsertQueueDpc(&Device->Dpc, NULL, NULL);
    return TRUE;
}

static NTSTATUS T6031PmgrSet(_In_ PUCHAR Base, _In_ ULONG Offset, _In_ ULONG Target)
{
    ULONG val = T6031Rd32(Base, Offset);
    val = (val & ~0x0fu) | (Target & 0x0fu);
    T6031Wr32(Base, Offset, val);

    for (ULONG i = 0; i < 2000u; ++i) {
        val = T6031Rd32(Base, Offset);
        if (((val >> 4) & 0x0fu) == (Target & 0x0fu))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(10);
    }
    NTASI_ISP_ERR("T6031 PMGR+%04lx failed target %lu (reg=%08lx)", Offset, Target, val);
    return STATUS_DEVICE_POWER_FAILURE;
}

/* ----------------------------------------------------- Live ADT Discovery */

static NTSTATUS T6031LoadAdtAndSnapshot(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    PHYSICAL_ADDRESS adtPa;

    if (s->Adt.Valid && s->Adt.IspFound && s->PristineData != NULL)
        return STATUS_SUCCESS;

    /* ARM64: map EL2 ADT cacheable (PAGE_READONLY) to avoid alignment faults */
    adtPa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    PUCHAR adtMap = (PUCHAR)MmMapIoSpaceEx(adtPa, APPLE_ADT_MAP_BYTES_LARGE, PAGE_READONLY);
    if (adtMap == NULL) {
        NTASI_ISP_ERR("T6031: failed to map Aura EL2 ADT at 0x%I64x", APPLE_ADT_AURA_EL2_PA);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(&s->Adt, sizeof(s->Adt));
    int ok = AppleAdtParseBuffer(adtMap, APPLE_ADT_MAP_BYTES_LARGE, APPLE_ADT_AURA_EL2_PA, &s->Adt);
    MmUnmapIoSpace(adtMap, APPLE_ADT_MAP_BYTES_LARGE);

    if (!ok || !s->Adt.Valid || !s->Adt.IspFound) {
        NTASI_ISP_ERR("T6031: live ADT missing /arm-io/isp0 segment-ranges");
        T6031LogStr(s, "ADT_MISSING\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (s->Adt.IspPlatformId == 0u)
        s->Adt.IspPlatformId = NTASI_ISP_T6031_PLATFORM_ID;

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

    T6031LogStr(s, "ADT plat=0x"); T6031LogHex(s, s->Adt.IspPlatformId);
    T6031LogStr(s, " T=0x"); T6031LogHex(s, s->Adt.IspText.Phys);
    T6031LogStr(s, "+0x"); T6031LogHex(s, s->Adt.IspText.Size);
    T6031LogStr(s, " D=0x"); T6031LogHex(s, s->Adt.IspData.Phys);
    T6031LogStr(s, "+0x"); T6031LogHex(s, s->Adt.IspData.Size);
    T6031LogStr(s, " dapf=0x"); T6031LogHex(s, s->Adt.IspDapfCount);
    T6031LogStr(s, "\n");
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- 4-Level T8110 DART & DAPF */

static VOID T6031DartFlushSid0(_Inout_ APPLE_ISP_T6031_STATE *S)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = S->Dart[d];
        if (!dart)
            continue;
        T6031Wr32(dart, T6031_DART_TLB_CMD,
                  T6031_DART_TLB_CMD_BUSY | T6031_DART_TLB_OP_SID | 0u);
        for (ULONG tries = 0; tries < 2000u; ++tries) {
            if ((T6031Rd32(dart, T6031_DART_TLB_CMD) & T6031_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(5);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static VOID T6031DartCaptureErrors(_Inout_ APPLE_ISP_T6031_STATE *S)
{
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        ULONG err = T6031Rd32(S->Dart[d], T6031_DART_ERROR);
        S->DartErr[d] = err;
        if (err != 0u) {
            ULONG lo = T6031Rd32(S->Dart[d], T6031_DART_ERROR_ADDR_LO);
            ULONG hi = T6031Rd32(S->Dart[d], T6031_DART_ERROR_ADDR_HI);
            T6031LogStr(S, "DART"); T6031LogHex(S, d);
            T6031LogStr(S, " ERR=0x"); T6031LogHex(S, err);
            T6031LogStr(S, " @0x"); T6031LogHex(S, ((ULONGLONG)hi << 32) | lo);
            T6031LogStr(S, "\n");
            NTASI_ISP_ERR("T6031 DART%lu FAULT status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
    }
}

static NTSTATUS T6031DartAllocTable(_Out_ PVOID *OutAlloc,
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

static NTSTATUS T6031DartGetL1(_Inout_ APPLE_ISP_T6031_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL1)
{
    *OutL1 = NULL;
    if (L0Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1[i].L0Index == L0Idx) {
            *OutL1 = S->L1[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L1Count >= NTASI_ISP_T6031_L1_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    NTSTATUS st = T6031DartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L1[S->L1Count].Allocation = alloc;
    S->L1[S->L1Count].Table = tbl;
    S->L1[S->L1Count].L0Index = L0Idx;
    S->L1Count++;

    KeMemoryBarrier();
    S->L0[L0Idx] = desc;
    KeMemoryBarrier();
    *OutL1 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6031DartGetL2(_Inout_ APPLE_ISP_T6031_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ ULONG L1Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL2)
{
    *OutL2 = NULL;
    if (L0Idx >= 2048u || L1Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].L0Index == L0Idx && S->L2[i].L1Index == L1Idx) {
            *OutL2 = S->L2[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L2Count >= NTASI_ISP_T6031_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    volatile ULONGLONG *l1 = NULL;
    NTSTATUS st = T6031DartGetL1(S, L0Idx, TRUE, &l1);
    if (!NT_SUCCESS(st))
        return st;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    st = T6031DartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L2[S->L2Count].Allocation = alloc;
    S->L2[S->L2Count].Table = tbl;
    S->L2[S->L2Count].L0Index = L0Idx;
    S->L2[S->L2Count].L1Index = L1Idx;
    S->L2Count++;

    KeMemoryBarrier();
    l1[L1Idx] = desc;
    KeMemoryBarrier();
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6031DartMapRange(_Inout_ APPLE_ISP_T6031_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ uint64_t ExtraFlags)
{
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T6031DartGetL2(S, l0Idx, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    if (S->DartActive)
        T6031DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T6031DartUnmapRange(_Inout_ APPLE_ISP_T6031_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L0 || Size == 0ULL)
        return;
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T6031DartGetL2(S, l0Idx, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }
    if (S->DartActive)
        T6031DartFlushSid0(S);
}

static VOID T6031FreeChunkList(_Inout_ APPLE_ISP_T6031_CHUNK_LIST *List)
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

static NTSTATUS T6031AllocChunkedAtIova(_Inout_ APPLE_ISP_T6031_STATE *S,
                                        _In_ ULONGLONG Iova,
                                        _In_ ULONGLONG AlignedSize,
                                        _Inout_ APPLE_ISP_T6031_CHUNK_LIST *Chunks)
{
    PHYSICAL_ADDRESS low, high, bound;
    const ULONGLONG maxChunk = 256ULL * 1024ULL;
    ULONG maxChunks = (ULONG)((AlignedSize + NTASI_ISP_DART_PAGE_SIZE - 1ULL) /
                              NTASI_ISP_DART_PAGE_SIZE);
    if (maxChunks > NTASI_ISP_T6031_MAX_CHUNKS)
        maxChunks = NTASI_ISP_T6031_MAX_CHUNKS;

    RtlZeroMemory(Chunks, sizeof(*Chunks));
    Chunks->Alloc = (PVOID *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             maxChunks * sizeof(PVOID),
                                             NTASI_ISP_POOL_TAG);
    Chunks->AllocSize = (SIZE_T *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  maxChunks * sizeof(SIZE_T),
                                                  NTASI_ISP_POOL_TAG);
    if (!Chunks->Alloc || !Chunks->AllocSize) {
        T6031FreeChunkList(Chunks);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    BOOLEAN prevActive = S->DartActive;
    S->DartActive = FALSE;

    ULONGLONG mapped = 0;
    NTSTATUS st = STATUS_SUCCESS;
    while (mapped < AlignedSize) {
        if (Chunks->Count >= maxChunks) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        ULONGLONG rem = AlignedSize - mapped;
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
        ULONGLONG alignedPa = T6031AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
        SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
        RtlZeroMemory((PUCHAR)raw + delta, (SIZE_T)want);

        st = T6031DartMapRange(S, Iova + mapped, alignedPa, want, 0ULL);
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
    S->DartActive = prevActive;
    if (!NT_SUCCESS(st)) {
        if (mapped > 0ULL)
            T6031DartUnmapRange(S, Iova, mapped);
        T6031FreeChunkList(Chunks);
        return st;
    }

    if (prevActive)
        T6031DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T6031ProgramDapf(_Inout_ APPLE_ISP_T6031_STATE *S)
{
    if (!S->Dapf || S->Adt.IspDapfCount == 0u)
        return;

    for (ULONG i = 0; i < S->Adt.IspDapfCount && i < 16u; ++i) {
        ULONG off = i * T6031_DAPF_STRIDE;
        ULONG r0  = S->Adt.IspDapf[i].R0 ? S->Adt.IspDapf[i].R0 : 0x31u;
        ULONG r4  = S->Adt.IspDapf[i].R4;
        ULONG r20 = S->Adt.IspDapf[i].R20 ? S->Adt.IspDapf[i].R20 : 1u;
        T6031Wr32(S->Dapf, off + T6031_DAPF_CTRL1, r4);
        T6031Wr64(S->Dapf, off + T6031_DAPF_START, S->Adt.IspDapf[i].Start);
        T6031Wr64(S->Dapf, off + T6031_DAPF_END,   S->Adt.IspDapf[i].End);
        T6031Wr32(S->Dapf, off + T6031_DAPF_CTRL0, r0);
        T6031Wr32(S->Dapf, off + T6031_DAPF_CTRL2, r20);
    }
    __dsb(_ARM64_BARRIER_SY);

    /* Log readback of slice 0 to verify DAPF is unlocked */
    ULONG rb0 = T6031Rd32(S->Dapf, T6031_DAPF_CTRL0);
    ULONGLONG rbs = T6031Rd64(S->Dapf, T6031_DAPF_START);
    T6031LogStr(S, "DAPF0 c0=0x"); T6031LogHex(S, rb0);
    T6031LogStr(S, " s=0x"); T6031LogHex(S, rbs);
    T6031LogStr(S, "\n");
}

static NTSTATUS T6031DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    NTSTATUS st;

    if (!s->L0) {
        st = T6031DartAllocTable(&s->L0Alloc, &s->L0, &s->L0Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }

    ULONGLONG textIova = (s->Adt.IspText.Iova < NTASI_ISP_T6031_IOVA_BASE)
                             ? (NTASI_ISP_T6031_IOVA_BASE + s->Adt.IspText.Iova)
                             : s->Adt.IspText.Iova;
    ULONGLONG dataIova = (s->Adt.IspData.Iova < NTASI_ISP_T6031_IOVA_BASE)
                             ? (NTASI_ISP_T6031_IOVA_BASE + s->Adt.IspData.Iova)
                             : s->Adt.IspData.Iova;

    st = T6031DartMapRange(s, textIova, s->Adt.IspText.Phys,
                           T6031AlignUp(s->Adt.IspText.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    st = T6031DartMapRange(s, dataIova, s->Adt.IspData.Phys,
                           T6031AlignUp(s->Adt.IspData.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    /* Allocate & map chunked heap tail [dataTop, 0x100_0100_0000) */
    ULONGLONG dataTop = T6031AlignUp(dataIova + s->Adt.IspData.Size,
                                     NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG heapTopIova = NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_HEAP_TOP;
    if (dataTop < heapTopIova) {
        ULONGLONG tailSize = heapTopIova - dataTop;
        if (s->MainTailChunks.Count == 0u) {
            st = T6031AllocChunkedAtIova(s, dataTop, tailSize, &s->MainTailChunks);
            if (!NT_SUCCESS(st))
                return st;
            s->MainTailIova = dataTop;
            s->MainTailSize = tailSize;
        }
    }

    /* Program all three T8110 DARTs in 4-level mode (SID 0) */
    ULONG ttbrVal = (ULONG)(((s->L0Phys >> 14) << 2) | T6031_DART_TTBR_VALID);
    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = s->Dart[d];
        ULONG prot = T6031Rd32(dart, T6031_DART_PROTECT);
        ULONG p3   = T6031Rd32(dart, T6031_DART_PARAMS3);
        if (d == 0u) {
            T6031LogStr(s, "DART0 p3=0x"); T6031LogHex(s, p3);
            T6031LogStr(s, " prot=0x"); T6031LogHex(s, prot);
            T6031LogStr(s, " l0=0x"); T6031LogHex(s, s->L0Phys);
            T6031LogStr(s, "\n");
        }

        T6031Wr32(dart, T6031_DART_TCR_BASE + 0u, 0u);
        T6031Wr32(dart, T6031_DART_TTBR_BASE + 0u, 0u);
        T6031Wr32(dart, T6031_DART_TTBR_BASE + 0u, ttbrVal);
        T6031Wr32(dart, T6031_DART_TCR_BASE + 0u,
                  T6031_DART_TCR_FOUR_LEVEL | T6031_DART_TCR_TRANSLATE);

        ULONG en = T6031Rd32(dart, T6031_DART_ENABLE_STREAMS);
        T6031Wr32(dart, T6031_DART_ENABLE_STREAMS, en | 1u);
    }

    s->DartActive = TRUE;
    T6031DartFlushSid0(s);
    T6031ProgramDapf(s);

    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T6031DartDeactivateAndFree(_Inout_ APPLE_ISP_T6031_STATE *S)
{
    if (S->DartActive && S->PmgrSysUp) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            T6031Wr32(dart, T6031_DART_DISABLE_STREAMS, 1u);
            T6031Wr32(dart, T6031_DART_TCR_BASE, 0u);
            T6031Wr32(dart, T6031_DART_TTBR_BASE, 0u);
        }
        T6031DartFlushSid0(S);
        S->DartActive = FALSE;
    }

    if (S->MainTailChunks.Count > 0u) {
        T6031FreeChunkList(&S->MainTailChunks);
        S->MainTailIova = 0;
        S->MainTailSize = 0;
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

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L1[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L1, sizeof(S->L1));
    S->L1Count = 0;

    if (S->L0Alloc) {
        MmFreeContiguousMemorySpecifyCache(S->L0Alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        S->L0Alloc = NULL;
        S->L0 = NULL;
        S->L0Phys = 0;
    }
}

/* ----------------------------------------------------- Surface Allocation */

static NTSTATUS T6031SurfaceCreateChunked(_Inout_ PNTASI_ISP_DEVICE Device,
                                          _In_ ULONGLONG Size,
                                          _Out_ PNTASI_ISP_SURFACE Surface,
                                          _Inout_ APPLE_ISP_T6031_CHUNK_LIST *Chunks)
{
    ULONGLONG alignedSize = T6031AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;

    RtlZeroMemory(Surface, sizeof(*Surface));
    RtlZeroMemory(Chunks, sizeof(*Chunks));
    if (alignedSize == 0ULL)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS st = T6031AllocChunkedAtIova(&Device->T6031, iova, alignedSize, Chunks);
    if (!NT_SUCCESS(st)) {
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        return st;
    }

    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS T6031SurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ ULONGLONG Size,
                                   _Out_ PNTASI_ISP_SURFACE Surface)
{
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = T6031AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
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
    ULONGLONG alignedPa = T6031AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
    SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
    PVOID virt = (PUCHAR)raw + delta;
    RtlZeroMemory(virt, (SIZE_T)alignedSize);
    __dsb(_ARM64_BARRIER_SY);

    st = T6031DartMapRange(&Device->T6031, iova, alignedPa, alignedSize, 0ULL);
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

static VOID T6031SurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                                _Inout_ PNTASI_ISP_SURFACE Surface)
{
    if (Surface->Mapped) {
        T6031DartUnmapRange(&Device->T6031, Surface->Iova, Surface->Size);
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

static PUCHAR T6031RingSlot(_In_ PNTASI_ISP_DEVICE Device,
                            _In_ const struct ntasi_isp_channel *Ch,
                            _In_ ULONG Idx)
{
    return (PUCHAR)Device->IpcSurface.Virtual +
           ntasi_isp_channel_message_offset(Ch, Idx);
}

static VOID T6031RingDoorbell(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ const struct ntasi_isp_channel *Ch)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    T6031Wr32(Device->T6031.Mbox2, T6031_MBOX2_DOORBELL, Ch->doorbell);
}

static VOID T6031ReadMsg(_In_ PNTASI_ISP_DEVICE Device,
                         _In_ const struct ntasi_isp_channel *Ch,
                         _In_ ULONG Idx,
                         _Out_ struct ntasi_isp_message *Msg)
{
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_decode(T6031RingSlot(Device, Ch, Idx), Msg);
}

static VOID T6031WriteMsg(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Ch,
                          _In_ ULONG Idx,
                          _In_ const struct ntasi_isp_message *Msg)
{
    PUCHAR slot = T6031RingSlot(Device, Ch, Idx);
    ntasi_isp_message_encode_tail(slot, Msg);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_encode_arg0(slot, Msg->arg[0]);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
}

static BOOLEAN T6031TxAcked(_In_ ULONGLONG SentArg0, _In_ ULONGLONG RspArg0)
{
    return RspArg0 == (SentArg0 | NTASI_ISP_IPC_FLAG_ACK);
}

static PVOID T6031ResolveIova(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ ULONGLONG Iova,
                              _In_ ULONGLONG Size)
{
    const NTASI_ISP_SURFACE *surfs[4] = {
        &Device->IpcSurface, &Device->DataSurface,
        &Device->ExtraSurface, &Device->MetaSurface
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(surfs); ++i) {
        if (surfs[i]->Virtual && Iova >= surfs[i]->Iova &&
            Iova - surfs[i]->Iova < surfs[i]->Size &&
            Size <= surfs[i]->Size - (Iova - surfs[i]->Iova))
            return (PUCHAR)surfs[i]->Virtual + (Iova - surfs[i]->Iova);
    }
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &Device->SharedSurface[i];
        if (sf->Virtual && Iova >= sf->Iova &&
            Iova - sf->Iova < sf->Size &&
            Size <= sf->Size - (Iova - sf->Iova))
            return (PUCHAR)sf->Virtual + (Iova - sf->Iova);
    }
    return NULL;
}

static VOID T6031HandleSharedMalloc(_Inout_ PNTASI_ISP_DEVICE Device,
                                    _In_ const struct ntasi_isp_message *Req,
                                    _Out_ struct ntasi_isp_message *Rsp)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;

    if (Req->arg[0] != 0ULL) {
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    ULONGLONG reqSize = Req->arg[1];
    ULONGLONG reqType = Req->arg[2];

    if (reqSize == 0ULL || reqSize > (512ULL * 1024ULL * 1024ULL) ||
        Device->SharedSurfaceCount >= NTASI_ISP_T6031_SHARED_MAX) {
        T6031LogStr(s, "SM_REFUSE sz=0x"); T6031LogHex(s, reqSize);
        T6031LogStr(s, "\n");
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
        st = T6031SurfaceCreate(Device, reqSize, &surf);
    else
        st = T6031SurfaceCreateChunked(Device, reqSize, &surf, &s->SharedChunks[idx]);
    if (!NT_SUCCESS(st)) {
        T6031LogStr(s, "SM_FAIL sz=0x"); T6031LogHex(s, reqSize);
        T6031LogStr(s, " st=0x"); T6031LogHex(s, (ULONG)st);
        T6031LogStr(s, "\n");
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    Device->SharedSurface[idx] = surf;
    Device->SharedSurfaceCount++;
    if (reqType == 0x4c4f47ULL) {
        s->LogVirt = surf.Virtual;
        s->LogIova = surf.Iova;
        s->LogSize = surf.Size;
    } else if (reqType == 0x4d495343ULL && surf.Size == 0xc000ULL) {
        s->BtVirt = surf.Virtual;
        s->BtIova = surf.Iova;
        s->BtSize = surf.Size;
    }

    ntasi_isp_sm_reply_allocated(Rsp, surf.Iova);
    T6031LogStr(s, "SM t=0x"); T6031LogHex(s, reqType);
    T6031LogStr(s, " sz=0x"); T6031LogHex(s, surf.Size);
    T6031LogStr(s, " -> 0x"); T6031LogHex(s, surf.Iova);
    T6031LogStr(s, "\n");
}

static VOID T6031HandleBufReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ const struct ntasi_isp_message *Req,
                                 _Out_ struct ntasi_isp_message *Rsp)
{
    ntasi_isp_stream_bt_reply(Rsp, Req->arg[0]);

    if (!Device->SurfacesAllocated)
        return;

    ULONGLONG declared = Req->arg[1];
    const uint8_t *list = (const uint8_t *)T6031ResolveIova(Device, Req->arg[0], declared);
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

        if (entry.pool_type == T6031_POOL_META) {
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

static BOOLEAN T6031DrainChannel(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ enum ntasi_isp_chan_role Role)
{
    ULONG idx = Device->Channels.role_index[Role];
    if (idx >= Device->Channels.count)
        return FALSE;

    struct ntasi_isp_channel *ch = &Device->Channels.channels[idx];
    BOOLEAN handledAny = FALSE;

    for (ULONG guard = 0; guard < ch->num; ++guard) {
        struct ntasi_isp_message req, rsp;
        T6031ReadMsg(Device, ch, ch->cursor, &req);
        if (ntasi_isp_message_rx_done(req.arg[0]))
            break;

        RtlZeroMemory(&rsp, sizeof(rsp));
        switch (Role) {
        case NTASI_ISP_CHAN_TERMINAL: {
            ULONGLONG logIova = req.arg[0] & ~0x3ULL;
            ULONGLONG logLen = req.arg[1];
            if (logLen > 512ULL)
                logLen = 512ULL;
            if (logIova && logLen) {
                const CHAR *line = (const CHAR *)T6031ResolveIova(Device, logIova, logLen);
                if (line)
                    T6031AppendLog(&Device->T6031, line, (ULONG)logLen);
            }
            ntasi_isp_tm_reply(&rsp);
            break;
        }
        case NTASI_ISP_CHAN_SHAREDMALLOC:
            T6031HandleSharedMalloc(Device, &req, &rsp);
            break;
        case NTASI_ISP_CHAN_BUF_T2H:
            T6031HandleBufReturn(Device, &req, &rsp);
            break;
        default:
            ntasi_isp_sm_reply_ack(&rsp, req.arg[0]);
            break;
        }

        T6031WriteMsg(Device, ch, ch->cursor, &rsp);
        T6031RingDoorbell(Device, ch);
        ch->cursor = ntasi_isp_channel_next_cursor(ch->cursor, ch->num);
        handledAny = TRUE;
    }

    return handledAny;
}

VOID AppleIspT6031ServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;

    PAGED_CODE();

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    if (s->Mbox && s->Mbox2 && s->PmgrSubUp) {
        ULONG pending = T6031Rd32(s->Mbox, T6031_MBOX_IRQ_INT);
        if (pending != 0u)
            T6031Wr32(s->Mbox2, T6031_MBOX2_ACK, pending);
    }

    for (ULONG pass = 0; pass < 4u; ++pass) {
        BOOLEAN more = FALSE;
        more |= T6031DrainChannel(Device, NTASI_ISP_CHAN_SHAREDMALLOC);
        more |= T6031DrainChannel(Device, NTASI_ISP_CHAN_TERMINAL);
        more |= T6031DrainChannel(Device, NTASI_ISP_CHAN_BUF_T2H);
        if (!more)
            break;
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspT6031CommandSend(_Inout_ PNTASI_ISP_DEVICE Device,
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

    if (InSize >= 8u && Device->CommandBlock) {
        ULONG hi = (ULONG)Device->CommandBlock[4] |
                   ((ULONG)Device->CommandBlock[5] << 8) |
                   ((ULONG)Device->CommandBlock[6] << 16) |
                   ((ULONG)Device->CommandBlock[7] << 24);
        Device->T6031.LastCispOpcode = hi;
    }

    struct ntasi_isp_message req, rsp;
    ntasi_isp_cisp_request(&req, Device->CommandIova, InSize, OutSize);
    T6031WriteMsg(Device, mut, slot, &req);
    T6031RingDoorbell(Device, mut);

    NTSTATUS status = STATUS_IO_TIMEOUT;
    ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG deadline100ns = start100ns + (ULONGLONG)NTASI_ISP_CISP_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0;
    for (;;) {
        T6031ReadMsg(Device, mut, slot, &rsp);
        if (T6031TxAcked(req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        AppleIspT6031ServiceChannels(Device);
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
        APPLE_ISP_T6031_STATE *s = &Device->T6031;
        Device->Telemetry.CommandTimeouts++;
        T6031DartCaptureErrors(s);
        T6031LogStr(s, "CISP_TO op=0x"); T6031LogHex(s, s->LastCispOpcode);
        T6031LogStr(s, " req0=0x"); T6031LogHex(s, req.arg[0]);
        T6031LogStr(s, " rsp0=0x"); T6031LogHex(s, rsp.arg[0]);
        T6031LogStr(s, " st=0x"); T6031LogHex(s, T6031Rd32(s->Coproc, T6031_COPROC_STATUS));
        T6031LogStr(s, " derr=0x"); T6031LogHex(s, s->DartErr[0]);
        T6031LogStr(s, "/0x"); T6031LogHex(s, s->DartErr[1]);
        T6031LogStr(s, "/0x"); T6031LogHex(s, s->DartErr[2]);
        T6031LogStr(s, "\n");
        NTASI_ISP_ERR("T6031 CISP cmd 0x%04lx timed out (in=%lu out=%lu)",
                      s->LastCispOpcode, InSize, OutSize);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ----------------------------------------------------- 3-Stage ISP15 Boot */

static NTSTATUS T6031PollGpio(_In_ PUCHAR Gpio, _In_ ULONG Idx, _In_ ULONG Want, _In_ ULONG Ms)
{
    for (ULONG i = 0; i < Ms; ++i) {
        if (T6031Rd32(Gpio, Idx * 4u) == Want)
            return STATUS_SUCCESS;
        AppleIspDelayMs(1);
    }
    NTASI_ISP_ERR("T6031 gpio[%lu]=0x%08lx want=0x%08lx", Idx, T6031Rd32(Gpio, Idx * 4u), Want);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS T6031ResetAndStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    NTSTATUS st;

    /* 1. Power up ps_ispsens0 and ps_isp_sys first (DART lives inside isp_sys) */
    st = T6031PmgrSet(s->PmgrSens, 0u, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSensUp = TRUE;

    st = T6031PmgrSet(s->PmgrSys, 0u, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSysUp = TRUE;

    /* 2. Init 4-level DART + map firmware & heap tail + program DAPF */
    st = T6031DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. Raise the 6 T6031 ISP15 sub-domains in parent-first order */
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_T6031SubDomains); ++i) {
        st = T6031PmgrSet(s->PmgrSub, g_T6031SubDomains[i], NTASI_ISP_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(st))
            return st;
    }
    s->PmgrSubUp = TRUE;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    /* Re-apply DAPF after sub-domains come up */
    T6031ProgramDapf(s);

    /* ISP15 requires GPIO_CLOCK_EN = 1 before reset */
    T6031Wr32(s->Gpio, T6031_GPIO_CLOCK_EN, 1u);

    /* 4. Legacy ISP15 coprocessor reset (Linux isp_reset_coproc) */
    T6031Wr32(s->Coproc, T6031_COPROC_EDPRCR, 2u);

    T6031Wr32(s->Coproc, T6031_COPROC_FABRIC_0, 0x00ff00ffu);
    T6031Wr32(s->Coproc, T6031_COPROC_FABRIC_1, 0x00ff00ffu);
    T6031Wr32(s->Coproc, T6031_COPROC_FABRIC_2, 0x00ff00ffu);
    T6031Wr32(s->Coproc, T6031_COPROC_FABRIC_3, 0x00ff00ffu);

    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_0, 0xffffffffu);
    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_1, 0xffffffffu);
    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_2, 0xffffffffu);
    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_3, 0xffffffffu);
    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_4, 0xffffffffu);
    T6031Wr32(s->Coproc, T6031_COPROC_IRQ_MASK_5, 0xffffffffu);

    /* Non-fatal drain reads matching Linux isp-fw.c:400-411 */
    for (ULONG r = 0; r < 128u; ++r) {
        if (T6031Rd32(s->Coproc, T6031_COPROC_DRAIN_0) == 0u)
            break;
    }
    for (ULONG r = 0; r < 128u; ++r) {
        if (T6031Rd32(s->Coproc, T6031_COPROC_DRAIN_1) == 0u)
            break;
    }

    for (ULONG w = 0; w < 200u; ++w) {
        if ((T6031Rd32(s->Coproc, T6031_COPROC_STATUS) & T6031_COPROC_IN_WFI) != 0u)
            break;
        AppleIspDelayMs(1);
    }
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* 5. Scratch handshake (boot_mode = 0 in GPIO[6], mbox[0x08] = 0, CONTROL = 0 -> 0x10) */
    for (ULONG i = 0; i < 8u; ++i)
        T6031Wr32(s->Gpio, i * 4u, 0u);
    T6031Wr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0u);

    T6031Wr32(s->Coproc, T6031_COPROC_CONTROL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    T6031Wr32(s->Coproc, T6031_COPROC_CONTROL, T6031_COPROC_START);
    s->CoprocStarted = TRUE;

    st = T6031PollGpio(s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        T6031LogStr(s, "STG1_TO g7=0x"); T6031LogHex(s, T6031Rd32(s->Gpio, 7u * 4u));
        T6031LogStr(s, " st=0x"); T6031LogHex(s, T6031Rd32(s->Coproc, T6031_COPROC_STATUS));
        T6031LogStr(s, "\n");
        return st;
    }

    Device->Telemetry.Stage1Magic = NTASI_ISP_FW_MAGIC_ALIVE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

static NTSTATUS T6031Stage2(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;
    NTSTATUS st;

    ULONG numChans   = T6031Rd32(s->Gpio, 0u * 4u);
    ULONG argsOffset = T6031Rd32(s->Gpio, 1u * 4u);
    ULONG descFlags  = T6031Rd32(s->Gpio, 2u * 4u);
    ULONG extraSize  = T6031Rd32(s->Gpio, 3u * 4u);

    Device->Telemetry.ChannelCount = numChans;
    Device->Telemetry.ChannelCountExpected = (numChans == 7u) ? 1u : 0u;
    Device->Telemetry.ExtraHeapSize = extraSize;

    T6031LogStr(s, "STG2 ch="); T6031LogHex(s, numChans);
    T6031LogStr(s, " off=0x"); T6031LogHex(s, argsOffset);
    T6031LogStr(s, " flg=0x"); T6031LogHex(s, descFlags);
    T6031LogStr(s, " ext=0x"); T6031LogHex(s, extraSize);
    T6031LogStr(s, "\n");

    if (numChans == 0u || numChans > NTASI_ISP_IPC_MAX_CHANNELS ||
        extraSize == 0u || extraSize > (512u * 1024u * 1024u)) {
        NTASI_ISP_ERR("T6031 Stage2 invalid: chans=%lu argsOff=0x%lx flags=0x%lx extra=0x%lx",
                      numChans, argsOffset, descFlags, extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    st = T6031SurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE, &Device->IpcSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = T6031SurfaceCreate(Device, NTASI_ISP_FIRMWARE_DATA_SIZE, &Device->DataSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = T6031SurfaceCreateChunked(Device, extraSize, &Device->ExtraSurface, &s->ExtraChunks);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + 0x40ULL;
    ULONGLONG cmdOffInSurf  = argsOffInSurf + T6031_BOOTARGS_SIZE + 0x40ULL;
    if (cmdOffInSurf + 0xb00ULL > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6031 Stage2 argsOffset=0x%lx does not fit IPC surface", argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = Device->IpcSurface.Iova + argsOffInSurf;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = Device->IpcSurface.Iova + cmdOffInSurf;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    /* Populate legacy struct isp_firmware_bootargs (0x180 bytes, Linux isp-fw.c:647) */
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;
    RtlZeroMemory(ba, T6031_BOOTARGS_SIZE);
    ULONGLONG sharedBase = NTASI_ISP_T6031_HEAP_TOP & 0xffffffffULL;
    ULONGLONG sharedSize = T6031_SHARED_CEILING - sharedBase;
    ULONGLONG unkIova1   = Device->Layout.args_iova + T6031_BOOTARGS_SIZE - 0xcULL;

    T6031Put64(ba + 0x008u, Device->IpcSurface.Iova);
    T6031Put64(ba + 0x010u, sharedBase);
    T6031Put64(ba + 0x018u, sharedSize);
    T6031Put64(ba + 0x020u, Device->ExtraSurface.Iova);
    T6031Put64(ba + 0x028u, Device->ExtraSurface.Size);
    T6031Put32(ba + 0x030u, s->Adt.IspPlatformId);
    T6031Put32(ba + 0x050u, (ULONG)Device->IpcSurface.Size);
    T6031Put32(ba + 0x068u, 0x40u);
    T6031Put32(ba + 0x0a4u, 0x1u);
    T6031Put32(ba + 0x0bcu, (ULONG)(unkIova1 & 0xffffffffULL));
    T6031Put32(ba + 0x17cu, 0x3u);
    __dsb(_ARM64_BARRIER_SY);

    T6031Wr32(s->Gpio, 0u * 4u, (ULONG)(Device->Layout.args_iova & 0xffffffffULL));
    T6031Wr32(s->Gpio, 1u * 4u, (ULONG)(Device->Layout.args_iova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    T6031Wr32(s->Gpio, 7u * 4u, NTASI_ISP_FW_MAGIC_REQUEST);

    st = T6031PollGpio(s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        T6031LogStr(s, "STG2_TO g7=0x"); T6031LogHex(s, T6031Rd32(s->Gpio, 7u * 4u));
        T6031LogStr(s, "\n");
        return st;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

static NTSTATUS T6031Stage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;

    ULONGLONG tableIova = (ULONGLONG)T6031Rd32(s->Gpio, 0u * 4u) |
                          ((ULONGLONG)T6031Rd32(s->Gpio, 1u * 4u) << 32);
    ULONGLONG tableSize = (ULONGLONG)Device->Telemetry.ChannelCount * NTASI_ISP_CHAN_DESC_SIZE;

    if (tableIova < Device->IpcSurface.Iova ||
        tableIova - Device->IpcSurface.Iova + tableSize > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6031 Stage3 channel table 0x%I64x outside IPC", tableIova);
        T6031LogStr(s, "STG3_BAD_TBL 0x"); T6031LogHex(s, tableIova);
        T6031LogStr(s, "\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    ULONGLONG tableOff = tableIova - Device->IpcSurface.Iova;
    int parsed = ntasi_isp_channel_table_parse(
        (PUCHAR)Device->IpcSurface.Virtual + tableOff, (size_t)tableSize,
        Device->Telemetry.ChannelCount,
        Device->IpcSurface.Iova, Device->IpcSurface.Size,
        &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("T6031 Stage3 channel table parse failed (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        const struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        T6031LogStr(s, "CH "); T6031LogStr(s, ch->name);
        T6031LogStr(s, " t="); T6031LogHex(s, ch->type);
        T6031LogStr(s, " s="); T6031LogHex(s, ch->src);
        T6031LogStr(s, " n="); T6031LogHex(s, ch->num);
        T6031LogStr(s, " iova=0x"); T6031LogHex(s, ch->iova);
        T6031LogStr(s, "\n");
    }

    /* Pre-ACK every slot of every COMMAND ring */
    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        if (ch->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;
        for (ULONG j = 0; j < ch->num; ++j) {
            PUCHAR slot = T6031RingSlot(Device, ch, j);
            RtlZeroMemory(slot, NTASI_ISP_IPC_MESSAGE_SIZE);
            ntasi_isp_message_encode_arg0(slot, NTASI_ISP_IPC_FLAG_ACK);
        }
    }
    __dsb(_ARM64_BARRIER_SY);

    T6031Wr32(s->Gpio, 3u * 4u, NTASI_ISP_FW_MAGIC_ALIVE);
    NTSTATUS st = T6031PollGpio(s->Gpio, 3u, 0u, 2000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        T6031LogStr(s, "STAGE3_TIMEOUT\n");
        return st;
    }

    /* Enable ISP15 T6031 mailbox IRQ at +0x08 */
    T6031Wr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0xfu);

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Legacy CISP Startup & ID */

static NTSTATUS T6031StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    /* 1. PRINT_ENABLE(1) (INOUT 0xc) */
    len = ntasi_isp_cmd_print_enable(blk, spc, 1u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. SET_ISP_PMU_BASE (0x292284008, IN 0x10) */
    len = ntasi_isp_cmd_set_isp_pmu_base(blk, spc, NTASI_ISP_T6031_PMU_BASE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. SET_DSID_CLR_REG_BASE (0x200f14000, 0x1000, IN 0x14) */
    len = ntasi_isp_cmd_set_dsid_clr_req_base(blk, spc,
                                              NTASI_ISP_T6031_DSID_CLR_BASE0,
                                              NTASI_ISP_T6031_DSID_CLR_RANGE0);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* Note: PMP_CTRL_SET is skipped on T6031 (clock_scratch == 0) */

    /* 4. START(0) (IN 0xc) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 5. CONFIG_GET (INOUT 0x1c) */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;
    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
    }

    /* 6. CH_INFO_GET (legacy 0x118-byte INOUT form) */
    len = ntasi_isp_cmd_ch_info_get(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    T6031LogStr(&Device->T6031, "SENSOR ver=0x"); T6031LogHex(&Device->T6031, info.version);
    T6031LogStr(&Device->T6031, " presets="); T6031LogHex(&Device->T6031, info.num_presets);
    T6031LogStr(&Device->T6031, "\n");
    NTASI_ISP_INFO("T6031 sensor version=0x%04lx presets=%lu sn='%s'",
                   info.version, info.num_presets, info.module_sn);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

NTSTATUS AppleIspT6031Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    st = T6031LoadAdtAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    if (ntasi_isp_iova_init(&Device->Iova,
                            NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_HEAP_TOP,
                            NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_DART_VM_SIZE) !=
        NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    st = T6031ResetAndStage1(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031Stage2(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031Stage3(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    return st;
}

/* ----------------------------------------------------- Legacy IMX558 Capture Config */

NTSTATUS AppleIspT6031ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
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

    /* Clean cold-restart if prior streams accumulated high SHAREDMALLOC or timed out */
    if (Device->SharedSurfaceCount > 120u || Device->Telemetry.CommandTimeouts > 0u) {
        PKSPIN savedPin = Device->CapturePin;
        KIRQL irql;
        AppleIspT6031Teardown(Device);
        KeAcquireSpinLock(&Device->StateLock, &irql);
        Device->CapturePin = savedPin;
        KeReleaseSpinLock(&Device->StateLock, irql);
        Device->Telemetry.Phase = (ULONG)NtasiIspPhaseResourcesMapped;
        Device->Telemetry.FailureStatus = STATUS_SUCCESS;
        Device->Telemetry.CommandTimeouts = 0u;
        st = AppleIspT6031Bring(Device);
        if (!NT_SUCCESS(st))
            return st;
    }

    blk = Device->CommandBlock;
    spc = (size_t)Device->Layout.cmd_space;

    /* 1. FLICKER_SENSOR_SET(0) (INOUT 0xc) */
    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);

    /* 2. Load optional IMX558 calibration setfile (isp_1921_01XX.dat, 64-bit IN-only) */
    if (Device->Telemetry.SensorVersion == NTASI_ISP_SENSOR_VERSION_IMX558 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        st = T6031ReadSetfileFromDisk(Device, &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64);
            T6031Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            T6031Put32(blk + 0x08u, 0u);
            T6031Put64(blk + 0x0cu, Device->DataSurface.Iova);
            T6031Put32(blk + 0x14u, setfileSize);
            st = AppleIspT6031CommandSend(Device, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64, 0u);
            if (NT_SUCCESS(st)) {
                Device->Telemetry.CalibrationLoaded = 1u;
                T6031LogStr(&Device->T6031, "CALIB_OK sz=0x");
                T6031LogHex(&Device->T6031, setfileSize);
                T6031LogStr(&Device->T6031, "\n");
            } else {
                NTASI_ISP_ERR("T6031 setfile load failed 0x%08lx (continuing)", st);
            }
        } else {
            NTASI_ISP_ERR("T6031 optional setfile not found (0x%08lx)", st);
        }
    }

    /* Note: lpdp == false on T6031, power-line freq skipped on legacy ABI */

    /* 3. SBS_ENABLE(1) */
    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. CAMERA_CONFIG_SELECT(0) — pinned to config 0 (higher configs invoke ANE MLVNR) */
    len = ntasi_isp_cmd_ch_camera_config_select(blk, spc, 0u, ntasi_isp_mode_config_index(ModeIndex));
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    /* 5. Buffer recycle mode + start */
    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CH_CROP_SCL1_SET (x, y, width, height — NOT x+w, y+h!) */
    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u,
                                    mode->crop_x, mode->crop_y,
                                    mode->crop_width, mode->crop_height);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 7. CH_OUTPUT_CONFIG_SCL1_SET (NV12 2-plane Rec709) */
    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 8. PREVIEW_STREAM_SET(1), CNR, MBNR */
    len = ntasi_isp_cmd_ch_preview_stream_set(blk, spc, 0u, 1u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_cnr_start(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_mbnr_enable(blk, spc, 0u, 0u, NTASI_ISP_MBNR_MODE_ENABLE, 1u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 9. AE suite (legacy ABI includes AE_FD_SCENE_METERING_CONFIG_SET — INOUT!) */
    len = ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_ae_metering_mode_set(blk, spc, 0u, NTASI_ISP_AE_METERING_MODE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_set(blk, spc, 0u, NTASI_ISP_AE_STABILITY);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_to_stable_set(blk, spc, 0u,
                                                      NTASI_ISP_AE_STABILITY_TO_STABLE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sif_pixel_format_set(blk, spc, 0u);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 10. Frame rate limits (legacy ABI: after SIF_PIXEL_FORMAT_SET) */
    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 11. TNR OFF (ISP_TEMPORAL_FILTER_OFF for IMX558 on T6031) */
    RtlZeroMemory(blk, 0x0cu);
    T6031Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_TNR_DISABLE));
    T6031Put32(blk + 0x08u, 0u);
    st = AppleIspT6031CommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x0cu);
    T6031Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_MOTION_HIST_STOP));
    T6031Put32(blk + 0x08u, 0u);
    st = AppleIspT6031CommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x0cu);
    T6031Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_TNR_STOP));
    T6031Put32(blk + 0x08u, 0u);
    st = AppleIspT6031CommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 12. Legacy buffer pools: META (0x4a40) + META_CAPTURE (0x4a40) only (INOUT 0x9c) */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T6031_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6031_META_SIZE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T6031_POOL_META_CAPTURE,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6031_META_SIZE);
    st = AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Stream Pools & Submit */

NTSTATUS AppleIspT6031StreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ const struct ntasi_isp_frame_geometry *Geometry)
{
    NTSTATUS st;

    if (Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;

    Device->Geometry = *Geometry;

    st = T6031SurfaceCreate(Device,
                            (ULONGLONG)NTASI_ISP_META_BUFFERS * NTASI_ISP_T6031_META_STRIDE,
                            &Device->MetaSurface);
    if (!NT_SUCCESS(st))
        goto fail;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        Device->MetaSlot[i].iova = Device->MetaSurface.Iova +
                                   (ULONGLONG)i * NTASI_ISP_T6031_META_STRIDE;
        Device->MetaSlot[i].submitted = false;
        Device->MetaSlot[i].held = false;
    }

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
        st = T6031SurfaceCreate(Device, Geometry->total_size, &Device->Frame[i]);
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
    AppleIspT6031StreamRelease(Device);
    return st;
}

VOID AppleIspT6031StreamRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    KIRQL irql;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlZeroMemory(Device->MetaSlot, sizeof(Device->MetaSlot));
    RtlZeroMemory(Device->FrameSlot, sizeof(Device->FrameSlot));
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = FALSE;
    Device->CapturePin = NULL;
    KeReleaseSpinLock(&Device->StateLock, irql);

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        T6031SurfaceDestroy(Device, &Device->Frame[i]);
    T6031SurfaceDestroy(Device, &Device->MetaSurface);
    RtlZeroMemory(&Device->Geometry, sizeof(Device->Geometry));

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspT6031StreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device)
{
    if (!Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;

    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_BUF_H2T);
    if (!chan)
        return STATUS_DEVICE_NOT_READY;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_stream_slot meta[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_FRAME_BUFFERS];
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlCopyMemory(meta, Device->MetaSlot, sizeof(meta));
    RtlCopyMemory(frames, Device->FrameSlot, sizeof(frames));
    KeReleaseSpinLock(&Device->StateLock, irql);

    PUCHAR raw = Device->CommandBlock;
    size_t rawLen = (size_t)Device->Layout.cmd_space;
    ULONG maxEntries = NTASI_ISP_META_BUFFERS + NTASI_ISP_FRAME_BUFFERS;
    size_t areaClear = NTASI_ISP_BUFLIST_HEADER_SIZE +
                       (size_t)maxEntries * NTASI_ISP_BUFLIST_ENTRY_SIZE;
    if (areaClear > rawLen)
        areaClear = rawLen;
    RtlZeroMemory(raw, areaClear);

    ULONG metaIdx[NTASI_ISP_META_BUFFERS];
    ULONG frameIdx[NTASI_ISP_FRAME_BUFFERS];
    ULONG nMeta = 0, nFrame = 0, written = 0;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        if (meta[i].submitted || meta[i].iova == 0ULL)
            continue;
        struct ntasi_isp_buflist_entry e;
        RtlZeroMemory(&e, sizeof(e));
        e.iova[0] = meta[i].iova;
        e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        e.num_planes = 1u;
        e.pool_type = T6031_POOL_META;
        ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
        metaIdx[nMeta++] = i;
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
        e.pool_type = T6031_POOL_RENDERED_SCL1;
        ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
        frameIdx[nFrame++] = i;
    }

    NTSTATUS status = STATUS_SUCCESS;
    if (written == 0u)
        goto done;

    ntasi_isp_buflist_write_header(raw, rawLen, written);
    uint64_t reqLen = ntasi_isp_buflist_request_length(written);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (ULONG i = 0; i < nMeta; ++i)  Device->MetaSlot[metaIdx[i]].submitted = true;
    for (ULONG i = 0; i < nFrame; ++i) Device->FrameSlot[frameIdx[i]].submitted = true;
    KeReleaseSpinLock(&Device->StateLock, irql);

    struct ntasi_isp_channel *mut =
        &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_BUF_H2T]];
    ULONG slot = mut->cursor;

    struct ntasi_isp_message req, rsp;
    ntasi_isp_stream_submit_request(&req, Device->CommandIova, reqLen);
    T6031WriteMsg(Device, mut, slot, &req);
    T6031RingDoorbell(Device, mut);

    status = STATUS_IO_TIMEOUT;
    ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG deadline100ns = start100ns + (ULONGLONG)NTASI_ISP_BUFFER_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0;
    for (;;) {
        T6031ReadMsg(Device, mut, slot, &rsp);
        if (T6031TxAcked(req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        AppleIspT6031ServiceChannels(Device);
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
        T6031DartCaptureErrors(&Device->T6031);
    }

done:
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

VOID AppleIspT6031StreamHalt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    AppleIspPollStop(Device);
    if (!Device->Streaming)
        return;

    Device->Streaming = FALSE;

    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    size_t len = ntasi_isp_cmd_ch_stop(blk, spc, 0u);
    if (len)
        (VOID)AppleIspT6031CommandSend(Device, (ULONG)len, 0u);

    len = ntasi_isp_cmd_ch_buffer_return(blk, spc, 0u);
    if (len)
        (VOID)AppleIspT6031CommandSend(Device, (ULONG)len, 0u);

    for (ULONG w = 0; w < 100u; ++w) {
        ULONG out = 0;
        KIRQL irql;
        AppleIspT6031ServiceChannels(Device);
        KeAcquireSpinLock(&Device->StateLock, &irql);
        for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
            out += Device->FrameSlot[i].submitted ? 1u : 0u;
        for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i)
            out += Device->MetaSlot[i].submitted ? 1u : 0u;
        KeReleaseSpinLock(&Device->StateLock, irql);
        if (out == 0u)
            break;
        AppleIspDelayMs(1);
    }
}

/* ----------------------------------------------------- Cold Stop & Teardown */

VOID AppleIspT6031Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T6031_STATE *s = &Device->T6031;

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive &&
        Device->CommandBlock && s->Gpio) {
        T6031Wr32(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_REQUEST);
        size_t len = ntasi_isp_cmd_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
        if (len)
            (VOID)AppleIspT6031CommandSend(Device, (ULONG)len, (ULONG)len);

        len = ntasi_isp_cmd_power_down(Device->CommandBlock, (size_t)Device->Layout.cmd_space);
        if (len && ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO)) {
            struct ntasi_isp_channel *mut =
                &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
            struct ntasi_isp_message req;
            ntasi_isp_cisp_request(&req, Device->CommandIova, (ULONG)len, (ULONG)len);
            T6031WriteMsg(Device, mut, mut->cursor, &req);
            T6031RingDoorbell(Device, mut);
        }
        (VOID)T6031PollGpio(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    }

    if (s->Mbox)
        T6031Wr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0u);
    if (s->Gpio)
        T6031Wr32(s->Gpio, 4u, NTASI_ISP_FW_MARKER_IRQ_TEARDOWN);

    if (s->CoprocStarted && s->Coproc) {
        for (ULONG i = 0; i < 200u; ++i) {
            if ((T6031Rd32(s->Coproc, T6031_COPROC_STATUS) & T6031_COPROC_IN_WFI) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        s->CoprocStarted = FALSE;
    }

    if (s->PmgrSubUp && s->PmgrSub) {
        for (ULONG i = RTL_NUMBER_OF(g_T6031SubDomains); i > 0u; --i)
            (VOID)T6031PmgrSet(s->PmgrSub, g_T6031SubDomains[i - 1u], NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSubUp = FALSE;
    }

    AppleIspT6031StreamRelease(Device);
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        T6031SurfaceDestroy(Device, &Device->SharedSurface[i]);
        T6031FreeChunkList(&s->SharedChunks[i]);
    }
    Device->SharedSurfaceCount = 0;
    T6031SurfaceDestroy(Device, &Device->ExtraSurface);
    T6031FreeChunkList(&s->ExtraChunks);
    T6031SurfaceDestroy(Device, &Device->DataSurface);
    T6031SurfaceDestroy(Device, &Device->IpcSurface);
    Device->CommandBlock = NULL;
    Device->CommandIova = 0;

    T6031DartDeactivateAndFree(s);

    if (s->PmgrSysUp && s->PmgrSys) {
        (VOID)T6031PmgrSet(s->PmgrSys, 0u, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSysUp = FALSE;
    }
    if (s->PmgrSensUp && s->PmgrSens) {
        (VOID)T6031PmgrSet(s->PmgrSens, 0u, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSensUp = FALSE;
    }

    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }
}
