# AppleSdhc: J414s SD card slot — evidence package **and** the start filter

Status (2026-08-01): the inbox stack **binds** — `PCI\VEN_17A0&DEV_9755` is
enumerated at `02:00.0` on `service=sdbus` — but it **does not start**:
`problem=10 status=0xC0000001`. The firmware work this README originally
called for is done; the blocker is inside `sdbus.sys`, which rejects the
message-signalled interrupt Windows grants it on this platform. See §5's
banner and §7 item 2 for the disassembly that pins it.

**As of 2026-08-01 the remedy is implemented**: `AppleSdhc.sys`, a ~330-line
WDM upper filter, described in §8. It builds, host-tests and signs; it has
**never run on hardware**. Everything in §1–§4 about identity, topology, the
`gP16` rail and ACPI is unchanged and still correct.

This directory holds the evidence in re-runnable form —
`verify-sdreader-adt.py` (42 machine-checked assertions) plus this README —
so the next agent checks it instead of re-deriving it. The same script now
also builds and runs the filter's own policy tests.

```sh
drivers/AppleSdhc/tests/run-host-tests.sh
```

Current result: **PASS** — the `AppleSdhcCore` rewrite-policy tests (plain and
ASan/UBSan) plus **42/42** ADT checks against pinned `j414s-adt.bin` sha256
`93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e`.
No hardware is touched; it only parses an already-captured binary.

---

## 1. No custom driver is required — this is now verified, not inferred

The device is a **Genesys Logic GL9755**, a third-party PCIe Gen2 SDHCI-4.0
SD/SDXC host controller: PCI VID `0x17A0`, DID `0x9755`, class code
**08/05/01** (Base System Peripheral / SD Host Controller / SDHCI 4.00 DMA).
It is not Apple silicon. Apple's own firmware calls it by its Genesys part
number: the ADT endpoint node carries 12 distinct `gl9755-*` tunables
(`gl9755-ssc_step`, `gl9755-sdr104-delay1/3`, `gl9755-reg_60-cd`,
`gl9755-layer-ver-sel`, …).

**The inbox stack is physically present in the target image.** Verified by
reading the WIM streams directly (nothing extracted, nothing mounted) in
`build/apple-dart-target-winpe-a89498c/boot.wim` — this repo's current
physical-target WinPE, build 10.0.26100.8037, in **both** image 1 (WinPE)
and image 2 (Setup) — and independently in
`…/hvf-aic3-driver/iso-tree/sources/install.wim` image 3 (Windows 11 Pro
ARM64, build 26200):

| File | Where |
|---|---|
| `sdbus.sys` (PE machine `0xaa64` ARM64) | `/Windows/System32/drivers/`, `…/DriverStore/FileRepository/sdbus.inf_arm64_1b4cf9c775b1c5f8/` |
| `sdstor.sys` (`0xaa64`) | `/Windows/System32/drivers/`, `…/sdstor.inf_arm64_adc9983fcaca8493/` |
| `sdport.sys` (`0xaa64`) | `/Windows/System32/drivers/` |
| `sdbus.inf`, `sdstor.inf`, `c_sdhost.inf` | `/Windows/INF/` + DriverStore |

`sdbus.inf` (`DriverVer = 06/21/2006,10.0.26100.7920`), verbatim:

```
[Generic.NTarm64]
%PCI\CC_080500.DeviceDesc%=SDHost, PCI\CC_080500
%PCI\CC_080501.DeviceDesc%=SDHost, PCI\CC_080501
%ACPI\PNP0D40.DeviceDesc%=SDHost, ACPI\PNP0D40

[SDHost.Services]
AddService = sdbus, 2, sdbus_Service_Inst

[sdbus_Service_Inst]
ServiceType    = %SERVICE_KERNEL_DRIVER%
StartType      = %SERVICE_DEMAND_START%
ServiceBinary  = %12%\sdbus.sys
LoadOrderGroup = System Bus Extender
```

Every `[Manufacturer]` decoration in that INF is `NTarm64` — it is an
ARM64-native INF, not a ported x86 one. The full inbox chain is:

```
PCI\CC_080501  ->  sdbus.sys   (System Bus Extender)
SD\CLASS_STORAGE  ->  sdstor.sys  (SCSIAdapter)  ->  disk/volume
```

`PCI\VEN_17A0&DEV_9755` is **not** in `[Models]`; the GL9755 binds via the
*compatible ID* `PCI\CC_080501`, which is the same class-code mechanism that
makes AHCI (`CC_0106`), NVMe (`CC_0108`) and xHCI (`CC_0C0330`) work inbox on
arbitrary hardware — and it is why GL9755-equipped x86 laptops (Lenovo, per
subsystem IDs `17AA:229E`/`17AA:22A4`) ship with no vendor SD driver.

`[ControlFlags]` marks `PCI\cc_080500`/`cc_080501` `ExcludeFromSelect`. That
only hides them from the manual "pick a driver from a list" dialog; it does
**not** block automatic PnP binding. Worth knowing because it means the
generic entry will not appear if you ever try to force the bind by hand.

### Two corrections to earlier assumptions in this project

- **There is no `sdhost.sys` and no `sdhost.inf` on Win11 ARM64 25H2.** The
  function driver is `sdbus.sys`. `c_sdhost.inf` is only the *class*
  installer (`Class=SDHost`,
  `ClassGuid={a0a588a4-c46f-4b37-b7ea-c82fe89870c6}`, `HKR,,BootCritical,,1`)
  and copies no binaries. `sdport.sys` ships with no INF of its own — it is
  the port library SoC miniports link against, and the PCI path does not need
  it to bind. An earlier revision of this README inferred a `sdhost` miniport
  from `sdport.h`/`sdbus.lib` in the pinned WDK; the shipped image
  contradicts that.
- The earlier topology diagram had the two DARTs swapped. Corrected in §2.

### Neither is an INF-only / filter package warranted

The task framing allowed for a small INF if class matching could not be
trusted — as with `drivers/NtasiUsbBot`, whose exact-`VID_310E&PID_3930` INF
exists because that USB bridge exposes an *ambiguous* interface (UAS-capable
alternate vs. BOT at `08/06/50`). SD host controllers have no such ambiguity:
one class code, one meaning, one inbox service. Writing a speculative
exact-ID INF would additionally require a live PCI config-space capture
(device/subsystem VID/DID, revision) that does not exist yet, and getting
`[Models]` wrong produces a driver that can never bind. Nothing is gained and
a real failure mode is added.

The SD stack is also neither injected nor pruned anywhere in this repo:
`build/apple-dart-target-winpe-a89498c/MANIFEST.json` excludes only
`AppleDisplay`/`AppleBcmWifi`/`AppleBcmBluetooth`/`AppleAns`, `wim-update.txt`
only *adds* the NTASI overlay, and `the ABG Windows boot workflow`
contains no driver-pruning at all. The inbox INFs survive intact in the
shipped WinPE.

---

## 2. The reader is on PCIe **port 1** — root port `00:01.0`, endpoint `02:00.0`

This matters operationally: the current wireless bring-up calls
`pcie_init_controller(APCIE, "/arm-io/apcie", BIT(0), true)`, which
explicitly logs `pcie: Leaving port %d disabled by profile` and `continue`s
for port 1. **The SD reader's port is never initialised at all in that
profile.** The mask must become `BIT(0) | BIT(1)`.

Seven independent lines of evidence, all machine-checked by the verifier:

1. ADT node path: `/arm-io/apcie/pci-bridge1/pcie-sdreader`, with
   `device_type = "pcie-device"`.
2. `pci-bridge1.apcie-port = 1` (and `pci-bridge0.apcie-port = 0`).
3. `pci-bridge1.AAPL,unit-string = '00010000'` → PCI **device 1**;
   `pci-bridge0` is `'00000000'` → device 0.
4. `pci-bridge1.function-perst` = GPIO phandle 163 (`/arm-io/gpio0`, reg
   `0x39b028000`) **pin 5**; `pci-bridge0` is **pin 4**.
5. `pcie-sdreader.function-pcie_port_control_sd = PrtC(phandle=97 /*apcie*/,
   args=[101])` — and **101 is `pci-bridge1`'s own `AAPL,phandle`** (bridge0
   is 98). The ADT itself cross-references the SD reader to port 1.
6. Asahi Linux, independently RE'd:
   `t600x-die0.dtsi` `port01: pci@1,0 { reg = <0x800 …>; reset-gpios =
   <&pinctrl_ap 5 GPIO_ACTIVE_LOW>; }` (`0x800` = device 1), and
   `t600x-j314-j316.dtsi` puts the reader there:
   ```
   &port01 {
       /* SD card reader */
       bus-range = <2 2>;
       pwren-gpios = <&smc_gpio 26 GPIO_ACTIVE_HIGH>;   /* 22 on J414/J416 */
       sdhci0: mmc@0,0 { compatible = "pci17a0,9755"; cd-inverted; wp-inverted; };
   };
   ```
   `pci17a0,9755` is the OpenFirmware form of VID `0x17a0` DID `0x9755`, and
   `cd-inverted`/`wp-inverted` match the ADT's
   `card-detect-polarity`/`write-protect-polarity = 1` exactly.
7. WiFi/BT are on the *other* bridge: `/arm-io/apcie/pci-bridge0/wlan`
   (`compatible = ["wlan-pcie,bcm4387", "wlan-pcie,bcm"]`) and
   `…/pci-bridge0/bluetooth-pcie`.

### Corrected topology

```
apcie  ("apcie,t6020", ECAM 0x580000000/256M, #ports 4, bus-range 0..8,
        msi-address 0xfffff000, #msi-vectors 32, msi-vector-offset 1672)
├── pci-bridge0  apcie-port 0, unit-string 00000000  -> 00:00.0, bus 1
│   ├── wlan            (BCM, RID 0x100)   iommu-parent -> dart-apcie0/mapper-apcie0-wlan
│   └── bluetooth-pcie  (BCM, RID 0x101)   iommu-parent -> dart-apcie0/mapper-apcie0-bt
│   PERST# = gpio0 pin 4      DART: dart-apcie0 (dart-id 2) @ 0x594000000
│
└── pci-bridge1  apcie-port 1, unit-string 00010000  -> 00:01.0, bus 2
    └── pcie-sdreader   (GL9755 17A0:9755, class 08/05/01)  -> 02:00.0, RID 0x200
    PERST# = gpio0 pin 5      DART: dart-apcie1 (dart-id 3) @ 0x595000000
                              iommu-parent -> dart-apcie1/mapper-apcie1
```

DART assignment cross-checks against Asahi's `pcie0` `iommu-map`:
`<0x100 &pcie0_dart_0 1 1>, <0x200 &pcie0_dart_1 1 1>` — RID `0x200`
(bus 2, dev 0, fn 0) → `dart_1`, SID 1. So the SD reader is **SID 1 on
dart-apcie1**, a completely separate IOMMU domain from WiFi/BT's SID 1 on
dart-apcie0.

### Derived register addresses (mechanically, not guessed)

m1n1's `regs_t602x` has `shared_reg_count = 8`; `/arm-io/apcie` has 28 `reg`
entries and `#ports = 4`, so the stride is 5 and port N's block is
`reg[8 + 5N]`. That yields port 0 at `0x594008000` and port 1 at
`0x595008000` — and `0x594008000 + APCIE_PORT_LINKSTS(0x208)` =
`0x594008208`, exactly the address measured on hardware. So for the SD
reader's port:

| What | Address |
|---|---|
| Port 1 register block | `0x595008000` |
| `LINKSTS` (`+0x208`) | `0x595008208` — measured `0xab000208`, UP+BUSY clear |
| `PERST#` (`APCIE_T602X_PORT_RESET`, `+0x82c`) | `0x59500882c` |
| `PORT_STATUS` (`+0x804`) | `0x595008804` |
| `RID2SID` table (`+0x3000`) | `0x59500b000` |
| `dart-apcie1` per-SID `TCR[1]` (`+0x1000 + 4*sid`) | `0x595001004` |
| `dart-apcie1` per-SID `TTBR[1]` (`+0x1400 + 4*sid`) | `0x595001404` |

---

## 3. The power enable: SMC key `gP16` (SMC GPIO pin 22), and **m1n1 must own it**

### What the rail is

`pcie-sdreader.function-sd_pwr_en = Container(phandle=210, name='pKW4',
args=[1733308726, 0])`. Phandle 210 is
`/arm-io/smc/iop-smc-nub/smc-pmu` (`compatible = ["smc-pmu"]`), `pKW4` is
"PMU key write, 4 bytes", and `1733308726` = `0x67503136` big-endian-decodes
to ASCII **`gP16`**. Three independent sources agree that is SMC GPIO pin
`0x16` = **22**, active-high:

- Asahi's `gpio-macsmc.c`: `macsmc_gpio_key(base, offset) = base |
  hex_asc_hi(offset) << 8 | hex_asc_lo(offset)` with base
  `_SMC_KEY("gP\0\0")` → pin `0x16` = `"gP16"`.
- Asahi's `t602x-j414-j416.dtsi:100-102`, this exact machine family:
  `&port01 { pwren-gpios = <&smc_gpio 22 GPIO_ACTIVE_HIGH>; };`
- This project's own already-cracked formula in
  `drivers/AppleSmcGpio/README.md` (`gP%02x`, pin 25 = `gP19`,
  pin 26 = `gP1a`).

`pci-bridge0`, `pci-bridge0/wlan` and `pci-bridge1` all carry **no**
`function-sd_pwr_en` — only the SD reader's endpoint node does. That is why
WiFi/BT's PDOs were already reachable without anyone touching the SMC.

There is also a top-level **`/pcie-sdreader-helper`** node carrying the same
two functions plus `interrupt-parent = 210, interrupts = [9]`, and
`smc-pmu.event_name-bit9 = 'sdconn'`. So macOS' model is: a helper driver
waits for the SMC PMU `sdconn` event, then asserts `gP16` and calls
`pcie_port_control_sd` to un-gate port 1. Combined with
`pcie-sdreader.power-gate-with-media = 1` and `pci-bridge1.manual-enable`,
this is direct evidence that **the rail is OFF and port 1 is down on a cold
boot** unless something explicitly turns them on. Nothing in the current
chain does.

Note: `sdconn` is *side-band* card detect, for the power-gating
optimisation. It is **not** how Windows will see a card. The GL9755 reports
card presence itself in its standard SDHCI Present State register over PCIe,
which is what `sdbus.sys` reads.

### Ordering constraint

Linux's `pcie-apple.c` sequences a port with a `pwren` as:

```
PORT_APPCLK enable -> assert PERST# -> pwren HIGH -> setup refclk
  -> msleep(100)            /* Tpvperl, only when pwren exists */
  -> deassert PERST# (PORT_PERST register + GPIO)
  -> msleep(100)            /* PCIe r5.0 6.6.1 */
  -> poll PORT_STATUS ready -> LTSSMCTL start -> wait link up
```

Those two 100 ms delays are exactly `pci-bridge1.t-refclk-to-perst = 100`
and `perst-to-config = 100` in the ADT. So **`gP16` must be asserted before
PERST# is de-asserted, with ~100 ms of settle** — not after link training.

### Why m1n1, and not Mu or Windows

**Not Mu.** Two independent reasons, both verified read-only in
the sibling Mu fork:

- Mu has **no SMC client at all**. It has a complete ASC-mailbox + RTKit
  transport (`AppleNANDStorageDxe/Shared/AppleAscCore.*`,
  `AppleRtkitCore.*`, ported from m1n1), but the endpoint list stops at the
  RTKit system endpoints (`MGMT`/`CRASHLOG`/`SYSLOG`/`DEBUG`/`IOREPORT`/
  `OSLOG`); **endpoint `0x20` appears nowhere**, there is no key codec, no
  `gP%02x` derivation, and no SMC MMIO discovery. `SMCG.asl` explicitly
  delegates: `Package () { "ntasp,preboot-owner", "iBoot" }`.
- Mu does **no PCIe port bring-up whatsoever**.
  `AppleSiliconPciPlatformDxe` — the only thing in Mu that reads
  `function-perst` and sequences a port — is **not in the firmware volume**:
  its FDF line is commented out (`MacBookProEarly2023.fdf:166-170`,
  "PCIe support is disabled for now"), and
  `Tools/j414s_mu_profile_manifest.py:409` asserts
  `"apple_silicon_pci_platform_dxe": False` as policy, fail-closed. Its own
  source says why: *"The PCIe controller itself seems to be brought up by
  m1n1 itself, including tunables."* Mu contributes only the static
  MCFG/`PCI0` description and the generic PCD-driven ECAM host bridge.

**Not Windows.** Windows' PCI bus driver enumerates the segment long before
any third-party driver loads; a rail asserted from a demand-start driver is
too late for the root port to have trained and for `pci.sys` to have created
a PDO at `02:00.0`. Re-scanning would need the root port to advertise PCIe
hot-plug, which Apple's `manual-enable` ports do not appear to do (inferred —
Linux's `pcie-apple.c` registers no hot-plug service for them). Separately,
this repo's `AppleSmcGpio` **deliberately refuses pin 22**:
`NTASI_SMCGPIO_ALLOWED_MASK` contains only pins 25 and 26, and
`AppleSmcGpioCore.h:29` names the reason — *"pin 22 is a PCIe port pwren"*.
That fail-closed decision is correct and should not be weakened for this.

**m1n1.** It already owns the entire apcie sequence, it already has the
primitive (`smc_write_u32(smc_dev_t *, u32 key, u32 value)` in `src/smc.c`,
plus `smc_init()`/`smc_shutdown()`), and there is a working in-tree
precedent: `src/dcp.c:49-54` reads `function-dp2hdmi_pwr_en` /
`function-hdmi_pwr_en` out of the ADT and writes both rails through the SMC.
The rail is a static one-time assert — unlike MTP's reset pulses it never
needs toggling — and `dcp.c` proves `smc_shutdown()` does not undo the write.

### The write value is the one genuinely open question

`gpio-macsmc.c`'s `macsmc_gpio_set()` writes `CMD_OUTPUT | value` with
`CMD_OUTPUT = 1 << 24`, i.e. **`0x01000001`** for output-high. But m1n1's
`dcp.c` writes **`0x00800001`** for the HDMI rails, which is the ADT's own
mode word for those pins (`function-hdmi_pwr_en` args `[key, 0x800000]`)
OR'd with 1. The mode words in this ADT are consistent per class:

| Function | key | args[1] |
|---|---|---|
| `dp2hdmi_pwr_en`, `hdmi_pwr_en`, amfm `reg_on`, stockholm `enable` | `gP06`,`gP17`,`gP0d`,`gp03` | `0x800000` |
| `afe-reset`, `stm-reset`, dp2hdmi `reset` | `gP19`,`gP1a`,`gP08` | `0x010000` |
| **`sd_pwr_en`** | **`gP16`** | **`0`** |

So `sd_pwr_en` is the odd one out, and blindly following `dcp.c`'s
`mode | 1` pattern would write a bare `0x1` — which in the `gpio-macsmc.c`
decode is `CMD_ACTION`, not `CMD_OUTPUT`, and is very likely a no-op or
worse. **Recommendation: use `0x01000001` (`CMD_OUTPUT | 1`)**, matching the
generic macsmc-gpio encoding that Asahi actually uses to drive this exact
pin on this exact machine, and matching this repo's own host-tested
`AppleSmcGpio` (`SMCG.asl`: `"ntasp,smc-gpio-cmd-output", 0x01000000`).
**Not verified on hardware.** Read the pin back first — see §6.

---

## 4. ACPI: nothing needs to change

Mu already publishes everything the inbox stack needs, and the gaps that
exist are correct rather than missing.

`Platform/MacBookProEarly2023Pkg/AcpiTables/DSDT.asl:112-133` is the whole
of `PCI0`: `_HID PNP0A08`, `_CID PNP0A03`, `_SEG 0`, `_BBN 0`, `_CCA 1`,
`_CBA` → `PcdPciExpressBaseAddress` (`0x580000000`), `_STA 0x0F`, and a
three-descriptor `_CRS`:

| Descriptor | Value | Covers the SD reader? |
|---|---|---|
| `WordBusNumber` | buses **0..4** (5 buses) | **yes** — the reader is on bus 2 |
| `QWordMemory` non-cacheable | bus `0xc0000000..0xffffffff`, translation `0x500000000`, len `0x40000000` | **yes** — matches ADT `ranges` entry `0x02000000` → parent `0x5c0000000`; the GL9755's SDHCI BAR is small and comes from here |
| `QWordMemory` prefetchable | `0x5a0000000..0x5bfffffff`, translation 0, len `0x20000000` | matches ADT `ranges` entry `0x43000000` |

`MCFG.aslc` is a static table with `BaseAddress 0x580000000`, segment 0,
buses **0..4** — consistent with `PcdPciBusMin|0x0` / `PcdPciBusMax|0x4`.
(Caveat for future work: the MCFG base is a literal, not
`FixedPcdGet64(PcdPciExpressBaseAddress)`, so the two could silently
diverge. They agree today.)

`DeviceAcpiTables.inf` installs `DBG2/FADT/MCFG/DSDT/DISP/KBL/MTP/SMCG`
**unconditionally**; only `WDRT.asl` (`NTASI_ENABLE_WIRELESS_DART_HANDOFF`)
and `GPU.asl` (`NTASI_J414S_GPU_RESOURCE_PROFILE`) are gated. So PCI0/MCFG
are in every profile, including `baseline`.

Deliberate absences that are all fine for this device:

- **No `_OSC`, no `_DSM`** anywhere. Windows gets no negotiated native PCIe
  feature control (hot-plug/AER/PME/LTR). Enumeration does not require it,
  and WiFi/BT PDOs at `01:00.0`/`01:00.1` already enumerated through exactly
  this DSDT.
- **No `_PRT`, no `Interrupt()` under `PCI0`.** Correct, and MSI is not merely
  preferred here — it is the only path. The earlier wording, "Apple's apcie
  does not do legacy INTx", was wrong about the silicon: the mechanism exists
  and Linux consumes it. `PORT_INTSTAT` (`port_base + 0x100`) has INTx on bits
  0..3, and each port raises one AIC line — `/arm-io/apcie` `interrupts =
  [1340, 1344, 1348, 1352]`, one per port, so port 0 (WiFi/BT) is 1340 and
  port 1 (the reader) is 1344.

  The accurate statement is that **m1n1 masks INTx and ACPI cannot unmask it**:
  `src/pcie.c:1613` writes `PORT_INTMSK` (`port_base + 0x104`) `= 0x7fffffff`,
  and a set bit means masked (Linux's `apple_pcie_setup_port` writes `~0` there
  under the comment "Disable all interrupts"), so only bit 31 `TUNNEL_ERR`
  survives. An endpoint asserting INTA sets `INTSTAT` bit 0 and AIC 1340 stays
  quiet. `PORT_INTMSK` is a bare MMIO register — `0x594008104` for port 0,
  `0x595008104` for port 1 — that no ACPI object describes, so no `_PRT` and no
  Windows driver can re-enable it.

  A `_PRT` would also be a trap even if it were unmasked, because that single
  level-sensitive GSIV is shared with `PORT_ERR`, AER, `LINK_UP`/`LINK_DOWN`,
  `CPL_TIMEOUT` and `MSI_ERR`, and nothing ACPI-describable can write-1-clear
  `INTSTAT`; one latched error bit would hold the line asserted permanently.

  > **UPDATED 2026-07-31 — the MSI capability question is closed, and MSI
  > turned out to be the problem rather than the fix.** A direct ECAM read of
  > `17a0:9755` still does not exist, but `build/m2-pro-readiness/logs/
  > boot-agw-head.log:1019` records the live requirement list PnP built for
  > the reader, and it is **MSI-preferred with a line-based alternative**:
  >
  > ```
  > Interrupt option=PREFERRED(0x01) share=DeviceExclusive
  >           flags=0x0003(LATCHED|MESSAGE) vectors=[0xfffffffe,0xfffffffe]
  > Interrupt option=ALTERNATIVE(0x08) share=Shared flags=0x0000(-)
  >           vectors=[0,0xffffffff]
  > ```
  >
  > `pci.sys` emits a `CM_RESOURCE_INTERRUPT_MESSAGE` descriptor only for a
  > function that actually exposes an MSI or MSI-X capability, so the GL9755
  > **does** have one. `vectors=[0xfffffffe,0xfffffffe]` is a request for
  > exactly one message.
  >
  > Note also that **no NTASI INF or script sets `MSISupported` for
  > `VEN_17A0`** (`grep -rn "MSISupported"` finds only `AppleBcmWifi.inx` and
  > `AppleBcmBluetooth.inx`), and inbox `sdbus.inf` contains the string
  > nowhere at all. The message descriptor is therefore this platform's
  > default. What changed since the code-12 reading is not a registry edit but
  > the link: with port 1 unpowered the whole config header read back as
  > all-ones, so pci.sys saw no capability list and emitted a line-based-only,
  > `Option=0` requirement, which no `_PRT` could satisfy → code 12. Now that
  > m1n1 raises `gP16` and trains port 1, pci.sys sees the MSI capability,
  > arbitration succeeds, and the failure moves *into* `sdbus.sys`. See §7
  > item 2.

  Assuming the capability is there, the SD reader
  needs no ACPI interrupt resource at all — Windows' PCI driver allocates
  MSI from the HAL, and `drivers/AppleAic/aic2_platform.h` registers lines
  `1672..1704` as `NTASI_AIC2_HAL_LINE_MSI` / subtype `V2M` with
  `msi_address 0xfffff000` and `gsi_base 1672`, so MSI data = line − 1672 =
  0..31. That matches the ADT's `msi-address = 0xfffff000`,
  `#msi-vectors = 32`, `msi-vector-offset = 1672`. The GSIV-1019 GIC-arbiter
  ceiling that forces the `37↔1274` / `39↔1292` xHCI aliases does **not**
  apply here, because MSI lines are allocated by the HAL rather than
  published as fixed `_CRS` GSIVs.
- **No `DRT1` for `dart-apcie1`.** Mu publishes only `DRT0`
  (`ACPI\NTAS0011`, `0x594000000..0x594003fff`) = dart-apcie0, WiFi/BT's
  DART. This is *not* a gap to fill: inbox `sdbus.sys` uses the standard
  Windows DMA API and there is no mechanism by which it could ever consult
  `AppleDart.sys`. The only workable model for the SD reader is that
  `dart-apcie1` presents an **identity/bypass** view so the physical
  addresses Windows hands the GL9755 translate to themselves — a firmware
  property, not an ACPI object. See §5 item 3.

Net: **zero Mu changes are required for the SD card reader.** If a future
change is wanted anyway, the registration points are
`AcpiTables/DeviceAcpiTables.inf` `[Sources]` for an unconditional table, or
the 5-file gated pattern (`FooAcpiTables.inf`, `.dsc`, `.fdf`,
`PlatformBuild.py`, `Tools/j414s_mu_profile_manifest.py`).

---

## 5. What actually has to happen, in order

> **Steps 1, 2 and 4 are DONE as of 2026-07-31.** m1n1 `5e6a9067` raises
> `gP16` (`SMC key 0x67503136 <- 0x1000001`), enables port 1, programs its
> bus numbers and its 32-vector MSI map, and the link comes up
> (`status 0xd9000001`); Windows enumerates `02:00.0`, binds inbox `sdbus`,
> and PnP grants it one MSI. The blocker is now step 6 below, which did not
> exist when this list was written.
>
> 6. **`sdbus.sys` refuses a message-signalled interrupt.** It gates start on
>    the raw interrupt descriptor's first `USHORT` being non-zero, which is
>    `u.Interrupt.Level` (a GSIV) for a line resource but
>    `u.MessageInterrupt.Raw.Group` (zero) for a message one. See §7 item 2
>    for the disassembly. **Remedy (a) is now built — see §8.** The three
>    candidate remedies, in increasing cost:
>    (a) a ~100-line NTASI **upper filter** on `Class=SDHost` /
>    `PCI\VEN_17A0&DEV_9755` that, on `IRP_MN_START_DEVICE`, writes a non-zero
>    sentinel into that one `USHORT` of the raw descriptor before forwarding —
>    the whole stack shares one `IO_STACK_LOCATION` for START, `sdbus` reads
>    that field exactly once (`0x140040adc`) and never again, and everything
>    it actually connects with comes from the *translated* descriptor and
>    `Flags`; (b) `MSISupported=0` on the devnode **plus** a `PCI0` `_PRT`
>    naming a CSRT-aliased low GSIV for AIC 1344 (port 1's INTx line)
>    **plus** m1n1 unmasking `PORT_INTMSK` bit 0 at `0x595008104` — all three
>    together, since `MSISupported=0` alone just restores code 12, and §4
>    explains why that shared level-sensitive line is a trap; (c) a full
>    Aurora Silicon SDHCI function driver, which nothing justifies.
>
> The original list is kept below for the record.

1. **PERST# via the SoC GPIO (in progress by another agent).** Both ports
   read `LINKSTS = 0xab000208` permanently. m1n1 *does* drive the port's
   internal reset register (`set32(port_base + 0x82c, BIT(0))`,
   `src/pcie.c:955` and again at `:984-985`), so "m1n1 never drives PERST#"
   is imprecise — what it never drives is the **ADT-declared GPIO** leg,
   `function-perst` on gpio0 pins 4/5. Linux drives *both* the register and
   the GPIO. `grep -c 'gpio\|perst' src/pcie.c` returns 1, not 0 — the sole
   hit is the comment `/* PERSTN */` at `:957`.
2. **Enable port 1 and assert `gP16`** — the two m1n1 changes in §6.
3. **`dart-apcie1` must be bypassed or identity-mapped** for SID 1, and
   port 1's `RID2SID` entry must be valid. **Unmeasured.** This project has
   measured that the *xHCI* DARTs power up fully bypassed (`TCR = 0x6` =
   `BYPASS_DAPF|BYPASS_DART`, no TTBR, `PROTECT = 0`) with nothing
   programming them; whether `dart-apcie1` resets the same way is a
   different DART instance behind a different fabric path and has to be read
   back. If it resets fail-closed, every DMA from `sdbus.sys` faults
   silently.
4. **MSI delivery must be activated** — the same blocker as WiFi/BT, not a
   separate one. Per `WIP.md`: the HAL publishes V2m lines 1672-1703 and
   m1n1 has a transactional RID2SID/MSI helper, but *"that helper has no
   runtime call site and is section-GC'd"* and nothing creates an ISR/DPC.
   `sdbus.sys` is interrupt-driven; there is no polled mode. Note m1n1's
   generic per-port loop already writes an identity MSI map
   (`MSIMAP_VALID | i` for i = 0..31) for every initialised port, so port 1
   needs no extra MSI-map work — the 32 vectors are a shared pool that
   Windows partitions.
5. **Then check Device Manager.** Expect `PCI\VEN_17A0&DEV_9755&CC_080501`
   at `02:00.0` binding "SDA Standard Compliant SD Host Controller"
   (`sdbus`), with an `SD\CLASS_STORAGE` child on `sdstor`.

---

## 6. Precise patch descriptions (both in the sibling m1n1 fork)

Not applied here — that tree is owned by another agent. Line numbers are
against `3994baa8` and will drift.

### Patch A — assert the SD rail during port bring-up

In `src/pcie.c`, inside the `for (u32 port = 0; port < state->port_count;
port++)` loop of `pcie_init_controller()`, **after**
`set32(state->port_base[port] + APCIE_PORT_APPCLK, APCIE_PORT_APPCLK_EN);`
(currently `:934`) and **before** the T602X `APCIE_T602X_PORT_RESET`
de-assert (currently `:955`):

- Walk the bridge node's children looking for `function-sd_pwr_en`. It lives
  on the **endpoint** child (`pcie-sdreader`), not on the bridge — so
  `adt_first_child_offset(adt, bridge_offset)` and iterate siblings; do not
  read it from `bridge_offset`. (`/pcie-sdreader-helper` at the ADT root
  carries a byte-identical copy if a child walk is inconvenient.)
- Decode with the same `struct adt_function_smc_gpio` that `src/dcp.c:34`
  uses for `function-dp2hdmi_pwr_en`; take the `.gpio` field as the SMC key.
- `smc_dev_t *smc = smc_init(); smc_write_u32(smc, key, 0x01000001);
  smc_shutdown(smc);` — mirroring `dcp.c:50-54`, but with `CMD_OUTPUT | 1`
  rather than `dcp.c`'s `0x800001`, per §3.
- Then `mdelay(100)` (Tpvperl / `t-refclk-to-perst`) before the PERST#
  de-assert. Only pay the delay on ports that actually had a rail.
- Fail soft, matching `dcp.c`: if `smc_init()` or the ADT lookup fails,
  `printf` and continue. A dead SMC should not take down port 0 / WiFi.

### Patch B — stop excluding port 1 from the J414s profile

`src/pcie.c:1118`, in `pcie_init_wireless()`:

```c
-    if (pcie_init_controller(APCIE, "/arm-io/apcie", BIT(0), true))
+    if (pcie_init_controller(APCIE, "/arm-io/apcie", BIT(0) | BIT(1), true))
```

Two cautions:

- `require_link_up = true` makes the whole controller init `return -1` if
  *any* enabled port's link is down (`:1080-1083`). With port 1 added, an
  empty-slot or unpowered SD reader would now fail the wireless bring-up
  too. Linux deliberately does the opposite — it warns "link didn't come up"
  and continues. Either relax this to per-port (record
  `initialized_port_mask` and only hard-fail port 0), or add a separate
  entry point rather than widening the wireless one. Recommend the former;
  the profile name should not decide whether a link-down port is fatal.
- The function is gated on `platform_is_j414s()`, which is correct and
  should stay.

No changes to `pcie_shutdown()` are needed — it already walks
`initialized_port_mask`. Nothing needs to de-assert `gP16`.

### Nothing to patch in Mu

See §4. `PCI0`/MCFG already describe bus 2 and the memory windows, and no
`_PRT`/`_OSC`/`DRT1` addition is warranted.

---

## 7. Verified vs. unverified

### Verified (mechanically re-checkable)

- GL9755 identity, class code 08/05/01, and 12 `gl9755-*` ADT tunables.
- Inbox ARM64 `sdbus.sys`/`sdstor.sys`/`sdport.sys` + `sdbus.inf` present in
  this repo's shipped WinPE **and** in `install.wim`; `[Generic.NTarm64]`
  matches `PCI\CC_080501`; PE machine field `0xaa64` on all three.
- The reader is on `pci-bridge1` / apcie-port 1 / PCI device 1, seven ways.
- WiFi/BT are on `pci-bridge0`; DARTs are `dart-apcie0` (id 2) for WiFi/BT
  and `dart-apcie1` (id 3) for SD — the earlier README had these swapped.
- `function-sd_pwr_en` → SMC PMU, `pKW4`, key `gP16` = pin 22; corroborated
  by Asahi's `pwren-gpios = <&smc_gpio 22 GPIO_ACTIVE_HIGH>` on `&port01`
  for J414/J416 and by this repo's own `gP%02x` formula.
- Port 1 register block `0x595008000`, derived from `regs_t602x`'s
  `shared_reg_count = 8`; port 0 derives to `0x594008208` for LINKSTS, the
  address actually measured.
- `power-gate-with-media = 1`, `manual-enable`, `t-refclk-to-perst = 100`,
  `perst-to-config = 100`; `sdconn` = SMC PMU event bit 9.
- Mu has no SMC client and `AppleSiliconPciPlatformDxe` is absent from the
  FV (FDF commented out; manifest asserts `False`).
- Mu's `PCI0` `_CRS` covers buses 0..4 and both memory windows; no `_OSC`,
  `_DSM`, or `_PRT` exists.
- `AppleSmcGpio` refuses pin 22 by design (`NTASI_SMCGPIO_ALLOWED_MASK`).
- m1n1 already drives the port-internal PERST# register and already
  implements the `expected-link-speed` override whose code comment names the
  SD card reader.

### Unverified — needs hardware

1. **The correct SMC write value for `gP16`.** `0x01000001` is the
   best-supported choice but is an inference from a different driver's
   generic path. **Read before writing** — read-only, no state change:
   ```py
   # m1n1 proxyclient, in an operator hardware session
   from m1n1.fw.smc import SMCClient
   smc = SMCClient(u, u.adt["arm-io"]["smc"].get_reg(0)[0]); smc.start()
   ep = smc.smcep
   print(hex(ep.rw32(0x67503136, 0x03000000)))  # CMD_PINMODE: 1 => output
   print(hex(ep.rw32(0x67503136, 0x01000000)))  # CMD_OUTPUT: current level
   ```
   If `CMD_PINMODE` returns 1 the pin is already an output; if the level
   reads 1, iBoot already powered the rail and Patch A only needs to keep it
   on. Repeat after a write to confirm the encoding took.
2. ~~**Whether port 1's link trains at all**, with or without the rail.~~
   **RESOLVED 2026-07-30 — it trains, and Windows enumerates the reader.**
   `build/m2-pro-readiness/logs/code12-fix2.log:1202` records the live PDO
   `PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&REV_01\4&25e88142&0&0008`, bound to
   inbox `service=sdbus`, on bus 2 behind root port `00:08.0`, together with
   that root port's assigned bridge window `0xC2100000 len 0x100000`. So
   port 1 links, the rail is up far enough to read config space, and the
   class-code match to `sdbus.inf` works.

   **The code-12 phase is over as of 2026-07-31.** With m1n1 raising the
   `gP16` rail and training port 1 (`boot-agw-head.log:583-591`,
   `pcie: Port 1 rail sd_pwr_en enabled (SMC key 0x67503136 <- 0x1000001)` /
   `Port 1 link up (status 0xd9000001)`), the requirement list gained an
   MSI-preferred descriptor, arbitration succeeded, and the reader moved to

   ```
   PNP PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&REV_01\4&25e88142&0&0008
       service=sdbus state=Removed problem=10 status=0xc0000001
   ```

   i.e. `CM_PROB_FAILED_START` — PnP granted resources and
   `IRP_MN_START_DEVICE` was refused by `sdbus.sys` itself with
   `STATUS_UNSUCCESSFUL`. (`resources(raw): <none>` on that line is a
   teardown artifact of `state=Removed`, not evidence that nothing was
   granted.)

   Also settled by Mu's own `PciBusDxe` (`mu-secondary-uart.log:2050511+`):
   firmware DOES assign this endpoint. It logs
   `PciBus: Discovered PCI @ [02|00|00] [VID = 0x17A0, DID = 0x9755]`,
   `BAR[0]: Mem32, Alignment 0xFFF, Length 0x1000`, then
   `Resource Map for Bridge [00|01|00]  Base = 0xC2100000; Length = 0x100000`
   with `Base = 0xC2100000; Length = 0x1000; Owner = PCI [02|00|00:10]`, and
   `GCD:AllocateMemorySpace(Base=00000005C0000000,...)` — so the `_TRA`
   `bus 0xC0000000 -> CPU 0x5C0000000` is applied on the firmware side too,
   and the CPU-side window is inside m1n1's stage-2
   `Mapping MMIO range: 0x580000000 .. 0x700000000` identity map.

   **Where `sdbus.sys` refuses.** Disassembly of the shipped ARM64
   `sdbus.sys` (`10.0.26100.7920`, from this repo's own `boot.wim`) gives
   exactly three reachable `STATUS_UNSUCCESSFUL` exits for a generic
   class-code PCI SDHCI device. RVAs are against image base `0x140000000`:

   | Site | Condition | Reachable? |
   |---|---|---|
   | `0x14004120c` | `IoStack->Parameters.StartDevice.AllocatedResources` is NULL or `->Count == 0` — the first thing the start worker at `0x1400402e0` tests | possible, but PnP reached START, so a list existed |
   | `0x14001ecd0` | `slots = (cfg[0x40] >> 4) + 1; slots > 6` — the SD Host Controller PCI **Slot Information Register**, read 1 byte through `BUS_INTERFACE_STANDARD.GetBusData` | **excluded**: this is inside the GL9755 and the same code runs on x86 |
   | `0x140040ae4` | `*(USHORT *)(raw_interrupt_descriptor + 4) == 0` | **the live candidate** |

   The last one is the whole diagnosis. `0x1400402e0` copies the first
   `CmResourceTypeInterrupt` descriptor of the **raw** list to
   `devext+0x2c8` and of the **translated** list to `devext+0x2dc` (proved by
   the `IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED)` at `0x140040ba8`
   taking `Irql` from `+0x2e0`, `Vector` from `+0x2e4` and `Affinity` from
   `+0x2e8`), then gates on `ldrh w8, [x19, #0x2cc]` — the raw descriptor's
   first `USHORT`. In `wdm.h` that field is
   `u.Interrupt.Level` for a line-based resource (a GSIV, non-zero) but
   `u.MessageInterrupt.Raw.Group` for a message resource — **zero** on a
   single-processor-group machine. `drivers/AppleBcmCommon/
   AppleBcmInterruptDiag.c:196` already documents that raw/translated skew.

   So: `sdbus.sys` is a line-interrupt-only driver on this path. Nothing in
   it ever tests `CM_RESOURCE_INTERRUPT_MESSAGE`, and inbox `sdbus.inf`
   never sets `MSISupported`, so this gate has plausibly never been
   exercised with MSI on any machine Microsoft ships to. On J414s, where MSI
   is the *only* arbitrable interrupt, it fails closed.

   `AddDevice` succeeding (problem is 10, not `CM_PROB_FAILED_ADD`) is itself
   proof that config space is reachable: `0x140041430` reads the full 256-byte
   header through `GetBusData` and returns `STATUS_UNSUCCESSFUL` unless class
   `08/05` comes back. Nothing about this failure implicates the BAR, the
   `_TRA`, the DART or the AIC MSI bank — `sdbus` bails before it maps the
   aperture.

   (Note the ADT calls the WiFi part `bcm4387`, while this
   repo's proven PDO and its BCM docs say `4434`/BCM4388; not chased, it
   does not affect port identity.)
3. **`dart-apcie1` reset-default state.** Read `TCR[1]` at `0x595001004`,
   `TTBR[1]` at `0x595001404`, `ENABLE_STREAMS` at `0x595000c00`, `ERROR` at
   `0x595000100`, and `PARAMS_0/4` at `0x595000000/4`. Compare against the
   measured xHCI-DART default `TCR = 0x6`.
4. **Port 1's `RID2SID` table** at `0x59500b000` (32 entries). Expect the SD
   reader to need `0x80010200` = valid | SID 1 | RID `0x200`, by analogy with
   m1n1's `PCIE_T602X_BCM4388_WIFI_RID2SID = 0x80010100`. Also unverified:
   whether Windows keeps firmware's bus-number assignment. If `pci.sys`
   assigns the reader's bus something other than 2, a pre-programmed RID
   `0x200` entry is wrong. Read the table before and after a Windows boot.
5. **Whether the inbox bind actually happens, and at what capability.**
   Binding is near-certain from the class code. *Full* functionality is not
   proven: `gl9755-reg_60-cd = 13` and `card-detect-polarity = 1` suggest
   Apple programs a board-specific CD polarity in a GL9755 vendor register
   that `sdbus.sys` will not touch, and `disallow-sdr50-tuning = 1` /
   `gl9755-sdr104-delay1/3` are tuning the inbox driver knows nothing about.
   The reassurance is that this same chip works inbox on ordinary x86
   laptops, so the defaults are presumably standard; the risk is degraded
   speed or a stuck card-detect, not a failure to enumerate. **This is the
   only scenario in which a small filter driver would become justified**, and
   it should not be built before a live PnP capture shows it is needed.
6. **MSI activation** (§5 item 4) — shared with WiFi/BT, not SD-specific.
7. **`/arm-io/i2c4/sd-card`** (phandle 69) is still unresolved. Its `reg`
   decodes as garbage because the parent `i2c4` spells `#address-cells` as
   `#address-cels`, so `parse_prop` falls back to a wrong cell layout.
   Likely a companion presence/power IC. Not chased; it gates nothing above.

---

## 8. `AppleSdhc.sys` — the start filter (v0.2.0.0; v0.1.0.0 bugchecked 0xA0)

A WDM **upper filter** on `PCI\VEN_17A0&DEV_9755`. On `IRP_MN_START_DEVICE` it

1. writes a non-zero sentinel into `u.MessageInterrupt.Raw.Group` of the
   **raw** list's first `CmResourceTypeInterrupt` descriptor, and
2. narrows that same descriptor's `Affinity` in the **translated** list to a
   single processor,

forwards the IRP down synchronously, and restores both before completing it
upward. Step 2 is new in 0.2.0.0 and is what stops the bugcheck below; see
[§8a](#8a-the-0xa0-internal_power_error-and-why-step-2-exists).

| File | What |
|---|---|
| `AppleSdhcCore.h` / `.c` | The rewrite policy, no WDK dependency: walk the `CM_RESOURCE_LIST`, classify the descriptor `sdbus` will latch, plan / apply / revert. |
| `AppleSdhc.h` | Device extension plus the `C_ASSERT` block that pins the mirrored offsets against the real `wdm.h`. |
| `AppleSdhc.c` | The filter: `AddDevice`, PnP/Power/pass-through dispatch, telemetry. |
| `AppleSdhc.inx` | Binds one hardware ID; `Include`/`Needs` `sdbus.inf` so sdbus stays the function driver. `DriverVer = 08/01/2026,0.1.0.0`. |
| `tests/AppleSdhcCoreTests.c` | Ten policy tests over hand-built byte-level resource lists. |
| `tools/driver package sdhc` | ARM64 build → embed-sign → stage → catalog → verify. Deploys nothing. |

### The four things that make a two-byte write into a live kernel structure safe

Each was re-derived from the shipped `sdbus.sys` (sha256
`0e712f8737aa2d054b5d810221aa2f3b8dc7dc12d709143ae0437756539c6e17`,
`10.0.26100.7920`, ARM64, image base `0x140000000`) rather than taken on
trust:

1. **`sdbus` reads the field exactly once.** `ldrh w8, [x19, #0x2cc]` at
   `0x140040adc`; `cbnz` to the connect path, else `mov w20, #-0x3fffffff`
   (`0xC0000001`) at `0x140040ae4`. A whole-image search finds `#0x2cc`
   **exactly once**.
2. **Nothing else in the raw descriptor is consumed.** The START worker reads
   only raw `Flags` at `+0x2ca` (`and w24, w8, #0x1` — `LATCHED`, for
   `InterruptMode`) and that one `Level`/`Group` halfword. Raw
   `Vector` (`+0x2d0`) and raw `Affinity` (`+0x2d4`) are never read back. The
   sentinel therefore cannot reach `IoConnectInterruptEx`, which takes `Irql`
   from `+0x2e0`, `Vector` from `+0x2e4` and `Affinity` from `+0x2e8` — all in
   the **translated** copy at `+0x2dc`, which the filter never touches.
3. **`AllocatedResources` is not re-read after START.** `STOP`/`REMOVE`
   (`0x14003fda0` / `0x14003fde0`) work from already-stored state, and
   `IRP_MN_FILTER_RESOURCE_REQUIREMENTS` falls into the pass-down stub at
   `0x14003ff84`.
4. **The buffer PnP passes is the devnode's own live list**, not a per-IRP
   copy — which is exactly why the filter restores rather than leaving the
   sentinel. The restore is race-free because the START IRP is forwarded
   *synchronously*: `IoCopyCurrentIrpStackLocationToNext` +
   `IoSetCompletionRoutine` returning `STATUS_MORE_PROCESSING_REQUIRED` +
   `KeWaitForSingleObject`, so the original value is back before the IRP is
   completed upward. PnP holds the devnode locked for that whole window and
   `sdbus` is the only driver below.

Refusals are hard: a **line-based** descriptor is never touched (that same
halfword is a live GSIV), a message descriptor whose `Group` is already
non-zero is left alone, a non-interrupt or empty or malformed list is
forwarded untouched, and `apply` re-validates type, flags and current value
immediately before writing.

### 8a. The 0xA0 INTERNAL_POWER_ERROR, and why step 2 exists

Revision 0.1.0.0 did step 1 only. It worked — sdbus cleared its gate — and the
machine then bugchecked during driver start, twice on consecutive boots with
identical parameters (only `Arg3`, a pointer, moved):

```
INTERNAL_POWER_ERROR (a0)
Arg1 0000000000004001   Arg2 0000000000000102
Arg3 ffff9d0a9514ea80 / ffffac08750e2020
Arg4 00000000c00000bb   STATUS_NOT_SUPPORTED
```

That is **not** a `DO_POWER_PAGABLE` mismatch, not a filter that completed a
power IRP, and not a PnP minor function that should have been passed down. It
is one site in the kernel, and every link below was read out of the shipped
ARM64 `ntoskrnl.exe` 10.0.26100 already in this repo at
`build/m2-pro-readiness/crash-0x109-20260727/` (image base `0xfffff8002f200000`,
with its paired `ntkrnlmp.pdb`).

**The site.** A whole-image scan for `movz x1, #0x4001` finds four call sites;
only one pairs `0x4001` with `0x102`, at `KiIntSteerSetDestination+0x68`
(rva `0x294870`):

```
ldr  w0, =0xc00000bb   ; STATUS_NOT_SUPPORTED
sxtw x4, w0            ; Arg4
mov  w0, #0xa0
mov  x3, x19           ; Arg3 = the steering line object
mov  x2, #0x102        ; Arg2
mov  x1, #0x4001       ; Arg1
bl   KeBugCheckEx
```

`Arg1 = 0x4001` is the interrupt-steering family (the other members are
`KiTurnOnFrozenProcessorInternal` and `IntPartCriticalFailure`); steering is a
core-parking feature, which is why an *interrupt* fault is reported as
`INTERNAL_POWER_ERROR`. `Arg3` is the `0xE0`-byte `'Itrk'`-tagged pool block
`KiIntSteerConnect` allocates at `rva 0x293a64` — which is exactly why `Arg3`
is the only parameter that moves between boots.

**The chain.**

| # | Where | What |
|---|---|---|
| 1 | `IopConnectInterruptFullySpecified` `rva 0x83ac30` | `ldr q16,[x12]` / `str q16,[sp,#0x50]` copies the **caller's** `{ProcessorEnableMask, Group}` verbatim into `INTERRUPT_VECTOR_DATA.TargetProcessors`. For `CONNECT_FULLY_SPECIFIED` there is no HAL re-arbitration in between. |
| 2 | `KeConnectInterrupt+0x1b8` | calls `KiIntSteerConnect` with `x2 = x19 + 8`, i.e. `INTERRUPT_CONNECTION_DATA.Vectors[0]`. |
| 3 | `IntPartIsInterruptSteerable` `rva 0x454b38` | the entire decision: `Steerable = (Group == 0) && (Mask == every CPU in group 0)`. |
| 4 | `KiIntSteerConnect+0x2f4` | steerable ⇒ mode 1 or 3 ⇒ calls `KiIntSteerSetDestination`; not steerable ⇒ mode 0 ⇒ the `cbnz w8` at `0x293b58` is not taken and the call never happens. |
| 5 | `KiIntSteerSetDestination` | calls `HalPrivateDispatchTable+0x2d8` (`HalpInterruptSetDestination`). This platform answers `STATUS_NOT_SUPPORTED`; `tbnz w0,#31` at `0x29485c` makes that fatal. A driver cannot decline — the kernel treats "cannot steer an interrupt I decided is steerable" as unrecoverable. |

sdbus takes the mask it passes at step 1 from the **translated** descriptor
(`devext+0x2e8`, the copy at `+0x2dc`) — the field §8's item 2 correctly says
`IoConnectInterruptEx` consumes. So the *raw* rewrite is innocent; what kills
the machine is that the granted mask covers every processor.

**Why only this device.** Every other Aurora Silicon driver is KMDF and connects
`CONNECT_MESSAGE_BASED`, where the HAL gives each message its own
single-processor target regardless of the arbitrated mask. `sdbus` is the one
consumer here that uses `CONNECT_FULLY_SPECIFIED` and hands the arbitrated mask
straight through. Note the trap: the repo-wide INF convention
`Interrupt Management\Affinity Policy\DevicePolicy = 3`
(`IrqPolicyAllProcessorsInMachine`, carried by `AppleNvme`, `AppleBcmWifi`,
`AppleBcmBluetooth`, `AppleMtpHid`, `AppleXhciAffinity`) is *exactly* the value
that produces the fatal mask here. `AppleSdhc.inx` asks for `2`
(`IrqPolicyOneCloseProcessor`) instead, and
`tools/driver verify sdhc` fails the package if a `3` ever
appears.

**The fix, and why it is belt and braces.** One bit is a proper subset of
*every* possible processor set, so narrowing the mask to the lowest granted
processor makes step 3 answer `FALSE` without the driver needing to know the
core count. It is done in two independent places on purpose:

- the INF policy, so the arbiter never grants the wide mask in the first place;
- the driver, at START, because this project has already watched an INF
  `AddReg` fail to land on a devnode (`drivers/AppleBcmWifi/README.md`,
  `gate1-policy`), and a boot costs more than twenty lines of C.

When the policy does land, the core reports `ALREADY_PINNED` and writes
nothing. The narrowing is refused outright for a non-zero processor group, an
empty mask, a mask that already names one processor, a malformed list, and any
plan whose replacement mask is not a single processor drawn from the granted
set — the last two are re-derived from the buffer at apply time, not trusted,
because widening the mask or naming an ungranted processor are the only two
ways this write could do real damage.

### Two things worth knowing before touching this code

- **`NT_PROCESSOR_GROUPS` renames this union without changing its layout.**
  The WDK's msbuild targets define it for 64-bit kernel builds; no header
  does, and none of this repo's macOS cross-build scripts pass it. With it,
  `Interrupt` is `{USHORT Level; USHORT Group; …}` and `Raw` is
  `{USHORT Group; USHORT MessageCount; …}`; without it, `Interrupt.Level` is a
  `ULONG` and `Raw` opens with `USHORT Reserved`. Both are 16 bytes with
  identical member offsets, so the two bytes at union offset 0 are the same
  bytes either way — and that aliasing *is* the bug. `AppleSdhc.h` asserts
  under both spellings.
- **Why WDM and not KMDF**, when every other NTASI driver is KMDF: KMDF's
  filter PnP state machine forwards START before any callback can see the
  resource lists (a filter's `EvtDevicePrepareHardware` runs after the FDO has
  already started), and the one hook that runs early enough —
  `WdfDeviceInitAssignWdmIrpPreprocessCallback` — hands the IRP back through
  `WdfDeviceWdmDispatchPreprocessedIrp`, which does its own
  `IoSkipCurrentIrpStackLocation`; a completion routine cannot be layered
  under that, so the sentinel could never be restored.

### Binding, and why it cannot spread

The INF matches `PCI\VEN_17A0&DEV_9755` and nothing else — no
`Class=SDHost` filter, no `PCI\CC_0805xx`. Because a hardware-ID match
outranks `sdbus.inf`'s compatible-ID match, this package becomes the selected
driver package, so it re-runs `sdbus.inf`'s own `[SDHost]`, `[SDHost.HW]` and
`[SDHost.Services]` via `Include`/`Needs` (the same mechanism
`drivers/NtasiUsbBot` uses against `usbstor.inf`). `sdbus` keeps
`SPSVCINST_ASSOCSERVICE`; `AppleSdhc` is added flagless and registered through
`HKR,,"UpperFilters",0x00010000,"AppleSdhc"` in the `.HW` section. On top of
that, `AddDevice` reads the PDO's hardware IDs and **declines to attach**
unless one is prefixed `PCI\VEN_17A0&DEV_9755`, so even a hand-written
class-wide filter entry could not put it in an unrelated stack.

`StartType = 3` / `ErrorControl = 1`: a filter that fails to load must leave
the inbox stack it is layered over running.

### Telemetry the operator can read back

On every START the filter writes REG_DWORDs to the devnode's driver key
(`IoOpenDeviceRegistryKey(..., PLUGPLAY_REGKEY_DRIVER, ...)`), so they survive
into an offline hive capture:

`NtasiSdhcFilterRevision` (**0x00020000** from the affinity fix on;
`0x00010000` is a machine that got the raw rewrite alone and will bugcheck),
`NtasiSdhcStartCount`, `NtasiSdhcRawDecision` (the `ntasi_sdhc_decision`
enum — **6 = REWRITE** is the J414s case, 4 = line-based, 5 = group already
non-zero, 3 = no interrupt, 1 = empty), `NtasiSdhcRawFlags`,
`NtasiSdhcRawGroupOriginal`, `NtasiSdhcRewriteApplied`,
`NtasiSdhcRewriteReverted`, `NtasiSdhcLowerStartStatus`,
`NtasiSdhcAffinityDecision` (the `ntasi_sdhc_affinity_decision` enum —
**6 = PIN** means the interrupt was granted every processor and the filter
narrowed it, **4 = ALREADY\_PINNED** means the INF policy landed and there was
nothing to do; both are healthy, and *anything else with 6 in
`NtasiSdhcRawDecision`* is not), `NtasiSdhcAffinityGroup`,
`NtasiSdhcAffinityOriginalLow`/`High`, `NtasiSdhcAffinityPinnedLow`/`High`,
`NtasiSdhcAffinityApplied`, `NtasiSdhcAffinityReverted`.

Those value names, their types, and the `ntasi_sdhc_decision` enum are also
described machine-readably in `AppleSdhcTelemetry.layout.json`, so the same
decoder covers this filter and the two binary-record drivers
(`AppleSmcBattery`, `AppleSmcGpio`):

    ABG diagnostics --driver AppleSdhc <export>

### The single confirming observable

**The machine reaches the desktop.** That is the whole test for 0.2.0.0: the
0xA0 fires during driver start, so a boot that gets to the desktop with
`AppleSdhc` installed has already proved that `IntPartIsInterruptSteerable`
answered `FALSE` and `KiIntSteerSetDestination` was never called. It is
binary, needs no capture, and cannot be faked by a partially-applied fix.

If it does bugcheck again, the discriminator is `Arg2`: `0x102` with
`Arg4 = 0xC00000BB` is still this path, and the devnode's driver key will say
which half missed — `NtasiSdhcAffinityDecision = 6` with
`NtasiSdhcAffinityApplied != 0` means the narrowing was planned and refused,
`= 4` means the mask was already narrow and the diagnosis is wrong.

Then, and only then, the original observable:

**the SD devnode leaves `problem=10 status=0xC0000001`** —
`PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&REV_01\4&25e88142&0&0008` reaches
`state=Started problem=0`, with an `SD\CLASS_STORAGE` child on `sdstor` when a
card is present.

The **pre-fix discriminator must be captured first, and before teardown**: the
granted `CmResourceTypeInterrupt` descriptor carries
`CM_RESOURCE_INTERRUPT_MESSAGE` with raw `Group == 0`. The devnode must not
yet be `state=Removed` when that is read — `resources: None` on a removed node
is a teardown artifact, not evidence. If the descriptor turns out to be
line-based, or its `Group` is already non-zero, then this filter is a no-op by
construction (`NtasiSdhcRawDecision` will read 4 or 5, not 6) and the
diagnosis is wrong, not the driver.

### Build and test

```sh
drivers/AppleSdhc/tests/run-host-tests.sh          # policy + ADT contract
python3 -m unittest discover -s tests -p 'test_*.py'
tools/driver package sdhc                         # ARM64 package + catalog
tools/driver verify sdhc                          # immutable-package check
```

No deploy script exists for this package yet, deliberately.
