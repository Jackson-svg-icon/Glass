/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleSioCore.h"

#define APPLE_SIO_TAG 'oiSA'

/*
 * MMIO context for the SIO/ASC mailbox register window. SIO rides on RTKit
 * (see the driver roadmap), so at runtime this device also needs the
 * RTKit mailbox doorbell/status registers; apple-rtkit-core is a separate,
 * not-yet-integrated seam, so only the bare mapping bookkeeping lives here.
 */
typedef struct _APPLE_SIO_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_SIO_MMIO_CONTEXT, *PAPPLE_SIO_MMIO_CONTEXT;

/*
 * Host-side firmware-staging state AppleSioCore.c's copy_rules[] walk would
 * populate: the DMA mapping list alloc_mapped_data()/mapping_fixup() build,
 * and the flat (key,value) parameter list add_fwdata() emits. Sized to the
 * seam's own capacity constants.
 */
typedef struct _APPLE_SIO_FIRMWARE_STAGE {
    struct ntasi_sio_mapping Mappings[NTASI_SIO_MAX_FWDATA];
    int MappingCount;
    struct ntasi_sio_fwparam Params[NTASI_SIO_MAX_FWPARAMS];
    int ParamCount;
    BOOLEAN Staged;
} APPLE_SIO_FIRMWARE_STAGE, *PAPPLE_SIO_FIRMWARE_STAGE;

typedef struct _APPLE_SIO_CONTEXT {
    WDFDEVICE Device;
    APPLE_SIO_MMIO_CONTEXT Mmio;
    APPLE_SIO_FIRMWARE_STAGE FirmwareStage;
    ULONG InterruptResourceCount;
    ULONG MemoryResourceCount;
} APPLE_SIO_CONTEXT, *PAPPLE_SIO_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SIO_CONTEXT, AppleSioGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSioEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSioEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSioEvtReleaseHardware;
