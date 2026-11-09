# J813 G17 render-command translator: C port and differential E2E

The WDDM driver must turn a client's M5 `drm_asahi` render payload into the
same `G17pRenderParameters` the public Linux M5 backend (J813, GPU G17G) builds.
`drivers/AppleAgxWddm/core/agxw_g17_translate.{h,c}` is a WDK-free C11 port of
aurora-silicon/linux `e50ba38b24140fc0751b811ea093c8f843bcec76`
`drivers/gpu/drm/asahi/m5/command.rs` (render half) and the render path of
`m5/drm.rs` `M5Queue::submit` (GPL-2.0-only OR MIT; MIT option). It includes
only `<stdint.h>`, `<stddef.h>`, `<string.h>` and the project headers
`agxw_g17_render.h` / `agxw_g17_uapi.h` (the latter for static offset asserts),
allocates nothing, has no VLAs or recursion, and reads every field
byte-by-byte little-endian. `FAILURE-MODEL.md` (written before the C) lists the
29 ways the port could diverge and the check for each.

## C API

| C | Rust |
|---|---|
| `agxw_g17_parse_render_command` | `UapiRenderCommand::parse` (+ `padded_payload`) |
| `agxw_g17_parse_attachments` | `UapiAttachmentList::parse` |
| `agxw_g17_queue_usc_window_validate` | `QueueUscWindow::validate` |
| `agxw_g17_validate_m5_reference_depth` | `validate_m5_reference_depth` |
| `agxw_g17_admit_reference_render` | drm.rs `admit_reference_render` |
| `agxw_g17_translate_render_command` | `translate_render_command` = `_with_capacity(.., 32_768, false)`, with `require_range`, `full_program`, `validate_zls/_sampler/_attachments`, `g17p_bg_resource_spec` |
| `agxw_g17_translate_render` | drm.rs:263-363 for one render: parse, admission, depth admission, translate with the reference profile, the drm.rs adjustments; outputs the parameters, controls and USC sizes passed to `submit_application` |

`struct agxw_g17_translate_space` stands in for `GpuAddressSpace` (a
`covers(context, va, size, access)` callback, access Read/Write/ReadWrite) plus
the queue's `QueueUscWindow` (`usc_base`, `user_start`, `user_end`). The
reference profile (`triangle_parameters()`) is an input, as Rust's
`RenderInternalState` is. Statuses (`enum agxw_g17_translate_status`) name every
`UapiTranslateError` variant (1..27, Rust order), `RENDER_BUILD + e`, and keep
the drm.rs stage: `REFERENCE_REFUSED` and `DEPTH_REFUSED | variant` (Rust maps
both to ENOTSUPP; everything else to EINVAL). On refusal no output is written.
Worst-case stack is 1.7 KiB (`agxw_g17_translate_render`, aarch64 Windows
`-O2`) plus at most 0.2 KiB below it; every frame is gated below 4 KiB.

## G17 only: what was left out

- `validate_zls`'s `g18_subpage` branches (sub-page `stride & 0x3fff == 0`,
  the 0x80 layer unit for even strides, the waived layered-stride rule): G17
  calls it with `false`, so only that path is ported.
- `translate_render_command_with_capacity`'s capacity parameter: fixed at
  32768 as `translate_render_command` passes; other capacities are the G18
  adapter's.
- `RENDER_G18_RESOURCES` (bit 21 in m5/command.rs): the parser keeps Rust's
  truncation/tail rules and reads the 20 resource words (so parsing is
  byte-exact), and translation refuses the bit as `FlagsUnknownBits`, exactly as
  the shared Rust translator does. The G18 adapter that strips it is not ported.
- The two private probe cfgs (`g17p_aux_fb_small_probe`, `g17p_mcache_aperture_probe`)
  are off, as in ordinary builds: bits 30/31 are refused.
- Not ported: `UapiCommandParser` (headers, barriers, command counts; its five
  variants are named but never returned), compute translation, and drm.rs's own
  `GpuAddressSpace` (`user_range_contains` + VM walk), which is the callback.

C-only behaviour (Rust cannot express it): a NULL payload or attachment buffer
with a nonzero length is refused (`PAYLOAD_TRUNCATED` / `ATTACHMENT_PAYLOAD_SIZE`);
a caller-built attachment list with `count > 16` is refused as
`ATTACHMENT_COUNT` (Rust would panic slicing it); a NULL `covers` maps nothing.
`translate_render`'s caller supplies the render payload and parsed attachment
lists rather than a command buffer; drm.rs's constant `submit_application`
count `1` is not an output.

Observations from the port (Rust behaviour, kept): m5/command.rs reads
`prior_vdm/prior_cdm` at 0x100/0x108 and refuses any nonzero byte past 272,
while asahi_drm.h (and `agxw_g17_uapi.h`, 448 bytes) put
`ts_frag_end_copies` at 256, `prior_*` at 320 and ray-query state after them;
`agxw_g17_uapi_render_load` ignores that tail, so it must not be used in place
of the parser. The header's G18 flag is bit 25, m5's is bit 21.
`agxw_g17_job.c` `full_program` checks the window against `USER_START`
(0x4000) where drm.rs uses `DRIVER_BASE`; it does not matter for its window.

## Repeatable offline validation

```sh
python3 integration/agx-wddm-g17-translate/run.py   # -> build/g17-translate-e2e-NN/result.json
```

`--output DIR` overrides the receipt directory, `--linux` points at any clone
containing the commit, `--job-rev REV` reads `agxw_g17_job.c` from git instead
of the working tree, `--no-mutants` skips step 7. It prints `PASS` or `FAIL`.

1. Extracts command.rs, render_desc.rs, render.rs, submission.rs (compiled
   unchanged; command.rs is `include!`d so two accessors can reach its private
   parsers; the only shim is `kernel::uapi`'s unused ADD3 flag) and drm.rs,
   resources/graphics_job.rs, resources/graphics_usc.rs (verbatim excerpts in
   `reference.rs`, compared line by line), each SHA-256 pinned. The drm.rs
   excerpts run on a shim queue (VM, CLPC, runtime recorder, errno).
2. Builds the reference with and without overflow checks; `replay.c` with the
   translator under ASan/UBSan; the translator alone with `-pedantic -Wvla
   -Wconversion -Wsign-conversion -ffreestanding` (imports limited to
   memcpy/memmove/stack protector); clang-cl `/W4 /WX` for aarch64 and x86-64
   Windows; aarch64 Windows `-fstack-usage` (every frame < 4096).
3. Compiles `agxw_g17_job.c`'s `triangle_command`, `translate()` and every
   static function it reaches (extracted by name, stub `fail()`/`covers()`)
   into a shim, runs it, and checks its `triangle_parameters()` equals the
   verbatim Rust `triangle_parameters()`.
4. `cases.py` writes one deterministic case file (splitmix64, fixed seed) from
   the job shim's triangle: the triangle at seven payload lengths; the drm.rs
   admission set (1x/2x/4x x 17 sizes x 10 Z/S choices, each also one byte short
   per surface, plus envelope edges); payload length/flag/tail sweeps; single-field
   sweeps of three valid commands; boundaries; every pair of 41 named faults on
   two bases; in-range random commands; random bytes and bit flips.
5. Pass requires: C status and every output byte (including the logged
   sequence of `covers()` calls) equal to Rust for every case; both Rust builds
   equal; Rust's staged status consistent with the verbatim drm.rs errno;
   3780 cases with an expected status (triangle, admission set, random) get it;
   every reachable status of every op produced; at least 9000 cases.
6. The triangle through `agxw_g17_translate_render` must equal job.c
   `translate()`'s parameters, controls and USC sizes; they are kept in
   `triangle/*.bin`.
7. Mutation testing: 40 plausible porting mistakes (flag bit, tail rule,
   crossed high words, check order, `>=` for `>`, access kinds, stride units,
   tag mask, Z16 test, output side effects, ...) must each change a case.

`result.json` records the pinned hashes, excerpt checks, toolchain, commands,
frame sizes, job.c extraction, case counts by op/class/status, the SHA-256 of
every case's output, failures, unreachable variants and mutants; the case file
and engine outputs are kept gzipped with their hashes.

Last run (rustc 1.99.1, Apple clang 21.0.0, arm64 macOS): PASS, 13842 cases
(27684 engine comparisons, 5.2 MB of compared output; 5911 mutation, 2309
admission, 1722 pair, 1450 random, 1217 boundary, 1210 fuzz, 23 triangle),
0 failures, 8/8 excerpts verbatim, triangle equal to job.c `translate()`,
40/40 mutants killed.
