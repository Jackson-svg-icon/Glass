# AppleMcaAudio — J414s (M2 Pro / T6020) MCA audio

ARM64 KMDF + ACX driver for `ACPI\NTAS0080`. It powers, clocks and configures the
MCA I2S/TDM complex and the six TAS2764/SN012776 speaker amplifiers, reads all of
it back, runs the two **capture** paths this machine has, and exposes the
evidence over a private read-only IOCTL surface.

Every register, address and constant is derived in
[`drivers/AppleMcaAudio/README.md`](../../drivers/AppleMcaAudio/README.md). Read section
8 of that document before touching anything in this directory.

---

## What this driver is, and is not

**It is** a complete hardware bring-up for the speaker/jack half of the audio
complex — pmgr_east power sequencing, NCO clock programming (including the
Galois-LFSR divisor encoding), MCA cluster and SERDES configuration, PASEMI I2C,
the full TAS2764 init sequence with hard safety clamps — plus two capture
streams:

| Stream | Path | What it is for |
|---|---|---|
| **I/V sense** | MCA cluster 0, RX unit **A**, ADMAC channel **1**, 12 × int16 | Feeds the voice-coil thermal supervisor. This is the thing that makes the protection in `AppleSpeakerSafetyCore` able to arm at all. |
| **Headset mic** | MCA cluster 2, RX unit **B**, ADMAC channel **11**, 1 × int32 | Published to Windows as an **ACX capture endpoint**. |

**It still produces no output.** There is no render pin anywhere in the binary,
no transmit SERDES is ever enabled, and the ring refuses to build a descriptor
for an even (MEM_TO_DEV) ADMAC channel. Installing this package cannot make a
sound through the internal speakers or the headphone jack.

Its `Class` is now `MEDIA` rather than `System`, because it publishes an audio
endpoint. The endpoint is capture only (`AcxCircuitTypeCapture`).

---

## Safety posture

The internal speakers are the one part of this machine that software can
**permanently destroy**. Both amplifier gain stages power on at maximum
(`CHNL_0` field `0x14` = +21.0 dBV, `DVC` = `0x00` = 0 dB attenuation) and the
six 3.2 Ω drivers are run close to their limits by design. Windows has no
`speakersafetyd`, so the equivalent thermal model lives **in the driver**:
`AppleSpeakerSafetyCore.{c,h}` (the two-time-constant voice-coil model and the
fail-closed supervisor) and `AppleMcaSpeakerSafety.{c,h}` (the watchdog timer,
the I2C fault/die-temp polling and the DVC programming).

| Invariant | Where enforced |
|---|---|
| `DVC` (0/`0x1a`) resting value is `0xc8` (≈ −100 dB) | `AppleMcaAmp.c`, `params.dvc` |
| `DVC` is never written below `40` (`0x28`, −20 dB) | `ntasi_tas2764_clamp_dvc()` + `ntasi_tas2764_audit_script()` |
| `CHNL_0` gain field never above `15` (+18.5 dBV) | `ntasi_tas2764_clamp_amp_gain()` + the audit |
| Clamps are the **first** writes after `SW_RST` | `ntasi_tas2764_build_init_script()` step 3, asserted by a host test |
| `PWR_CTRL` is left in `SHUTDOWN` on every path | `AppleMcaAmp.c` |
| `Thermal Threshold 1` is never disabled | the audit rejects page 1 reg `0x47` |
| **No MEM_TO_DEV ADMAC channel is ever started** | `ntasi_mca_ring_init()` returns `ERR_DIRECTION` for an even channel; `AppleMcaDmaStartCapture()` re-checks; both have host tests |
| **No transmit SERDES is ever enabled** | `AppleMcaCaptureCore` only emits RX unit offsets, and its configuration plans contain no `SERDES_STATUS` write at all |
| **No headphone output path exists** | `ntasi_cs42l84_audit_script()` refuses `DAC_CTL1.UNMUTE`, the DAC block enable, a non-zero `ASP_RX_EN` and a non-blank `BUS_DAC_SRC` |
| ADMAC cannot reach memory outside its ring | a translating SID-2 domain on the SIO DART; bypass is never used as a fallback |
| Read-back mismatch drops the SDZ supply | `AppleMcaAmpInitAll()` |
| No IOCTL can change any of the above | `AppleMcaIoctl.h` has no write verbs |

`ntasi_tas2764_audit_script()` and `ntasi_cs42l84_audit_script()` run on **every**
script before a byte reaches I2C, including the ones this driver builds itself.

`tools/driver package mca-audio` runs the host tests **before** it builds
or signs anything, so a binary whose clamps do not hold cannot be packaged.

### How the capture path arms the thermal supervisor

The supervisor is a latch. It starts closed and there is exactly one way to open
it, spelled out in `AppleMcaSpeakerSafety.h`:

1. `AppleMcaSafetyStart()` runs in `PrepareHardware` **before anything is
   powered**, so there is no window in which the amplifiers exist without it.
2. The cluster-0 receive path captures 12-channel I/V sense in 4096-frame
   periods — the same period `speakersafetyd`'s `[Globals] period = 4096` uses,
   because one DMA period must be exactly one model block or a block would
   straddle a ring wrap.
3. Every completed period is copied out of the DMA ring into a staging buffer
   and handed to `AppleMcaSafetySubmitSenseBlock()`, which runs the model for all
   six speakers and programs the resulting DVC values over I2C before returning.
4. Once `NTASI_SPKSAFE_ARM_MIN_BLOCKS` (4) blocks have been submitted,
   `AppleMcaSenseDrainLocked()` calls `AppleMcaSafetyArm()`. The core refuses if
   it disagrees about how many blocks it has seen, so this is a request rather
   than an assignment.
5. The watchdog keeps running at 50 ms. A gap longer than
   `NTASI_SPKSAFE_LEASE_MS` (250 ms) re-clamps the amplifiers from the timer,
   whatever anything else thinks it is doing.

Before this driver had a capture path, steps 2–4 were impossible and the
supervisor was permanently, deliberately inert.

### What arming does and does not prove — read this before believing it

The six amplifiers are left in `PWR_CTRL = SHUTDOWN` **with I/V sense powered
down**, because `AppleMcaAmp.c` must not change that. So the sense stream this
driver captures is expected to be *silent*: real transport, real timing, twelve
real channels, and sample values of zero.

Arming on that stream proves the **chain** — cluster-0 receive SERDES, the DMA
adapter, SIO-DART translation, ADMAC channel 1, ring accounting, block delivery,
model execution, DVC programming. It does **not** prove the sensors work, and
`IOCTL_NTASI_MCA_GET_SAFETY_POSTURE`'s `ThermalProtectionPresent` therefore means
"armed", not "safe to drive".

The supervisor already knows the difference. `NTASI_SPKSAFE_TRIP_SENSE_DEAD`
fires when the driver has asserted `output_active` and a speaker's mean current
stays below `NTASI_SPKSAFE_SENSE_FLOOR_MA` for
`NTASI_SPKSAFE_SENSE_DEAD_BLOCKS` consecutive blocks. Nothing in this driver ever
asserts `output_active`, so that check is armed and waiting rather than
satisfied. Any future change that powers the amplifiers gets it for free, and
gets it as a fail-closed trip rather than a silent fail-open.

### Do not play audio through the internal speakers to test this driver

You do not need to. Loading, enumerating, powering, clocking, initialising and
now *capturing* is the test, and all of it is observable through
`IOCTL_NTASI_MCA_GET_TELEMETRY` and `IOCTL_NTASI_MCA_GET_CAPTURE_STATE` without a
single sample leaving the SoC.

### Opening the render gate

Three independent gates must all be open, and this build cannot open the first:

1. **ACPI**: `AppleMcaReadAcpiRenderOptIn()` is hard-coded `FALSE`. Implementing
   it means evaluating `ntasp,mca-allow-render` from `_DSD`, and the shipped
   `MCA.asl` deliberately does not contain that property.
2. **Registry**: `AllowSpeakerRender` under the device key, written as `0` by the
   INF.
3. **The supervisor**: armed, untripped, and fed within the last 250 ms.

The SIO-DART item that used to be on this list is done — ADMAC now runs behind a
translating SID-2 domain. What remains before any of the three is changed:

- the sense stream must carry **real** current and voltage, which means powering
  the amplifiers' I/V sense, which means changing files this driver deliberately
  does not own;
- a decision, made by a human who has read section 8, about what maximum output
  is acceptable.

---

## DMA: why the SIO DART is programmed rather than bypassed

The audio ADMAC has `iommus = <&sio_dart 2>` (t602x-die0.dtsi:897): every address
in a descriptor is a SID-2 IOVA, not a physical address. There are two ways to
make that work.

* **Bypass.** Two register writes, no page tables, and a bus master that can
  write to every byte of the machine's RAM for as long as the driver is loaded.
* **Translate.** Install a domain that maps exactly the capture arena, so a
  descriptor built from a wrong address takes a DART fault instead of quietly
  corrupting unrelated kernel memory.

This driver translates, and **does not fall back to bypass** — if the DART cannot
be taken it simply does not capture. The project already has one subsystem whose
DARTs are in bypass and it is recorded as a standing hazard; adding a second to a
driver whose whole purpose is keeping an unprotected amplifier array safe would
be a bad trade.

`AppleMcaDma.c` refuses before writing a single DART register if: the granule is
not 16 KiB, SID 2 does not exist, `PROTECT` bit 0 locks TCR/TTBR, or some other
owner already has SID 2 with a valid TTBR and translation enabled. Every one of
those is reported through `IOCTL_NTASI_MCA_GET_CAPTURE_STATE` with the raw
before/after register values, so a single boot says which it was.

The page-table arithmetic itself is `../AppleDart/AppleDartRuntimeCore.c`,
compiled directly into this driver rather than reimplemented: a second copy of
safety-relevant page-table code is a second thing to get wrong.

**Coherency is an assumption.** The arena is `MmCached` and the DART tables live
in it, which is only correct if ADMAC is cache-coherent with the CPU — what the
device's `_CCA = One` asserts. `KeMemoryBarrier()` brackets every table publish
and every descriptor push. If a first boot shows stale sense data the fix is a
non-cached arena, not a longer poll.

## No interrupt by design

Every AIC line this subsystem owns is above the GIC carrier's 1019 limit and is
therefore illegal as a GSIV: MCA clusters **1211/1212/1213**, ADMAC **1218**,
i2c1/i2c2/i2c3 **1220/1221/1222**, sio_dart **1231**. Each would need a low GSIV
plus a CSRT `ALI2` translation entry, exactly like xHCI (37→1274) and ANS
(38→1832).

So the whole capture path is **polled** from a 10 ms WDF timer:
`REG_REPORT_RING` is drained, the descriptor ring is refilled, and completed
periods are handed on. `REG_CHAN_INTMASK` is written to **zero** for both
channels — leaving the ADMAC's interrupt enabled would assert a level line at an
AIC input nothing is connected to. The report ring and the residue register are
readable regardless of the mask, which is what makes polling work.

The jack's plug detection is polled from the same timer. It is debounced in the
codec (500 ms rise / 125 ms fall on tip sense), so polling loses nothing a human
would notice.

---

## Model decision: ACX, not PortCls

Superseding the earlier analysis in this file, which argued for a PortCls WaveRT
miniport. That argument was about *render*; for a capture-only endpoint it does
not survive contact with the toolchain.

| Option | Verdict |
|---|---|
| **ACX (audio class extension)** | **Correct and used.** Plain C over WDF object handles, `acxstub.lib` ships for ARM64 in the pinned WDK, and a capture-only circuit with one host pin, one bridge pin and a fixed channel count is close to the smallest thing ACX can express. |
| PortCls + WaveRT miniport | Usable in principle, but its miniports are COM-lite interfaces whose C form needs hand-written vtables — in C mode `THIS_` expands to `INTERFACE FAR* This`, so the compiler cannot check that a vtable's entries are in the right order. A single misordered entry is a guaranteed bugcheck at first stream open. |
| AVStream (`ks.lib`) | Wrong layer. Bypasses the Windows audio engine entirely — no endpoint, no volume, no app compatibility. |
| An APO | Not a driver. APOs attach to an existing endpoint. |

Two toolchain details that will bite anyone touching `AppleMcaAcx.c`:

* the pinned WDK has no `Include/km/ks.h`, so the SDK's `shared` copy is used and
  needs shims for `CDECL`/`BOOL`/`FLOAT`/`DWORD`/`WORD`/`RECT`/
  `BITMAPINFOHEADER` — pulling in `windef.h` drags the user-mode type system into
  a `/kernel` translation unit;
* `mmreg.h` **must** come before `ksmedia.h`, or `KSDATAFORMAT_WAVEFORMATEXTENSIBLE`
  silently does not exist and the error points at an unrelated ACX typedef.

### The capture endpoint

* **Mono.** `/arm-io/mca2/mca2b/audio-codec-input` declares one receive channel
  (mask `0x1`); the CS42L84's capture DAI is `channels_min == channels_max == 1`.
  The headset ring carries one electret. Publishing stereo would mean inventing a
  channel.
* **32-bit containers, 24 valid bits.** The MCA receive slot is 32 bits and the
  DMA adapter's `RX_MSB_PAD` is therefore 0, so the ADC's 24-bit sample arrives
  left-justified with the low byte undefined. Declaring `wValidBitsPerSample = 24`
  is what stops the audio engine treating ADC noise as signal.
* **48 000 / 44 100 / 96 000 / 88 200 Hz**, the ADT's advertised rates intersected
  with the CS42L84 PLL table at a bit-clock ratio of 64. 48 kHz is the default.
* ACX packets are **copied** out of the DMA ring rather than aliased onto it. At
  192 KB/s the copy is not worth arguing about, and it means the OS never holds a
  pointer into memory a bus master is actively writing.
* The circuit is created **only** if the CS42L84 answered and the DART domain
  installed. A capture endpoint that returns silence would be selected as the
  default microphone and would fail with no error anywhere.

---

## Not implemented, and why

| Gap | Why it is a gap, not an oversight |
|---|---|
| **Render / speaker playback** | Needs a real I/V sense signal (see "What arming does and does not prove"), a human decision about maximum output, and the ACPI opt-in. The mechanism is in place; the evidence is not. |
| **Interrupts** | See "No interrupt by design". Polling does not gate first light; interrupts are what a low-latency streaming path would want. The exact GSIV aliases needed are in the CSRT/ACPI requirements below. |
| **Headphone output on the jack** | The CS42L84's DAC side is deliberately absent from the software. `ntasi_cs42l84_audit_script()` refuses every write that would enable it. |
| **The MCA clock muxes** | `m1n1`'s `clk_set_mca_muxes()` only runs from `kboot_boot()`, i.e. never on this project's boot path. The driver takes the window as an optional ninth `_CRS` resource and fails open, reporting the cluster MCLK/syncgen read-backs so one boot settles whether it mattered. Details in docs section 3. |
| **Internal microphone array** | Not on MCA at all — it is behind the AOP coprocessor. See `drivers/AppleAopAudio/README.md`. |
| **OMTP headsets** | Headset detection assumes CTIA wiring, as Asahi's does. An OMTP headset reads as a bare headphone, which is the safe answer. |

---

## Layout

| File | Role | Host-tested |
|---|---|---|
| `AppleMcaCore.{c,h}` | MCA cluster/SERDES/switch register arithmetic | yes |
| `AppleAdmacCore.{c,h}` | ADMAC register offsets, ring and descriptor math | yes |
| `AppleNcoCore.{c,h}` | NCO rate math + the Galois-LFSR coarse divisor encoding | yes |
| `AppleTas2764Core.{c,h}` | Amplifier register model, **safety clamps**, init-script builder | yes |
| `AppleSpeakerSafetyCore.{c,h}` | Voice-coil thermal model + fail-closed supervisor | yes |
| `AppleCs42l84Core.{c,h}` | Jack codec register model, PLL/clocking, ADC path, jack detection, **output-path auditor** | yes |
| `AppleMcaDmaCore.{c,h}` | Polled cyclic ring accounting + SIO-DART SID-2 register arithmetic | yes |
| `AppleMcaCaptureCore.{c,h}` | The two capture stream descriptors and their register plans | yes |
| `AppleMcaHw.c` | MMIO, pmgr_east sequencing, both pinctrl blocks, PASEMI I2C transport | no (MMIO) |
| `AppleMcaSpeakerSafety.c` | Watchdog timer, amp polling, DVC programming, panic path | no (I2C) |
| `AppleMcaAmp.c` | Sequences the six amps; read-back verification | no (I2C) |
| `AppleMcaMca.c` | NCO + cluster bring-up **ordering** | no (MMIO) |
| `AppleMcaDma.c` | DART domain install, contiguous arena, ring start/stop/drain | no (MMIO) |
| `AppleMcaSense.c` | The I/V sense capture that arms the supervisor | no |
| `AppleMcaJack.c` | CS42L84 bring-up, headset detection, mic stream | no (I2C) |
| `AppleMcaAcx.c` | The ACX capture circuit | no |
| `AppleMcaAudio.c` | KMDF/ACX plumbing, resource mapping, telemetry IOCTLs | no |
| `AppleMcaIoctl.h` | The read-only IOCTL surface | — |

`../AppleI2c/AppleI2cCore.c` and `../AppleDart/AppleDart{,Runtime}Core.c` are
compiled directly into this driver rather than taken as runtime dependencies,
following the `AppleSmc` precedent of building `../AppleRtkit/AppleAscCore.c`.
Both are already host-tested in their own directories.

The split is deliberate: everything that is *arithmetic* lives in a `*Core.c`
with no WDK dependency and is exhaustively tested on the host; everything that is
*ordering* or *transport* lives in a driver file and is honestly marked as
unverifiable without hardware.

## Building and testing

```sh
# host tests only (includes the safety clamp tests and the live-ADT contract)
drivers/AppleMcaAudio/tests/run-host-tests.sh

# ARM64 driver
drivers/AppleMcaAudio/build-macos.sh

# host tests + build + embed-sign + stage catalog inputs
tools/driver package mca-audio
```

The catalog itself is produced by the usual QEMU/WinPE `makecat` step from
`integration/hardware/m2-pro/mca-audio/`, matching every other driver here. The
file set did not change when capture was added — still one `.sys` and one
`.inf` — so `AppleMcaAudio.cdf` is unchanged.

## ACPI

`integration/hardware/m2-pro/project-mu/MCA.asl` publishes `\_SB.MCA0` with
`_HID` `NTAS0080`. The `_CRS` order is a hard contract; the driver fails start
rather than mapping the wrong block.

| Index | Window | Required for |
|---|---|---|
| 0 | MCA clusters, `0x39b600000 + 0x10000` | bring-up |
| 1 | MCA switch, `0x39b500000 + 0x20000` | bring-up |
| 2 | ADMAC, `0x39b400000 + 0x34000` | bring-up |
| 3 | NCO, `0x28e03c000 + 0x14000` | bring-up |
| 4 | pmgr_east, `0x290280000 + 0x1000` | bring-up |
| 5 | i2c1, `0x39b044000 + 0x4000` | left amps |
| 6 | i2c3, `0x39b04c000 + 0x4000` | right amps |
| 7 | pinctrl_ap, `0x39b028000 + 0x4000` | speaker SDZ (pin 57) |
| 8 | mca-switch clock mux, `0x28e03807c + 0x18` | optional |
| **9** | **i2c2, `0x39b048000 + 0x4000`** | **CS42L84 at 0x4b** |
| **10** | **pinctrl_nub, `0x29e1f0000 + 0x4000`** | **codec reset (pin 8)** |
| **11** | **sio_dart, `0x39b008000 + 0x4000`** | **ADMAC SID-2 domain** |

Windows 9–11 are **all-or-nothing**. Because the list is matched positionally, a
partial set would shift the meaning of every later index — window 9 would be read
as i2c2 whatever it actually was, and the driver would then reset a GPIO and
program a DART through the wrong aperture. `AppleMcaMapResources()` accepts
exactly 8, 9 or 12 memory descriptors and refuses anything in between.

With 8 or 9 windows the driver still completes bring-up; it simply never captures
and therefore never arms the supervisor.

## Telemetry

`IOCTL_NTASI_MCA_GET_TELEMETRY` returns pmgr before/after values for the whole
power chain, the first domain that would not settle, ADMAC's `IMPRINT` and SRAM
sizes, per-cluster `STATUS`/`SYNCGEN_STATUS`, per-channel NCO `CTRL`, the amp
probe mask, and per-amp die temperature, latched faults and `DVC`/`CHNL_0`
read-backs.

`IOCTL_NTASI_MCA_GET_SAFETY_POSTURE` returns the compiled-in clamp bounds and
which gates are open, so a verifier can check the binary against docs section 8
without trusting the INF.

`IOCTL_NTASI_MCA_GET_CAPTURE_STATE` answers, in order: did the SSDT publish the
capture windows; was the SIO DART takeable (with the raw `PARAMS1..4`, `PROTECT`
and before/after `TCR`/`TTBR` for SID 2); did the I/V sense ring run and how many
model blocks did it submit; is the supervisor armed; did the CS42L84 answer
(device id, revision, plug status, headset type); is there an ACX circuit.

All three are read-only. There is no write verb in the IOCTL surface at all.

## Live-ADT verification

Every address, IRQ line, I2C address and ADMAC channel this driver uses is
asserted against the pinned live ADT capture of the target machine
(sha256 `93d96b4a...`), not just against Asahi's transcription of it:

```sh
tools/verify-j414s-av-adt.py --section audio
```

It runs automatically inside `tests/run-host-tests.sh` and is skipped (not
failed) when the private evidence capture is unavailable. No hardware is touched.
Three results worth knowing before reading further:

* The `/arm-io/mca-switch` **clock-mux window is `0x28e03807c + 0x18`** (`reg`
  index 2, six registers), published as optional `_CRS` window 8.
* **All six amplifiers and all twelve I/V sense channels are on cluster 0.**
  `mca0a/audio-speaker` declares 6 TX channels (mask `0x3f`) and 12 RX channels
  (mask `0xfff`) at 16 bits, and carries `internal-bclk-loopback`; `mca1a` is a
  2-in/2-out internal loopback with no speakers on it. Asahi's DT splits the amps
  across clusters 0 and 1 — that is the J314 configuration, not this machine's.
* **The sense capture is on unit A, not unit B.** ADMAC index is
  `4*cluster + 2*(unit B) + (is RX)`, so ADMAC 1 is cluster 0 / unit A / RX, i.e.
  the RXA SERDES at cluster offset `0x200`. Asahi compiles `mca.c` with
  `USE_RXB_FOR_CAPTURE` and would use RXB. The headset microphone genuinely *is*
  on unit B (ADMAC 11 → RXB at `0x400`), so both are needed and hard-coding
  either one breaks the other. `AppleMcaCore.h`'s `NTASI_MCA_CLUSTER_RX_OFF` is
  Asahi's choice and is deliberately unused by the capture core.
