/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "ApplePcieCore.h"

#define APPLE_PCIE_TAG 'cPpA'

/*
 * One {Base, Length} mapping per MMIO window this driver would need on real
 * hardware. The seam models three independent address spaces (ECAM config
 * space, per-port control registers, per-PHY/PHY-IP register blocks); Apple's
 * ADT typically exposes ECAM plus one "reg" entry per port/PHY rather than a
 * single fixed-size window, so the real count/layout is ADT-driven and is
 * NOT guessed here -- see ApplePcieEvtPrepareHardware.
 */
typedef struct _APPLE_PCIE_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_PCIE_MMIO_CONTEXT, *PAPPLE_PCIE_MMIO_CONTEXT;

typedef struct _APPLE_PCIE_CONTEXT {
    WDFDEVICE Device;
    APPLE_PCIE_MMIO_CONTEXT Ecam;
    ULONG MemoryResourceCount;
    ULONG InterruptResourceCount;
} APPLE_PCIE_CONTEXT, *PAPPLE_PCIE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PCIE_CONTEXT, ApplePcieGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ApplePcieEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ApplePcieEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ApplePcieEvtReleaseHardware;
