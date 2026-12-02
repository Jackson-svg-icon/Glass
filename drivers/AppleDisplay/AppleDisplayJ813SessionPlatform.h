/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_J813_SESSION_PLATFORM_H
#define APPLE_DISPLAY_J813_SESSION_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayJ813Core.h"
#include "AppleDisplayGpuInterface.h"

/*
 * J813 DCP session gates 5b ('D13B'), 5c ('D13C') and 5d ('D13D', screen
 * sleep: blank, hold, restore of iBoot's scanout), kernel side. Failure
 * model: tests/J813-GATE-FAILURE-MODEL.md.
 *
 * Called by AppleDisplayJ813PlatformProbeStart at PASSIVE_LEVEL after the
 * arm was consumed and the read-only probe ran (Probe is its result). Maps
 * the DCP registers and the three inherited DART roots, runs the portable
 * session core with spin polling, watches the mailbox for 2 s, writes
 * REG_BINARY AppleDisplayJ813SessionV1 to the device key and returns a
 * failure status for StartDevice, so BasicDisplay keeps the panel. Memory
 * the DCP was given is never freed; the DCP is left adopted until reboot.
 *
 * Compiled only into AppleDisplay.sys (APPLE_DISPLAY_J813_SESSION).
 */
NTSTATUS AppleDisplayJ813SessionGateRun(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe);
NTSTATUS AppleDisplayJ813SessionGateRunEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe);

/*
 * Gate 6 ('D13G'): the panel owner. Same start as 5c, then the session
 * lives on: a system thread services the mailbox every 2 ms and rewrites
 * AppleDisplayJ813SessionV1 and AppleDisplayJ813OwnerV1 every 10 s and after
 * every power change. STATUS_SUCCESS means the DCP is up and StartDevice
 * may continue on the POST-only path; on failure everything is recorded and
 * StartDevice must fail. Failure model items 26-36.
 */
/*
 * Arm 'D13L' (failure model item 74): copy the DCP's crashlog into REG_BINARY
 * AppleDisplayJ813CrashlogV1, read-only, adopting nothing (no RTKit, no DCP
 * call, no mailbox write). Probe is this start's read-only probe; only a
 * range inside one of its walked sid-23 runs, outside OS RAM, is mapped.
 * The record (v2, items 80-86) also holds the 'CLGH' layout found, a second
 * read's comparison and the display DARTs' error registers (read only).
 * PASSIVE_LEVEL. The caller still fails StartDevice.
 */
/* Read-only administrator COLLECT; every destructive experiment mode refused. */
VOID AppleDisplayJ813OwnerCollect(_Inout_updates_bytes_(Size) PUCHAR Io,
                                  _In_ ULONG Size);
#if APPLE_DISPLAY_J813_BURST
/*
 * Range build, item 6 (experiment version only). J813DcpBurstEnable = 1 was
 * consumed at this StartDevice: the owner started next may run the burst.
 */
VOID AppleDisplayJ813SetBurstArmed(_In_ BOOLEAN Armed);

/*
 * One burst step from DxgkDdiEscape, PASSIVE_LEVEL, in the caller's thread.
 * Io is the caller's fixed ASI_J813_BURST_IO_SIZE buffer, already copied
 * into kernel memory. Refused unless the caller's token is an
 * administrator's; then the owner lock, the step, and the owner record
 * written and flushed before return.
 */
VOID AppleDisplayJ813OwnerBurst(_Inout_updates_bytes_(Size) PUCHAR Io,
                                _In_ ULONG Size);
#endif

NTSTATUS AppleDisplayJ813CrashlogDump(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_j813_probe_result *Probe);
NTSTATUS AppleDisplayJ813CrashlogDumpEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board,
    _In_ const struct asi_j813_probe_result *Probe);

NTSTATUS AppleDisplayJ813OwnerStart(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe);
NTSTATUS AppleDisplayJ813OwnerStartEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_j813_probe_result *Probe);
BOOLEAN AppleDisplayJ813OwnerActive(VOID);
const struct asi_dcp_board_config *AppleDisplayJ813OwnerBoard(VOID);
/* Live active refresh rate (60 inherited, or 120 on J516c ProMotion) and
 * DCP 16.16 timing fps + HDR/XDR capability + per-surface color metadata. */
uint32_t AppleDisplayJ813OwnerRefreshHz(VOID);
uint32_t AppleDisplayJ813OwnerTimingFps16_16(VOID);
BOOLEAN AppleDisplayJ813OwnerHdrCapable(VOID);
NTSTATUS AppleDisplayJ813ScanoutSetColor(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint8_t Colorspace, uint8_t XferFunc, uint32_t EdrHeadroomX1000);
/* Selected remains true after stop, so v3 handles never fall through to a
 * different backend. All functions below require PASSIVE_LEVEL. */
BOOLEAN AppleDisplayJ813ScanoutSelected(VOID);
BOOLEAN AppleDisplayJ813ScanoutExclusive(VOID);
NTSTATUS AppleDisplayJ813ScanoutCaps(struct apple_display_scanout_caps_v3 *Caps);
NTSTATUS AppleDisplayJ813ScanoutRegister(
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback, PVOID Context);
NTSTATUS AppleDisplayJ813ScanoutMap(const uint64_t *Pages, uint32_t Count,
    uint32_t Width, uint32_t Height, uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *Handle, uint64_t *Dva);
NTSTATUS AppleDisplayJ813ScanoutPresent(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *SwapId);
NTSTATUS AppleDisplayJ813ScanoutRetired(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *Retired);
NTSTATUS AppleDisplayJ813ScanoutUnmap(APPLE_DISPLAY_SCANOUT_HANDLE Handle);
/* The internal panel's monitor power; callable at IRQL <= APC_LEVEL. */
NTSTATUS AppleDisplayJ813OwnerSetPanelPower(_In_ BOOLEAN On);
/* Live panel power state (TRUE when panel is unblanked / D0). */
BOOLEAN AppleDisplayJ813OwnerPanelOn(VOID);
/* Deliver any external completion event settled during power/brightness ops.
 * PASSIVE_LEVEL, no AppleDisplay DcpRuntimeLock held. */
VOID AppleDisplayJ813OwnerDeliverPending(VOID);
/* Gate 7 ('D13H') only: Windows' brightness goes through the owner. */
BOOLEAN AppleDisplayJ813OwnerBrightnessEnabled(VOID);
/* Live saved/reported panel brightness in nits (0 if unavailable). */
ULONG AppleDisplayJ813OwnerGetBrightness(VOID);
/* Gate 7: show the POST framebuffer through the DCP (PASSIVE, unlocked). */
NTSTATUS AppleDisplayJ813OwnerAttachSurface(_In_ PHYSICAL_ADDRESS Physical,
                                            _In_ ULONG Width,
                                            _In_ ULONG Height,
                                            _In_ ULONG Pitch);
/* Gate 8 (items 69, 70): the same attach with a back buffer mapped first;
 * *FlipsEnabled when flips are on, *BackMapped when the DART maps the back
 * buffer (then it must never be freed). PASSIVE, unlocked. */
NTSTATUS AppleDisplayJ813OwnerAttachSurfaces(_In_ PHYSICAL_ADDRESS Physical,
                                             _In_ PHYSICAL_ADDRESS BackPhysical,
                                             _In_ ULONG64 BackLength,
                                             _In_ ULONG Width, _In_ ULONG Height,
                                             _In_ ULONG Pitch,
                                             _Out_ BOOLEAN *FlipsEnabled,
                                             _Out_ BOOLEAN *BackMapped);
/* Gate 7: a nits level from Windows; IRQL <= APC_LEVEL. */
NTSTATUS AppleDisplayJ813OwnerSetBrightness(_In_ ULONG Nits);
/*
 * Gate 8 ('D13I'): vsync-paced, tear-free flips (failure model items 55-71).
 * AttachSurfaces maps the back buffer before the first swap (items 69, 70).
 * FlipBegin (PASSIVE) records the
 * frame's damage (NULL = whole screen) as {left, top, right, bottom}, waits
 * for the previous flip, and on STATUS_SUCCESS returns with the owner lock
 * HELD: draw Copy into buffer Index (0 = the POST framebuffer, 1 = the back
 * buffer), then FlipCommit, which flips and releases the lock.
 * STATUS_DEVICE_BUSY: the frame was skipped (item 56); STATUS_DEVICE_NOT_READY:
 * no flips (use the gate 7 path).
 */
BOOLEAN AppleDisplayJ813OwnerFlipArmed(VOID);
NTSTATUS AppleDisplayJ813OwnerFlipBegin(_In_opt_ const LONG *Damage,
                                        _Out_ ULONG *Index, _Out_ LONG *Copy,
                                        _Out_ BOOLEAN *CopyValid);
VOID AppleDisplayJ813OwnerFlipCommit(_In_ BOOLEAN Drawn);
/* PASSIVE_LEVEL. Stops the service thread and writes the final records. */
VOID AppleDisplayJ813OwnerStop(VOID);
/* Graceful normal lifecycle: exact POST restore plus all external token
 * unmaps, while service and completion delivery remain alive on BUSY. */
NTSTATUS AppleDisplayJ813OwnerQuiesce(VOID);
NTSTATUS AppleDisplayJ813OwnerTryStop(VOID);

#endif
