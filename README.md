# Borealis

Open-source Windows 11 ARM64 kernel drivers, HAL extension (`AicHal`), user-mode
graphics/media components, and bring-up tooling for Apple Silicon Macs — part of
the [Aurora Silicon](https://github.com/aurora-silicon) project.

> [!WARNING]
> Borealis is experimental research software. It requires Windows Test Signing
> (`bcdedit /set testsigning on`) and can crash Windows, corrupt data, or leave
> a test machine needing recovery. Use disposable installations, verified
> backups, and a known-good recovery path.

---

## Architecture Overview

Apple Silicon Macs do not expose standard PC/SBSA ACPI, PCIe, or GPU interfaces.
Borealis provides the Windows 11 ARM64 driver layer on top of four companion
Aurora Silicon repositories:

```text
Apple iBoot (macOS 1TR / custom boot object)
  └── aura (EL2 hypervisor, hardware handoff, development proxy)
        └── mu (Project Mu UEFI firmware, ACPI / CSRT / MADT / SMBIOS)
              └── Windows 11 ARM64
                    ├── Borealis Kernel Drivers & HAL (this repo, MIT)
                    │     ├── AicHal (AIC2/AIC3 HAL extension)
                    │     ├── AppleAgxWddm (unified WDDM render + DCP display)
                    │     ├── AppleNvme, AppleMtpHid, AppleCpuFreqPep, AppleTso
                    │     ├── Wireless (AppleCentauri* / AppleBcm*), Camera (AppleIsp)
                    │     └── SMC, AOP Sensors, ANE, AVD/AVE, USB-C/USB4, SDHost
                    ├── Borealis User-Mode (umd/, apps/, gpu/)
                    │     └── AuroraD3D11Triton, AuroraVideoEncMft, AuroraControl/FanControl
                    └── mesa (vulkan_asahi.dll, native ARM64X AuroraD3D12.dll, AuroraD3D11, OpenGL)
```

| Companion Repository | Role |
| :--- | :--- |
| [`aura`](https://github.com/aurora-silicon/aura) | EL2 bootloader, hypervisor, and development proxy (replaces deprecated `m1n1`) |
| [`mu`](https://github.com/aurora-silicon/mu) | Project Mu UEFI firmware and per-Mac ACPI / CSRT / MADT publication |
| [`mesa`](https://github.com/aurora-silicon/mesa) | Borealis Vulkan 1.4 ICD (`vulkan_asahi.dll`), native ARM64X Direct3D 12 (`AuroraD3D12.dll`), `AuroraD3D11`, and OpenGL UMDs |
| [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) | Extracts per-machine macOS vendor firmware (`ESP:\vendorfw\`) for Windows & Linux |

---

## Hardware Compatibility

**Status legend:**
`✅` Working (hardware-verified on Windows 11 ARM64) ·
`🟡` Partial / in bring-up ·
`❌` Not yet supported ·
`—` Not applicable

### Supported Macs at a glance

| Mac Model | Board | SoC / GPU | Boot Stack | Current State |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Air 13" (M5)** | `j813` | `T8142` / G17G | [`aura`](https://github.com/aurora-silicon/aura) EL2 + [`mu`](https://github.com/aurora-silicon/mu) | **Primary target** — native D3D12/D3D11/Vulkan GPU desktop, NVMe, N1 Wi-Fi/BT, Camera, NPU, Sensors |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | [`aura`](https://github.com/aurora-silicon/aura) EL2 + [`mu`](https://github.com/aurora-silicon/mu) | **Primary target** — 120 Hz ProMotion HDR native D3D12/D3D11/Vulkan GPU desktop, NVMe, Jura Wi-Fi/BT, Sensors/Fans, parity stack |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18 | [`aura`](https://github.com/aurora-silicon/aura) EL2 carrier + [`mu`](https://github.com/aurora-silicon/mu) | **Carrier-hosted desktop** ([`targets/j804/`](targets/j804/windows/README.md)) — GPU-composited DWM, NVMe/RAM AHCI, input |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` | Aura / SPTM + [`mu`](https://github.com/aurora-silicon/mu) | **Bring-up profile** ([`targets/j714s/`](targets/j714s/windows/README.md)) |
| **MacBook Pro 14" (M2 Pro)** | `j414s` | `T6020` / G14S | [`aura`](https://github.com/aurora-silicon/aura) + [`mu`](https://github.com/aurora-silicon/mu) | **Reference target** ([`targets/j414s/`](targets/j414s/)) |

> [!NOTE]
> Sibling Macs on the same SoC (for example M5 Air 15" `j815`, M5 Pro/Max
> variants, or M3 Max 14" `j514c`/`j514m`) share silicon foundations but are
> **untested** unless explicitly listed above. All other Apple Silicon Macs
> (M1, M4, A18 Pro) are not yet supported as tested Windows boot targets.

### Subsystem Matrix (Active Targets)

| Subsystem | M5 MacBook Air (`j813`) | M3 Max MacBook Pro (`j516c`) | M6 MacBook Pro (`j804`) |
| :--- | :--- | :--- | :--- |
| **Windows 11 Boot & Internal NVMe** | ✅ `AppleNvme` (SART3, QD=64 async) | ✅ `AppleNvme` (T6031 ANS2 async) | ✅ Carrier AHCI (NVMe partition or RAM) |
| **CPU / SMP & Interrupts** | ✅ `AicHal` + AIC3 + Aura EL2 (10 cores) | ✅ `AicHal` + AIC3 V2m MSI + Aura EL2 (16 cores) | ✅ Carrier vGIC (12 cores) |
| **Display & Scanout** | ✅ Unified DCP + HW cursor (60 Hz) | ✅ Unified DCP 27.2 + IRQ + HW cursor (120 Hz ProMotion HDR) | ✅ Carrier DCP scanout (60 Hz) |
| **3D GPU (D3D12 / D3D11 / Vulkan / DWM)** | ✅ `AppleAgxWddm` G17G + Mesa (Native D3D12 ARM64X, D3D11, Vulkan 1.4, UWP AppContainer) | ✅ `AppleAgxWddm` G15C + Mesa (Native D3D12 ARM64X, D3D11, Vulkan 1.4, UWP AppContainer, 1380 MHz DVFS) | ✅ GPU DWM (57–58 fps via external `g18wddm` + Mesa) |
| **Keyboard & Trackpad** | ✅ `AppleMtpHid` (keyboard + multitouch)[^extfw] | ✅ `AppleMtpHid` (keyboard + multitouch)[^extfw] | ✅ `m6input` (keyboard, pointer, tap, scroll) |
| **Wi-Fi** | ✅ `AppleCentauriWifi` (Apple N1, WiFiCx)[^fw] | ✅ `AppleBcmWifi` (Broadcom Jura, WiFiCx)[^extfw] | ❌ Not yet |
| **Bluetooth** | ✅ `AppleCentauriBluetooth` (N1 HCI + LE)[^fw] | ✅ `AppleBcmBluetooth` (Jura HCI)[^extfw] | ❌ Not yet |
| **Camera (FaceTime HD)** | ✅ `AppleIsp` (ISP17a + IMX958, Media Foundation)[^fw] | 🟡 `AppleIsp` (ISP15 + IMX558, `AURA6037` bring-up)[^fw] | ❌ Not yet |
| **Neural Engine (NPU)** | ✅ `AppleAne` (H17 MCDM / DXCore NPU) | 🟡 `AppleAne` (H15 MCDM driver running) | ❌ Not yet |
| **Video Decode / Encode** | 🟡 `AppleAvd` (v5-t2) / `AppleAve` + MFT (`AuroraVideoEncMft`) & OBS plugin | 🟡 `AppleAvd` (v4-t0) / dual-engine `AppleAve` drivers installed | ❌ Not yet |
| **Sensors, Thermal & Lid** | ✅ `AppleSmcSensors` (8 WMI thermal zones), `AppleAopSensors` (6 WinRT HID sensors)[^fw], Lid (`MSLD`) | ✅ `AppleSmcSensors` (8 WMI thermal zones, fans, Lid `MSLD`, power button), `AppleAopSensors` (6 WinRT HID sensors)[^fw] | ❌ Not yet |
| **Battery & Keyboard Backlight** | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ❌ Not yet |
| **CPU Frequency (DVFS) & TSO** | ✅ `AppleCpuFreqPep` (3.05 / 4.46 GHz + thermal ladder) + `AppleTso` | ✅ `AppleCpuFreqPep` (2.57 / 4.06 GHz + C2 Deep WFI) + `AppleTso` | ❌ Not yet |
| **SD Card Reader** | — (no slot) | 🟡 `AppleSdHost` (GL9755 SDPORT miniport) | ❌ Not yet |
| **USB-C / USB4** | 🟡 `AppleTypeC` / `AppleUsb4` bring-up (host CDC serial active) | 🟡 `AppleTypeC` (T8122 ATCPHY + dual SPMI) + `AppleUsb4` (ACIO v1) running | ❌ Not yet |
| **Audio (Speakers / Mic)** | ❌ Not yet (`AppleMcaAudio` / `AppleAopAudio` T6020 WIP) | ❌ Not yet | ❌ Not yet |
| **Sleep / Hibernate** | ❌ Not yet | ❌ Not yet | ❌ Not yet |
| **Secure Boot (Non-Test-Signed)** | ❌ Test Signing required | ❌ Test Signing required | ❌ Test Signing required |

[^fw]: Requires per-machine vendor firmware extracted from your own macOS installation by [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) and staged on Windows via [`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1) into `C:\Windows\System32\drivers\aurora-firmware\`.
[^extfw]: Requires user-extracted macOS firmware staged outside source control (Broadcom wireless under `C:\NTASI\wireless\manifest.json`, MTP trackpad `tpmtfw.bin` via `FirmwarePath`).

<details>
<summary><strong>Reference &amp; Bring-up Targets (M5 Pro <code>j714s</code> &amp; M2 Pro <code>j414s</code>)</strong></summary>

| Subsystem | M5 Pro MacBook Pro (`j714s` / `T6050`) | M2 Pro MacBook Pro (`j414s` / `T6020`) |
| :--- | :--- | :--- |
| **Boot & Storage** | 🟡 WinPE / read-only `AppleNvme` default | ✅ Internal NVMe (`AppleNvme`) |
| **Interrupts & SMP** | 🟡 Native AIC/FIQ (17/18 CPUs) | ✅ `AicHal` + AIC2 |
| **Display & GPU** | 🟡 iBoot framebuffer (no DCP driver) | 🟡 `AppleDisplay` + G14S WDDM bring-up |
| **Input** | ✅ `AppleMtpHid` (M5 profile) | ✅ `AppleMtpHid` / `AppleSpiHid` |
| **USB / Networking** | 🟡 USB installer + Realtek USB Ethernet; N1 drivers built | 🟡 Left/right xHCI + USB4; Broadcom Wi-Fi/BT WIP; `AppleSdHost` GL9755 |
| **Power & SMC** | 🟡 SMC / Battery / PEP profile built | ✅ `AppleSmcBattery`, `AppleKbdBacklight`, SMC/Lid |

See [`targets/j714s/windows/README.md`](targets/j714s/windows/README.md) and [`targets/j414s/`](targets/j414s/) for profile-specific details.

</details>

---

## External Firmware and Calibration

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

### Drivers Consuming `aurora-firmware\` Automatically

| Hardware | Driver | Staged Path under `C:\Windows\System32\drivers\aurora-firmware\` |
| :--- | :--- | :--- |
| J813 FaceTime HD Camera | `AppleIsp` | `apple\isp_2224_01XX.dat` (raw macOS IMX958 setfile; H17 fixup runs in-driver) |
| J516c FaceTime HD Camera | `AppleIsp` | `apple\isp_1921_01XX.dat` (raw macOS IMX558 setfile) |
| J813 & J516c Ambient Light Sensor | `AppleAopSensors` | `apple\aop-als-cal.bin` (per-machine VD6286 `CalibrationData`) |
| J813 N1 Wi-Fi / Bluetooth | `AppleCentauriBus` | `apple\centauri\j813-ftab.bin` (pass `-ProvisionCentauriHash` to bind `FirmwareSha256`) |
| Neural Engine Harness | `ane-test.exe` | Pass `--fixture-dir <dir>` with your own compiled `.hwx` + aux sections |

### Drivers Using Separate User-Staged Firmware Paths

| Hardware | Driver | Expected Runtime Staging |
| :--- | :--- | :--- |
| Broadcom Jura Wi-Fi / Bluetooth (`j516c`, `j414s`) | `AppleBcmWifi` / `AppleBcmBluetooth` | `C:\NTASI\wireless\manifest.json` (or `FirmwarePackagePath` registry value) |
| MTP Keyboard & Trackpad (`j813`, `j516c`, `j714s`, `j414s`) | `AppleMtpHid` | User-extracted `tpmtfw.bin` (via device `FirmwarePath`) |

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

---

## Repository Layout

| Path | Purpose |
| :--- | :--- |
| `drivers/` | Windows ARM64 kernel drivers, `AicHal`, and portable hardware cores |
| `common/` | Shared cross-driver portable libraries (for example `common/adt/` Apple Device Tree walker) |
| `include/` | Shared public IOCTL and cross-driver ABI headers (for example `include/aurora/apple_tso_ioctl.h`) |
| `umd/` | Borealis D3D11 UMD (`AuroraD3D11Triton` + vendored MIT Triton frontend) and UMD build scripts |
| `gpu/` | Windows build overlays/patches (`honeykrisp-port`, `dxvk-port`, `vkd3d-port`, `vulkan-loader-port`), probes (`vkprobe`, `vktests`, `dxil-corpus`, `g17-triangle-client`) |
| `apps/` | Windows companion utilities (`AuroraControl`, `AuroraFanControl` [.NET 10], `AuroraFurMarkVK`) |
| `auroradbg/` | `abg` build, boot, recovery, and guest-control CLI/service |
| `targets/` | Per-machine manifests and target profiles (`j414s`, `j714s`, `j804`; note `j813`/`j516c` boot/ACPI profiles live in `aura` and `mu`) |
| `integration/` | Host/hardware integration and differential test harnesses |
| `tests/` | Repository-level host contracts, platform test runner, and kernel-safety checks |
| `tools/` | Driver CLI (`tools/driver`), signing, packaging, firmware staging, and telemetry decoders |
| `docs/` | Architecture notes and subsystem documentation |
| `LICENSES/` | Full license texts (`MIT.txt`, `GPL-2.0-only.txt`, `Apache-2.0.txt`) |

---

## Quick Start: Build and Test

### 1. Host Prerequisites

- **Portable host tests (Linux or macOS):** `cc` / `clang` (with ASan/UBSan support), `python3` (`>= 3.10`), and `git`.
- **ARM64 Windows driver cross-build (macOS):** Homebrew `llvm` (`clang-cl`, `llvm-readobj`, `llvm-objdump`) + `lld` (`lld-link`), `zsh`, `osslsigncode` (for test-signing packages), and Microsoft **WDK + Windows SDK `10.0.26100.6584`** NuGet packages extracted locally (containing `Include/10.0.26100.0/` and `Lib/10.0.26100.0/km/ARM64/`).
- **Optional companion apps:** `.NET 10 SDK` for `apps/AuroraFanControl`.

### 2. Run Portable Host Tests (No WDK or Hardware Required)

```sh
python3 tests/check-kernel-safety.py
drivers/AppleAgxWddm/tests/run-host-tests.sh
drivers/AppleDisplay/tests/run-host-tests.sh
drivers/AppleIsp/tests/run-host-tests.sh
```

Or run the entire platform host test suite through `tools/driver`:

```sh
tools/driver list
tools/driver test all
```

> [!NOTE]
> `tests/check-kernel-safety.py` enforces HVCI / NX-pool and legacy-API bans
> across the active WDDM/display/wireless/storage/core driver set; each driver's
> `tests/run-host-tests.sh` also runs C11 `-Wall -Wextra -Wpedantic -Werror` and
> ASan/UBSan checks on its portable cores.

### 3. Cross-Build ARM64 Windows Drivers on macOS

Set either `WDK_ROOT` + `SDK_ROOT` (+ optional `SDK_LIB_ROOT`) directly, or
`AURORA_ASAHI_WORKSPACE` if using the standard `build/deps/*-26100.6584/package/c`
layout:

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
SDK_LIB_ROOT=/path/to/windows-sdk-cpp-arm64-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/AppleAgxWddm/build-macos.sh
```

To install built drivers on a Windows 11 ARM64 test machine, enable Windows Test
Signing (`bcdedit /set testsigning on`), trust your local test signing
certificate in `LocalMachine\Root` and `LocalMachine\TrustedPublisher`, and
stage drivers via `pnputil /add-driver <driver>.inf /install`.

---

## Security, Provenance, Licensing, and Contributing

- **Security:** Report kernel-driver or firmware-parsing vulnerabilities
  privately via GitHub Security Advisories — see [`SECURITY.md`](SECURITY.md).
- **Provenance:** Acceptable inputs include Asahi/Aurora Linux sources, upstream
  `aura`/Mu/Mesa work, public Arm/ACPI/UEFI/HID/WDK documentation, and hardware
  traces from project-owned Macs. Leaked source, private Apple documentation,
  internal binaries, and proprietary blobs are never accepted.
- **Licensing:** All Borealis drivers and original contributions are licensed
  under the **MIT License** (with select files dual-licensed `GPL-2.0-only OR
  MIT` or `BSD-2-Clause-Patent OR MIT`, usable under MIT, and Apache-2.0 for
  `auroradbg/native/vdm`). Per-file `SPDX-License-Identifier` headers and
  [`LICENSE`](LICENSE) / [`LICENSES.md`](LICENSES.md) govern each file.
- **Contributing:** Read [`CONTRIBUTING.md`](CONTRIBUTING.md) before opening
  issues or pull requests.

## Project Relationship & Trademarks

Borealis (Aurora Silicon) is independent experimental work, not an official
Asahi Linux or NT-for-ASi product, and is not affiliated with, endorsed by, or
sponsored by Apple Inc. or Microsoft Corporation. Apple, Mac, MacBook Air,
MacBook Pro, Apple Silicon, ProMotion, and FaceTime are trademarks of Apple
Inc. Windows, Direct3D, and DirectX are trademarks of Microsoft Corporation.

Thanks to Asahi Linux, NT-for-ASi, Aura, Project Mu, TianoCore, Mesa, and all
contributors testing hardware, traces, and reviews.
