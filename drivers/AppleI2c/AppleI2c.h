/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleI2cCore.h"

#define APPLE_I2C_TAG 'CI2A'

typedef struct _APPLE_I2C_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_I2C_MMIO_CONTEXT, *PAPPLE_I2C_MMIO_CONTEXT;

typedef struct _APPLE_I2C_CONTEXT {
    WDFDEVICE Device;
    WDFWAITLOCK TransferLock;
    APPLE_I2C_MMIO_CONTEXT Mmio;
    /*
     * NEEDS-HARDWARE: set TRUE only once a real PMGR power-enable sequence
     * (see AppleI2cEvtD0Entry) has been implemented and validated against
     * hardware. Left FALSE by this scaffold so callers cannot mistake an
     * inert device for a usable bus.
     */
    BOOLEAN HardwareReady;
    ULONG InterruptResourceCount;
    ULONG TransfersAttempted;
    ULONG TransferErrors;
    ULONG NotImplementedTransfers;
} APPLE_I2C_CONTEXT, *PAPPLE_I2C_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_I2C_CONTEXT, AppleI2cGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleI2cEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleI2cEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleI2cEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleI2cEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleI2cEvtD0Exit;
