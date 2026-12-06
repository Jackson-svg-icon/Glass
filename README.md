# Borealis

Open-source Windows 11 ARM64 kernel drivers, HAL extension (`AicHal`), user-mode
graphics/media components, and bring-up tooling for Apple Silicon Macs — part of
the [Aurora Silicon](https://github.com/aurora-silicon) project.

> [!WARNING]
> Borealis is experimental research software. It requires Windows Test Signing
> and can crash Windows, corrupt data, or leave a test machine needing recovery.
> Use disposable installations, verified backups, and a known-good recovery path.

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
| **MacBook Air 13" (M5)** | `j813` | `T8142` / G17G | [`aura`](https://github.com/aurora-silicon/aura) EL2 + [`mu`](https://github.com/aurora-silicon/mu) | **Primary target** — full GPU desktop, NVMe, Wi-Fi/BT, Camera, NPU, Sensors |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | [`aura`](https://github.com/aurora-silicon/aura) EL2 + [`mu`](https://github.com/aurora-silicon/mu) | **Active target** — 120 Hz ProMotion HDR GPU desktop, NVMe, Wi-Fi/BT, Fans/SMC |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18 | [`aura`](https://github.com/aurora-silicon/aura) EL2 carrier + [`mu`](https://github.com/aurora-silicon/mu) | **Carrier-hosted desktop** — GPU-composited DWM, NVMe/RAM AHCI, input |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` | Aura / SPTM + [`mu`](https://github.com/aurora-silicon/mu) | **Bring-up profile** ([`targets/j714s/`](targets/j714s/)) |
| **MacBook Pro 14" (M2 Pro)** | `j414s` | `T6020` / G14S | [`aura`](https://github.com/aurora-silicon/aura) + [`mu`](https://github.com/aurora-silicon/mu) | **Reference target** ([`targets/j414s/`](targets/j414s/)) |

> [!NOTE]
> Sibling Macs on the same SoC (for example M5 Air 15" `j815`, M5 Pro/Max variants,
> or M3 Max 14" `j514m`) share silicon foundations but are **untested** unless
> explicitly listed above. All other Apple Silicon Macs (M1, M4, A18 Pro) are not
> yet supported in this tree.

### Subsystem Matrix (Active Targets)

| Subsystem | M5 MacBook Air (`j813`) | M3 Max MacBook Pro (`j516c`) | M6 MacBook Pro (`j804`) |
| :--- | :--- | :--- | :--- |
| **Windows 11 Boot & Internal NVMe** | ✅ `AppleNvme` (SART3, QD=64 async) | ✅ `AppleNvme` (T6031 ANS2 async) | ✅ Carrier AHCI (NVMe partition or RAM) |
| **CPU / SMP & Interrupts** | ✅ AIC3 + Aura EL2 (10 cores) | ✅ AIC3 V2m MSI + `AicHal` (16 cores) | ✅ Carrier vGIC (12 cores) |
| **Display & Scanout** | ✅ Unified DCP + HW cursor (60 Hz) | ✅ Unified DCP 27.2 (120 Hz ProMotion HDR) | ✅ Carrier DCP scanout (60 Hz) |
| **3D GPU (D3D11 / Vulkan / DWM)** | ✅ `AppleAgxWddm` G17G + Mesa (D3D11, Vulkan 1.4) | ✅ `AppleAgxWddm` G15C + Mesa (1380 MHz DVFS) | ✅ GPU DWM (57–58 fps via external `g18wddm` + Mesa) |
| **Keyboard & Trackpad** | ✅ `AppleMtpHid` (keyboard + multitouch) | ✅ `AppleMtpHid` (keyboard + multitouch) | ✅ `m6input` (keyboard, pointer, tap, scroll) |
| **Wi-Fi** | ✅ `AppleCentauriWifi` (Apple N1, WiFiCx)[^fw] | ✅ `AppleBcmWifi` (Broadcom Jura)[^fw] | ❌ Not yet |
| **Bluetooth** | ✅ `AppleCentauriBluetooth` (N1 HCI + LE)[^fw] | ✅ `AppleBcmBluetooth` (Jura HCI)[^fw] | ❌ Not yet |
| **Camera (FaceTime HD)** | ✅ `AppleIsp` (ISP17a + IMX958, Media Foundation)[^fw] | ❌ Not yet | ❌ Not yet |
| **Neural Engine (NPU)** | ✅ `AppleAne` (H17 MCDM / DXCore NPU) | ❌ Not yet | ❌ Not yet |
| **Video Decode / Encode** | 🟡 `AppleAvd` / `AppleAve` drivers running | ❌ Not yet | ❌ Not yet |
| **Sensors, Thermal & Lid** | ✅ 8 WMI thermal zones, 5 WinRT sensors, Lid | ✅ SMC thermal, fans, Lid (`MSLD`), power button | ❌ Not yet |
| **Battery & Keyboard Backlight** | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ❌ Not yet |
| **CPU Frequency (DVFS) & TSO** | ✅ `AppleCpuFreqPep` (2.7 / 4.46 GHz) + `AppleTso` | ✅ `AppleCpuFreqPep` (2.57 / 4.06 GHz + C2 Deep WFI) + `AppleTso` | ❌ Not yet |
| **USB-C / USB4** | 🟡 Host CDC serial (guest USB disabled in profile) | 🟡 Bring-up (`AppleUsbDwc3` / `AppleTypeC`) | ❌ Not yet |
| **Audio (Speakers / Mic)** | ❌ Not yet (`AppleMcaAudio` / `AppleAopAudio` WIP) | ❌ Not yet | ❌ Not yet |
| **Sleep / Hibernate** | ❌ Not yet | ❌ Not yet | ❌ Not yet |
| **Secure Boot (Non-Test-Signed)** | ❌ Test Signing required | ❌ Test Signing required | ❌ Test Signing required |

[^fw]: Requires per-machine vendor firmware extracted from your own macOS installation by [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) and staged on Windows via [`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1).

<details>
<summary><strong>Reference &amp; Bring-up Targets (M5 Pro <code>j714s</code> &amp; M2 Pro <code>j414s</code>)</strong></summary>

| Subsystem | M5 Pro MacBook Pro (`j714s` / `T6050`) | M2 Pro MacBook Pro (`j414s` / `T6020`) |
| :--- | :--- | :--- |
| **Boot & Storage** | 🟡 WinPE / read-only `AppleNvme` default | ✅ Internal NVMe (`AppleNvme`) |
| **Interrupts & SMP** | 🟡 Native AIC/FIQ (17/18 CPUs) | ✅ `AicHal` + AIC2 |
| **Display & GPU** | 🟡 iBoot framebuffer (no DCP driver) | 🟡 `AppleDisplay` + G14S WDDM bring-up |
| **Input** | ✅ `AppleMtpHid` (M5 profile) | ✅ `AppleMtpHid` / `AppleSpiHid` |
| **USB / Networking** | 🟡 USB installer + Realtek USB Ethernet; N1 drivers built | 🟡 Left/right xHCI + USB4; Broadcom Wi-Fi/BT WIP |
| **Power & SMC** | 🟡 SMC / Battery / PEP profile built | ✅ `AppleSmcBattery`, `AppleKbdBacklight`, SMC/Lid |

See [`targets/j714s/windows/README.md`](targets/j714s/windows/README.md) and [`targets/j414s/`](targets/j414s/) for profile-specific details.

</details>

---

## Companion Stack

Apple Silicon does not expose the standard PC interfaces Windows expects.
Borealis sits on top of four companion Aurora Silicon repositories:

| Repository | Role |
| :--- | :--- |
| [`aura`](https://github.com/aurora-silicon/aura) | EL2 bootloader, hypervisor, and development proxy (replaces deprecated `m1n1`) |
| [`mu`](https://github.com/aurora-silicon/mu) | Project Mu UEFI firmware and per-Mac ACPI / CSRT publication |
| [`mesa`](https://github.com/aurora-silicon/mesa) | Borealis Vulkan ICD (`vulkan_asahi.dll`) and `AuroraD3D11` / OpenGL UMDs |
| [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) | Extracts per-machine macOS vendor firmware (`ESP:\vendorfw\`) for Windows & Linux |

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

Drivers consume staged `aurora-firmware\` paths automatically (with legacy
manual fallbacks preserved):

| Hardware | Driver | Staged Path under `C:\Windows\System32\drivers\aurora-firmware\` |
| :--- | :--- | :--- |
| J813 FaceTime HD Camera | `AppleIsp` | `apple\isp_2224_01XX.dat` (raw macOS setfiles work drop-in; H17 fixup runs in-driver) |
| J813 Ambient Light Sensor | `AppleAopSensors` | `apple\aop-als-cal.bin` |
| J813 N1 Wi-Fi / Bluetooth | `AppleCentauriBus` | `apple\centauri\j813-ftab.bin` (pass `-ProvisionCentauriHash` to bind `FirmwareSha256`) |
| J813 Neural Engine Harness | `ane-test.exe` | Pass `--fixture-dir <dir>` with your own compiled `.hwx` + aux sections |

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

---

## Repository Layout

| Path | Purpose |
| :--- | :--- |
| `drivers/` | Windows ARM64 kernel drivers, `AicHal`, and portable hardware cores |
| `umd/` | D3D11 user-mode display driver components |
| `gpu/` | Borealis Vulkan / DXVK / vkd3d / G17 probes and test tools |
| `apps/` | Windows user-mode companion utilities (`AuroraControl`, `AuroraFanControl`, `AuroraFurMarkVK`) |
| `auroradbg/` | `abg` build, boot, recovery, and guest-control CLI/service |
| `targets/` | Per-machine manifests, profiles, and launch contracts |
| `integration/` | Host/hardware integration and differential test harnesses |
| `tests/` | Repository-level host contracts and kernel-safety checks |
| `tools/` | Build, signing, packaging, firmware staging, and telemetry decoding tools |
| `docs/` | Architecture notes and subsystem documentation |
| `LICENSES/` | Full license texts (`MIT`, `GPL-2.0-only`, `Apache-2.0`) |

---

## Build and Test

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

---

## Provenance, Licensing, and Contributing

Acceptable inputs include Asahi/Aurora Linux sources, upstream `aura`/Mu/Mesa
work, public Arm/ACPI/UEFI/HID/WDK documentation, and hardware traces from
project-owned Macs. Leaked source, private Apple documentation, and proprietary
blobs are never accepted.

Original contributions in this repository are MIT-licensed by default; per-file
`SPDX-License-Identifier` headers and [`LICENSE`](LICENSE) /
[`LICENSES.md`](LICENSES.md) govern each file. See
[`CONTRIBUTING.md`](CONTRIBUTING.md) before opening issues or pull requests.

## Project Relationship

Borealis (Aurora Silicon) is independent experimental work, not an official
Asahi Linux or NT-for-ASi product. Thanks to Asahi Linux, NT-for-ASi, Aura,
Project Mu, TianoCore, and all contributors testing hardware, traces, and
reviews.
