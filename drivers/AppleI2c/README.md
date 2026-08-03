# Apple I2C (PASemi) Controller Driver

This is a scaffold ARM64 KMDF driver for the Apple/PASemi I2C controller
found on Apple Silicon platforms, enumerated here as `ACPI\NTAS0021`. I2C is
exposed as an SPB peripheral: sensors, PD controllers, and other simple
targets sit behind it. This driver is **not** production ready and has never
been built or run on real hardware -- see "Status" below.

## Provenance

The FIFO command-word codec in `AppleI2cCore.c`/`.h` is copied verbatim
(MIT SPDX header and m1n1 provenance comments intact) from
`~/Developer/WindowsASi/src/apple-i2c-core/apple_i2c.c`/`.h`, itself ported
from the MIT-licensed m1n1 driver (`repos/m1n1/src/i2c.c`, `i2c.h`). All new
glue in this directory (`AppleI2c.c`/`.h`, the `.inx`, the `.vcxproj`,
`Build-Arm64.ps1`, the test runner) is also MIT.

## The FIFO protocol

The PASemi block has no per-transaction register file; instead a 32-bit word
written to the transmit FIFO (**MTXFIFO**, offset `0x00`) doubles as a data
byte, a START/address token, or a READ-request token, selected by control
bits in the same word; a 32-bit word read from the receive FIFO (**MRXFIFO**,
offset `0x04`) carries a received data byte plus an EMPTY/valid flag. Status
is **SMSTA** (`0x14`, `XFER_BUSY`/`XFER_ENDED`) and control is **CTL**
(`0x1C`, `CLEAR_TX`/`CLEAR_RX`). `AppleI2cCore` models exactly the bit
layouts m1n1 builds/parses for these words -- see its header comment for the
full register map -- with no MMIO/UEFI/WDK dependency at all.

## What's modeled vs. what's left to the runtime

Modeled (pure integer codec, host-tested):

- `ntasi_i2c_mtxfifo_start_word` / `_data_word` / `_read_word` -- the three
  MTXFIFO command words, address/count-overflow checked instead of silently
  truncated.
- `ntasi_i2c_build_read_request` -- the exact two-word sequence
  `i2c_xfer_start_read` writes.
- `ntasi_i2c_mrxfifo_decode`, `ntasi_i2c_status_xfer_ended` /
  `_status_xfer_busy` -- MRXFIFO/SMSTA decoders.

Explicitly **not** modeled by the portable core, and **not** implemented by
this KMDF scaffold either (see `NEEDS-HARDWARE` markers in `AppleI2c.c`):

- The actual MMIO reads/writes to MTXFIFO/MRXFIFO/SMSTA/CTL against a real
  register base -- `AppleI2cRead32`/`Write32` exist and are wired to one
  real word-write in `AppleI2cTransfer` as a demonstration, but the function
  fails closed (`STATUS_NOT_IMPLEMENTED`) before anything relies on a
  transfer actually completing.
- The ADT lookup and **PMGR power-enable** that must run before the PASemi
  block will respond to MMIO at all (`i2c_init` in m1n1). `apple-pmgr-core`
  is a separate, not-yet-built seam (`drivers/_SCAFFOLD_SPEC.md`,
  `ACPI\NTAS0030`); until it exists, `AppleI2cEvtD0Entry` leaves
  `Context->HardwareReady = FALSE` rather than pretend the bus works.
  I2C support is out of scope for `AppleI2c`.
- FIFO push/pop timing. m1n1 polls MRXFIFO for `!EMPTY` in a
  10 us/5000-iteration loop and SMSTA for `XFER_ENDED` in a 50000-iteration
  loop -- both loop bounds are integration behavior the portable core
  deliberately does not model, and this driver does not invent replacement
  numbers for them. A real transfer implementation needs its own measured
  timeout/backoff strategy validated against hardware.
- Which ACPI resource index/count `ACPI\NTAS0021`'s real `_CRS` hands this
  driver, and whether more than one memory resource is present (e.g. a
  PASemi block shared across several I2C bus instances). `AppleI2cEvtPrepareHardware`
  walks the resource list generically and maps the first memory descriptor
  it finds, accepting whatever length ACPI reports, rather than asserting a
  guessed length the way `AppleSpi3Diag` can for its already
  reverse-engineered j316s addresses.
- The SMBus-level protocol built on top (`i2c_smbus_read`/`_write` and the
  8/16/32-bit accessors) -- sequences of the primitives above plus
  timing/retry logic, not additional bit layouts, so not reproduced here.

## Status

- **Host tests**: `AppleI2cCore` is fully covered by `tests/run-host-tests.sh`
  (plain `cc`, strict warnings, repeated under Clang ASan/UBSan when
  available). This is the only part of the driver that is actually verified.
- **KMDF build**: `AppleI2c.vcxproj` is well-formed and lists every source
  file, but it is **unverified-on-host** -- there is no WDK on this Mac, so
  it has never been compiled. Building and testing on real Windows-ARM64
  hardware is future work.
- **Hardware bring-up**: fails closed everywhere it would otherwise need to
  guess a hardware constant (PMGR sequence, timing-loop bounds, ACPI
  resource shape). See the `NEEDS-HARDWARE` comments in `AppleI2c.c`.

Run the host tests with:

```sh
tests/run-host-tests.sh
```
