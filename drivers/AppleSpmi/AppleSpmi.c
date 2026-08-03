/* SPDX-License-Identifier: MIT */

#include "AppleSpmi.h"

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSpmiEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSpmiEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_SPMI_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSpmiEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSpmiEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleSpmiEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSpmiEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_SPMI_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSpmiGetContext(device);
    context->Device = device;
    context->RegisterMap = NULL;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpmiEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPMI_CONTEXT context = AppleSpmiGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG memoryResources = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    RtlZeroMemory(&context->Registers, sizeof(context->Registers));
    context->RegisterMap = NULL;

    /*
     * NEEDS-HARDWARE: this generically maps the first CmResourceTypeMemory
     * range the ACPI companion device reports. Confirming that this is in
     * fact the SPMI status/cmd/reply block (as opposed to some other
     * resource), and resolving which of ntasi_spmi_regs_gen1/_gen4 applies,
     * both require the real ACPI\NTAS0033 device's _CRS/_DSD, which is not
     * available on this development host. No physical address or register
     * generation is guessed.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        memoryResources++;
        if (context->Registers.Base != NULL)
            continue;

        context->Registers.Base = (PUCHAR)MmMapIoSpaceEx(
            descriptor->u.Memory.Start, descriptor->u.Memory.Length,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (context->Registers.Base == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Exit;
        }
        context->Registers.Length = descriptor->u.Memory.Length;
    }

    if (memoryResources == 0 || context->Registers.Base == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    /* NEEDS-HARDWARE: register-generation selection (see AppleSpmi.h) is not
     * performed; RegisterMap stays NULL, so AppleSpmiIssueCommand() fails
     * closed rather than assuming gen1 or gen4. */

Exit:
    if (!NT_SUCCESS(status) && context->Registers.Base != NULL) {
        MmUnmapIoSpace(context->Registers.Base, context->Registers.Length);
        RtlZeroMemory(&context->Registers, sizeof(context->Registers));
    }
    return status;
}

NTSTATUS
AppleSpmiEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPMI_CONTEXT context = AppleSpmiGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    if (context->Registers.Base != NULL) {
        MmUnmapIoSpace(context->Registers.Base, context->Registers.Length);
        RtlZeroMemory(&context->Registers, sizeof(context->Registers));
    }
    context->RegisterMap = NULL;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpmiEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    /* NEEDS-HARDWARE: bringing the bus to a known state (e.g. draining any
     * leftover RX data, per spmi.c's raw_command() comments) requires the
     * register mapping this driver does not yet resolve. Nothing to do. */
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpmiEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpmiIssueCommand(
    _In_ PAPPLE_SPMI_CONTEXT Context,
    _In_ UINT8 Sid,
    _In_ UINT8 Opcode,
    _In_ UINT16 Extra
    )
{
    UNREFERENCED_PARAMETER(Sid);
    UNREFERENCED_PARAMETER(Opcode);
    UNREFERENCED_PARAMETER(Extra);

    /*
     * NEEDS-HARDWARE: AppleSpmiCore's ntasi_spmi_cmd_encode() (and the
     * ntasi_spmi_cmd_reset/sleep/shutdown/wakeup/reg0_write/ext_* builders
     * layered on it) are ready to produce the exact 32-bit command word
     * m1n1's raw_command() writes. What is not implemented is the MMIO
     * write to Context->Registers.Base + Context->RegisterMap->cmd_offset,
     * the status-word poll loop (ntasi_spmi_status_tx_empty/rx_empty), and
     * the reply read/validate step (ntasi_spmi_reply_check_frame) -- all of
     * which require Context->RegisterMap to be non-NULL (see
     * AppleSpmiEvtPrepareHardware) and real hardware to validate timing
     * against. Returning a placeholder register offset or generation would
     * be guessing; this returns STATUS_NOT_IMPLEMENTED instead.
     */
    if (Context->RegisterMap == NULL || Context->Registers.Base == NULL)
        return STATUS_NOT_IMPLEMENTED;

    return STATUS_NOT_IMPLEMENTED;
}
