# AuroraSilicon

Open-source Windows-on-Arm kernel drivers, HAL extension (`AicHal`), user-mode
graphics/media components, and bring-up tooling for Apple Silicon Macs.

> [!WARNING]
> This is experimental research software. It can crash Windows, corrupt data,
> or leave a test machine needing recovery. Use disposable installations,
> verified backups, and a known-good recovery path.

## Scope and targets

Apple Silicon does not expose the standard PC interfaces Windows expects.
AuroraSilicon provides portable hardware cores, Windows 11 ARM64 drivers,
ACPI/firmware contracts, and diagnostics across the unified stack:

- **Boot / hypervisor / firmware / graphics companions**:
  [`aura`](https://github.com/aurora-silicon/aura) (EL2 hypervisor),
  [`mu`](https://github.com/aurora-silicon/mu) (Project Mu UEFI + ACPI), and
  [`mesa`](https://github.com/aurora-silicon/mesa) (Borealis Vulkan ICD & `AuroraD3D11`).
- **Active unified targets**:
  - **J813** (MacBook Air M5 / `T8142` / G17G) — NVMe, AIC3, Display/DCP + HW cursor, WDDM GPU, Wi-Fi/BT (N1 Centauri), Camera (ISP17a), Neural Engine (MCDM NPU), AVD/AVE video decode/encode, SMC + AOP Sensors, Battery, Keyboard/Trackpad (MTP), Backlight, CPUFreq.
  - **J516c** (MacBook Pro M3 Max / `T6031` / G15C) — NVMe, AIC3 V2m MSI, 120 Hz ProMotion HDR Display/DCP 27.2, WDDM GPU, Broadcom/Jura Wi-Fi & Bluetooth, MTP input, SMC battery/lid/buttons, CPUFreq PEP.
  - **J804** (MacBook Neo A18 Pro / `T8152` / G18) — carrier-hosted Windows profile, `m6input`, G18 GPU/scanout, session & QEMU tooling (`targets/j804/`).
  - **J414s / J714s** — reference manifests and platform profiles (`targets/j414s/`, `targets/j714s/`).

## Layout

| Path | Purpose |
| --- | --- |
| `drivers/` | Windows ARM64 kernel drivers, `AicHal`, and portable hardware cores |
| `umd/` | D3D11 user-mode display driver components |
| `gpu/` | Borealis Vulkan / DXVK / vkd3d / G17 probes and test tools |
| `apps/` | Windows user-mode companion utilities (`AuroraControl`, `AuroraFanControl`, `AuroraFurMarkVK`) |
| `auroradbg/` | `abg` build, boot, recovery, and guest-control CLI/service |
| `targets/` | Per-machine manifests, profiles, and launch contracts |
| `integration/` | Host/hardware integration and differential test harnesses |
| `tests/` | Repository-level host contracts and kernel-safety checks |
| `tools/` | Build, signing, packaging, and telemetry decoding tools |
| `docs/` | Architecture notes and subsystem documentation |
| `LICENSES/` | Full license texts (`MIT`, `GPL-2.0-only`, `Apache-2.0`) |

## Build and test

Run portable host tests (Linux or macOS with `clang` and `python3`):

```sh
python3 tests/check-kernel-safety.py
drivers/AppleAgxWddm/tests/run-host-tests.sh
drivers/AppleDisplay/tests/run-host-tests.sh
drivers/AppleIsp/tests/run-host-tests.sh
```

Cross-build ARM64 Windows drivers on macOS by pointing `AURORA_ASAHI_WORKSPACE`
(or `WDK_ROOT` / `SDK_ROOT`) at your extracted Microsoft WDK/SDK 10.0.26100
dependencies:

```sh
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  OUT_DIR=/path/to/out \
  drivers/AppleAgxWddm/build-macos.sh
```

Shared driver commands are also available via `tools/driver`:

```sh
tools/driver list
tools/driver test all
```

## External firmware and calibration

No proprietary Apple firmware, calibration blobs, Apple compiler outputs, or
Microsoft WDK/Windows binaries are distributed in this repository.
[`aurora-installer`](https://github.com/aurora-silicon/aurora-installer)
extracts per-model and per-machine firmware onto `ESP:\vendorfw\firmware.tar`
and `ESP:\vendorfw\manifest.txt` during installation. On Windows 11, run
[`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1) as
Administrator to verify SHA-256 digests and stage the tree atomically into
`C:\Windows\System32\drivers\aurora-firmware\`:

```powershell
powershell -ExecutionPolicy Bypass -File tools\stage-aurora-vendorfw.ps1
```

Drivers consume staged `aurora-firmware\` paths automatically (with legacy
manual fallbacks preserved):

- **J813 Camera ISP color calibration (`AppleIsp`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\isp_2224_01XX.dat` (raw `aurora-installer` setfiles work drop-in; H17 lens-shading fixup runs in-driver)
- **J813 AOP Ambient Light calibration (`AppleAopSensors`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\aop-als-cal.bin`
- **J813 N1 Wi-Fi/BT FTAB (`AppleCentauriBus`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\centauri\j813-ftab.bin` (pass `-ProvisionCentauriHash` to bind `FirmwareSha256`)
- **J813 ANE live inference harness**: pass `--fixture-dir <dir>` to `ane-test.exe` with your own compiled `.hwx` + aux sections

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

## Provenance, licensing, and contributing

Acceptable inputs include Asahi/Aurora Linux sources, upstream `aura`/Mu/Mesa
work, public Arm/ACPI/UEFI/HID/WDK documentation, and hardware traces from
project-owned Macs. Leaked source, private Apple documentation, and proprietary
blobs are never accepted.

Original contributions in this repository are MIT-licensed by default; per-file
`SPDX-License-Identifier` headers and [`LICENSE`](LICENSE) /
[`LICENSES.md`](LICENSES.md) govern each file. See
[`CONTRIBUTING.md`](CONTRIBUTING.md) before opening issues or pull requests.

## Project relationship

AuroraSilicon is independent experimental work, not an official Asahi Linux or
NT-for-ASi product. Thanks to Asahi Linux, NT-for-ASi, Aura, Project Mu,
TianoCore, and all contributors testing hardware, traces, and reviews.
