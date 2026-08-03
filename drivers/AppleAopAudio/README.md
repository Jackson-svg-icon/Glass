# AppleAopAudio — J414s internal microphone array (AOP)

A KMDF + ACX **capture-only** driver for the internal PDM microphone array on a
MacBook Pro 14" M2 Pro (J414s / T6020), plus the four host-tested protocol cores
it is built on.

**Status: it builds, it links, it has never run.** `build-macos.sh` produces an
ARM64 `AppleAopAudio.sys` and `tests/run-host-tests.sh` passes every core suite
under `-Werror` and under clang ASan/UBSan. No line of the hardware path has
executed on the machine. Everything below separates what is **VERIFIED** from
what is **ASSUMED**, and the whole driver is written to fail closed and to
publish, through a telemetry IOCTL, the register values that let the *next* boot
decide what actually happened.

**It cannot make a sound.** The ACX circuit is `AcxCircuitTypeCapture`, there is
no render pin, `EvtAcxStreamSetRenderPacket` is deliberately NULL, and there is
no TAS2764 or MCA code anywhere in the binary.

---

## Why the microphone is a separate project from the speakers

The single most common wrong assumption about this machine's audio is that the
microphone is another I2S port on the MCA complex. It is not.

`arch/arm64/boot/dts/apple/t600x-j314-j316.dtsi` (which J414s inherits) declares
exactly **two** dai-links under the `sound` node: `"Speakers"` and
`"Headphone Jack"`. There is no mic DAI, no mic codec on any host I2C bus, and
no MCA cluster carrying microphone audio. The internal array is PDM, decimated
by **AOP (Always-On Processor)** firmware, and delivered over the AOP's *own*
ADMAC instance through the AOP's *own* IOMMU. Reaching it is a second complete
coprocessor bring-up that shares no hardware and no code with `AppleMcaAudio`.

## Hardware inventory (VERIFIED against the pinned live ADT, sha256 `93d96b4a…`)

| Block | Address | Size | AIC line | Notes |
|---|---|---|---|---|
| `aop` ASC | `0x2a6400000` | `0x6c000` | 613–616 (mailbox) | `iop,ascwrap-v4`; `CPU_CONTROL` at `+0x44`, mailbox at `+0x8000` |
| `aop` SRAM | `0x2a6c00000` | `0x250000` | — | firmware pre-placed; bootargs pointer at `+0x22c`, length at `+0x230` |
| `aop_dart` | `0x2a6808000` | `0x4000` | 628 | `apple,t8110-dart`, `page-size 16384`; stream 0 = AOP, stream 10 = AOP ADMAC |
| `aop_admac` | `0x2a6980000` | `0x34000` | 631 | **IRQ output index 2**; 16 channels, audio is channel **1** (odd ⇒ RX) |

The `aop` node has **no** `power-domains`. There is no `ps_aop` in
`t602x-pmgr.dtsi`, so there is no power gate to raise first — unlike MCA, which
needs a `pmgr_east` page.

Stream format (`aop_pcm_open`): **48 kHz only, exactly 3 channels, 32-bit IEEE
float little-endian, interleaved**, period 256 bytes to `0x4000`, `fifo_size`
16. There is no rate conversion in the coprocessor, so the ACX format list has
exactly one entry and the stream-create callback refuses anything else rather
than substituting.

---

## The two open questions

### 1. Is the AOP already running when Windows starts?

**Answer: not decidable offline, but bounded — and both cases are implemented.**

What was established by reading `drivers/soc/apple/aop.rs` and
`drivers/soc/apple/rtkit.c` at Asahi `030248d39b4`:

* **VERIFIED — Linux does not detect a running core.** `probe()` is
  unconditional: map `reg[0]` and `reg[1]`, patch four bootargs keys, call
  `apple_rtkit_init`, then `let _ = data.start_cpu(asc_mmio)`. `start_cpu` is a
  blind read-modify-write of `ASC + 0x44 |= 1 << 4`; it never tests the bit and
  the driver even discards the result. There is no reset, no CPU-status read, no
  "if running" branch.
* **VERIFIED — no firmware is ever loaded.** Grepping `aop.rs` for
  `request_firmware`, `segment`, `carveout`, `memory-region` yields nothing but
  the string `"AOP firmware crashed"`. Linux learns where the bootargs *are* by
  reading a pointer at `SRAM + 0x22c` that something else already wrote. That is
  structural evidence the image is placed and parsed before the OS arrives.
* **VERIFIED — `rtkit.c` has no register-based liveness test at all.** Grepping
  it for `readl|writel|ioread|iowrite|__iomem|ioremap` returns zero hits.
  `apple_rtkit_is_running()` is pure cached software state (`iop_power_state`
  and `ap_power_state`, both hard-initialised to `PWR_STATE_OFF`), so it is
  always false at probe time regardless of what the hardware is doing.
* **VERIFIED — `pre-loaded = 1` is not evidence of a running core.** It is on
  the AOP nub, and it is equally on `ans`, `smc`, `sio`, `dcp0`, `isp0`, `mtp`,
  `pmp` and the `acio` nubs, several of which this project demonstrably has to
  start itself. It says "the image is staged", not "the core runs".
* **ASSUMED (and the most likely reading):** the AOP is already running. Nothing
  in the boot chain would place a firmware image, populate its bootargs blob and
  leave the core halted, and the block has no power gate to hold it in.

**The one-shot measurement that settles it.** All reads, no writes, in this
order, exactly what `AppleAopProbeBoot` performs and publishes:

| # | Read | J414s absolute | Meaning |
|---|---|---|---|
| r1 | `ASC + 0x44` | `0x2a6400044` | `r1 & 0x10 != 0` ⇒ core released ⇒ **ATTACH**; `== 0` ⇒ held in reset ⇒ **COLD_BOOT** |
| r2 | `MBOX + 0x114` | `0x2a6408114` | I2A control; `EMPTY` (bit 17) clear ⇒ the IOP queued messages nobody read ⇒ drain before HELLO |
| r3 | `MBOX + 0x110` | `0x2a6408110` | A2I control |
| r4 | `SRAM + 0x22c` | `0x2a6c0022c` | bootargs offset; must be in `(0, 0x250000)` |
| r5 | `SRAM + 0x230` | `0x2a6c00230` | bootargs length; must be in `(0, 0x250000 - r4]` |

If r4/r5 are `0` or `0xffffffff` the SRAM mapping is wrong and **nothing** is
written: `ntasi_aop_boot_plan()` returns `REFUSE`.

**Both paths are implemented and both are untested.**

* `ATTACH` writes nothing at all — no bootargs patch, no `CPU_CONTROL`. It is
  the *safer* path.
* `COLD_BOOT` patches the four T6020 keys and sets `CPU_RUN`. It is the *better
  attested* path, because it is byte-for-byte what Linux does on this SoC.
* Either way the driver then sends RTKit `SET_IOP_PWR_STATE = INIT (0x220)`.
  That single message is what makes ATTACH work: a live core is already past
  HELLO and will not send one spontaneously, and `INIT` is what makes it re-run
  the whole HELLO/EPMAP sequence. It is also harmless on a core just released
  from reset, which is why both paths converge on it.

`BootPolicy` in the service's registry key pins the behaviour without a rebuild:
`0` AUTO (shipped), `1` FORCE_ATTACH, `2` FORCE_COLD, `3` PROBE_ONLY. **Set it
to 3 for the first boot**: PrepareHardware takes the five measurements, writes
nothing, and returns success so the telemetry IOCTL can be read.

One divergence from upstream worth naming. On T6020 the `EC0p` bootarg value is
`0x010000000000`, a 48-bit quantity. `aop.rs:796` truncates a too-wide value to
the declared field width (`&(*v as u64).to_le_bytes()[..size]`), so a 4-byte
slot would silently write `0`. This driver treats that as an error and refuses
to boot rather than writing a half value.

### 2. The ADT carries 100 PDM coefficients; Asahi hardcodes 120

**RESOLVED. There is no conflict, and the driver does not paper over it.**

The wire field is a **fixed 120-slot array of `u32`** — 480 bytes — at offset
`0x32` of `PDMConfig` and offset `0x10` of `DecimatorConfig`. The ADT's
`dc-2400000` table is 400 bytes, and:

* the 480-byte literal in `aop_audio.rs` is **non-zero only in its first 100
  `u32` slots**; entries 100–119 are 80 bytes of trailing zero. Decoding the
  literal shows the last non-zero index is exactly 99.
* those first 400 bytes are the ADT table byte-for-byte.
* the elements are **`i32` fixed point, not `f32`**. Decoded they run
  `904, 2178, 4689, 8970, 15822, 26263, …` and go negative; as `f32` they would
  be denormals.
* the real tap count is a function of `filterLengths`, not of `coeff_bulk`. The
  three low bytes of `0x00542C47` are 71, 44, 84 — three symmetric FIR stages
  storing only their half-tables:

  ```
  taps = Σ over i∈{0,1,2} of (((filterLengths >> 8i) & 0xff) + 1) / 2
  ```

  which reproduces both J414s tables exactly:

  ```
  dc-2400000  0x00542c47 -> (71,44,84) -> 36+22+42 = 100 u32 = 400 bytes
  dc-800000   0x00542c11 -> (17,44,84) ->  9+22+42 =  73 u32 = 292 bytes
  ```

  The decoded coefficient data independently confirms the split: the ramp
  restarts at index 36 and again at index 58.

So `coeff_bulk = 120` is the array capacity the host is transferring, not the
tap count. The driver takes the tap count and the table from platform data,
recomputes the count from `filterLengths`, and **fails closed on mismatch**
(`ntasi_aop_pdm_params_validate` plus an explicit equality check in
`AppleAopReadPdmParams`). It never configures the front end from a table it
could not corroborate.

`IOCTL_NTASI_AOP_GET_PDM_PARAMS` reports both numbers — the count supplied and
the count `filterLengths` implies — plus whether the table came from ACPI or
from the compiled-in fallback.

---

## What is in this directory

### Host-tested cores (no MMIO, no WDK, no allocation)

| File | What it models |
|---|---|
| `AppleAopAudioCore.{c,h}` | EPIC header (`0x28` bytes, explicit offsets), `AudioAttachDevice` (`0xc3000002`), the 52-byte `AudioSetDeviceProp<T>` prologue (`0xc3000005`), `PDMConfig` (632 B), `DecimatorConfig` (496 B), `PowerSetting` (48 B), `LpaiChannelConfig`, the FourCC codec, the `APDM` ACPI blob codec, the power-state walk |
| `AppleAopAfkCore.{c,h}` | AOP-flavour AFK: derived ring stride, the *two different* size decodings (`aop.rs:254` vs `:312`), both queue magics `" POI"`/`" POA"`, the RX rewind rule, the TX placement rule, the endpoint state machine, the 8-slot in-flight call table |
| `AppleAopBootCore.{c,h}` | The bootargs blob walk/patch, the T6020 patch set, and `ntasi_aop_boot_plan()` — the ATTACH/COLD/REFUSE decision from the five measurements |
| `AppleAopCaptureCore.{c,h}` | Format check, ring plan, ADMAC `BUS_WIDTH`/`FIFOCTL`, cyclic descriptor addressing, ring position from residue, and integer-only float32 → S32/S16 conversion |

The sample converters use **no floating point at all**: they operate on the
IEEE-754 bit patterns with integer arithmetic, because a kernel-mode driver may
not touch the FPU without `KeSaveExtendedProcessorState()` and doing that per
buffer on a real-time audio path would be both slow and easy to get wrong.

The capture core compiles against `../AppleMcaAudio/AppleAdmacCore.c` as a
second translation unit rather than duplicating the ADMAC register model, which
is instance-agnostic. That is the established pattern here — `AppleMcaAudio`
itself compiles `../AppleI2c/AppleI2cCore.c` the same way.

### The driver

| File | What it does |
|---|---|
| `AppleAopAudio.{c,h}` | KMDF plumbing: resource mapping, boot policy, PnP, the telemetry IOCTL surface, `DriverEntry` + `AcxDriverInitialize` |
| `AppleAopHw.c` | The part that cannot be host-tested: MMIO, the boot decision, the RTKit handshake, AFK endpoint bring-up, EPIC calls, aop_dart inspection, the polled ADMAC ring |
| `AppleAopAcx.c` | One capture circuit, one host pin, one bridge pin, one format |
| `AppleAopIoctl.h` | The telemetry ABI: every measurement above, plus the DART and ADMAC state |
| `AppleAopAudio.inx` | `Class = MEDIA`, `ACPI\NTAS0081`, KMDF 1.33 |
| `build-macos.sh` | clang-cl + lld-link against the pinned WDK, ACX 1.1 headers and `acxstub.lib` |

`AppleAopHw.c` deliberately does **not** reuse
`../AppleRtkit/AppleRtkitRuntimeCore.c`, for one concrete reason: that module
discards every EPMAP bit for an endpoint at or above `0x20`, and the AOP
publishes its entire AFK block there. The transport (`AppleAscCore.c`) and the
management-message codec (`AppleRtkitCore.c`) *are* reused, unchanged.

---

## Design decisions worth arguing with

### ACX, not PortCls

`../AppleMcaAudio/README.md` argued for PortCls WaveRT, and for the speaker path
that argument still stands. It does not transfer here. PortCls's miniports are
COM-lite interfaces whose C form needs hand-written vtables (`THIS_` expands to
`INTERFACE FAR* This`), and that README documents the exact vtable orders it had
to read out of `portcls.h` to get right. ACX is plain C: every entry point is a
function taking WDF object handles, the pinned WDK ships `acxstub.lib` for
ARM64, and a capture-only circuit with a single fixed format is close to the
smallest thing ACX can express. This is the first ACX driver in this repo.

One build wrinkle, recorded so it is not rediscovered: the pinned WDK ships no
`Include/km/ks.h`, so the SDK's `Include/shared` copy gets used and it leans on
a handful of Win32 spellings the kernel headers never define (`CDECL`, `BOOL`,
`FLOAT`, `DWORD`, `WORD`, `NEAR`/`FAR`, `RECT`, `BITMAPINFOHEADER`, …). They are
supplied at the top of `AppleAopAcx.c` with their documented layouts rather than
by pulling in `windef.h`. None of them is ever instantiated. Also: `mmreg.h`
must be included *before* `ksmedia.h`, because
`KSDATAFORMAT_WAVEFORMATEXTENSIBLE` is guarded behind
`#if defined(_INC_MMSYSTEM) || defined(_INC_MMREG)`, and without it the struct
silently does not exist and the compiler points at an unrelated ACX typedef.

### No interrupt, on purpose

The AOP's AIC lines are 613–616, 628 and 631. **All are below 1019**, so unlike
the MCA/ADMAC lines (1211–1218) they are legal GSIVs under the GIC carrier and
would need **no CSRT `ALI2` alias**. They are still not published, because the
GIC carrier's declared SPI count is not something this driver can verify and a
`_CRS` the interrupt arbiter cannot satisfy stops the device from starting at
all. Instead:

* the RTKit/AFK handshake is pumped by bounded polling of the ASC mailbox
  (1 µs stalls, hard poll-count ceilings, never an unbounded loop);
* the capture ring is advanced by a 2 ms WDF timer that reads the ADMAC residue
  using the double-read protocol `apple-admac` documents;
* the channel's interrupt mask is written as **zero** at IRQ output index 2 —
  deliberately, since an unmasked level line with no ISR connected would assert
  forever with nobody to acknowledge it.

The cost is latency, reported honestly through `EvtAcxStreamGetHwLatency` as the
tick period. See "What another agent must provide" for what an interrupt needs.

### aop_dart is inspected, never programmed

The driver reads `PARAMS1/2/3/4` and the per-stream `TCR`/`TTBR` for streams 0
and 10, and decides:

* `TCR & 1` (`TRANSLATE_ENABLE`) set on either stream ⇒
  `NtasiAopDataPathBlockedTranslate`. The capture path never arms.
* `TCR & 2` (`BYPASS_DART`) set on both and translate clear ⇒
  `NtasiAopDataPathBypass`. DVA == PA, and the ring is usable.
* neither ⇒ `NtasiAopDataPathBlockedStreamOff`.
* `log2` page size != 14, or fewer than 11 streams ⇒
  `NtasiAopDataPathBlockedParams`.

(T8110 TCR bit assignments from m1n1 `src/dart.c`, MIT: `BIT(0)`
`TRANSLATE_ENABLE`, `BIT(1)` `BYPASS_DART`, `BIT(2)` `BYPASS_DAPF`.)

Installing a translation into a DART whose domain was inherited from the boot
chain is exactly the class of operation this project has repeatedly found to be
silent when wrong, and `AppleDart`'s client server is scoped to the wireless
SID-1 handoff and has nothing to say about this DART. So bypass is usable and
anything else is refused **with a named reason** that one boot can confirm. This
is the single largest known gap: if the DART turns out to be translating, a real
page-table path is required and none exists here.

### The circuit is only published if the hardware answered

If the coprocessor does not come up, or the DART is not in bypass, the device
still starts and still serves telemetry, but **no ACX circuit is created**. A
capture endpoint that returns silence would be selected as the default
microphone and would fail with no error anywhere; refusing to publish is louder.

---

## VERIFIED / ASSUMED

**VERIFIED** (live ADT, Linux DT, m1n1, or the Asahi sources, all cited above)

- every address, size and AIC line in the inventory table;
- `aop_mbox` == ASC + `0x8000`;
- ADMAC channel 1, IRQ output index 2, DART streams 0 and 10, page size 16384;
- the EPIC device FourCCs `pdm0`/`hpai`/`lpai` (the ADT node *names* are
  `audio-pdm2`/`audio-hp`/`audio-lp-mic-in` — do not "correct" them);
- the stream format and its period bounds;
- every wire-format size, cross-checked against the Rust `static_assert!`s:
  `PDMConfig` 632, `DecimatorConfig` 496, `SetDeviceProp` prologue 52,
  `PowerSetting` 48, `AttachDevice` buffer `0x30` with `len` `0x2c`, EPIC header
  `0x28`;
- the PDM coefficient resolution in question 2 above;
- the AOP has no power domain;
- Linux performs no liveness detection.

**ASSUMED** (reasonable, unconfirmed, and each one is a place this can fail)

- the AOP is already running under m1n1 + Mu (question 1);
- `aop_dart` is left in bypass by the boot chain, as the USB DARTs are. If it is
  not, the capture path does not arm;
- `MmAllocateContiguousMemorySpecifyCache` with a 42-bit ceiling returns a
  16 KiB-aligned block for the ring. The driver checks and refuses if not;
- answering the RTKit log endpoints' buffer requests with a zero payload is
  accepted (this is what m1n1 does when it does not want the log). If the AOP
  insists on a real region, the boot stalls at the IOP power ACK;
- the three-microphone channel mask maps sensibly to
  `FRONT_LEFT|FRONT_RIGHT|FRONT_CENTER`. The ADT says `enabledChannels = 7`, a
  3-bit mask, with FourCCs `imi1`/`imi2`/`imi3` and no geometry;
- ACX 1.1 is present on the target Windows 11 ARM64 build;
- one ACX packet == one ADMAC period. `EvtAcxStreamAllocateRtPackets` maps them
  directly and refuses a geometry the plan rejects.

**UNTESTED ON HARDWARE: all of it.** Nothing in `AppleAopHw.c` or
`AppleAopAcx.c` has executed.

---

## What another agent must provide

1. **ACPI.** Add `integration/hardware/m2-pro/aop-audio/AOPA.asl` to the SSDT
   set Mu loads (`AcpiPlatformDxe/AcpiPlatform.c`). It is a self-contained
   `DefinitionBlock` and compiles clean under `iasl` (0 errors, 0 warnings). It
   publishes `ACPI\NTAS0081` with **four** memory windows in a fixed order —
   ASC, SRAM, DART, ADMAC — which the driver validates and refuses to start
   without.
2. **CSRT / GSIV: nothing is needed.** All six AOP lines (613, 614, 615, 616,
   628, 631) are below 1019 and are therefore legal plain GSIVs under the GIC
   carrier. **No `ALI2` alias entries are required** — unlike the xHCI and ANS
   lines (1274/1832/1292 → 37/38/39) and unlike MCA (1211–1218). If and when the
   interrupt path is wanted, the request is:
   - publish `Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 631 }`
     as the **last** `_CRS` entry of `AOPA` (ADMAC completion), and optionally
     `{ 613 }` for the mailbox;
   - confirm the GIC carrier declares at least 632 SPIs, because a `_CRS` the
     arbiter cannot satisfy stops the device from starting;
   - no HAL extension change, no CSRT change.
3. **A `dart-aop` decision.** If the boot chain leaves `aop_dart` translating
   rather than bypassing, this driver refuses the data path by design. Somebody
   owns either putting streams 0 and 10 into bypass, or building a real T8110
   page-table client for this DART.

---

## Building and testing

```sh
# host tests: four core suites, each also under clang ASan/UBSan,
# plus the live-ADT topology contract (skipped when the capture is absent)
sh drivers/AppleAopAudio/tests/run-host-tests.sh

# cross-build the .sys on macOS
zsh drivers/AppleAopAudio/build-macos.sh

# tests + build + Authenticode + WinPE catalog stage
tools/driver package aop-audio
```

The ADT contract is asserted by `tools/verify-j414s-av-adt.py --section mic`
(51 checks) against the pinned capture; it runs inside the host-test script and
**skips** rather than fails when the private evidence capture is not present.

## The interim microphone that *is* reachable without any of this

MCA cluster 2 plus the CS42L84 codec (i2c2 `0x39b048000`, 7-bit `0x4b`) carries
the **headset microphone** on the 3.5 mm jack. That is pure MMIO + I2C, the same
difficulty class as the speakers, and it needs no AOP, no DART and no RTKit. It
will not give you the internal array, but it is the cheapest route to a second
real Windows capture endpoint. See `../AppleMcaAudio/README.md`.

## Licensing

The wire formats, register offsets, magic constants and struct offsets here are
facts taken from `drivers/soc/apple/aop.rs` and `sound/soc/apple/aop_audio.rs`
at Asahi linux-asahi `030248d39b401c94695c9f7df2fed630d35120cd`, cross-checked
against the MIT-licensed m1n1 proxyclient modules. Those files are GPL-2.0
Rust; **no Rust source was copied**. This is a clean C reimplementation with
provenance in every header. See `LICENSES.md`.

The compiled-in 480-byte coefficient table is Asahi reverse-engineering work
checked in as data, not a redistributable Apple firmware blob, and it is kept as
a fallback of last resort — the intended source is the machine's own ADT, passed
through as the ACPI `APDM` buffer. That path is specified in
`AppleAopAudioCore.h` and reserved in `AOPA.asl` but is **not yet emitted**:
filling it in means transcribing `dc-2400000`'s `coefficients` out of the pinned
private capture, which needs a generator this directory does not have.

## Further reading

`drivers/AppleMcaAudio/README.md` §11 has the full write-up, including the
`get_reg()` address trap on the `aop` node (the raw `reg` value `0x2a6c00000` is
correct and `get_reg(2)`'s `0x4a6c00000` is not — the inverse of this project's
usual rule).
