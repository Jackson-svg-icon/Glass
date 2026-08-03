/* SPDX-License-Identifier: MIT */

#include "AppleGpio.h"

static
VOID
AppleGpioUnmapResource(
    PAPPLE_GPIO_MMIO_CONTEXT Target
    )
{
    if (Target->Base != NULL)
        MmUnmapIoSpace(Target->Base, Target->Length);
    Target->Base = NULL;
    Target->Length = 0;
}

static
NTSTATUS
AppleGpioMapResource(
    PAPPLE_GPIO_MMIO_CONTEXT Target,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Target->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                  Descriptor->u.Memory.Length,
                                  PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Target->Length = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleGpioEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleGpioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_GPIO_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleGpioEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleGpioEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_GPIO_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleGpioGetContext(device);
    context->Device = device;
    context->PinCount = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleGpioEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_GPIO_CONTEXT context = AppleGpioGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_DEVICE_CONFIGURATION_ERROR;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));
    context->PinCount = 0;

    /*
     * Map the ACPI\NTAS0066 companion's first CmResourceTypeMemory
     * resource -- this is a mechanical WDF resource-list walk, not a
     * guessed base address. Every field-level pin operation past this
     * point is still NEEDS-HARDWARE (see AppleGpio.h) because the pin
     * count and interrupt-group routing for this instance are not yet
     * confirmed against real ACPI firmware.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        status = AppleGpioMapResource(&context->Mmio, descriptor);
        break;
    }

    if (context->Mmio.Base == NULL) {
        if (NT_SUCCESS(status))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        return status;
    }

    /*
     * NEEDS-HARDWARE: the per-instance pin count (ADT `apple,npins`
     * analogue) would be read from an ACPI _DSD property here. Left 0
     * ("unknown") until that binding is confirmed; apple_gpio_pin_is_valid
     * treats pin_count==0 as "every pin invalid", so this fails closed
     * rather than silently accepting an unbounded pin index.
     */
    return STATUS_SUCCESS;
}

NTSTATUS
AppleGpioEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_GPIO_CONTEXT context = AppleGpioGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleGpioUnmapResource(&context->Mmio);
    context->PinCount = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleGpioConfigureOutput(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ int Value
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Value);

    /*
     * NEEDS-HARDWARE: would validate apple_gpio_pin_is_valid(Pin,
     * Context->PinCount), then READ_REGISTER_ULONG the pin's GPIOx
     * register, pass it through apple_gpio_build_configure_output(raw,
     * Value), and WRITE_REGISTER_ULONG the result back. Left
     * unimplemented until PinCount is populated from a confirmed ACPI
     * binding (see AppleGpioEvtPrepareHardware).
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioConfigureInput(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);

    /* NEEDS-HARDWARE: same shape as AppleGpioConfigureOutput, using
     * apple_gpio_build_configure_input(). */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioGetValue(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _Out_ int *Value
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);

    if (Value != NULL)
        *Value = 0;

    /*
     * NEEDS-HARDWARE: would READ_REGISTER_ULONG the pin's GPIOx register
     * and pass it to apple_gpio_decode(), returning decoded.data.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioSetValue(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ int Value
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Value);

    /* NEEDS-HARDWARE: same shape as AppleGpioConfigureOutput, using
     * apple_gpio_build_set_value(). */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioSetPeripheral(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ ULONG Function
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Function);

    /* NEEDS-HARDWARE: same shape as AppleGpioConfigureOutput, using
     * apple_gpio_build_set_peripheral(). */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioSetPull(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ enum apple_gpio_pull Pull
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Pull);

    /*
     * NEEDS-HARDWARE: same shape as AppleGpioConfigureOutput, using
     * apple_gpio_build_set_pull(). See AppleGpioCore.h's field-position
     * note: PULL is modeled at the field-position level only, with no
     * reference-driver evidence it is ever exercised in software, so this
     * stays fail-closed even more conservatively than the other setters.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioConfigureInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ enum apple_gpio_trigger Trigger,
    _In_ ULONG Group
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Trigger);
    UNREFERENCED_PARAMETER(Group);

    /*
     * NEEDS-HARDWARE: would validate apple_gpio_group_is_valid(Group) and
     * apple_gpio_pin_is_valid(), then apply
     * apple_gpio_build_configure_interrupt(). Left unimplemented: how this
     * ACPI companion's interrupt groups map onto the platform interrupt
     * controller is not confirmed (see AppleGpio.h).
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioMaskInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);

    /* NEEDS-HARDWARE: same shape as AppleGpioConfigureOutput, using
     * apple_gpio_build_mask_interrupt(). */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioAcknowledgeInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);

    /*
     * NEEDS-HARDWARE: would READ_REGISTER_ULONG the pin's GPIOx register
     * to learn its current GROUP field, compute
     * apple_gpio_interrupt_status_offset(Pin, group), and
     * WRITE_REGISTER_ULONG apple_gpio_interrupt_ack_value(Pin) to that
     * offset.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleGpioIsInterruptPending(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _Out_ BOOLEAN *Pending
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Pin);

    if (Pending != NULL)
        *Pending = FALSE;

    /*
     * NEEDS-HARDWARE: would READ_REGISTER_ULONG the pin's GPIOx register
     * for its GROUP field, READ_REGISTER_ULONG the status word at
     * apple_gpio_interrupt_status_offset(Pin, group), and evaluate
     * apple_gpio_interrupt_is_pending().
     */
    return STATUS_NOT_IMPLEMENTED;
}
