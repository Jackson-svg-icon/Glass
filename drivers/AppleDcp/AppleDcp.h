/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

/*
 * DCP composes three endpoint codecs (classic dcpep, dptx-port, and the
 * boot-time iboot swap interface) on top of the shared RTKit mailbox codec
 * and AFK/EPIC ring-framing codec in drivers/AppleRtkit/. Those two modules
 * are referenced here by relative path exactly like AppleSpi3Diag.h reaches
 * into ../AppleSpiHid/ for its shared transport modules.
 */
#include "AppleDcpDcpepCore.h"
#include "AppleDcpDptxCore.h"
#include "AppleDcpIbootCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"
#include "../AppleRtkit/AppleAfkCore.h"

#define APPLE_DCP_TAG 'PcdA'

typedef struct _APPLE_DCP_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_DCP_MMIO_CONTEXT, *PAPPLE_DCP_MMIO_CONTEXT;

typedef struct _APPLE_DCP_CONTEXT {
    WDFDEVICE Device;
    APPLE_DCP_MMIO_CONTEXT Mmio;
    /*
     * NEEDS-HARDWARE: whether ACPI \NTAS0020 exposes any AP-visible MMIO
     * aperture at all (as opposed to every interaction riding the ASC
     * mailbox + shared memory) is unknown without a live T6050 capture.
     * Mmio.Base stays NULL, and HardwareReady stays FALSE, until a real
     * mailbox transport exists to actually drive the device.
     */
    BOOLEAN HardwareReady;
    ULONG MessagesComposed;
} APPLE_DCP_CONTEXT, *PAPPLE_DCP_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_DCP_CONTEXT, AppleDcpGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleDcpEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleDcpEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleDcpEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleDcpEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleDcpEvtD0Exit;
