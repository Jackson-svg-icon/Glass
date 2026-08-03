# Apple DAPF (DART Aperture Filter) Driver

This ARM64 KMDF driver targets `ACPI\NTAS0061`, the Apple DAPF (DART
Aperture Filter) security/config block. It follows the shape established by
`AppleSpi3Diag`/`AppleSpiHid`: a portable, host-tested core module
(`AppleDapfCore.c/.h`) plus a thin KMDF integration layer
(`AppleDapf.c/.h`).

## What `dapf.c` does

DAPF is a small per-DART security/filter config block present on
T8020/T6000/T8110-class SoCs. m1n1's `dapf_init()`
(`repos/m1n1/src/dapf.c:87-127`) programs one DAPF instance:

1. Resolves the DART/DAPF ADT node by path (`adt_path_offset_trace`,
   dapf.c:91).
2. Optionally powers the node on via PMGR if it has a non-zero
   `clock-gates` property (dapf.c:97-101), then powers it back off
   afterwards (dapf.c:120-121). **This is out of scope for this seam** --
   power-domain sequencing belongs to this repo's `ApplePmgr` driver.
3. Reads the associated DART node's `index`-th `reg` cell as this DAPF
   instance's MMIO base (dapf.c:104). `index` is 1 or 5 depending on which
   instance, per the known-instance table (dapf.c:129-137, below).
4. Dispatches on the DART node's ADT `compatible` string (dapf.c:109-118) to
   one of two config-record layouts and programs each record into MMIO
   registers at a fixed 0x40-byte stride per record.

`dapf_init_all()` (dapf.c:139-157) drives this for every ADT-present path in
a fixed table of known DAPF instances:

```c
struct entry dapf_entries[] = {                                  // dapf.c:134-137
    {"/arm-io/dart-aop", 1}, {"/arm-io/dart-mtp", 1},  {"/arm-io/dart-pmp", 1},
    {"/arm-io/dart-isp", 5}, {"/arm-io/dart-isp0", 5}, {NULL, -1},
};
```

## Two config-record layouts, three generations

Despite `struct dapf_t8020_config`'s name, dapf.c:109-112 dispatches **both**
`"dart,t8020"` **and** `"dart,t6000"` DART instances to `dapf_init_t8020()`
-- same 24-byte record layout, same 4-register program. Only `"dart,t8110"`
gets the separate 52-byte layout and its 5-register program (adds `R20`).
Anything else is an unrecognized type and m1n1 fails with an error
(dapf.c:115-117) rather than guessing.

| Layout | Compatible strings | Record size | Registers written per record |
|---|---|---|---|
| T8020-shaped | `dart,t8020`, `dart,t6000` | 24 bytes (dapf.c:12-20) | R0 (+0x00), R4 (+0x04), START (+0x08, 64-bit), END (+0x10, 64-bit) |
| T8110-shaped | `dart,t8110` | 52 bytes (dapf.c:45-56) | same four, plus R20 (+0x20) |

Both layouts advance the register base by `0x40` after each record
(dapf.c:40,82). The R0 register packs two nibble fields:
`(r0_hi << 4) | r0_lo` (dapf.c:39,80).

## Provenance

**`AppleDapfCore.c` / `.h`** is ported from the MIT-licensed m1n1 driver
`repos/m1n1/src/dapf.c` (+ `dapf.h`). It models, with every constant cited to
its source line:

- `struct ntasi_dapf_t8020_config` / `struct ntasi_dapf_t8110_config` --
  byte-exact ADT-property record layouts (dapf.c:12-20, 45-56), each with a
  `_Static_assert(sizeof(...))` and a per-field `_Static_assert(offsetof(...))`,
  and a portable `#pragma pack(push,1)` / `__attribute__((packed))` split
  (mirroring `AppleDcpDcpepCore.h`) so the layout is byte-identical whether
  compiled with GCC/Clang (host tests) or MSVC's `cl.exe` (the eventual KMDF
  build).
- `NTASI_DAPF_REG_R0/_R4/_START/_END/_R20` and `NTASI_DAPF_ENTRY_STRIDE` --
  the register offsets and per-record stride (dapf.c:36-40 t8020,
  dapf.c:77-82 t8110), with compile-time asserts that every register write
  stays within its own 0x40-byte record slot.
- `ntasi_dapf_entry_offset(index)` = `0x40 * index` (dapf.c:40,82).
- `ntasi_dapf_r0_value(r0_hi, r0_lo)` = `(r0_hi << 4) | r0_lo` (dapf.c:39,80),
  including m1n1's lack of masking on `r0_lo` (preserved verbatim, not
  "fixed").
- `ntasi_dapf_t8020_config_count()` / `ntasi_dapf_t8110_config_count()` --
  ADT-property-length validation and record count (dapf.c:26-33, 62-74),
  preserving m1n1's per-generation error granularity: t8020 combines
  emptiness and misalignment into one check (dapf.c:28) while t8110 already
  checks them separately with distinct messages (dapf.c:64,69) -- this port
  reports them as distinct status codes in both cases, a deliberate
  refinement for t8020 and a direct mirror for t8110.
- `ntasi_dapf_generation_from_compatible()` /
  `ntasi_dapf_generation_uses_t8020_layout()` -- the three-way (plus
  "unknown") compatible-string dispatch (dapf.c:109-118), including the
  T8020/T6000-share-a-layout fact.
- `ntasi_dapf_known_entries[]` / `ntasi_dapf_reg_index_for_path()` -- the
  fixed table of known DAPF instance paths and DART `reg`-cell indices
  (dapf.c:129-137).

Not modeled here, because it is not arithmetic: the ADT node/property
lookups themselves (`adt_path_offset_trace`, `adt_getprop`, `adt_get_reg`,
`adt_is_compatible`), the PMGR power-domain sequencing, and the actual MMIO
`write32`/`write64` calls. See `AppleDapf.c/.h` below.

## Portable and host-tested vs. hardware-gated

**Portable and host-tested** (`AppleDapfCore.c/h`): both config-record
layouts' byte-exact sizes and field offsets, the register offset/stride
constants and their non-overlap invariant, the R0 nibble packing (including
its unmasked-overlap behavior), both generations' record-count validation
with their distinct error cases, the compatible-string generation dispatch
(all three known strings plus the unknown/fail-closed case), and the
known-instance path table lookup. No MMIO, no ADT parsing, no PMGR calls.
`tests/AppleDapfCoreTests.c` exercises all of the above, including hand
cross-checked values for the R0 packing and the record-count boundary cases
for both generations.

**Hardware-gated stub** (`AppleDapf.c/h`): `AppleDapfEvtPrepareHardware`
generically walks the ACPI resource list and maps the first memory resource
(mechanical WDF plumbing), then returns `STATUS_NOT_IMPLEMENTED`:

- Whether that first (and only) memory resource really is the DAPF
  instance's DART `reg` cell -- and, if there is more than one DAPF-relevant
  memory resource, which cell index (1 or 5, per instance) it corresponds
  to -- is an **unverified positional assumption**, not a confirmed hardware
  fact; this repository has not captured the real ACPI `_CRS` description
  for any `ACPI\NTAS0061` node from T-series hardware.
- Which generation (T8020/T6000/T8110) a given instance is -- an ADT
  `compatible`-string fact (dapf.c:109-118) -- has no ACPI-equivalent source
  on this platform yet, so `Context->Generation` is left
  `NTASI_DAPF_GEN_UNKNOWN`.
- `AppleDapfProgramEntries()` -- the function that would actually drive the
  MMIO register writes using `AppleDapfCore`'s ported contract -- is marked
  `// NEEDS-HARDWARE:` and unconditionally returns
  `STATUS_NOT_IMPLEMENTED`. It would also need the config-record data
  itself, which on m1n1 comes from an ADT property (`filter-data-instance-0`
  for T8020/T6000, `dapf-instance-0` for T8110, dapf.c:25,61) this
  repository has no ACPI-equivalent source for.
- PMGR power-domain sequencing around programming (dapf.c:97-101,120-121) is
  not implemented here at all; it is `ApplePmgr`'s concern.

DAPF gates DMA-adjacent security config for its DART, so writing it with a
guessed generation, base, or record data is not an acceptable risk. No
hardware constant is guessed anywhere in `AppleDapf.c`; what the m1n1 source
left as an ADT-dependent fact stays an open question here too.

## Open questions (not resolved here)

- The ACPI `_CRS`/`_DSD` shape for `ACPI\NTAS0061` nodes -- specifically,
  how the associated DART's multiple `reg` cells (only cells 1 and 5 are
  ever DAPF-relevant, per `ntasi_dapf_known_entries`) map onto ACPI-reported
  resources -- is not hardware-verified.
- The generation/`compatible`-string equivalent for ACPI (or another
  hardware-verified source for T8020 vs. T6000 vs. T8110 identification) is
  not defined.
- The config-record data source (ACPI `_DSD` or otherwise, standing in for
  the ADT `filter-data-instance-0`/`dapf-instance-0` properties) is not
  defined.
- PMGR power-domain gating around DAPF programming is deferred entirely to
  `ApplePmgr`; this driver does not attempt it.

## Running the host tests

```sh
sh tests/run-host-tests.sh
```

This builds and runs `AppleDapfCoreTests.c` against `AppleDapfCore.c` with
strict warnings (`-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`),
and repeats under Clang ASan/UBSan when `clang` is available. **This is the
acceptance gate for this driver** -- the `.vcxproj` requires a Windows 11 WDK
and cannot be built on this macOS host, so it is unverified-on-host by
design; only the host tests above are runnable and required to pass here.

## Provenance and license

`AppleDapfCore.c/.h` is ported from the MIT-licensed m1n1 driver
`repos/m1n1/src/dapf.c`/`dapf.h`. The WDF project shape follows this repo's
`AppleSpi3Diag`/`AppleDart`/`ApplePmgr` templates, its `AppleDcpDcpepCore.h`
packed-struct MSVC-portability pattern, and Microsoft's public Windows
Driver Samples. All code in this driver directory is
`SPDX-License-Identifier: MIT`.
