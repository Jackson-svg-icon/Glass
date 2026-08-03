# J414s speaker safety on Windows

Audience: whoever is deciding whether this machine may be allowed to make a
sound, and whoever maintains the code that decides it at runtime.

**Nothing in this document was obtained by touching the target Mac.** It is
source archaeology, arithmetic, and a decode of an already-captured Apple
Device Tree.

---

## 0. The short version

| Question | Answer |
|---|---|
| Is there thermal protection on Windows today? | **Yes, as of this work.** In-kernel, in `drivers/AppleMcaAudio`. |
| Is it fed real data yet? | **No.** The I/V sense capture path is not running. |
| Can the driver make a sound today? | **No**, and no configuration change can make it. `NTASI_SPKSAFE_OUTPUT_AUTHORISED` is 0 in every shipped build, which pins the resting attenuation at ≈ −100 dB regardless of what any caller asks for. |
| What is the single blocker? | The 12-channel I/V sense capture on MCA cluster 0. |
| Has any of it run on hardware? | **No.** Everything here is host-tested only. |

---

## 1. Why this is a hardware-destruction risk and not a volume preference

Both amplifier gain stages come out of reset at maximum:

| Register | Reset value | Meaning |
|---|---|---|
| `TAS2764_CHNL_0` (0/`0x03`) bits [5:1] | `0x14` | **+21.0 dBV**, the chip maximum |
| `TAS2764_DVC` (0/`0x1a`) | `0x00` | **0 dB attenuation**, i.e. loudest |

The analog gain is a *chassis* parameter: Apple picks it per machine model so
that full-scale digital input corresponds to the speaker's rated excursion.
J314/J414's value is **15** (+18.5 dBV), not the reset default of 20. A part
that has been reset and then handed audio is therefore both louder than the
chassis calibration allows *and* completely unattenuated.

That gets you excursion damage. The slower and more certain failure is thermal:
the voice coil heats, its resistance rises, and past roughly 140 °C the former
deforms and the coil rubs or opens. Nothing in the amplifier protects against
this. `Thermal Threshold 1` protects the *silicon*, which is a different object
several millimetres away from the thing that burns.

Linux's answer is `speakersafetyd`, a userspace daemon that models coil
temperature from the amplifiers' own current/voltage sense telemetry and pulls
the digital volume down as the model heats. The kernel refuses to unlock the
volume unless that daemon holds a lease it must renew every 250 ms.

**Windows has no such daemon and no such lease mechanism.** That is the gap
this work closes.

---

## 2. How Asahi's speakersafetyd actually works

Source: `github.com/AsahiLinux/speakersafetyd`, `src/types.rs`, `src/main.rs`,
`conf/apple/j314.conf`. Licence is **MIT**, `(C) 2022 The Asahi Linux
Contributors` — compatible with this tree, which is why the port could follow
the algorithm closely rather than being a behavioural reimplementation.

`conf/apple/j414.conf` is a symlink whose entire content is the nine bytes
`j314.conf`. **J414 and J314 share one configuration.**

### 2.1 The two-body thermal model

Per speaker, two lumped thermal masses in series — voice coil, then magnet
assembly, then ambient:

```
step     = 1 / sample_rate
a_coil   = step / (tau_coil   + step)
a_magnet = step / (tau_magnet + step)

per sample:
    v = sample[vs_chan] / 32768 * vs_scale          [volts]
    i = sample[is_chan] / 32768 * is_scale          [amps]
    p = v * i                                       [watts]

    t_coil_target   = t_magnet  + p * tr_coil
    t_magnet_target = t_ambient + p * tr_magnet

    t_coil   += a_coil   * (t_coil_target   - t_coil)
    t_magnet += a_magnet * (t_magnet_target - t_magnet)
```

The coil relaxes toward the *magnet*, not toward ambient. That is the whole
point of the two-body model: a tweeter coil with a 2.31 s time constant sitting
on a magnet with a 61.4 s time constant cannot be modelled as one RC.

### 2.2 The gain law

```
t_coil_hyst   = min(max(t_coil_hyst,   t_coil),   t_coil   + t_hysteresis)
t_magnet_hyst = min(max(t_magnet_hyst, t_magnet), t_magnet + t_hysteresis)

temp      = max(t_coil_hyst, t_magnet_hyst)
reduction = max(0, (temp - (t_limit - t_window)) / t_window)
gain      = min_gain * reduction        -> 0 if gain > -0.01
```

`min_gain` is fixed at init and is the reduction needed at full limit:

```
max_pwr  = (t_limit - t_ambient) / (tr_coil + tr_magnet)
peak_pwr = 10^(amp_gain_dBV/10) / z_nominal * 2
min_gain = min(0, 10*log10(max_pwr / peak_pwr))
```

For a J414 woofer that is `max_pwr = 90/62.52 = 1.4395 W`,
`peak_pwr = 10^1.85/3.2*2 = 44.25 W`, `min_gain = -14.876 dB`.

The hysteresis is one-sided: the held value tracks temperature up instantly and
follows it down only to within `t_hysteresis`. This stops the gain oscillating
around the threshold.

Speakers are grouped (`group = 0` tweeters, `group = 1` woofers) and every
speaker in a group receives the group's **worst** gain, so a stereo pair cannot
drift apart in level.

### 2.3 The J414 constants

```ini
[Globals]                      [Speaker/... woofers]      [... tweeters]
visense_pcm  = 2               tr_coil    = 28.09         34.50
t_ambient    = 50.0            tr_magnet  = 34.43         48.20
t_hysteresis = 5.0             tau_coil   = 3.05          2.31
t_window     = 20.0            tau_magnet = 192.45        61.40
channels     = 12              t_limit    = 140.0         140.0
period       = 4096            t_headroom = 10.0          10.0
link_gains   = True            z_nominal  = 3.20          3.20
uclamp_max   = 64              is_scale   = 3.75          3.75
                               vs_scale   = 14            14
```

Channel map (`is_chan`/`vs_chan`) is exactly `imon_slot/2` and `vmon_slot/2`
from the device tree — two unrelated sources agreeing, so the slot assignment
can be treated as solid:

| Speaker | group | is/vs chan |
|---|---|---|
| Left Woofer 1 | 1 | 0 / 1 |
| Right Woofer 1 | 1 | 2 / 3 |
| Left Tweeter | 0 | 4 / 5 |
| Right Tweeter | 0 | 6 / 7 |
| Left Woofer 2 | 1 | 8 / 9 |
| Right Woofer 2 | 1 | 10 / 11 |

Provenance of the numbers themselves: Asahi extracted them once from macOS's
own CoreAudio DSP description for this chassis
(`.../DSP/Strips/builtin_speaker_out_general.austrip`, AU subtype `spp3`;
Apple's own parameter names `T_sett_vc`, `tau_Tvc`, `Reb_ref`, `x_lim`,
`SafeTlim` survive in the label tables). They are per-**model**, not per-unit.

> Aside: the ADT additionally carries `/device-tree/product/audio`
> `speaker-thiele-small`, six entries `spA0..spA5` with factory-measured
> `r_mohm` (3630–3771 mΩ) **for this specific machine**. Per-unit calibration
> exists and is not currently used by anything. It is recorded here because it
> is the obvious future refinement, not because anything depends on it.

### 2.4 The failure model, and why it is the interesting part

`speakersafetyd` is written to die. Its module docstring says so: *"This code
is designed to fail safe. The kernel keeps the speakers capped at a low volume
level until this daemon initializes. If at any time we run into an
unrecoverable error or a timeout, we panic and let the kernel put the speakers
back into a safe state."*

It `panic!()`s on: coil or magnet above `t_limit + t_headroom`, negative mean
power (which means the sense data is lying), an invalid sample rate, SIGQUIT,
or any ALSA error. Every loop iteration it writes `UNLOCK_MAGIC = 0xdec1be15`
to a `Speaker Volume Unlock` control; `macaudio.c` re-clamps to ALSA max 1
(register `0xc8`, ≈ −100 dB) if that write does not recur within
`SPEAKER_LOCK_TIMEOUT = 250 ms`, or if any of the affected controls is not
locked by the same process.

Cold-start handling: a flag file at `/run/speakersafetyd/speakersafetyd.flag`
distinguishes "first start since boot, speakers are cold"
(`t_coil = t_limit - t_window - 1`) from "daemon restarted, assume the worst"
(`t_coil = t_limit`).

---

## 3. The Windows design

### 3.1 The one deliberate divergence: the model lives in the kernel

Linux splits the model (userspace) from the enforcement (kernel) and bridges
them with a lease. That split exists because ALSA's mixer controls are the
natural interface and because a distribution can ship a daemon.

Windows has neither. Reproducing the split would have meant inventing a
user-mode service, an IPC channel, a watchdog, and an installation story — and
every one of those is a new way for the protection to be **absent** on a
machine that still has amplifiers attached.

So the whole model moved into `AppleMcaAudio`, the driver that already owns the
I2C buses the amplifiers sit on. This is strictly safer than the Linux
arrangement:

- there is no IPC to fail,
- there is no user-mode scheduling dependency,
- there is no configuration in which the protection is "not installed",
- the lease becomes an internal watchdog with no trust boundary to cross.

### 3.2 Fixed point, not floating point

The model runs from a DPC at `DISPATCH_LEVEL`. A Windows kernel driver may not
use the floating-point/NEON register file there without bracketing every use in
`KeSaveExtendedProcessorState()`. Wrapping a safety loop in a call that can
fail is a worse trade than doing the arithmetic in integers.

Everything is **Q31.32 in an `int64_t`**. Products go through a portable
64×64→128 multiply so a term like `50 W × 28.09 °C/W` cannot silently overflow,
and both multiply and divide saturate rather than wrap. `log10` is implemented
by repeated squaring; no exponential is needed, because

```
min_gain = 10*log10(max_pwr / peak_pwr) = 10*log10(max_pwr * z_nominal / 2) - amp_gain_dBV
```

removes the only `pow10`.

A side benefit: the host tests are bit-exact and reproducible, and they check
the fixed-point model against a double-precision reference implementation of
speakersafetyd's algorithm compiled into the same binary.
`tests/test_j414s_av_memory_contract.py` fails the build if `float` or `double`
appears outside a comment in any of the four safety files.

### 3.3 What replaces `panic!()`

A latched trip. `ntasi_spksafe_supervisor_trip()` accumulates a reason bitmask,
clears `armed`, and sets every speaker's DVC to the chip maximum
(`0xc9`, ≈ −100.5 dB). Nothing clears it short of tearing the device down and
rebuilding it. The trip reasons:

| Reason | Fires when |
|---|---|
| `TRIP_OVER_LIMIT` | modelled coil or magnet above `t_limit + t_headroom` |
| `TRIP_BAD_SENSE` | mean electrical power meaningfully negative |
| `TRIP_SENSE_DEAD` | output active but a speaker reports no current |
| `TRIP_LEASE_EXPIRED` | no sense block within 250 ms while output is active |
| `TRIP_AMP_FAULT` | any real bit in `INT_LTCH0` (bit 3, "limiter active", excluded) |
| `TRIP_DIE_TEMP` | amplifier die temperature ≥ 100 °C |
| `TRIP_RATE_UNKNOWN` | sample rate unusable, so the model cannot run |
| `TRIP_NOT_ARMED` | output requested before the protection armed |
| `TRIP_INTERNAL` | an invariant broke, including "the DVC write failed" |

If a DVC write fails, the code cannot make the amplifier quieter, so it drops
the shared SDZ shutdown GPIO and takes the whole array down. That is the one
failure this driver will not shrug off.

### 3.4 Three additions Asahi does not have

**1. Always assume hot.** Windows cannot prove a cold boot: a Windows session
can follow a macOS session that was playing loudly seconds earlier, and there
is no trustworthy persistent record. The driver therefore always starts at
`t_coil = t_limit`, pays a few minutes of extra attenuation, and recovers as
the model cools. The cool start exists only so the tests can exercise the ramp.

**2. Sense plausibility.** If output is active, a speaker is being **driven**
(mean |V| above 0.1 V) and its mean |current| stays under 5 mA for 12
consecutive blocks (~1 s), the sense path is not reporting that speaker, its
model is running on zeros, and it has **no protection**. That trips. This
converts a silent fail-open into a loud fail-closed, and it is the runtime
mitigation for the topology question in §4.

The discriminator is *driven but silent*, not *silent*. A block with neither
voltage nor current is genuine digital silence — playing a quiet passage — and
must not trip; a protection that cuts out during silence is one nobody will
leave enabled. Both halves are pinned by tests.

> ### Armed is NOT the same as protected. Read this before trusting telemetry.
>
> Arming requires only that sense blocks are **arriving**. It does not, and
> cannot, require that the sensors work: current only flows once something is
> driven, so demanding proof of current before permitting output would be
> circular.
>
> With the amplifiers in `SHUTDOWN` and I/V sense powered down — which is the
> normal, healthy state of this machine today — the sense stream is **all
> zeros**, and the supervisor will arm on it after ~4 blocks (~350 ms). At that
> moment the thermal model is running on zeros and knows nothing about any
> voice coil.
>
> `ntasi_spksafe_sense_proven()` is the separate predicate that reports whether
> every speaker's current sense has ever measured real current. Any report
> shown to a human must surface it **separately** from "armed". Reading
> "armed = 1" as "thermal protection is live" is precisely the misreading that
> would destroy the speakers, which is why the two are different functions with
> different names rather than one flag.

**3. Independent die-temperature tripwire.** The watchdog polls `TAS2764_TEMP`
(0/`0x56`, °C = raw − 93) and `INT_LTCH0` on all six amplifiers over I2C every
50 ms and trips at 100 °C. This does not depend on the sense stream being wired
correctly at all, so it survives the failure mode the thermal model cannot see.
`raw == 0` means "the ADC has not sampled" (it is off in software shutdown) and
is correctly treated as *no information*, not as 0 °C.

### 3.5 Conservative cool-down

Asahi solves the two-pole system analytically for gaps with no audio. The
driver instead runs the same one-pole recurrence with `p = 0` and a single
large step. For a one-pole the exact decay factor is `1 - exp(-dt/tau)` and
ours is `dt/(dt+tau)`, which is **smaller for every `dt > 0`** — so the model
always believes the speaker is hotter than it is. Erring hot costs volume;
erring cool costs speakers. A host test pins this inequality against `exp()`.

---

## 4. The amplifier topology conflict — RESOLVED

This mattered because it determines where the sense stream comes from, and
getting it wrong is a **fail-open**: configure 12 sense channels on a cluster
that only carries 6, and six speakers are modelled as stone cold forever.

### The conflict as it stood

| | Apple's live ADT | Asahi's Linux DT |
|---|---|---|
| cluster 0 | `mca0a/audio-speaker`, all six amps | left 3 amps, TDM mask `0x15` |
| cluster 1 | `mca1a/audio-loopback` | right 3 amps, TDM mask `0x2a` |

### What settled it

Every `audio-data` node in the ADT carries a 36-byte `reg` blob. Four
independent instances pin the layout of its tail, because in **all four** the
population count of the u32 at `+20` equals the byte at `+28`, and the popcount
of the u32 at `+24` equals the byte at `+29`:

```
  +20 u32  TX channel mask      +28 u8  TX channel count
  +24 u32  RX channel mask      +29 u8  RX channel count
                                +30 u8  TX sample width
                                +31 u8  RX sample width
```

Applying it:

| Node | TX mask / count | RX mask / count | widths |
|---|---|---|---|
| `mca0a/audio-speaker` | `0x3f` / 6 | **`0xfff` / 12** | 24 / **16** |
| `mca1a/audio-loopback` | `0x3` / 2 | `0x3` / 2 | 16 / 16 |
| `mca2a/audio-codec-output` | `0x3` / 2 | `0x0` / 0 | 32 / 32 |
| `mca2b/audio-codec-input` | `0x0` / 0 | **`0x1` / 1** | 32 / **32** |

**Twelve receive channels arrive on cluster 0 alone.** Twelve is exactly six
amplifiers' worth of I and V, and it is the same twelve `speakersafetyd`'s
`channels = 12` expects. If the amps were split across clusters 0 and 1,
cluster 0 could only see six. Corroborating: `mca0a` carries
`internal-bclk-loopback` — the receive side takes the transmit bit clock, which
is only meaningful when RX and TX are the same physical bus — and `mca1a` does
not. `mca1a/audio-loopback` is a 2-in/2-out 48 kHz internal loopback
(`data-sources` literally contains the ASCII string `Loopback`) with no
speakers on it.

**Conclusion: all six amplifiers and all twelve I/V sense channels are on MCA
cluster 0.** Asahi's 0/1 split is the J314 configuration inherited through
`t600x-j314-j316.dtsi`; it is not what this machine's own ADT describes.

The sense sample width of 16 bits independently corroborates
`speakersafetyd`'s use of `io_i16()` and its `is_scale`/`vs_scale` magnitudes.

All of this is now machine-checked: `tools/verify-j414s-av-adt.py --section
audio`, 101 assertions, no hardware touched.

**Residual risk and its mitigation.** The decode is inference from a
self-consistent pattern across four instances, not a datasheet. It is possible
— unlikely, but possible — that it is wrong. That is precisely why §3.4's
sense-plausibility check exists: the driver does not merely trust this
conclusion, it makes the sense stream *prove* itself at runtime before output
is ever permitted, and trips if any speaker goes quiet while being driven.

### A second new fact, for the capture work

`mca2b/audio-codec-input` is **0 TX / 1 RX**: the headset microphone on the
3.5 mm jack is **MONO**. Any capture endpoint that publishes it as stereo is
wrong.

---

## 5. What exists in code today

| File | What it is | Tested |
|---|---|---|
| `drivers/AppleMcaAudio/AppleSpeakerSafetyCore.h` | model + supervisor contract | — |
| `drivers/AppleMcaAudio/AppleSpeakerSafetyCore.c` | fixed-point model, J414 constants, supervisor | 20 host test groups |
| `drivers/AppleMcaAudio/AppleMcaSpeakerSafety.h` | driver-side contract | — |
| `drivers/AppleMcaAudio/AppleMcaSpeakerSafety.c` | watchdog timer, I2C polling, DVC programming, panic | cross-compiles |
| `drivers/AppleMcaAudio/tests/AppleSpeakerSafetyCoreTests.c` | incl. a double-precision reference model | passes |
| `tests/test_j414s_av_memory_contract.py` | static fail-closed checks | 12 tests, pass |

The host tests check the fixed-point model against a `double` reimplementation
of `types.rs` over 200 blocks (17 s of modelled audio) and require agreement
within 0.05 °C; they assert the supervisor starts closed, refuses to arm
without sense data, trips on lease expiry one millisecond past 250 ms, trips on
dead sense, trips on amp faults but not on "limiter active", and that no gain
value can produce a DVC the TAS2764 clamp would reject.

The driver cross-builds for ARM64 with the safety module linked in.

### The pre-existing clamps this sits on top of

`AppleTas2764Core` already enforced, and still enforces:

1. resting `DVC` = `0xc8` (≈ −100 dB),
2. `DVC` never below `40` (`0x28`, −20 dB) under any circumstances,
3. `CHNL_0` gain field never above `15` (+18.5 dBV),
4. clamps emitted **first**, before any TDM/BOP/quirk write, so a transfer that
   fails part-way through init cannot leave a part at reset gain,
5. `Thermal Threshold 1` never disabled,
6. every script audited before a byte reaches I2C.

The thermal supervisor only ever makes the amplifiers *quieter* than these.

---

## 6. What is still missing

**1. The I/V sense capture path is not running.** This is the whole blocker.
`AppleMcaSafetySubmitSenseBlock()` exists and is waiting; nothing calls it.
Until MCA cluster 0's receive side and ADMAC channel 1 are brought up and
delivering 4096-frame blocks of 12-channel int16, the supervisor cannot arm,
and because it cannot arm, no output is possible. **The protection is
fail-closed, so "not finished" and "safe" are the same state here.**

**2. Nothing has run on hardware.** Every claim above is host-tested or
derived. The model's constants, the register map and the ADT decode are as good
as evidence gets without a boot; the *behaviour* is unproven.

**3. No per-unit calibration.** The ADT's `speaker-thiele-small` per-unit
resistances are unused. The model uses per-model constants, like Asahi.

**4. No excursion model.** `speakersafetyd` models temperature only. Apple's
own `spp3` Audio Unit also carries displacement parameters (`x_lim`), and
neither Asahi nor this port implements excursion limiting. Mechanical
protection is provided only indirectly, by the high-pass corners (800 Hz on
tweeters, 2 Hz on woofers) and by the gain ceiling.

**5. The interrupt path is not wired.** All the audio AIC lines are above 1019
and illegal as GSIVs under the GIC carrier; they need CSRT `ALI2` translation,
which is another agent's work. Everything is designed to run by polling so this
does not gate anything, but it means the amplifier fault line is currently
sampled every 50 ms rather than delivered.

---

## 7. What would have to be true before any sound is played

All of the following, and this list is the answer to "can we test the
speakers?" — the answer today is **no**.

1. **The I/V sense capture runs**, delivering 12-channel int16 blocks from MCA
   cluster 0 RX, and the supervisor arms on real data.
2. **The sense stream is proven correct**, not merely present:
   `ntasi_spksafe_sense_proven()` returns true — i.e. all six current sensors
   have measured real current — **and** somebody has looked at the numbers and
   confirmed the channel map. An armed supervisor is *not* evidence of this;
   see the boxed warning in §3.4. §3.4's plausibility check is a floor, not a
   proof.

   Note the bootstrap: proving the sensors requires driving the speakers, and
   driving them is what the protection is for. The only honest way out is that
   the **first** output must be at a level that would be survivable with no
   thermal model at all — the −20 dB floor, briefly — with somebody watching
   the telemetry. That first step is a hardware decision, not a code change,
   and it is item 7's to authorise.
3. **The model has been observed on hardware to track a known stimulus**, at a
   level far below anything audible, with the telemetry read back through
   `IOCTL_NTASI_MCA_GET_TELEMETRY`. A driven-but-inaudible signal is enough to
   validate the sense path and the model; it does not require playing music.
4. **The watchdog has been observed to trip on hardware** — deliberately starve
   the sense path and confirm the amplifiers go to `0xc9` and SDZ drops.
5. **A human who has read this document and section 8 of
   `drivers/AppleMcaAudio/README.md` decides what maximum output is acceptable**,
   and sets the ACPI `_DSD` and registry opt-ins accordingly. Both currently
   default closed and the ACPI half is not implemented at all.
6. **`NTASI_SPKSAFE_OUTPUT_AUTHORISED` is changed from 0 to 1**, in
   `AppleSpeakerSafetyCore.h`, deliberately and in its own reviewable change.
   Until then the resting attenuation is pinned at the locked value and items
   1–5 cannot produce an audible result no matter how they are configured.
7. **The user explicitly authorises a listening test.** They have not.

Note the ordering: items 1–4 are engineering, and none of them require the
speakers to produce an audible sound. The first genuinely audible event is
gated behind items 6 and 7, and nothing in this tree should move it.

### Explicitly not proposed

A test plan that plays audio. Do not write one. The bring-up is observable end
to end through telemetry, and "make a noise and see if it survives" is not a
test, it is the failure mode.

---

## 8. Licensing note

`speakersafetyd` is MIT-licensed, so its algorithm and its per-machine
constants could be ported directly with attribution, which is what
`AppleSpeakerSafetyCore.{c,h}` does in its header. This is **unlike** the Linux
kernel drivers this project reads (`tas2764.c`, `mca.c`, `macaudio.c`,
`aop.rs`, the ISP driver), which are GPL-2.0 and from which only register
layouts, field positions and documented behaviour may be taken — see
`LICENSES.md`.
