/* SPDX-License-Identifier: MIT */

#pragma once

/*
 * KMDF integration skeleton for the Apple GPIO / pin-controller ACPI node
 * (ACPI\NTAS0066).
 *
 * CLEAN-ROOM REIMPLEMENTATION: clean-room reimplementation from documented
 * Apple GPIO/efuse register behavior; the GPL Linux driver
 * (drivers/pinctrl/pinctrl-apple-gpio.c) was read as behavioral reference
 * only, no code copied. See AppleGpioCore.h for the full register-model
 * provenance and README.md for what is/isn't verified against real
 * hardware.
 *
 * This retires drivers/AppleSpiHid/AppleGpio.c: that file is
 * GPL-2.0-only and quarantined to the AppleSpiHid/AppleSpi3Diag bring-up
 * tree. This driver is the clean, MIT-licensed, independently-derived
 * replacement intended for general use. AppleSpiHid/AppleGpio.c itself is
 * left untouched -- superseded, not modified.
 */

#include <ntddk.h>
#include <wdf.h>

#include "AppleGpioCore.h"

#define APPLE_GPIO_TAG 'ipGA'

typedef struct _APPLE_GPIO_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_GPIO_MMIO_CONTEXT, *PAPPLE_GPIO_MMIO_CONTEXT;

typedef struct _APPLE_GPIO_CONTEXT {
    WDFDEVICE Device;
    APPLE_GPIO_MMIO_CONTEXT Mmio;
    /*
     * Pin count for this block instance. Real Apple GPIO block instances
     * (AP pinctrl, nub/PMU GPIO, ...) have very different pin counts; this
     * is instance/platform data (the ADT-side analogue is the
     * `apple,npins` property), never a hardware constant, and is left 0
     * ("unknown") until a confirmed ACPI binding populates it. See
     * AppleGpioEvtPrepareHardware.
     */
    ULONG PinCount;
} APPLE_GPIO_CONTEXT, *PAPPLE_GPIO_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_GPIO_CONTEXT, AppleGpioGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleGpioEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleGpioEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleGpioEvtReleaseHardware;

/*
 * Each entry point below documents exactly what it would do once wired to
 * real MMIO: read the pin's GPIOx register with READ_REGISTER_ULONG at
 * Context->Mmio.Base + apple_gpio_pin_offset(Pin), transform it with the
 * matching AppleGpioCore.h apple_gpio_build_*()/apple_gpio_decode()
 * function, and (for writes) write the result back with
 * WRITE_REGISTER_ULONG.
 *
 * NEEDS-HARDWARE: all of them are left unimplemented and return
 * STATUS_NOT_IMPLEMENTED. The register *model* (AppleGpioCore.c) is
 * derived from documented behavior and is host-tested, but this driver
 * has no confirmed ACPI binding yet for: which pin index space this
 * ACPI\NTAS0066 companion node's _CRS memory resource actually is, the
 * per-instance pin count (the `apple,npins` ADT-property analogue), or
 * how interrupt groups here map onto the platform's interrupt controller.
 * Guessing any of those and driving real MMIO from it is exactly the
 * failure mode this scaffold is required to avoid -- so every pin
 * operation fails closed until that binding is confirmed on real
 * hardware.
 */

NTSTATUS
AppleGpioConfigureOutput(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ int Value
    );

NTSTATUS
AppleGpioConfigureInput(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    );

NTSTATUS
AppleGpioGetValue(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _Out_ int *Value
    );

NTSTATUS
AppleGpioSetValue(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ int Value
    );

NTSTATUS
AppleGpioSetPeripheral(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ ULONG Function
    );

NTSTATUS
AppleGpioSetPull(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ enum apple_gpio_pull Pull
    );

NTSTATUS
AppleGpioConfigureInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _In_ enum apple_gpio_trigger Trigger,
    _In_ ULONG Group
    );

NTSTATUS
AppleGpioMaskInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    );

NTSTATUS
AppleGpioAcknowledgeInterrupt(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin
    );

NTSTATUS
AppleGpioIsInterruptPending(
    _In_ PAPPLE_GPIO_CONTEXT Context,
    _In_ ULONG Pin,
    _Out_ BOOLEAN *Pending
    );
