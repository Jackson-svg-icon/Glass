# AppleIsp — J414s (M2 Pro / T6020) FaceTime camera / ISP

An AVStream (KS) capture minidriver for the Apple ISP coprocessor, plus the
five host-tested cores that carry every hardware fact it acts on.

**It does not deliver frames.** Read [What this is and is not](#what-this-is-and-is-not)
before anything else.

---

## What this is and is not

### It is

- A **loadable ARM64 kernel driver** that cross-builds from macOS
  (`build-macos.sh` → `AppleIsp.sys`, verified to be `IMAGE_FILE_MACHINE_ARM64`
  and to import `ks.sys`).
- A complete implementation of the ISP **bring-up**: DART page-table adoption,
  power domains, coprocessor reset, the three-stage firmware handshake, IPC
  channel discovery, the CISP command round trip, sensor identification, and
  capture configuration.
- A **measuring instrument**. It records how far it got in fifteen named
  phases and exposes that through a private KS property set, readable without a
  kernel debugger.
- A camera device that **enumerates** and publishes five NV12 formats.

### It is not

- A working webcam. The capture pin has **no `Process` handler**. Everything
  through `CISP_CMD_CH_START` is implemented and runs; the buffer-exchange loop
  — submitting frame surfaces on `BUF_H2T`, decoding the `isp_bufexc_stat` the
  firmware writes back on `BUF_T2H`, and copying into a KS stream pointer — is
  not. An application that opens the camera gets no samples.

  The encoders and decoders for that loop already exist and are host-tested in
  `AppleIspIpcCore`. What does not exist is any way to check the sequence is
  right. Shipping an unverifiable frame loop would make "the camera does not
  work" mean four different things at once instead of one.

- Tested on hardware. **No line of the runtime in this directory has executed
  on the target machine.** Everything below marked VERIFIED was verified on the
  host — against source, against the pinned live-ADT capture, or by the compiler.

This is deliberately the scope `drivers/AppleIsp/README.md` §0 set:
*"an AVStream driver that enumerates, powers the domains, runs the documented
three-stage handshake, and reports exactly where it stopped. That converts an
unknown into a measured fact in one boot, which is the thing that actually
unblocks the work."*

---

## The rule that must never be relaxed

**`CISP_CMD_CH_CAMERA_CONFIG_SELECT` (`0x0107`) must always be `0` on this
machine.**

`t602x-j414-j416.dtsi:146-152` deletes the preset table J414s would inherit from
J314 and includes `isp-imx558-cfg0.dtsi` instead, whose header says:

> These platforms enable MLVNR for all configs except #0, which we don't
> support. Config #0 is an uncropped square 1920x1920 sensor, with dark
> corners. Therefore, we synthesize common resolutions by using crop/scale
> while always choosing config #0.

MLVNR is ML noise reduction that runs on the **Apple Neural Engine**. There is
no ANE driver on Linux and there is certainly none here. `CISP_CMD_CH_INFO_GET`
will happily report several presets and the firmware will happily *accept* a
higher index — and then crash mid-stream with no host-side diagnostic.

The rule is therefore enforced at three independent layers, on purpose:

| Layer | Mechanism |
|---|---|
| `AppleIspCore` | `ntasi_isp_mode_config_index()` returns 0 for every mode; `ntasi_isp_config_index_is_permitted()` rejects everything else |
| `AppleIspCmdCore` | `ntasi_isp_cmd_ch_camera_config_select()` refuses a non-zero preset and has **no override parameter** |
| `ISP.asl` | `ntasp,isp-camera-config-index-pinned = 1` |

Both host-test suites pin it. Do not loosen any of the three.

---

## Answer: one DART node with six windows, or three DARTs?

Both descriptions are of the same silicon, and the practical answer matters
because it determines what the driver programs.

Asahi's device tree models three IOMMU devices — `isp_dart0/1/2` — and its
(never-committed) binding says of the ISP's `iommus` property: `minItems: 3`,
`maxItems: 3`, *"All 3 must be kept in sync"*. The live J414s ADT instead has a
**single `/arm-io/dart-isp0` node with six `reg` windows**.

Those six are not three DARTs plus three spares. The node carries an `instance`
property — six 16-byte records of `{FourCC, index, 8-char name}` — which names
them exactly. Decoded from the pinned capture and paired with `reg` in record
order:

| `reg` | Address | FourCC | idx | ADT name | Asahi node | Driver programs it? |
|---|---|---|---|---|---|---|
| 0 | `0x3860E8000` | `DART` | 0 | `DARTLLT` | `isp_dart0` | **yes** |
| 1 | `0x3860F4000` | `DART` | 1 | `DARTBULK` | `isp_dart1` | **yes** |
| 2 | `0x3860FC000` | `DART` | 2 | `DARTRT` | `isp_dart2` | **yes** |
| 3 | `0x3860F0000` | `SMMU` | 1 | `SMMUBULK` | — | no |
| 4 | `0x3860F8000` | `SMMU` | 2 | `SMMURT` | — | no |
| 5 | `0x3860EC000` | `DAPF` | 0 | `APF` | — | no |

So: **three translation instances**, named for three traffic classes
(low-latency, bulk, real-time), living inside one ADT node, plus two SMMU
shadows and one address filter that the known-working Linux driver never
touches. Asahi's three-device model is a Linux binding convenience over the
same three register instances — it is not describing three separate IOMMUs.

### What "kept in sync" actually costs

Much less than the binding's wording suggests. `apple-dart.c` allocates exactly
**one** `io_pgtable` per domain (`apple_dart_finalize_domain`), and
`apple_dart_map_pages`/`unmap_pages` go through that single `pgtable_ops`. The
per-instance work is only two things:

1. at attach, write the **same** TTBR into each instance and enable translation;
2. on every invalidation, issue the TLB command on **each** instance.

Therefore:

- **LOAD-BEARING** — broadcasting TLB invalidation to all three instances.
  `AppleIspDartFlush()` does this and logs loudly if any instance's `BUSY` bit
  never clears.
- **REDUNDANT** — anything that looks like maintaining three page tables, three
  allocators, or three IOVA spaces. There is one of each. Page-table *edits* are
  inherently shared: one tree in memory, three sets of walker registers.
- **NOT APPLICABLE HERE** — the TTBR programming, because this driver **adopts**
  rather than installs (below).
- **NOT TOUCHED** — the two SMMU windows and the DAPF. They are deliberately not
  even published in `_CRS`: a window that is not in `_CRS` cannot be mapped by
  accident.

### Adopt, never replace

iBoot placed the ISP firmware in DRAM (`pre-loaded = 1`) and installed a SID-0
page table mapping it at IOVA 0. `AppleIspDartAdopt()` reads the inherited TTBR,
maps the L1 table, and **adds** entries above `heap_top`. It never writes TTBR
and never allocates an L1.

Installing a fresh TTBR would unmap a coprocessor's own text out from under it
in the moment before we reset it into that text. There is no recovery short of a
machine power cycle, and the symptom — the stage-1 magic never appearing — is
indistinguishable from the firmware carveout having been destroyed by Windows.
Which is precisely the question this driver exists to answer, so the two must
not be confusable.

---

## The single most valuable measurement

`NtasiIspPhaseFirmwareMappingVerified` is reached **before any power domain is
raised and before the coprocessor is reset**. It means:

1. the inherited SID-0 page table was found and walked, and
2. IOVA `0x0` still resolves to physical `0x100009FC000` (`__TEXT`), and
3. IOVA `0x934000` still resolves to physical `0x1000196C000` (`__DATA`).

Check 3 is genuinely independent of check 2, not a restatement: the IOVA image
is contiguous across the seam but the **physical backing is not** — there is a
`0x63C000` hole between the segments. `__TEXT` alone passing would be consistent
with only the first few megabytes having been spared.

Reaching this phase closes blocker #1 of `drivers/AppleIsp/README.md` §7
without powering anything on. Failing it means the fix is in Mu's memory map,
not in this driver, and the driver stops rather than resetting a coprocessor
into rubble.

**Independently, this is already expected to pass.** Using captured `boot_args`,
the carveout `0x100009FC000..0x10001C80000` ends 1.75 MiB below
`phys_base = 0x10001E40000`, so Mu never describes that range to Windows at all.
`tests/test_j414s_av_memory_contract.py` pins that, cross-checking
`NTASI_ISP_FW_CARVEOUT_PHYS`/`_END` in `AppleIspCore.h`. Do not rename those two
macros.

---

## Published formats: landscape only, and the stride trap

The mode table has ten entries; **five are published**, entries 0/2/4/6/8:

| Mode | Output | Crop from 1920×1920 | Stride (64-aligned) |
|---|---|---|---|
| 0 | 1920×1080 | `(0,420) 1920×1080` | 1920 |
| 2 | 1920×1440 | `(0,240) 1920×1440` | 1920 |
| 4 | 1280×720 | `(0,420) 1920×1080` | 1280 |
| 6 | 1280×960 | `(0,240) 1920×1440` | 1280 |
| 8 | 640×480 | `(0,240) 1920×1440` | 640 |

Portrait entries 1/3/5/7/9 are not offered. Asahi shipped all ten and then spent
nine months on application bugs caused by portrait entries being chosen as "the
biggest mode" (AsahiLinux/linux#384). There is no upside to publishing a
1080×1920 webcam on a laptop lid.

### The stride trap

`KS_BITMAPINFOHEADER.biWidth` carries the **stride**, not the visible width;
`rcSource`/`rcTarget` carry the visible rect. The ISP writes with a 64-byte
aligned stride and assuming `width × bpp` produces the green diagonal tearing
the Asahi author documented.

Notice that on all five published modes the stride *happens to equal the width*
— 1920, 1280 and 640 are already multiples of 64. **That coincidence is exactly
why the descriptors are cross-checked rather than trusted.**
`AppleIspValidatePublishedFormats()` runs at device-add and compares every
published range against `ntasi_isp_nv12_geometry()`, refusing to start on a
mismatch. The moment anyone adds a mode whose width is not 64-aligned — every
portrait entry: 1080→1088, 1440→1472, 720→768, 480→512 — a hand-written
`width × bpp` would break, and it would break only for that one mode.

The chroma plane's stride is the **luma** stride, not half of it: U and V are
interleaved in NV12, so a chroma row is as many bytes as a luma row, there are
just half as many rows.

---

## Model decision: AVStream, not KMDF

Every other driver in this repository is KMDF. This one is not, and the reason
is structural rather than stylistic.

`KsInitializeDriver()` takes ownership of `DriverObject->MajorFunction[]` and of
`DriverExtension->AddDevice`. So does KMDF's `FxDriverEntry`/`WdfDriverCreate`.
Two frameworks cannot both own the dispatch table of one driver object.

Nothing is lost. `KSDEVICE_DISPATCH`'s `Start` callback is handed the translated
`CM_RESOURCE_LIST` directly — exactly what `EvtDevicePrepareHardware` provides —
and `Stop`/`Remove` give the teardown edges. The build therefore links
`ks.lib` + `ksguid.lib` and uses `/entry:DriverEntry`, with no
`wdfdriverentry.lib` and no `[.Wdf]` INF section.

One build wrinkle worth recording: `ks.h` and `ksmedia.h` live in the **SDK's**
`shared` directory, not in the WDK, and they assume `windef.h` has been
included. `windef.h` drags in the user-mode `winnt.h`, which does not compile in
`/kernel` mode. `AppleIspKsCompat.h` supplies exactly the names they reference
(`CDECL`, `WINAPI`, `CALLBACK`, `MAX_PATH`, `BOOL`/`UINT`/`INT`/`DWORD`/`WORD`/
`BYTE`/`FLOAT`, `RECT`/`POINT`/`SIZE`) with the SDK's own definitions for a
64-bit non-x86 target.

---

## Directory contents

### Host-tested cores (no MMIO, no WDK dependency)

| File | What it pins |
|---|---|
| `AppleIspCore.{c,h}` | addresses, power domains and their parent graph, boot-step enum, firmware version pairing, the 10-entry J414s mode table, 64-byte stride, NV12 geometry, carveout overlap gate |
| `AppleIspIpcCore.{c,h}` | runtime channel discovery, the 0x100-byte descriptor layout, the 64-byte message ring, SHAREDMALLOC classification, buffer lists |
| `AppleIspCmdCore.{c,h}` | CISP command encode/decode and the config-0 pin |
| `AppleIspBootCore.{c,h}` | the three-stage handshake as data, the 0x180-byte bootargs block, the reset sequence |
| `AppleIspIovaCore.{c,h}` | the six-window decode, T8110 TTBR/PTE codecs, the inherited-mapping oracle, the IOVA allocator |

### Driver

| File | Role |
|---|---|
| `AppleIsp.{c,h}` | `DriverEntry`, `KSDEVICE_DISPATCH`, filter/pin descriptors, published formats, capture configuration, telemetry property |
| `AppleIspHw.c` | pmgr, coproc reset, stages 1–3, IPC ring runtime, CISP round trip |
| `AppleIspDart.c` | DART adoption, page-table walk, map/unmap, TLB broadcast, DMA surfaces |
| `AppleIspKsCompat.h` | the kernel-mode shim that lets `ks.h`/`ksmedia.h` compile |
| `AppleIsp.inx` | INF template (Class `Camera`, HID `ACPI\NTAS0090`) |
| `build-macos.sh` | clang-cl + lld-link cross-build |

`drivers/AppleDart/AppleDartCore.c` is compiled directly rather than duplicated,
for the leaf-PTE codec — the `AppleMcaAudio`/`AppleI2cCore` precedent.

### Elsewhere

- `integration/hardware/m2-pro/isp/ISP.asl` — the SSDT specification
- `integration/hardware/m2-pro/isp/AppleIsp.cdf`, `make-apple-isp-catalog.cmd`
- `tools/driver package isp` — build, host-test, sign, stage

---

## Reading the result

The driver **stays loaded on failure**. A driver that unloads takes its
telemetry with it, and the telemetry is the entire point of the first boot.

Phases, in order:

| # | Phase | Meaning |
|---|---|---|
| 1 | `resources-mapped` | `_CRS` gave eight windows in the expected order |
| 2 | `dart-adopted` | the inherited SID-0 TTBR was valid and its L1 mapped |
| 3 | **`firmware-mapping-verified`** | **the firmware carveout survived the Windows boot chain** |
| 4 | `power-domains-up` | `ps_isp_sys` + seven domains reached PS_ACTIVE |
| 5 | `coproc-reset` | the core parked in WFI |
| 6 | **`firmware-alive`** | **`gpio[7]` read back `0x8042006`** |
| 7 | `surfaces-mapped` | IPC / data / extra surfaces allocated and DART-mapped |
| 8 | `stage2-complete` | bootargs accepted |
| 9 | `channels-resolved` | all seven IPC channels found by name |
| 10 | `command-channel-live` | PMU/DSID/PMP commands round-tripped |
| 11 | `sensor-identified` | `CH_INFO_GET` reported IMX558 |
| 12 | `config-selected` | `CAMERA_CONFIG_SELECT(0)` accepted |
| 13 | `capture-configured` | the full `isp_ch_configure_capture` sequence ran |
| 14 | `streaming` | `CH_START` accepted (still no frames — no `Process` handler) |

Read it with the private KS property set
`{0D5B2F21-9E31-4F7A-9C2E-4B1F1C9A5D80}`, property `0`, on the filter — it
returns `NTASI_ISP_TELEMETRY`, which also carries `FailureStatus`, the observed
vs. expected IOVA-0 physical, the sensor version, and the reported preset count.
Every transition is additionally logged via `DbgPrintEx(DPFLTR_IHVVIDEO_ID)`.

---

## Interrupts

AIC line **569**. Unlike the entire audio subsystem (1211–1222), it is **below
the GIC carrier's 1019 limit**, so it is a legal plain GSIV needing **no CSRT
`ALI2` translation entry**.

It is published in `_CRS` and connected — but **the whole bring-up is polled**,
and a failure to connect is non-fatal and logged. An interrupt that has never
been observed to fire on this machine must not be able to block the measurement
that would tell us whether it fires. The interrupt makes the command wait finish
sooner; it is not the only way it finishes.

The ADT also lists 570/571/572 for `isp0`. Linux wires only 569 and so do we.

---

## Corrections made here that are worth knowing

**The T8110 TTBR shift was wrong and could never have worked.** An earlier
revision of `AppleIspIovaCore.c` encoded the TTBR as `(paddr >> 12) << 2` — the
T8020 convention — while `dart-isp0` is `dart,t8110`. Three independent sources
give 14:

- `apple-dart.c:145-148`: `DART_T8110_TTBR_SHIFT 14`,
  `DART_T8110_TTBR_ADDR_FIELD_SHIFT 2`, `DART_T8110_TTBR_VALID BIT(0)`;
- this repo's own `AppleDartT8110DomainCore.c`, which already shifts by 14;
- the ADT. The address field is bits [29:2] — 28 bits. With shift 14 that spans
  2⁴², exactly `dart-isp0`'s published `pa_width`. With shift 12 it spans 2⁴⁰,
  which is **below this machine's DRAM base of `0x10000000000`**. The old code
  would have *rejected every real L1 table address on this machine*.

Fixed, and pinned by a test that asserts the exact encoded word for
`0x10000000000` rather than only a round trip.

**L1 table descriptors are not leaf PTEs.** m1n1 `src/dart.c:512-514` builds a
table descriptor as `FIELD_PREP(offset_mask, tbl >> 14) | DART_PTE_VALID`,
deliberately *without* `params->pte_flags`, which the leaf at `:535-537` does
include. Those flags are the subpage start/end fields; OR-ing them into a
pointer makes the walker follow a corrupted address, and the failure looks like
random DMA rather than like a bad table. `ntasi_isp_dart_table_descriptor_encode()`
exists so the distinction cannot be lost, and a test asserts the two encodings
differ while sharing an address field.

---

## Tests

```sh
sh drivers/AppleIsp/tests/run-host-tests.sh
```

Runs five suites — `Core`, `IpcCore`, `CmdCore`, `BootCore`, `IovaCore` — each
twice: once at `-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`, once
more under clang ASan+UBSan. Then, when the pinned private capture is present,
`tools/verify-j414s-av-adt.py --section isp` re-derives the ISP topology from
the live ADT (36 checks).

**No hardware is touched.** Nothing opens `/dev/cu.usbmodem*`, no proxy
connection is made; `m1n1/proxyclient` is imported only as a decoding library
for a file already on disk. The ADT step *skips* rather than fails when the
capture is absent.

---

## What remains

1. **Take one boot.** Install the package, read the phase. That single number
   decides everything below it and costs one reboot.
2. **The frame loop**, if and only if phase 14 is reached: buffer-pool
   surfaces, `BUF_H2T` submission, `isp_bufexc_stat` decode on `BUF_T2H`, a
   `Process` handler, and `KSALLOCATOR_FRAMING_EX`. The wire formats are
   already host-tested; what is missing is the sequence and a way to check it.
3. **Interrupt-driven completion**, replacing the polled command wait — only
   worth doing once the interrupt has been *observed* to fire.

Do not attempt 2 before 1. Everything in step 2 is unverifiable guesswork until
the phase number says the coprocessor is alive and talking.
