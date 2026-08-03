/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration skeleton for Apple SIO, the peripheral DMA coprocessor.
 *
 * AppleSioCore.c/.h (ported from m1n1's src/sio.c/.h, MIT) model the
 * bootloader-side ADT->firmware-blob staging contract: the copy_rules[]
 * table, the 4-character key codec, keyed-blob validation, the (key,value)
 * firmware-parameter pair encoding, and the page-granular placement math
 * that packs firmware blobs into DMA mappings. None of that touches MMIO.
 *
 * What is NOT modeled by the core, and is stubbed here, is everything that
 * requires real T-series hardware or ADT data: the SIO/RTKit mailbox MMIO
 * base and length, interrupt assignment, walking the actual Apple Device
 * Tree to read the copy_rules[] source properties, and the RTKit handshake
 * that would consume the staged firmware parameters at runtime. This driver
 * has no ADT capture to verify any of that against, so it is left as clearly
 * marked NEEDS-HARDWARE stubs rather than guessed.
 */

#include "AppleSio.h"

#ifndef APPLE_SIO_ENABLE_DIAGNOSTICS
#define APPLE_SIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SIO_ENABLE_DIAGNOSTICS
#define SIO_LOG(_level, _format, ...)                                           \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleSio: " _format, __VA_ARGS__))
#else
#define SIO_LOG(_level, _format, ...) do { } while (0)
#endif

/*
 * Mechanical MMIO helpers over whatever region EvtDevicePrepareHardware maps.
 * Not currently called: no verified register offsets exist for the SIO/RTKit
 * mailbox on this seam (sio.c itself never touches MMIO -- see AppleSio.h),
 * so wiring these into a real init sequence is NEEDS-HARDWARE work. Kept
 * here, unused, as the same Read32/Write32 shape AppleSpi3Diag.c uses, ready
 * for whichever real register map a future ADT capture supplies.
 */
static uint32_t
AppleSioRead32(
    PAPPLE_SIO_MMIO_CONTEXT Mmio,
    ULONG Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset));
}

static VOID
AppleSioWrite32(
    PAPPLE_SIO_MMIO_CONTEXT Mmio,
    ULONG Offset,
    ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset), Value);
}

static VOID
AppleSioUnmapResource(
    PAPPLE_SIO_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSioEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_SIO_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSioEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSioEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_SIO_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSioGetContext(device);
    context->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSioEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SIO_CONTEXT context = AppleSioGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->InterruptResourceCount = 0;
    context->MemoryResourceCount = 0;
    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));
    RtlZeroMemory(&context->FirmwareStage, sizeof(context->FirmwareStage));

    /*
     * Generic, mechanical WDF resource-list walk (matches
     * AppleSpi3Diag.c's AppleSpi3EvtPrepareHardware loop) -- this is not a
     * guessed hardware constant, just counting/mapping whatever ACPI handed
     * us. Unlike AppleSpi3Diag, there is no bring-up-verified physical
     * address to match against here, so the first memory resource found is
     * mapped generically rather than matched to a named region.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            context->InterruptResourceCount++;
            continue;
        }

        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        context->MemoryResourceCount++;
        if (context->Mmio.Base == NULL) {
            context->Mmio.Length = descriptor->u.Memory.Length;
            context->Mmio.Base = MmMapIoSpaceEx(descriptor->u.Memory.Start,
                                                descriptor->u.Memory.Length,
                                                PAGE_READWRITE | PAGE_NOCACHE);
            SIO_LOG(context->Mmio.Base != NULL ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                     "resource PA=%08lx:%08lx length=0x%lx mapped=%d\n",
                     descriptor->u.Memory.Start.HighPart,
                     descriptor->u.Memory.Start.LowPart,
                     descriptor->u.Memory.Length, context->Mmio.Base != NULL);
        }
    }

    SIO_LOG(DPFLTR_INFO_LEVEL,
             "resource memory-count=%lu interrupt-count=%lu\n",
             context->MemoryResourceCount, context->InterruptResourceCount);

    /*
     * NEEDS-HARDWARE: everything past generic resource enumeration needs a
     * real T-series ADT capture, which is not available on this host:
     *   - which mapped memory resource (if more than one) is the SIO/RTKit
     *     mailbox versus some other region ACPI happens to expose;
     *   - the RTKit mailbox doorbell/status register offsets and the boot
     *     handshake sequence (apple-rtkit-core is a separate, not-yet-
     *     integrated seam);
     *   - walking the real ADT to read the copy_rules[] source properties
     *     ("asio-ascwrap-tunables", "map-range", "dmashim", "device-type")
     *     that AppleSioCore.c's portable logic expects as input -- Windows
     *     ACPI does not expose the Apple Device Tree, so this needs a
     *     documented translation strategy before it can be implemented;
     *   - actually driving AppleSioCore.c's ntasi_sio_place_fwdata() /
     *     ntasi_sio_fwparam_encode() over that real data and handing the
     *     result to RTKit.
     * None of these are guessed here. Unmap what was mapped and report not
     * implemented rather than proceed on invented values.
     */
    SIO_LOG(DPFLTR_WARNING_LEVEL, "%s",
             "NEEDS-HARDWARE: ADT copy-rule sourcing and RTKit mailbox bring-up "
             "are not implemented; no verified T-series MMIO/ADT data available\n");
    AppleSioUnmapResource(&context->Mmio);
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleSioEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SIO_CONTEXT context = AppleSioGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleSioUnmapResource(&context->Mmio);
    return STATUS_SUCCESS;
}
