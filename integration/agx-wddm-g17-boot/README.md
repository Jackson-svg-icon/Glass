# J813 G17 two-processor firmware startup

`drivers/AppleAgxWddm/core/agxw_g17_boot.c` starts both J813 GPU firmware
processors (GFX and GFX1, firmware 25G76 / RTKit-3255.160.4) the way the
public Linux M5 backend does at `e50ba38b24140fc0751b811ea093c8f843bcec76`
(`drivers/gpu/drm/asahi/m5/live_boot.rs` and the mailbox, RTKit, MMU, register
and PMGR code it calls). It is original C, WDK-free, polled and bounded.

`drivers/AppleAgxWddm/km/AppleAgxWddmG17.c` is its Windows platform. It runs
only when the driver key has `AgxwStartMode = 0x47313742` ('G17B') and
`AgxwDiagnosticHardwareProfile = 1` (J813). It admits nine translated memory
resources, maps them, runs the startup inside `DxgkDdiStartDevice`, writes
`AgxwG17BootTrace`, `AgxwG17BootResources` and `AgxwG17BootOutcome` to the
driver key, and then fails the start on purpose, so no adapter is published
and the existing display driver keeps the screen. PnP sees
`STATUS_NOT_SUPPORTED` when the firmware runs and
`STATUS_DEVICE_HARDWARE_ERROR` when it does not; the trace is the evidence.
Every allocation and mapping is retained until reboot.

## Sequence

1. Admit regions; power `gpx` then `gfx` with the Linux PMGR sequence
   (`SGX+0xe80000`, `SGX+0xe80110`).
2. Identity from registers: family 0xb, one die, 8 or 10 enabled cores.
3. UAT: handoff init, TTBAT contexts 0 and 1 (lower driver-owned root, upper
   firmware `pagetables` root), crash-log views at `(DATA + 0xa0000) & (2^40-1)`.
4. PMGR boot control `SGX+0xe90000`: `0x30000|0x30001` to `0x30001`.
5. Start GFX1 and boot its RTKit (HELLO v12, EPMAP, system endpoints, IOP and
   AP power ON), then GFX.
6. Adopt root entries 0 to 2 and clear 3 to 2047; build and map the graph;
   confirm entries 0 to 2; mirror into the secondary root at `+0x40000`.
7. Enable G17 gating (`SGX+0xd06030 &= ~6`).
8. Initdata doorbell and ACK `0x0009000000000000`: GFX1, then GFX.
9. Power-transition-end `0x0089000000000000`: GFX, then GFX1; counters
   `[[1,1,1],[1,1,1]]`.
10. Idle policy (record opcode 0x0a, producer 2, `0x0084000000000011`);
    counters `[[2,2,2],[1,1,1]]`.

There is no interrupt: both mailboxes are polled, and every wait is bounded as
in Linux (1 s per RTKit phase, 200 x 10 ms per initdata ACK, 1000 x 1 ms for
the counters, 500 ms per send).

## Resource contract (`_CRS` order, memory only)

| # | Range |
|---|---|
| 0 | SGX `0x580000000`, `0x1000000` |
| 1 | GFX ASCWrap v6 `0x582600000`, `0x88000` |
| 2 | GFX1 ASCWrap v6 `0x582e00000`, `0x88000` |
| 3 | ADT `gfx-handoff` |
| 4 | ADT `gpu-region` (TTBAT) |
| 5 | ADT `gfx-shared-region` (page tables, at least `0x44000`) |
| 6 | ADT `gfx-shared-l2-region` |
| 7 | ADT GFX `__DATA` (`0x134000`) |
| 8 | ADT GFX1 `__DATA` (`0x130000`) |

## Repeatable offline validation

```sh
python3 integration/agx-wddm-g17-boot/run.py --output build/g17-boot-e2e
```

The replay builds the production core with ASan and UBSan and runs it
against a model of the SGX/PMGR registers, both mailboxes and both firmware
roles. The model enforces the Linux order and protocol, walks the page tables
the driver wrote with its own walker, and injects one failure per case: bad
regions, power never active, wrong identity, stuck handoff lock, wrong boot
control, bad HELLO, silent firmware, bad AP power, DMA failure, changed or
absent root entries, wrong ACK, crash, recovery report, corrupt cursor, stuck
counters and a full outbound FIFO. Each failure must stop at the expected
stage, request a stop of exactly the started CPUs (GFX then GFX1), free
nothing and leave the graph unreleasable. `result.json` records source hashes,
the check count, the mailbox transcript and the trace blob.

This is offline evidence, not hardware qualification. Open hardware
questions: whether a guest-EL1 `tlbi vmalle1os` reaches the GPU's UAT under
the Aura hypervisor, the real `gfx` power state Windows inherits, and whether
25G76 ever asks for syslog/ioreport/oslog buffers.
