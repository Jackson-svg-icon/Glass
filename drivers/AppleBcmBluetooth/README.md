# Apple BCM4377/BCM4388 Bluetooth transport

This ARM64 KMDF driver binds the Apple PCIe Bluetooth functions (`14e4:5f71`
and `14e4:5f72`) and exposes a static `MS_BTHX_BTHMINI` child to the Windows
Bluetooth stack. That transport-miniport model is the same one `bthusb.sys`
implements over USB (`bthxddi.h`'s five `IOCTL_BTHX_*` codes:
`GET_VERSION`/`SET_VERSION`/`QUERY_CAPABILITIES`/`WRITE_HCI`/`READ_HCI`); it
is bus-agnostic by design, so binding it to a PCIe Converged-IPC transport
instead of a USB one is the correct, not merely convenient, choice for a
non-USB Bluetooth radio.

The converged-IPC ABI, control messages, ring numbering, entry layouts,
config-space vendor windows, OTP TLV format, calibration/PTB vendor HCI
commands, and BD_ADDR placeholder-detection logic are clean-room adaptations
of Asahi Linux's `drivers/bluetooth/hci_bcm4377.c`. The portable protocol
core has no Linux or Windows dependency and is covered by host tests in
`drivers/AppleBcmBluetooth/tests/` (run with `tests/run-host-tests.sh`) plus
the pre-existing shared `tests/AppleBcmWirelessCoreTests.c` at the repo root.

## Two transports, one protocol core

**Synthetic (QEMU test transport).** Selected only by the unique
`PCI\VEN_14E4&DEV_5F72&SUBSYS_00021B36` identity. Boots a firmware state
machine without shipping vendor firmware, negotiates RTI context version
1/capabilities 2, creates real guest-DMA control and HCI rings, and
transports HCI commands and events through those rings. This path is
unchanged from the previously-validated baseline.

**Physical (production BCM4387/4388 IDs).** Was previously a hard
`STATUS_NOT_SUPPORTED` before any resource parsing. It now runs a fully
instrumented, staged bring-up sequence -- resource classification, BAR
mapping, PCI config-space vendor-window programming, a function-level reset
with a full configuration save/restore, live OTP read/parse,
firmware-manifest resolution and
SHA-256 verification, MSI interrupt connection, DART client acquisition,
firmware download, the RTI handshake, ring creation, and HCI
Reset/Read-Local-Version/Read-BD_ADDR -- logging a distinct, greppable
`stage=... status=0x...` line and a structured binary telemetry snapshot at
every step.

**The physical path now goes all the way to a live HCI transport.** The two
gates that previously stopped it are closed:

1. **The DART client interface exists.** `AppleDart.sys` publishes the single
   reconciled contract in `drivers/AppleBcmCommon/AppleDartClientAbi.h`
   (interface class `{C6282074-5ECC-496C-A111-FB1E6D0C8D10}`,
   `IRP_MJ_INTERNAL_DEVICE_CONTROL`, opcodes QUERY_PROVIDER / ACQUIRE /
   RELEASE / MAP / UNMAP / QUERY_STATS), and this driver consumes it through
   the shared `AppleBcmDartClient` library using RID `0x101` / SID `1`.
   The superseded Bluetooth-only proposal is **deleted**, not adapted:
   `AppleBcmBluetoothDart{,Core}.{c,h}`'s invented GUID, public IOCTL numbers,
   four-phase protocol, and hardcoded partition constants are all gone. The
   usable IOVA partition is now learned from the provider at ACQUIRE time,
   which is what structurally prevents the two designs from drifting apart
   again.

   One DART-mapped arena is created per device and sub-allocated in software
   (converged-IPC context + rings, both ACL mapped-payload pools, and the
   firmware staging image), so the SID-1 TLB is flushed a fixed number of
   times at bring-up and never in the datapath. `WDFCOMMONBUFFER` is still
   used for the synthetic transport only -- Windows knows nothing about the
   DART, so a WDF "logical address" is a raw physical address that would fault
   in m1n1's deny-all domain.
2. **A captured firmware/PTB/calibration manifest is still required.** BCM4388 Bluetooth
   needs OTP-keyed firmware, PTB, and two Taurus calibration blobs
   (`drivers/AppleBcmWifi/README.md`). Capturing those requires live
   hardware and is out of scope for this driver; `AppleBcmBluetoothOtp.c`
   (OTP TLV parse, stepping/vendor selector, firmware/PTB basename
   construction) and `AppleBcmBluetoothManifest.c` (a bounded
   `schema_version: 2` manifest scanner plus a self-contained SHA-256
   implementation) are the *consumer* side: point the driver's software
   registry key's `FirmwarePackagePath` value at a directory produced by
   `tools/stage-j414s-wireless-firmware.py resolve` and it will load, parse,
   cross-check against the live OTP, and hash-verify all four blobs. No
   Apple firmware is stored in this repository.

   **Both manifest shapes are accepted.** `resolve` writes each per-role
   `path` as a bare filename (its offline validator resolves paths under the
   package root); `tools/make-j414s-wireless-device-manifest.py` rewrites them
   to absolute NT object-manager paths (`\??\C:\NTASI\wireless\<name>`) because
   `AppleBcmWifi` hands that field straight to `ZwCreateFile` with no base
   directory. `AppleBcmBtManifestPathIsAbsolute()` decides which shape an entry
   is and `AppleBcmBtBuildBlobPath()` joins accordingly. Before 2026-07-31 the
   driver blindly concatenated `FirmwarePackagePath` with the entry path and no
   separator, which produced `\??\C:\NTASI\wirelesstokara.trx` for the first
   shape and `\??\C:\NTASI\wireless\??\C:\NTASI\wireless\<name>` for the
   second -- neither opens. The scanner also refused every JSON `\\` escape, so
   the device-form manifest was rejected outright while the *same bytes* loaded
   fine for Wi-Fi, whose parser decodes escapes.

Firmware boot follows `hci_bcm4377.c` `bcm4377_boot()` (:1827-1905) and
`bcm4377_setup_rti()` (:1907-1963): open the BAR0 host-DMA window, publish the
firmware IOVA and size, ring the firmware doorbell, require bootstage 2, drive
RTI 0->1, reopen the RTI IOVA window, publish the converged-IPC context IOVA,
then require RTI state 2. Every register offset is defined in
`AppleBcmBluetooth.h` with its own `hci_bcm4377.c` line citation.

**BAR2 addressing is a two-part sum and is easy to get wrong.** The
`BCM4377_BAR2_*` constants already embed `0x200000`, and BCM4388's variant adds
a *further* `.bar2_offset = 0x200000` (`hci_bcm4377.c:2515`), so BOOTSTAGE is at
`BAR2 + 0x400454`, not `+0x200454`. The driver keeps the sum visible at each
call site rather than pre-folding it, and a host test pins the arithmetic.

### Interrupts: there is no status/mask/ack register, by design

`drivers/AppleBcmWifi/README.md` gate 6 asks for a "measured
per-function status source". The authoritative answer is that no such register
is known for any chip in this family, and that is exactly why the reference
driver refuses line-based interrupts:

> "Legacy interrupts result in an IRQ storm because we don't know where the
> interrupt mask and status registers for these chips are. MSIs are acked
> automatically instead." -- `hci_bcm4377.c:2353-2357`

So this driver **requires** a message-signaled interrupt and refuses to connect
to a line-based one (which, being level-triggered with no acknowledgeable
source, would livelock the machine). An MSI is not shared, so any message is
unambiguously ours -- identification -- and delivery is its own acknowledgement.
The ISR touches no device register; it counts the message and queues the DPC.

Because MSI delivery is **not yet active on this platform**, every wait is
interrupt-preferring with a *bounded, explicitly logged* register-poll or
completion-drain fallback, and the completion log line states plainly how many
interrupts were delivered and whether the fallback was used. Nothing reports
success without the register or a real routed completion confirming it.

The previously documented completion-ring race is closed: `AppleBcmBtSendControl`
and `AppleBcmBtSendHciCommand` no longer touch completion indices at all. One
`AppleBcmBtDrainCompletionRings()` -- shared by the DPC and the senders' poll
fallback, always under `InterruptLock` -- owns every completion ring and routes
each entry to whichever waiter is outstanding, mirroring `hci_bcm4377.c`'s
per-message routing.

### Function 1 of a combo part

Bluetooth is function 1 of the same physical PCIe device as Wi-Fi
(`bus1:dev0:fn0` = `14e4:4434`, `bus1:dev0:fn1` = `14e4:5f72`; one link, one
die). Consequences the code enforces:

- The only reset issued is a PCIe **function-level** reset scoped to fn1. It is
  requested from the PCI bus driver through
  `GUID_DEVICE_RESET_INTERFACE_STANDARD` when that interface is published, and
  only otherwise issued directly on fn1's own Device Control register. No
  secondary bus reset, no chip-wide ChipCommon watchdog reset, no D3cold cycle
  of the shared link -- any of those would take Wi-Fi down as collateral damage.
- **An FLR resets configuration space, and whoever issues it owns putting it
  back.** When this driver issues the reset itself it snapshots all 256 bytes
  of legacy config space first and restores them afterwards -- BARs before
  COMMAND, capabilities (MSI, PCI Express) before the decodes come back --
  then reads COMMAND and BAR0 back to prove the restore landed. This mirrors
  `pci_reset_function_locked()` (`drivers/pci/pci.c:5258-5275`), which is what
  `hci_bcm4377.c:2316` actually calls: a `pci_save_state` /
  reset / `pci_restore_state` sandwich. Porting only the middle third is what
  produced the measured unhandled synchronous external abort described in
  `AppleBcmBtResetFunction`'s header comment.
- **Every memory-mapped register access is gated on COMMAND.MEMORY_SPACE.**
  `AppleBcmBtEnsureMemoryDecodeEnabled` runs immediately before the first BAR
  read of each phase. A BAR access with the decode off is an Unsupported
  Request and an unhandled external abort on this platform -- there is no
  recovering from it after the fact, so it is checked before.
- There is **no ordering dependency** on Wi-Fi for firmware load, and none
  should be added: `hci_bcm4377` is a standalone driver bound to fn1 that loads
  its own firmware over its own BARs and shares no state with `brcmfmac`.
- If Bluetooth firmware ever halts unexplained, check the Wi-Fi log for a
  "chip-wide ChipCommon watchdog subsystem reset" warning -- the Wi-Fi driver
  makes that reset conditional and names fn1 as collateral on purpose.

## The transport DDI: how Windows actually binds this radio

This is the layer that failed on the live J414s on 2026-08-01 with an entirely
healthy transport underneath it, and it is worth stating precisely because the
symptom -- "Windows has no Bluetooth" -- looks identical to a bring-up failure
and is not one.

**What Windows requires.** A non-USB Bluetooth radio is bound by `bth.inf`
through the compatible id `MS_BTHX_BTHMINI`. `bth.inf` installs the `BthMini`
service, which becomes the **FDO on top of the transport's PDO** and drives
`bthxddi.h`'s five control codes. There is no device interface to publish and
no `IRP_MN_QUERY_INTERFACE` handshake: the entire contract is the five IOCTLs,
and Microsoft's reference implementation of it is
[`Windows-driver-samples/bluetooth/serialhcibus`][serialhcibus], whose PDO
carries the identical `MS_BTHX_BTHMINI` compatible id next to its own
`SerialBusWdk\UART_H4` hardware id.

[serialhcibus]: https://github.com/microsoft/Windows-driver-samples/tree/main/bluetooth/serialhcibus

Three properties of that contract are load-bearing and none of them are stated
in `bthxddi.h`:

1. **The IOCTLs arrive as `IRP_MJ_DEVICE_CONTROL`, not
   `IRP_MJ_INTERNAL_DEVICE_CONTROL`.** `bthxddi.h`'s own comment calls them
   "kernel-level (internal) IOCTLs" and this driver took that literally,
   registering only `EvtIoInternalDeviceControl` on the child PDO's queue. The
   sample registers only `EvtIoDeviceControl`, on both its PDO (`pdo.c:750`)
   and its FDO (`driver.c:260`). A request type with no dispatch target is
   completed by `FxPkgIo` with `STATUS_INVALID_DEVICE_REQUEST` **before**
   dispatch -- so every `IOCTL_BTHX_GET_VERSION` was refused by the framework
   and `BthMini`'s `AddDevice` failed, producing exactly what `pnputil` showed:

   ```
   Instance ID:   APPLEBCM\BCM4388_HCI\5&23f0ff0&0&0
   Driver Name:   bth.inf     Problem Code:   31 (CM_PROB_FAILED_ADD)
   Class Name:    Bluetooth   Problem Status: 0xC0000010
   ```

   `0xC0000010` is `STATUS_INVALID_DEVICE_REQUEST` -- the same number, from the
   same mechanism, as the missing-route defect fixed in AppleDart 0.7.0.0. This
   driver now routes **both** majors on both devices; the telemetry record
   reports which one the stack really used, so the assumption is measured
   rather than inherited from a sample.

2. **The queue carrying them must not be power-managed.** `pdo.c:743-748`, in
   the sample's own words: *"Cannot be power managed queue (dispatch only at
   D0) as BthMini issues BthX DDI to get version and capabilities before enter
   D0. A deadlock occurs if this is power managed."* That is also why the
   failure appears as `CM_PROB_FAILED_ADD` rather than a start failure.

3. **The PDO callback can be invoked at `DISPATCH_LEVEL`** (`pdo.c:1109-1110`).
   The child therefore only forwards; the parent's queue -- which runs
   `AppleBcmBtSendHciCommand`, and therefore waits on a `KEVENT` -- is
   explicitly `WdfExecutionLevelPassive`. Without that, the first
   `IOCTL_BTHX_WRITE_HCI` would have bugchecked; it never fired only because
   the framework had refused every request before this driver saw one.

`BTHX_CAPABILITIES.MaxAclTransferInSize` **includes** the 4-byte HCI ACL
header, matching the sample's `MAX_HCI_ACLDATA_SIZE = HCI_ACL_HEADER_SIZE +
HCI_MAX_ACL_PAYLOAD_SIZE`. This driver used to report the application-data size
alone, four bytes short of the 1028-byte inbound frame it can deliver -- so a
maximum-length ACL packet would have been completed `STATUS_BUFFER_TOO_SMALL`
against a buffer `BthMini` sized from this driver's own number.

**The ids are already right and an INF of our own would change nothing.**
`bth.inf` *did* match this PDO on hardware (`pnputil` names it as the driver),
which is direct evidence that the hardware id, the `MS_BTHX_BTHMINI` compatible
id and the `Bluetooth` setup class are all correct. Nothing about the failure
was an identification problem, so publishing our own INF, or a lower filter, or
a different compatible id would have moved the devnode without changing the
outcome.

Everything the handler decides once it is reached -- the five control codes,
the buffer contract, the write payload's self-declared length, the read packet
type, the declared ACL capability -- is freestanding logic in
`AppleBcmBluetoothCore.c` covered by `tests/AppleBcmBluetoothBthxTests.c`. The
control codes are reconstructed there from `CTL_CODE` arithmetic and pinned to
the real `bthxddi.h` macros by `_Static_assert`s in `AppleBcmBluetooth.c`, so
the two derivations are independent and a drift is a build failure.

## HCI transport: command, event, ACL, SCO

The shared converged-IPC ring topology (`AppleBcmBtGetTransferRingConfig`/
`AppleBcmBtGetCompletionRingConfig` in `AppleBcmBluetoothCore.h`) now covers
all seven transfer rings and five completion rings hci_bcm4377.c creates
unconditionally (ring ids/doorbells/completion-ring assignments are
firmware-hardcoded, not negotiable). `AppleBcmBtSetupExtendedRings()` creates
the SCO and ACL rings as a best-effort step *after* the core HCI rings are
already up, and never aborts bring-up if it fails -- the synthetic (QEMU)
device model this driver has actually been validated against only implements
the original HCI-only ring set, so extended-ring creation is expected to
time out and log a warning there today; `ExtendedRingsReady` tracks whether
it actually succeeded. `IOCTL_BTHX_WRITE_HCI`/`READ_HCI` now accept
`HciPacketAclData` in addition to `HciPacketCommand`/`HciPacketEvent`, ACL
enqueue is fire-and-forget (matching `bcm4377_hci_send_frame`'s non-blocking
ACL path, not the older ad hoc synchronous-wait pattern), and inbound
Event/ACL delivery goes through bounded 8-deep queues
(`drivers/AppleBcmCommon/AppleBcmRing.h`) instead of the previous single-slot
buffer. SCO is still declared unsupported at the BTHX capability level
(`ScoSupportNone`) per the bring-up doc's explicit guidance, even though the
SCO rings themselves are created for firmware compliance.

Calibration (opcode `0xfd97`, `0xe6`-byte chunks, unconditional beamforming
blob per `bcm4388_send_calibration()` -- BCM4388 does not have BCM4378/4387's
stepping-conditional selection) and PTB (opcode `0xfe0d`, `0xcf`-byte chunks)
vendor HCI commands are implemented as portable, host-tested builders in
`AppleBcmBluetoothCore.c` and are **actually sent** by
`AppleBcmBtSendCalibrationAndPtb()` from `AppleBcmBtRunHciInit`, after HCI
Reset and before Read BD_ADDR -- the order `hci_dev_setup_sync` +
`bcm4377_hci_setup` (:1444-1468) uses. The failure policies are upstream's and
they differ: a calibration failure is fatal (:1450-1453), a PTB failure is not,
because that command "seems to always fail on more recent firmware versions
(even in traces taken from the macOS driver)" (:1247-1256). Until 2026-07-31
these builders were dead code referenced only from the test binary, so the four
blobs were resolved, SHA-pinned and verified and then never reached the
controller.

BD_ADDR placeholder detection uses `AppleBcmBtIsPlaceholderBdAddr()`
(`AppleBcmBluetoothOtp.c`), which matches `bcm4377_is_valid_bdaddr()`
(:1398-1412): `93:76:00:xx:<chip-id-lo>:<chip-id-hi>`. The key is the **chip**
id `0x4388`, not the PCI device id `0x5f72`; the all-zero address is treated as
a placeholder as well. The real address lives in the ADT as
`/chosen/mac-address-bluetooth0` and is the platform's to supply -- this driver
does not invent one and does not yet issue the `0xfc01` "Change address"
command.

## Diagnostics

Every physical bring-up stage now logs a distinct `stage=... status=0x...`
line via the existing `KdPrintEx(DPFLTR_IHVDRIVER_ID, ...)` mechanism, and a
structured, versioned binary telemetry record
(`AppleBcmBluetoothTelemetry.h`, magic + version + size + monotonic sequence
number, following the `AppleNvmeTelemetry.h` pattern) is persisted to the
driver's own software registry key (`PLUGPLAY_REGKEY_DRIVER`) after every
stage transition. Every telemetry write failure is logged, not silently
dropped -- `AppleDisplay`'s telemetry wrote to `PLUGPLAY_REGKEY_DEVICE` and
its write failures were a bare `return;`, which cost hours before anyone
noticed the record never landed.

**The record is v2, and the reason is a diagnosis that should not have been
needed.** On 2026-07-31 a live J414s record read `stage=255`,
`last_status=0xC00000A3` (`STATUS_DEVICE_NOT_READY`), `OtpValid=1`,
`ManifestResolved=0`. That status is written by the
`if (!Context->FirmwareVerified)` gate in `AppleBcmBtPrepareHardwarePhysical`,
several stages downstream of the real failure, and it overwrites `LastStatus`
on the way out -- so five distinct manifest failures (no registry value,
unreadable file, schema mismatch, OTP mismatch, blob SHA mismatch) all produce
byte-identical records. Naming the actual cause took a full offline audit of
the parser against the staged bytes. The v2 record appends four fields the
later stages cannot clobber: `ManifestStatus` (the NTSTATUS the manifest step
itself returned), `ManifestFailure`, `ManifestFailureRole` and
`ManifestRejectReason` (which parser check failed, and on which role). The
56-byte v1 prefix is frozen so an older offline reader still decodes every
field it knew, with `Version`/`Size` discriminating -- the same discipline
`AppleDisplayStartTelemetry.h` uses. The firmware gate now logs all four.

**The record is now v4 (124 bytes), and again the reason is a diagnosis that
should not have been needed.** On 2026-08-01 a live J414s record read
`Stage=255`, `LastStatus=0xC0000010` (`STATUS_INVALID_DEVICE_REQUEST`),
`SequenceNumber=10` -- the tenth `AppleBcmBtTelemetrySetStage` call, which is
the DART client step -- with `DartClientAcquired=0` and `TerminalGate=0`. Three
histories with three *opposite* repairs produce exactly that record:

1. the acquire IRP was completed by WDF **before** `AppleDart`'s handler ran,
   because the provider has no dispatch target for
   `IRP_MJ_INTERNAL_DEVICE_CONTROL`. Repair: deploy `AppleDart` 0.7.0.0+, whose
   `AppleDartClientServerCreate` calls `WdfDeviceConfigureRequestDispatching`.
2. the handler ran and rejected the control code. Repair: an ABI mismatch
   between the two binaries.
3. the handler ran, accepted the request, and **refused** the operation -- core
   status `-43`, "a client already holds this RID on the shared SID-1 stream".
   Repair: an ordering/sharing bug in these drivers.

Only (3) produces a reply, and only (3) makes this a sharing question. The
shared client library maps *every* provider refusal to
`STATUS_DEVICE_CONFIGURATION_ERROR` (`0xC0000182`), never `0xC0000010`
(`AppleBcmCommon/AppleBcmDartClient.c`), so the observed status already argues
for (1) -- but the record could not *say* so, and the confirmation lived only
in the provider's own telemetry, which does not exist if the provider never
started.

v4 appends the answer to the consumer's record:

| Field | Offset | What it settles |
| --- | ---: | --- |
| `DartIoControlCode` | 68 | the control code **this** binary issues, comparable byte-for-byte against `AppleDart`'s `client_expected_ioctl` |
| `DartRequestedRid` / `DartRequestedSid` | 72 / 76 | `0x101` / `1` -- what was actually asked for |
| `DartOpenStatus` | 80 | `AppleBcmDartClientOpen` alone; no longer folded with the acquire |
| `DartAcquireStatus` | 84 | `AppleBcmDartClientAcquire` alone |
| `DartCoreStatus` | 88 | the **provider's own** reason code (`-43` = duplicate client) |
| `DartProviderFlags` | 92 | `DOMAIN_ADOPTED` / `CLIENT_TABLE_LIVE` from the reply |
| `DartPartitionBase` / `Length` / `MsiDoorbellIova` | 96 / 104 / 112 | the geometry granted, when one was |
| `DartStep` | 120 | which of the eleven exits of the client library ran; **6** = the IRP never reached the provider, **9** = the provider answered and refused |
| `DartReplyReceived` | 121 | the hard discriminator: a provider that refuses *always* answers |
| `ResetPath` | 122 | see below |

`DartStep`'s codes are a value-for-value mirror of `enum
ntasi_dart_client_step` in `AppleBcmCommon/AppleDartClientAbi.h`, pinned by
`_Static_assert`s in `AppleBcmBluetooth.c` and by the host test, because a
stale name on a persisted record is a confident lie.

**`ResetPath` exists because stage 5 returns `STATUS_SUCCESS` for three
different histories.** `AppleBcmBtResetFunction` succeeds when the default-deny
gate declined to ask for a reset, when a reset was asked for and the bus
driver's interface could not deliver one, and when `pci.sys` actually performed
one -- all persisted identically as "stage 5, status 0". On a part where a
function-level reset has been measured to take the whole BCM4388 off the PCIe
bus until PERST, "was a reset attempted?" should not need a serial log.
`ResetPath = 1` (`SkippedByPolicy`) is the expected value and is written at the
`AllowFunctionLevelReset` gate itself.

**The record is now v5 (164 bytes), and this time the reason is that v4's last
word on a working device was `TransportReady = 1`.** On 2026-08-01 the record
read `Stage=21` (`AppleBcmBtStageTransportReady`), `TransportKind=2`
(`PHYSICAL`), `OtpValid=1`, `ManifestResolved=1`, `FirmwareVerified=1`,
`DartClientAcquired=1` with partition `0x21804000 + 0x7f8000`, `DartStep=11`
(`Acquired`), `ExtendedRingsReady=1`, `TransportReady=1` -- every gate green --
and Windows had no Bluetooth radio at all, because `BthMini`'s `AddDevice`
failed with `0xC0000010` on a DDI handshake the record did not describe. v4
could not distinguish *"the Bluetooth stack never spoke to us"* from *"it spoke
and we refused it"*, and those have opposite repairs.

| Field | Offset | What it settles |
| --- | ---: | --- |
| `TransportDdiRequestCount` | 124 | whether `BthMini` issued anything at all |
| `TransportDdiFirstStatus` / `LastStatus` | 128 / 132 | what we answered first, and most recently; `First` is never overwritten |
| `TransportDdiRejectCount` | 136 | how many we failed |
| `TransportDdiWriteCount` / `ReadCount` | 140 / 144 | accepted `WRITE_HCI` / `READ_HCI` -- nonzero means HCI is flowing through the Windows stack, not just through bring-up |
| `ChildPdoStatus` | 148 | the `NTSTATUS` from the child-PDO step below |
| `TransportDdiSeenMask` | 152 | one bit per request kind; `GET`+`SET`+`QUERY` all set is a completed handshake |
| `TransportDdiFirstRequest` / `LastRequest` | 154 / 155 | which request kinds those statuses belong to |
| `TransportDdiMajorFunction` | 156 | **the field this whole block exists for**: 1 = `IRP_MJ_DEVICE_CONTROL`, 2 = internal, 3 = both, 0 = nothing ever arrived |
| `TransportDdiVersionOffered` / `VersionSet` | 157 / 158 | kept apart, so a stack that selects a version we never offered is visible |
| `ChildPdoStep` | 159 | which call in `AppleBcmBtCreateChild` failed; `10` = published |
| `ChildPdoPresent` | 160 | the PDO exists right now |

A registry write per HCI packet would be its own outage, so
`AppleBcmBtTelemetryNoteTransportDdi` returns nonzero -- and the driver
persists -- only for a *novel* fact: a request kind seen for the first time,
the first failure, or a change of major function. The counters keep advancing
either way and are written out by the next persist-worthy event. That gate is
host-tested against a thousand repeated writes.

`TransportDdiMajorFunction` is derived, never assigned: the moment a second
major function appears it becomes `Mixed` and stays there, because "internal or
not?" having two answers is the one outcome that would make the routing
decision conditional rather than universal.

**Also fixed in 0.8.0.0:** `AppleBcmBtCleanupPhysicalFailure` closed the DART
client only when the *acquire* had succeeded, so the one path that matters --
target open, acquire failed -- ran no teardown at all. It leaked the
`WDFIOTARGET` (parented to the `WDFDEVICE`, so it survives
`ReleaseHardware`) and left an `IoRegisterPlugPlayNotification` registration
pointing at a client struct that the next `PrepareHardware` zeroes. Every
failed device restart added another. `AppleBcmDartClientClose` is idempotent,
so it is now called unconditionally.

**Important cross-cutting finding, unrelated to Bluetooth specifically:**
this project's `KdPrintEx` calls compile to a complete no-op unless `DBG` is
defined, because the WDK's `wdm.h` defines `KdPrintEx(_x_)` to nothing at all
under `#if DBG` / `#else` when `DBG` is unset (confirmed by `-Wunused-parameter`
firing on parameters used only inside `BT_LOG(...)` calls until `/DDBG=1` was
added). No build script in this repository defined `DBG`, including the one
that the actual signed-package pipeline invokes
(`tools/driver package bcm-wireless` builds both transports). `/DDBG=1` has
been added to the Bluetooth build only. Every other driver in this
project that uses `KdPrintEx`/`KdPrint` and does not separately define `DBG`
is very likely shipping with all of its diagnostic logging silently
compiled out; this is worth checking project-wide before relying on
`nt!KdPrintCircularBuffer` output from any of them.

## Physical bring-up facts, cited from `hci_bcm4377.c`

- BCM4388's chip-specific config-space windows: offset `0x80` =
  `0x18002000`, `0x70` = `0x18109000`, `0x74` = `0x18011000` (written for
  every chip variant, not just those with a "core 2 window 1"), `0x78` =
  `0x18106000`, `0x84` = `0x19000000`, `0x88` read/modify/write sets bit 16
  only -- BCM4388 does **not** clear bit 19 (`clear_pciecfg_subsystem_ctrl_bit19`
  is a BCM4387-only errata flag).
- Exactly one MSI vector (`pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI)`).
  Legacy interrupts are never used because Linux's own comment says the
  status/mask register semantics for this chip are unknown and would storm.
- **The MSI interrupt has no separate status/mask/ack register at all.**
  `bcm4377_irq()` unconditionally reads bootstage/RTI status and drains
  every completion ring on every message, then always returns
  `IRQ_HANDLED`. Because the vector is exclusively owned (one MSI message,
  not shared), there is no false-claim risk. This directly answers
  `drivers/AppleBcmWifi/README.md` gate 6's "measured interrupt
  source" concern for the MSI path: `AppleBcmBtEvtInterruptIsr`/`Dpc`
  implement exactly this model.
- OTP is a `(u8 type, u8 length, value)` TLV stream; the one relevant tag is
  `0x15` (`SYS_VENDOR`), whose payload is a 4-byte little-endian header
  (`0x00000008`) followed by two NUL-terminated `tag=value` strings: chip
  params (contains `s=<stepping>`, lowercased) then board params (contains
  `V=<vendor>`, case-preserved).
- Firmware/PTB basenames: `brcm/brcmbt4388<stepping>-apple,tokara-<vendor>.<bin|ptb>`,
  falling back to the same name without `-<vendor>`.
- BD_ADDR placeholder pattern: `93:76:00:xx:<chip-id-lo>:<chip-id-hi>`, where
  the chip id is `bcm4377_hw.id` (`0x4388`) and **not** the PCI device id
  (`0x5f72`). `bcm4377_is_valid_bdaddr()` compares `b[4]`/`b[5]` against
  `hw->id`; `b[3]` is not compared at all.

## Every MMIO access is planned before it is issued

On this platform an MMIO access to an address the PCIe fabric does not decode
is completed as an Unsupported Request and reaches the CPU as a **synchronous
external abort** (`ESR` `EC=0x24`, `DFSC 0b010000`). m1n1 traps it and the
**entire guest stops** until the machine is physically power-cycled. Three of
those have been paid for on J414s, so this driver treats an unplanned access as
a defect on the same footing as a wild pointer.

- Four MMIO instructions exist in the whole driver, all inside
  `AppleBcmBtBar0Write32`, `AppleBcmBtBar0ReadBytes`, `AppleBcmBtBar2Read32`
  and `AppleBcmBtBar2Write32`. Each first calls `AppleBcmBtPlanBarAccess` /
  `AppleBcmBtPlanBar2Access` against the length recorded from the **translated**
  resource list, and returns `FALSE` without issuing anything if the access does
  not fit. Every caller propagates that as `STATUS_DEVICE_CONFIGURATION_ERROR`.
- The refusal is published as telemetry `TerminalGate` =
  `BarAccessRefused` (6). Its two siblings are `BarCoverage` (5), the up-front
  whole-driver aperture gate, and `UnsupportedVariant` (7).
- BAR2's **two-part sum** (`Bar2Offset + BCM4377_BAR2_<reg>`) is computed in
  exactly one place, in 64 bits, inside the planner. Call sites name only the
  register. They used to spell the sum themselves, twelve times over.
- BAR0 is write-only in this driver. The only BAR0 read is the byte-wise OTP
  window, and its whole `0xe0`-byte range is planned once before the first byte.
- Per-part constants are **enumerated, not assumed**. `AppleBcmBtIdentifyVariant`
  reads configuration dword `0x00` before any BAR is mapped and takes the OTP
  offset, the BAR2 variant offset and the chip id from
  `AppleBcmBtGetVariant()`. The INF binds `DEV_5F71` (BCM4387) as well, and
  upstream gives that part `otp_offset = 0x413c` and **no** `bar2_offset` -- so
  running BCM4388's `0x200000` on one would address BAR2 2 MiB above the
  registers. BCM4387 has no table entry and fails closed with code 7 rather
  than being handed numbers that were measured on a different die.

## Status honesty

- **Compiles clean** under `/W4 /WX` (ARM64 KMDF cross-build) and
  `-Wall -Wextra -Wpedantic -Wconversion -Werror` plus ASan/UBSan (host
  tests). Signed-package steps were not run by this change.
- **Host-tested**: OTP/selector parsing, firmware-manifest schema scanning,
  SHA-256 (against known FIPS test vectors and independently-computed
  boundary vectors), telemetry record init/update/validate, DART
  reservation-bounds validation, ring-topology table self-consistency
  (every ring's byte range fits `APPLE_BCM_BT_DMA_SIZE` and none overlap),
  the calibration/PTB command builders, and the per-access MMIO planner plus
  the variant table (`AppleBcmBluetoothBarAccessTests.c`, including an access
  driven past the end of a mapped BAR that must be refused rather than turned
  into an address). That suite was mutation-checked: six independent
  corruptions of the planner -- a wrapping `Offset + Length` comparison, a
  dropped 32-bit overflow guard on the BAR2 sum, a BAR2 sum that ignores the
  variant offset, an unconditional accept, and a BCM4387 entry populated with
  BCM4388's constants -- each made it fail.
- **Untested beyond compilation**: essentially all of `AppleBcmBluetooth.c`
  (as before this change -- it has never had host coverage, matching the
  rest of this driver's split between portable Core and Windows glue), and
  in particular the entire physical bring-up pipeline, the interrupt
  ISR/DPC, and the extended-ring/ACL data path. None of it has run on
  hardware or against a live QEMU instance. The DART client and firmware
  manifest gates mean the physical path cannot reach firmware boot today
  even in principle.
- **Not done**: the DART-side server implementing the client contract this
  driver expects (that is `AppleDart.sys`'s side of the fence); resolving
  the lock-ordering gap between the DPC and the synchronous command path
  noted in `AppleBcmBtEvtInterruptDpc`'s comment (currently moot because
  that code path is unreachable); exercising the extended SCO/ACL rings
  against a QEMU model that actually implements them (unknown whether the
  current model does).

The J414s package contract in `integration/hardware/wireless` requires both
the stepping/vendor-matched BCM4388 firmware and PTB plus the target ADT's
`bluetooth-taurus-calibration-bf` blob. The included validator
(`tools/validate-apple-bcm-wireless-firmware.py`) verifies every file by
SHA-256 before hardware deployment; this driver's manifest consumer accepts
exactly that validator's schema.

Build on macOS with:

```sh
tools/driver build bcm-bluetooth
```

Run the portable-core host tests with:

```sh
./drivers/AppleBcmBluetooth/tests/run-host-tests.sh
```
