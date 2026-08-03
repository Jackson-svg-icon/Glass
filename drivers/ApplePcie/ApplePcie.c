/* SPDX-License-Identifier: MIT */
/*
 * ARM64 KMDF integration skeleton for Apple's PCIe root complex.
 *
 * The portable ECAM/port/PHY address-arithmetic contract lives in
 * ApplePcieCore.c/.h (ported from m1n1's src/pcie.c) and is exercised by
 * tests/ApplePcieCoreTests.c on the host, with no WDK required. Everything
 * in this file that would need a real Apple-silicon Mac -- MMIO base
 * addresses, interrupt/MSI assignment, PHY bring-up, tunable application,
 * link training -- is stubbed and marked NEEDS-HARDWARE rather than guessed.
 * See README.md for exactly what is and isn't modeled.
 */

#include "ApplePcie.h"

#ifndef APPLE_PCIE_ENABLE_DIAGNOSTICS
#define APPLE_PCIE_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_PCIE_ENABLE_DIAGNOSTICS
#define PCIE_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "ApplePcie: " _format, __VA_ARGS__))
#else
#define PCIE_LOG(_level, _format, ...) do { } while (0)
#endif

static VOID
ApplePcieUnmapResource(
    PAPPLE_PCIE_MMIO_CONTEXT Mmio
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

    WDF_DRIVER_CONFIG_INIT(&config, ApplePcieEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
ApplePcieEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_PCIE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ApplePcieEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = ApplePcieEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_PCIE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = ApplePcieGetContext(device);
    context->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePcieEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PCIE_CONTEXT context = ApplePcieGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    RtlZeroMemory(&context->Ecam, sizeof(context->Ecam));
    context->MemoryResourceCount = 0;
    context->InterruptResourceCount = 0;

    /*
     * Generic ACPI/WDF resource-list plumbing: count what firmware handed
     * us. This is mechanical (matches AppleSpi3Diag's EvtPrepareHardware
     * loop) and does not depend on any Apple-specific constant.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            context->InterruptResourceCount++;
        } else if (descriptor->Type == CmResourceTypeMemory) {
            context->MemoryResourceCount++;
        }
    }

    PCIE_LOG(DPFLTR_INFO_LEVEL,
             "resource memory-count=%lu interrupt-count=%lu\n",
             context->MemoryResourceCount, context->InterruptResourceCount);

    /*
     * NEEDS-HARDWARE: everything past counting resources requires facts this
     * repo does not have and must not guess:
     *
     *   - Which ACPI/_CRS memory resource (index/order) is the ECAM window
     *     vs. per-port/per-PHY register blocks. m1n1 reads these out of the
     *     ADT's per-device "reg" array (pcie.c:240-393); the ACPI-side
     *     resource ordering this KMDF driver would see from an ACPI\NTAS0012
     *     device object is unverified on real T-series hardware -- there is
     *     no ADT/DSDT capture to correlate against here.
     *   - Port count and per-port/per-PHY base addresses (ApplePcieCore.h's
     *     README "Left to runtime": PHY bring-up, per-lane fuse trimming,
     *     tunable application, MSI mapping, link training/LTSSM polling).
     *   - Interrupt vector assignment / MSI table programming.
     *
     * Once a real base address and port/PHY topology are confirmed on
     * hardware, register access should use READ_REGISTER_ULONG/
     * WRITE_REGISTER_ULONG against ApplePcieCore.h's verified offsets
     * (NTASI_APCIE_PORT_*, NTASI_DWC_DBI_*) -- those offsets are pinned and
     * tested, only the base address/topology is unverified.
     */
    PCIE_LOG(DPFLTR_ERROR_LEVEL, "%s",
             "stage=prepare-hardware NEEDS-HARDWARE: ECAM/port/PHY base "
             "addresses and topology are ADT-derived and unverified on real "
             "hardware; PCIe root-complex bring-up is not implemented\n");
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
ApplePcieEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PCIE_CONTEXT context = ApplePcieGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    ApplePcieUnmapResource(&context->Ecam);
    return STATUS_SUCCESS;
}
