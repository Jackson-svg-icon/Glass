/* SPDX-License-Identifier: MIT */
#include "AppleDisplayJ813Platform.h"
#include "AppleDisplayJ813Core.h"
#if APPLE_DISPLAY_J813_SESSION
/* Only AppleDisplay.sys builds the session gates; AppleAgxWddm compiles this
 * file without them (tests/J813-GATE-FAILURE-MODEL.md item 15). */
#include "AppleDisplayJ813SessionCore.h"
#include "AppleDisplayJ813SessionPlatform.h"
#endif

#define J813_POOL_TAG 'P31J'
#define J813_PAGE 0x4000u

typedef struct _J813_PROBE_CONTEXT {
    PUCHAR Asc;
    PUCHAR Mailbox;
    PUCHAR Disp0Dart;
    PUCHAR DcpDart;
    PPHYSICAL_MEMORY_RANGE Ram;
} J813_PROBE_CONTEXT, *PJ813_PROBE_CONTEXT;

static int J813Read32(void *Context, enum asi_j813_role Role, uint32_t Offset,
                      uint32_t *Value)
{
    PJ813_PROBE_CONTEXT Probe = Context;
    PUCHAR Base = NULL;
    ULONG Relative = 0;
    ULONG Limit = 0;

    /* Second, independent guard: the core refuses the same offsets. */
    if (Probe == NULL || Value == NULL || (Offset & 3u) != 0 ||
        !asi_j813_probe_offset_allowed(Role, Offset)) {
        return -1;
    }
    switch (Role) {
    case ASI_J813_DISP_3:
        if (Offset >= ASI_J813_MAILBOX_OFFSET &&
            Offset < ASI_J813_MAILBOX_OFFSET + J813_PAGE) {
            Base = Probe->Mailbox;
            Relative = Offset - ASI_J813_MAILBOX_OFFSET;
        } else if (Offset >= ASI_J813_ASC_OFFSET &&
                   Offset < ASI_J813_ASC_OFFSET + J813_PAGE) {
            Base = Probe->Asc;
            Relative = Offset - ASI_J813_ASC_OFFSET;
        }
        Limit = J813_PAGE;
        break;
    case ASI_J813_DISP0_DART:
        Base = Probe->Disp0Dart;
        Relative = Offset;
        Limit = (ULONG)ASI_J813_DISP0_DART_LENGTH;
        break;
    case ASI_J813_DCP_DART:
        Base = Probe->DcpDart;
        Relative = Offset;
        Limit = (ULONG)ASI_J813_DCP_DART_LENGTH;
        break;
    default:
        break;
    }
    if (Base == NULL || Relative > Limit - sizeof(ULONG)) {
        return -1;
    }
    *Value = READ_REGISTER_ULONG((volatile ULONG *)(Base + Relative));
    return 0;
}

static int J813OsRamOverlaps(void *Context, uint64_t PhysicalAddress,
                             uint64_t Length)
{
    PJ813_PROBE_CONTEXT Probe = Context;
    PPHYSICAL_MEMORY_RANGE Range;

    if (Probe == NULL || Probe->Ram == NULL || Length == 0 ||
        PhysicalAddress > MAXULONGLONG - Length) {
        return -1;
    }
    for (Range = Probe->Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (PhysicalAddress < End && PhysicalAddress + Length > Start) {
            return 1;
        }
    }
    return 0;
}

static int J813MapTable(void *Context, uint64_t PhysicalAddress,
                        const uint64_t **CpuAddress)
{
    PHYSICAL_ADDRESS Physical;
    PVOID Mapping;

    UNREFERENCED_PARAMETER(Context);
    if (CpuAddress == NULL || PhysicalAddress == 0 ||
        (PhysicalAddress & (J813_PAGE - 1u)) != 0 ||
        PhysicalAddress > (uint64_t)MAXLONGLONG) {
        return -1;
    }
    /* Never reached for OS RAM: the core asks J813OsRamOverlaps first. */
    Physical.QuadPart = (LONGLONG)PhysicalAddress;
    Mapping = MmMapIoSpaceEx(Physical, J813_PAGE,
                             PAGE_READONLY | PAGE_NOCACHE);
    if (Mapping == NULL) {
        return -1;
    }
    *CpuAddress = Mapping;
    return 0;
}

static void J813UnmapTable(void *Context, const uint64_t *CpuAddress,
                           uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    if (CpuAddress != NULL) {
        MmUnmapIoSpace((PVOID)(ULONG_PTR)CpuAddress, J813_PAGE);
    }
}

static PUCHAR J813MapWindow(uint64_t PhysicalAddress, SIZE_T Length)
{
    PHYSICAL_ADDRESS Physical;

    Physical.QuadPart = (LONGLONG)PhysicalAddress;
    return MmMapIoSpaceEx(Physical, Length, PAGE_READONLY | PAGE_NOCACHE);
}

static VOID J813UnmapWindows(_Inout_ PJ813_PROBE_CONTEXT Probe)
{
    if (Probe->Asc != NULL)
        MmUnmapIoSpace(Probe->Asc, J813_PAGE);
    if (Probe->Mailbox != NULL)
        MmUnmapIoSpace(Probe->Mailbox, J813_PAGE);
    if (Probe->Disp0Dart != NULL)
        MmUnmapIoSpace(Probe->Disp0Dart, (SIZE_T)ASI_J813_DISP0_DART_LENGTH);
    if (Probe->DcpDart != NULL)
        MmUnmapIoSpace(Probe->DcpDart, (SIZE_T)ASI_J813_DCP_DART_LENGTH);
    Probe->Asc = Probe->Mailbox = Probe->Disp0Dart = Probe->DcpDart = NULL;
}

/* The arm value if it was present with one of the accepted magics AND
 * has been deleted (key flushed), so a reboot or PnP restart cannot repeat
 * the run; 0 otherwise. Any other value is left alone and never runs. */
static ULONG J813ConsumeArm(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                            _In_ PCWSTR Name,
                            _In_reads_(AcceptCount) const ULONG *Accept,
                            _In_ ULONG AcceptCount)
{
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    OBJECT_ATTRIBUTES Attributes;
    UNICODE_STRING SubKeyName;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    HANDLE Parameters = NULL;
    ULONG ResultLength = 0;
    ULONG Armed = 0;
    ULONG Value;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return 0;
    }
    RtlInitUnicodeString(&SubKeyName, L"Parameters");
    InitializeObjectAttributes(&Attributes, &SubKeyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, Key,
                               NULL);
    Status = ZwOpenKey(&Parameters, KEY_QUERY_VALUE | KEY_SET_VALUE,
                       &Attributes);
    ZwClose(Key);
    if (!NT_SUCCESS(Status)) {
        return 0;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwQueryValueKey(Parameters, &ValueName,
                             KeyValuePartialInformation, Info, sizeof(Buffer),
                             &ResultLength);
    if (NT_SUCCESS(Status) && Info->Type == REG_DWORD &&
        Info->DataLength == sizeof(ULONG)) {
        Value = *(UNALIGNED ULONG *)Info->Data;
        ULONG Index;
        BOOLEAN Accepted = FALSE;

        for (Index = 0; Index < AcceptCount; Index++)
            Accepted = Accepted || Value == Accept[Index];
        if (Accepted) {
            BOOLEAN Persist = FALSE;
            UNICODE_STRING SessionArmName;

            RtlInitUnicodeString(&SessionArmName, L"J813DcpSessionArm");
            if (RtlEqualUnicodeString(&ValueName, &SessionArmName, TRUE)) {
                UCHAR PBuffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) +
                              sizeof(ULONG)];
                PKEY_VALUE_PARTIAL_INFORMATION PInfo =
                    (PKEY_VALUE_PARTIAL_INFORMATION)PBuffer;
                UNICODE_STRING PersistName;
                ULONG PBytes = 0;

                RtlInitUnicodeString(&PersistName, L"J813DcpSessionPersist");
                if (NT_SUCCESS(ZwQueryValueKey(Parameters, &PersistName,
                                               KeyValuePartialInformation,
                                               PInfo, sizeof(PBuffer),
                                               &PBytes)) &&
                    PInfo->Type == REG_DWORD &&
                    PInfo->DataLength == sizeof(ULONG) &&
                    *(UNALIGNED ULONG *)PInfo->Data != 0) {
                    Persist = TRUE;
                }
            }
            if (Persist) {
                Armed = Value;
            } else {
                Status = ZwDeleteValueKey(Parameters, &ValueName);
                if (NT_SUCCESS(Status) && NT_SUCCESS(ZwFlushKey(Parameters))) {
                    Armed = Value;
                }
            }
        }
    }
    ZwClose(Parameters);
    return Armed;
}

static NTSTATUS J813WriteRecord(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                                _In_reads_bytes_(Size) const UCHAR *Record,
                                _In_ ULONG Size)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                     &Key);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlInitUnicodeString(&ValueName, L"AppleDisplayJ813ProbeV1");
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY, (PVOID)Record,
                           Size);
    if (NT_SUCCESS(Status)) {
        Status = ZwFlushKey(Key);
    }
    ZwClose(Key);
    return Status;
}

/* Collect the exact AURA8180 inventory; FALSE if it is anything else. */
static BOOLEAN J813MatchResources(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    struct asi_j813_range Memory[ASI_J813_RESOURCE_COUNT + 1];
    struct asi_j813_range Normalized[ASI_J813_RESOURCE_COUNT];
    SIZE_T MemoryCount = 0;
    SIZE_T InterruptCount = 0;
    ULONG FullIndex;

    if (Translated == NULL) {
        return FALSE;
    }
    for (FullIndex = 0; FullIndex < Translated->Count; FullIndex++) {
        PCM_FULL_RESOURCE_DESCRIPTOR Full = &Translated->List[FullIndex];
        ULONG PartialIndex;

        for (PartialIndex = 0; PartialIndex < Full->PartialResourceList.Count;
             PartialIndex++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor =
                &Full->PartialResourceList.PartialDescriptors[PartialIndex];

            if (Descriptor->Type == CmResourceTypeMemory) {
                if (MemoryCount >= RTL_NUMBER_OF(Memory) ||
                    Descriptor->u.Memory.Start.QuadPart < 0) {
                    return FALSE;
                }
                Memory[MemoryCount].start =
                    (uint64_t)Descriptor->u.Memory.Start.QuadPart;
                Memory[MemoryCount].length = Descriptor->u.Memory.Length;
                MemoryCount++;
            } else if (Descriptor->Type == CmResourceTypeInterrupt) {
                InterruptCount++;
            }
        }
    }
    return asi_j813_resources_validate(Memory, MemoryCount, InterruptCount,
                                       Normalized) == ASI_J813_OK;
}

static NTSTATUS J813ProbeStartKnownInventory(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _Out_ PBOOLEAN Handled)
{
    J813_PROBE_CONTEXT Probe;
    struct asi_j813_probe_io Io;
    struct asi_j813_probe_result *Result;
    UCHAR *Record;
    SIZE_T RecordSize;
    BOOLEAN Armed;
    ULONG SessionArm = 0;
    static const ULONG ProbeArm = ASI_J813_PROBE_ARM;
#if APPLE_DISPLAY_J813_SESSION
    static const ULONG SessionArms[] = {
        ASI_J813_GATE_ARM_B, ASI_J813_GATE_ARM_C, ASI_J813_GATE_ARM_D,
        ASI_J813_GATE_ARM_G, ASI_J813_GATE_ARM_H, ASI_J813_GATE_ARM_I,
        ASI_J813_GATE_ARM_L};
#endif
    NTSTATUS Status;

    if (Handled == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Handled = FALSE;
    if (PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_SUCCESS;
    }
    *Handled = TRUE;

    Result = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Result),
                             J813_POOL_TAG);
    Record = ExAllocatePool2(POOL_FLAG_NON_PAGED, ASI_J813_PROBE_RECORD_MAX,
                             J813_POOL_TAG);
    if (Result == NULL || Record == NULL) {
        if (Result != NULL)
            ExFreePoolWithTag(Result, J813_POOL_TAG);
        if (Record != NULL)
            ExFreePoolWithTag(Record, J813_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    asi_j813_probe_init(Result);
    RtlZeroMemory(&Probe, sizeof(Probe));

#if APPLE_DISPLAY_J813_SESSION
    /* A session gate includes the probe: consume both arms, so only one run
     * happens (gate failure model item 1). */
    SessionArm = J813ConsumeArm(PhysicalDeviceObject, L"J813DcpSessionArm",
                                SessionArms, RTL_NUMBER_OF(SessionArms));
#endif
#if APPLE_DISPLAY_J813_SESSION && APPLE_DISPLAY_J813_BURST
    {
        /* Range build, item 6: the burst switch, consumed at the same
         * StartDevice as the gate arm (volatile like it, off by default). */
        static const ULONG BurstOn = 1;

        AppleDisplayJ813SetBurstArmed(
            J813ConsumeArm(PhysicalDeviceObject, L"J813DcpBurstEnable",
                           &BurstOn, 1) == BurstOn &&
            SessionArm != 0);
    }
#endif
    Armed = J813ConsumeArm(PhysicalDeviceObject, L"J813DcpProbeArm",
                           &ProbeArm, 1) != 0 ||
            SessionArm != 0;
    if (Armed) {
        Probe.Ram = MmGetPhysicalMemoryRanges();
        Probe.Asc = J813MapWindow(ASI_J813_DISP_3_BASE + ASI_J813_ASC_OFFSET,
                                  J813_PAGE);
        Probe.Mailbox = J813MapWindow(
            ASI_J813_DISP_3_BASE + ASI_J813_MAILBOX_OFFSET, J813_PAGE);
        Probe.Disp0Dart = J813MapWindow(ASI_J813_DISP0_DART_BASE,
                                        (SIZE_T)ASI_J813_DISP0_DART_LENGTH);
        Probe.DcpDart = J813MapWindow(ASI_J813_DCP_DART_BASE,
                                      (SIZE_T)ASI_J813_DCP_DART_LENGTH);
        if (Probe.Ram == NULL || Probe.Asc == NULL ||
            Probe.Mailbox == NULL || Probe.Disp0Dart == NULL ||
            Probe.DcpDart == NULL) {
            Result->armed = true;
            Result->status = ASI_J813_ERR_MAP;
        } else {
            Io.context = &Probe;
            Io.read32 = J813Read32;
            Io.map_table = J813MapTable;
            Io.unmap_table = J813UnmapTable;
            Io.os_ram_overlaps = J813OsRamOverlaps;
            (VOID)asi_j813_probe_collect(&Io, Result);
        }
        J813UnmapWindows(&Probe);
        if (Probe.Ram != NULL) {
            ExFreePool(Probe.Ram);
        }
    }

    RecordSize = asi_j813_probe_serialize(Result, Record,
                                          ASI_J813_PROBE_RECORD_MAX);
    Status = RecordSize != 0
                 ? J813WriteRecord(PhysicalDeviceObject, Record,
                                   (ULONG)RecordSize)
                 : STATUS_BUFFER_TOO_SMALL;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 DCP probe armed=%u status=%d "
               "cpu_control=%08x record=%x\n",
               Armed ? 1u : 0u, (int)Result->status,
               (ULONG)Result->asc_cpu_control, Status);
#if APPLE_DISPLAY_J813_SESSION
    if (SessionArm == ASI_J813_GATE_ARM_L) {
        /* Item 74: the crashlog, read-only; nothing is adopted. */
        (VOID)AppleDisplayJ813CrashlogDump(PhysicalDeviceObject, Result);
        SessionArm = 0;
    }
    if (SessionArm == ASI_J813_GATE_ARM_G ||
        SessionArm == ASI_J813_GATE_ARM_H ||
        SessionArm == ASI_J813_GATE_ARM_I) {
        /* Gate 6: on a clean probe the DCP session stays up and AppleDisplay
         * continues StartDevice on its POST-only path, owning the panel
         * (J813-GATE-FAILURE-MODEL.md items 26-36). */
        Status = AppleDisplayJ813OwnerStart(PhysicalDeviceObject, SessionArm,
                                            Result);
        ExFreePoolWithTag(Record, J813_POOL_TAG);
        ExFreePoolWithTag(Result, J813_POOL_TAG);
        if (NT_SUCCESS(Status)) {
            *Handled = FALSE;
            return STATUS_SUCCESS;
        }
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (SessionArm != 0) {
        /* Runs only on a clean probe; writes AppleDisplayJ813SessionV1. */
        (VOID)AppleDisplayJ813SessionGateRun(PhysicalDeviceObject, SessionArm,
                                             Result);
    }
#endif
    ExFreePoolWithTag(Record, J813_POOL_TAG);
    ExFreePoolWithTag(Result, J813_POOL_TAG);
    /* Always fail: this stage never takes the display from BasicDisplay. */
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

/* One normalized snapshot, supplied by the enclosing unified resource owner.
 * The same probe/arm/session implementation is used; no second DXGK query. */
NTSTATUS AppleDisplayJ813PlatformProbeInventoryStart(
    PDEVICE_OBJECT PhysicalDeviceObject, const struct asi_j813_range *Memory,
    SIZE_T Count, PBOOLEAN Handled)
{
    struct asi_j813_range Normalized[ASI_J813_RESOURCE_COUNT];
    if (Handled == NULL) return STATUS_INVALID_PARAMETER;
    *Handled = TRUE; /* malformed unified input must never fall through */
    if (PhysicalDeviceObject == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        asi_j813_resources_validate(Memory, Count, 0, Normalized) != ASI_J813_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return J813ProbeStartKnownInventory(PhysicalDeviceObject, Handled);
}

NTSTATUS AppleDisplayJ813PlatformProbeStart(
    PDEVICE_OBJECT PhysicalDeviceObject, PCM_RESOURCE_LIST TranslatedResources,
    PBOOLEAN Handled)
{
    if (Handled == NULL) return STATUS_INVALID_PARAMETER;
    *Handled = FALSE;
    if (!J813MatchResources(TranslatedResources)) return STATUS_SUCCESS;
    return J813ProbeStartKnownInventory(PhysicalDeviceObject, Handled);
}
