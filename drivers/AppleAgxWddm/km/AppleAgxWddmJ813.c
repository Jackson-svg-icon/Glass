/* SPDX-License-Identifier: MIT */
/* Closed unified-owner admission. This deliberately publishes no adapter:
 * primary GPU/display leases and a truthful DWM cadence are not implemented. */
#include "AppleAgxWddm.h"
#include "agxw_j813_resources.h"

static int AgxwJ813RamOverlap(void *Context, uint64_t Base, uint64_t Bytes)
{
    PPHYSICAL_MEMORY_RANGE p = Context;
    if (p == NULL || Bytes == 0 || Base > UINT64_MAX - Bytes) return -1;
    for (; p->BaseAddress.QuadPart || p->NumberOfBytes.QuadPart; p++) {
        uint64_t b = (uint64_t)p->BaseAddress.QuadPart;
        uint64_t n = (uint64_t)p->NumberOfBytes.QuadPart;
        if (n > UINT64_MAX - b) return -1;
        if (Base < b + n && b < Base + Bytes) return 1;
    }
    return 0;
}

/* Bounded exact hardware ID; no substring or legacy AURA8170 fallback. */
static NTSTATUS AgxwJ813UnifiedIdentity(PDEVICE_OBJECT Pdo, PBOOLEAN Match)
{
    WCHAR ids[256];
    ULONG bytes = 0;
    NTSTATUS status;
    UNICODE_STRING expected;
    RtlInitUnicodeString(&expected, L"ACPI\\AURA8171");
    *Match = FALSE;
    RtlZeroMemory(ids, sizeof(ids));
    status = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, sizeof(ids), ids, &bytes);
    if (!NT_SUCCESS(status)) return status;
    if (bytes < 2 * sizeof(WCHAR) || bytes > sizeof(ids) || bytes % sizeof(WCHAR))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    ULONG count = bytes / sizeof(WCHAR);
    if (ids[count - 1] != 0 || ids[count - 2] != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i = 0; i + 1 < count && ids[i] != 0;) {
        ULONG end = i;
        UNICODE_STRING current;
        while (end < count && ids[end]) end++;
        if (end == count) return STATUS_DEVICE_CONFIGURATION_ERROR;
        current.Buffer = ids + i;
        current.Length = current.MaximumLength = (USHORT)((end - i) * sizeof(WCHAR));
        if (RtlEqualUnicodeString(&current, &expected, TRUE)) *Match = TRUE;
        i = end + 1;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwJ813UnifiedPreflight(PAGXW_ADAPTER Adapter,
    const DXGKRNL_INTERFACE *Dxgk, PBOOLEAN Handled)
{
    struct agxw_j813_resource memory[AGXW_J813_UNIFIED_RESOURCES];
    struct agxw_j813_inventory inventory;
    DXGK_DEVICE_INFO info;
    PPHYSICAL_MEMORY_RANGE ram = NULL;
    BOOLEAN match;
    ULONG count = 0;
    NTSTATUS status;
    HANDLE key = NULL;
    UNICODE_STRING value;
    struct {
        ULONG magic, version, bytes, blocked;
        LONG status;
        ULONG resource_count;
        struct agxw_j813_inventory inventory;
    } record;
    if (Adapter == NULL || Dxgk == NULL || Handled == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    *Handled = FALSE;
    status = AgxwJ813UnifiedIdentity(Adapter->PhysicalDeviceObject, &match);
    if (!NT_SUCCESS(status)) return status;
    if (!match) return STATUS_SUCCESS;
    *Handled = TRUE;
    /* A retained owner cannot replace either half of its snapshot. */
    if (Adapter->J813UnifiedResourcesReady || Adapter->Started ||
        Adapter->HardwarePrepared || Adapter->FirmwareBooted ||
        Adapter->G17Session != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&inventory, sizeof(inventory));
    RtlZeroMemory(&record, sizeof(record));
    if (AgxwReadStartMode(Adapter->PhysicalDeviceObject) != AGXW_START_MODE_FULL)
        return STATUS_DEVICE_NOT_READY;
    if (Dxgk->Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbGetDeviceInformation) ||
        Dxgk->DxgkCbGetDeviceInformation == NULL) return STATUS_REVISION_MISMATCH;
    RtlZeroMemory(&info, sizeof(info));
    status = Dxgk->DxgkCbGetDeviceInformation(Dxgk->DeviceHandle, &info);
    if (!NT_SUCCESS(status)) goto Done;
    if (info.TranslatedResourceList == NULL || info.TranslatedResourceList->Count != 1) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
    }
    PCM_PARTIAL_RESOURCE_LIST list = &info.TranslatedResourceList->List[0].PartialResourceList;
    /* Device-private descriptors are not an invisible extra grant in the new
     * contract. Exactly16 memory entries, no port/IRQ/DMA/unknown resources. */
    if (list->Count != AGXW_J813_UNIFIED_RESOURCES) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
    }
    for (ULONG i = 0; i < list->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
        if (d->Type != CmResourceTypeMemory || d->u.Memory.Start.QuadPart <= 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
        memory[count].start = (uint64_t)d->u.Memory.Start.QuadPart;
        memory[count].length = d->u.Memory.Length;
        memory[count++].flags = d->Flags;
    }
    ram = MmGetPhysicalMemoryRanges();
    if (agxw_j813_unified_resources(memory, count, 0, AgxwJ813RamOverlap, ram,
                                   &inventory) != 0) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
    }
    /* Establish which backend owns the normalized snapshot. No MMIO, arm
     * consumption, POST acquisition, firmware boot or adapter publication.
     * The future start transaction must reuse this snapshot, never re-query. */
    status = AppleDisplayLibrarySetJ813ResourceInventory(&Adapter->Display,
                         inventory.display, ASI_J813_RESOURCE_COUNT);
    if (NT_SUCCESS(status)) {
        Adapter->J813UnifiedResources = inventory;
        KeMemoryBarrier();
        Adapter->J813UnifiedResourcesReady = TRUE;
    }
Done:
    if (ram != NULL) ExFreePool(ram);
    record.magic = 0x5533314au; /* J13U */
    record.version = 1;
    record.bytes = sizeof(record);
    /* Independent missing contracts: primary=1, GPU lease=2, cadence=4. */
    record.blocked = 7;
    record.status = status;
    record.resource_count = count;
    record.inventory = inventory;
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key))) {
        RtlInitUnicodeString(&value, L"AgxwJ813UnifiedAdmissionV1");
        (VOID)ZwSetValueKey(key, &value, 0, REG_BINARY, &record, sizeof(record));
        (VOID)ZwFlushKey(key);
        ZwClose(key);
    }
    /* Positive resource admission is never successful StartDevice. */
    return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;
}
