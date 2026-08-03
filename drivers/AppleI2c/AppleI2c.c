/* SPDX-License-Identifier: MIT */
/*
 * ARM64 KMDF bring-up skeleton for the Apple/PASemi I2C controller
 * (ACPI\NTAS0021). The FIFO command-word codec (MTXFIFO/MRXFIFO/SMSTA/CTL
 * bit layouts) is the portable, host-tested AppleI2cCore module -- see
 * tests/. Everything below is new WDF glue over that MIT seam; unlike
 * AppleSpi3Diag (which reverse-engineered exact physical addresses on real
 * j316s hardware), this driver has never run on real Apple Silicon: it does
 * not know T6050's actual ACPI \NTAS0021 resource shape, PMGR power-enable
 * sequence, or any FIFO timing/backoff constants, so those are stubbed and
 * clearly marked NEEDS-HARDWARE rather than guessed.
 */

#include "AppleI2c.h"

static uint32_t
AppleI2cRead32(
    void *Context,
    uint32_t Offset
    )
{
    PAPPLE_I2C_MMIO_CONTEXT mmio = Context;

    return READ_REGISTER_ULONG((volatile ULONG *)(mmio->Base + Offset));
}

static VOID
AppleI2cWrite32(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    PAPPLE_I2C_MMIO_CONTEXT mmio = Context;

    WRITE_REGISTER_ULONG((volatile ULONG *)(mmio->Base + Offset), Value);
}

static NTSTATUS
AppleI2cMapResource(
    PAPPLE_I2C_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleI2cUnmapResource(
    PAPPLE_I2C_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

/*
 * Demonstrates wiring AppleI2cCore's pure word-builders to real MMIO: the
 * START-token write itself is genuine (the register offset and bit layout
 * are known-good, ported verbatim from m1n1). What is NOT implemented is
 * everything after it -- waiting for SMSTA XFER_ENDED / MRXFIFO !EMPTY, and
 * bringing the controller's PMGR clock gate up in the first place (a
 * separate, not-yet-built apple-pmgr-core seam; see
 * drivers/_SCAFFOLD_SPEC.md's ACPI-ID table, NTAS0030). AppleI2cCore's own
 * README is explicit that m1n1's timing loops (10us/5000-iter MRXFIFO poll,
 * 50000-iter SMSTA poll) are integration behavior, not part of the codec, so
 * this driver does not invent iteration counts or timeouts for them -- it
 * fails closed instead.
 */
static NTSTATUS
AppleI2cTransfer(
    PAPPLE_I2C_CONTEXT Context,
    UCHAR Address,
    BOOLEAN Read
    )
{
    uint32_t startWord;
    int codecStatus;

    Context->TransfersAttempted++;

    if (!Context->HardwareReady) {
        Context->NotImplementedTransfers++;
        return STATUS_NOT_IMPLEMENTED;
    }

    codecStatus = ntasi_i2c_mtxfifo_start_word(Address, Read != FALSE, &startWord);
    if (codecStatus != NTASI_I2C_OK) {
        Context->TransferErrors++;
        return STATUS_INVALID_PARAMETER;
    }

    // NEEDS-HARDWARE: writing the START word is real, but nothing below it
    // is implemented -- the driver has no validated way to know when the
    // controller has actually latched the address without a live SMSTA
    // poll loop, whose bound this scaffold refuses to guess. A single,
    // non-blocking status read is taken for diagnostics only; it is not a
    // substitute for the poll-to-completion loop a real transfer needs.
    AppleI2cWrite32(&Context->Mmio, NTASI_I2C_REG_MTXFIFO, startWord);
    {
        uint32_t status = AppleI2cRead32(&Context->Mmio, NTASI_I2C_REG_SMSTA);

        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleI2c: start-word issued addr=%02x read=%u "
                   "smsta=%08x busy=%u ended=%u (poll loop not implemented)\n",
                   Address, Read != FALSE, status,
                   ntasi_i2c_status_xfer_busy(status),
                   ntasi_i2c_status_xfer_ended(status)));
    }

    Context->NotImplementedTransfers++;
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleI2cEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleI2cEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_I2C_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleI2cEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleI2cEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleI2cEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleI2cEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_I2C_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleI2cGetContext(device);
    context->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = device;
    return WdfWaitLockCreate(&lockAttributes, &context->TransferLock);
}

NTSTATUS
AppleI2cEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->HardwareReady = FALSE;
    context->InterruptResourceCount = 0;
    context->TransfersAttempted = 0;
    context->TransferErrors = 0;
    context->NotImplementedTransfers = 0;
    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));

    // NEEDS-HARDWARE: which resource index/count ACPI actually assigns to
    // \NTAS0021, and whether more than one memory resource is present (e.g.
    // a PASemi block shared across several I2C bus instances), is
    // unverified without a real ACPI _CRS from hardware. This walks the
    // list generically and maps the first memory resource it finds,
    // accepting whatever length is given rather than asserting one.
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            context->InterruptResourceCount++;
            continue;
        }

        if (descriptor->Type != CmResourceTypeMemory || context->Mmio.Base != NULL)
            continue;

        status = AppleI2cMapResource(&context->Mmio, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    if (context->Mmio.Base == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        AppleI2cUnmapResource(&context->Mmio);
    return status;
}

NTSTATUS
AppleI2cEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->HardwareReady = FALSE;
    AppleI2cUnmapResource(&context->Mmio);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleI2cEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    // NEEDS-HARDWARE: bringing the PASemi block out of reset requires the
    // PMGR power-enable sequence (apple-pmgr-core, ACPI\NTAS0030) this
    // scaffold does not implement, plus the ADT-derived register base that
    // sequence depends on. The device object starts successfully -- PnP is
    // allowed to proceed -- but the bus is left explicitly not-ready so no
    // caller can mistake this for a working I2C controller.
    context->HardwareReady = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleI2cEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    context->HardwareReady = FALSE;
    return STATUS_SUCCESS;
}
