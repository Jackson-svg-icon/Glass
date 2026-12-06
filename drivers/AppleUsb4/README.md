# Apple USB4 host-router driver & portable components

KMDF driver (`AppleUsb4.sys`, declarative SoC profiles for T6031 `j516c` ACIO v1
and T8142 `j813`) and host-tested portable cores for Apple's ACIO/USB4 host
router. `AppleUsb4.sys` cross-builds (`build-macos.sh`) and loads on J516c/J813
bring-up profiles; full hot-plug, DisplayPort/PCIe tunneling, and XDomain remain
in active bring-up.

## Why a platform driver is required

Windows' inbox USB4 stack expects a PCI-enumerated, specification-compatible
NHI. Apple's host router is SoC MMIO behind an Apple DART, uses generation-
specific ring and interrupt layouts, requires an RTKit coprocessor and PHY
bring-up, and consumes vendor-specific cable information. These differences
cannot be described by an INF alone.

A firmware-created static USB3 tunnel remains the cheapest end-to-end proof for
the current target. A guest driver is still required for hot-plug, topology,
DisplayPort/PCIe tunnels, authorization, and host-to-host networking.

## Implemented components

- `AppleUsb4NhiCore.c`, `.h`: ring geometry, descriptors, doorbells, PDFs, and
  interrupt mapping.
- `AppleUsb4AcioCore.c`, `.h`: ordered ACIO bring-up/teardown, power-domain
  remapping, and Apple cable-info encoding.
- `AppleUsb4RouterCore.c`, `.h`: router configuration channel and capability
  walk.
- `AppleUsb4TunnelCore.c`, `.h`: Type-5 hop and USB3 tunnel activation.
- `tests/`: strict-warning and sanitizer coverage.

Not implemented: driver/INF integration, DART/AIC/RTKit binding, DROM, TMU,
CLx, XDomain, or DP/PCIe tunnel management.

## Build and test

```sh
drivers/AppleUsb4/tests/run-host-tests.sh
```

Target-specific T6020 and J414s facts remain in Aura target documentation and
fixtures rather than generic core APIs.
