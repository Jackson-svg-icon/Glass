/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleSpmiCore.h"

#define APPLE_SPMI_TAG 'impS'

/*
 * NEEDS-HARDWARE: a real T6050 ACPI companion device is expected to expose
 * exactly one CmResourceTypeMemory range for the SPMI controller's
 * status/cmd/reply register block (spmi.c's single MMIO BAR), and to convey
 * -- via a custom _DSD, or some other ACPI mechanism not yet designed -- the
 * "gen" property m1n1 reads from the ADT (see spmi_init(), spmi.c:106-120)
 * that selects ntasi_spmi_regs_gen1 vs. ntasi_spmi_regs_gen4. Neither the
 * _DSD shape nor the real MMIO base is known without hardware/ACPI table
 * access, so both are left unresolved here rather than guessed.
 */
typedef struct _APPLE_SPMI_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_SPMI_MMIO_CONTEXT, *PAPPLE_SPMI_MMIO_CONTEXT;

typedef struct _APPLE_SPMI_CONTEXT {
    WDFDEVICE Device;
    APPLE_SPMI_MMIO_CONTEXT Registers;
    /* NEEDS-HARDWARE: which generation's register map (gen1 vs. gen4) and
     * offsets apply to this instance is an ACPI/_DSD fact, not decided here.
     * NULL until EvtDevicePrepareHardware resolves it (it never does yet). */
    const struct ntasi_spmi_regs *RegisterMap;
} APPLE_SPMI_CONTEXT, *PAPPLE_SPMI_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SPMI_CONTEXT, AppleSpmiGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSpmiEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSpmiEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSpmiEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSpmiEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSpmiEvtD0Exit;

/*
 * NEEDS-HARDWARE: issues one SPMI bus transaction (encode via AppleSpmiCore's
 * ntasi_spmi_cmd_* builders, write to Registers.Base + RegisterMap->cmd_offset,
 * poll Registers.Base + RegisterMap->status_offset via
 * ntasi_spmi_status_tx_empty/rx_empty, then read
 * Registers.Base + RegisterMap->reply_offset and validate it with
 * ntasi_spmi_reply_check_frame). Not implemented: doing so without a real
 * MMIO base and confirmed register generation would mean guessing hardware
 * behavior, which this project does not do. Always returns
 * STATUS_NOT_IMPLEMENTED.
 */
NTSTATUS
AppleSpmiIssueCommand(
    _In_ PAPPLE_SPMI_CONTEXT Context,
    _In_ UINT8 Sid,
    _In_ UINT8 Opcode,
    _In_ UINT16 Extra
    );
