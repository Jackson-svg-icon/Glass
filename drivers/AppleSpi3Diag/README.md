# Apple SPI3 Diagnostic Driver

This ARM64 KMDF driver is the staged j316s internal-input bring-up driver. The
early packages established SPI3/AP GPIO/nub GPIO resources, reset, 8 MHz SPI,
the complete discovery exchange, and both hardware HID descriptors. Version
0.7 proved built-in keyboard input using two VHF children and bounded passive
polling. Version 0.8 adds deferred VHF feature/output callbacks and the exact
Asahi-derived trackpad multitouch-enable feature report for product
`05ac:0343`. Version 0.9 keeps polling active when a bounded read drains
non-input control traffic and then reaches its normal timeout. Version 0.10
parses the Asahi-documented Apple multitouch payload and publishes one-finger
motion plus the physical click through a conventional relative-mouse VHF
descriptor. This is the first usable Windows pointer proof, not a Precision
Touchpad implementation.

Version 0.11 experimentally raises the first-proof pointer sensitivity by
changing only the raw-coordinate divisor from 8 to 3. Hardware testing found
that scale responsive but too aggressive. Windows Precision Touchpad
acceleration and the nub GPIO interrupt remain follow-on work.

Version 0.12 keeps that calibration unchanged and requests a high-resolution
KMDF timer for the one-shot 1 ms polling loop. This isolates coarse timer
quantization as the first-touch latency hypothesis; the final design remains
the Asahi-proven nub GPIO 6 level-low interrupt followed by one SPI read.

Hardware accepted version 0.12's timer change: first-touch delay improved
materially, while divisor 3 remained too aggressive and motion was sometimes
choppy. Version 0.13 keeps the accepted timer and changes only the provisional
relative-pointer divisor from 3 to 5. This remains a bring-up calibration, not
a replacement for a Precision Touchpad report path.

The remaining hitch repeated every two seconds. The polling hot path logged
every 128th successful report to the tethered kernel debugger, matching that
measured cadence. Version 0.14 removes only the recurring success print while
retaining the first eight startup proofs and every error report; timer,
transport, VHF behavior, and divisor 5 are unchanged.

Version 0.15 replaces the timer with nub GPIO 6 interrupt delivery. The pin is
assigned to Apple GPIO interrupt group 0 and configured level-low. Mu exposes
that group's source-backed level-high AIC parent as guest INTID 623; the driver
uses a passive KMDF interrupt callback as the one-shot threaded boundary,
masks and acknowledges the GPIO source, drains bounded SPI-HID reports under
the existing transport lock, then acknowledges and rearms it. SPI-controller
IRQ 1109 is not used. This direct controller path is a contained bring-up step;
a reusable GpioClx controller remains the production architecture.

Version 0.16 replaces the trackpad's mouse-only VHF descriptor with a
Microsoft-specified Precision Touchpad collection plus a mouse fallback. It
translates up to five Apple contacts into stable IDs, absolute coordinates,
tip/confidence state, 100-microsecond scan time, contact count, and the
physical click. Device-capability, certification-status, input-mode, and
selective-reporting feature reports are answered locally because they describe
the synthetic Windows collection, not Apple's wire protocol. Windows can
switch report mode from fallback mouse (0) to Precision Touchpad (3). Before
creating the VHF child, the driver performs Asahi's source-backed `0xd9`
sensor-dimensions query and patches the descriptor's physical size and raw
coordinate mapping; the public Asahi fallback remains available only when the
query cannot be parsed. This version is offline-tested but not hardware-
accepted.

Version 0.17 hardens both internal-input devices for production-oriented
testing. The keyboard's discovered HID descriptor is parsed once and every
input report must match the descriptor's exact report ID and byte length.
Malformed keyboard or trackpad reports and individual VHF submission failures
are counted and dropped without disabling the other device; only three
consecutive transport read failures stop shared input. Keyboard feature/output
requests (including LED state) remain serialized through the passive VHF work
item and transport lock. Hardware discovery and VHF creation now occur on each
D0 entry, with queued operations flushed and both VHF devices removed on D0
exit, so resume does not reuse stale device state. Release builds compile out
the diagnostic logging path; development builds retain bounded startup and
error evidence.

Version 0.18 changes only interrupt-service cadence: one complete HID report
is serviced per passive one-shot GPIO interrupt before the level-low source is
rearmed. Hardware testing showed that this was insufficient: continuous touch
still starved the single-CPU WinPE session until contact ended.

Version 0.19 makes the passive ISR mask and acknowledge the GPIO source and
queue an interrupt work item, then return immediately. The work item performs
one bounded SPI-HID read, translation, and VHF submission after KMDF releases
the passive interrupt lock; it briefly reacquires that lock only to rearm the
level-low GPIO source. This adapts Asahi's threaded one-shot service model to
KMDF without holding Windows' relatively high-priority passive interrupt lock
across synchronous SPI and VHF work.

Version 0.20 adds the separate SPI3 controller-completion interrupt required
by Asahi's 8 MHz transfer path. The first firmware interrupt remains nub-GPIO
group 0 for peripheral-ready notification; the second is guest INTID 1002,
mapped by m1n1 to physical AIC IRQ 1109. SPI FIFO and transfer waits now block
on a kernel event signaled through the DIRQL controller ISR and DPC instead of
repeatedly calling `KeStallExecutionProcessor`. The GPIO work-item
architecture, one-report bound, protocol translation, keyboard validation,
and Precision Touchpad reports are unchanged.

Hardware testing found that version 0.20 selected interrupt completion during
`EvtDeviceD0Entry`, before KMDF enabled either interrupt object. Its first
discovery read therefore timed out and device start failed. Version 0.21 keeps
only the finite D0 reset, discovery, and VHF bootstrap on the existing polling
fallback. `EvtDeviceD0EntryPostInterruptsEnabled` then selects controller
interrupt completion for steady-state input and control transfers. This
follows KMDF's documented D0-entry/interrupt-enable ordering without changing
the controller IRQ mapping, report path, or runtime scheduling design.

Development builds log every stage and VHF control operation to KD. Production
builds contain no driver diagnostic logging.

## Release packaging requirement

Before this driver is treated as a finished input driver, produce two packages
from one source tree:

- **Production:** compile out all diagnostic-only KD output and omit private
  debugging artifacts. The only SPI transactions must be those required by
  the HID lifecycle: boot/device discovery, report-descriptor discovery,
  feature/output control, trackpad activation, and ready-gated input reports.
- **Development:** preserve symbols and bounded startup/error diagnostics, but
  do not add diagnostic SPI transactions or recurring input-hot-path output.

Both variants must use the same controller, transport, HID, and VHF code so
enabling diagnostics cannot change SPI transaction ordering, timing, or bus
ownership. Verify the production driver object has no KD logging reference,
the linked image has no driver diagnostic strings, and audit every
`AppleSpiControllerTransfer` call site before release. The KMDF support
libraries may retain their own `DbgPrintEx` image import; do not misidentify
that framework dependency as an active driver diagnostic path.

Build from a Visual Studio Developer Command Prompt with the Windows 11 WDK:

```text
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

The helper requests WDK test signing, runs `InfVerif` when available, and
collects the ARM64 `.inf`, `.sys`, `.cat`, optional `.cer`, and SHA-256
manifest under `artifacts`. Do not run an x64 build for the j316s target.

For the RAM-ISO smoke test, stage that artifact directory with
`NTASP_DRIVER_DIR=<path> ./m5-assets/build-winpe-img.sh`. After the external
USB keyboard is working in WinPE, trust the staged test certificate (when one
is present) and load `X:\drivers\AppleSpi3Diag\AppleSpi3Diag.inf` with
`drvload`. Keep this as a separate boot from USB enumeration.

The expected KD prefix is `AppleSpi3Diag:`. Current trackpad tests should
capture the three resource mappings, discovery, both VHF starts,
`stage=trackpad-enable`, `stage=trackpad-dimensions`, the host's input-mode
feature write, interrupt enable/submission counters, and any generic VHF
control operations requested by HIDClass.

## Provenance and license

The SPI register offsets are derived from Asahi Linux
`drivers/spi/spi-apple.c`; GPIO interrupt modes, group selection, status, and
write-one-to-clear acknowledgement are derived from
`drivers/pinctrl/pinctrl-apple-gpio.c`. The WDF project shape follows
Microsoft's public Windows Driver Samples. The synthetic trackpad descriptor
and feature contract follow Microsoft's public Windows Precision Touchpad
implementation guide and sample descriptor. This driver is licensed
`GPL-2.0-only` to preserve the Asahi-derived implementation boundary.
