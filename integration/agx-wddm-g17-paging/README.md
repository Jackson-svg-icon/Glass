# agx-wddm-g17-paging: BuildPagingBuffer through the production entry

Offline E2E for the J813 G17 render adapter's paging path:
- SINGLE_PAGE fills;
- never-fail client paging (drops);
- the dropped-binds submit gate;
- the persisted paging record set.

See `drivers/AppleAgxWddm/FAILURE-MODES-singlepage.md`.

```
AURORA_ASAHI_WORKSPACE=/Volumes/Untitled/aurora-silicon/asahi-workspace \
  python3 integration/agx-wddm-g17-paging/run.py --output build/g17-paging
```

## What runs

`run.py` compiles the whole AppleAgxWddm miniport, using the source list from
`build-macos.sh`, the pinned WDK/SDK headers and the production clang-cl
target with `/O2`. Two flags differ: `/GS` and `/guard:cf` are left out, and
`RELOCATABLE_USER_SHARED_DATA` is added. One source file is replaced:
`km/AppleAgxWddmG17.c`, the firmware session, becomes a running,
hardware-free session in `replay.c`.

The build links with:
- `kstubs.c`: every kernel import, either as a bounded local implementation or
  as a trap that fails the run;
- `replay.c` / `replay-cases.c`: the cases.

It then runs bare-metal on `qemu-system-aarch64 -accel tcg`. No hardware,
dxgkrnl or VidMm is involved, and nothing is fetched.

### Adapter bring-up

The adapter comes up through the same calls AddDevice and the G17 render
start make:
- `AgxwInitializePagingState`, the queue backend, the UAT;
- `AgxwSelectHardwareProfile` (J813);
- `AgxwG17RenderInitialize`.

Every process, device, context and allocation comes from the real DDIs:
`AgxwCreateProcess`, `AgxwCreateDevice`, `AgxwCreateContext` and
`AgxwCreateAllocation`.

### The cases

Every update goes through `AgxwBuildPagingBuffer`, and every submit through
`AgxwSubmitCommandVirtual`. Each case states the hardware-table result it
expects, and checks it against:
- the hardware twin, read back from the adapter's own page-table shadow;
- VidMm's canonical copy;
- the direct-binding registry, read with its own lookup;
- the persisted registry, an in-memory table in `kstubs.c` that the driver
  writes through `ZwSetValueKey`;
- the persisted DDI journal (`AgxwG17DdiJournal`), decoded with
  `integration/agx-wddm-g17-render-start/decode-ddi-journal.py --registry`.

The harness also checks:
- no registry write happens while DeviceLock is held;
- no DDI returns with a lock held.

### Refused fences (0.19.18.0)

`drivers/AppleAgxWddm/FAILURE-MODES-refusal-evidence.md` R1-R4. A G17 submit
refused with `STATUS_INVALID_PARAMETER` (here at PRIVATE_DATA) raises
`LastCompletedFence` to its fence when nothing older is outstanding. The
replay's own `DxgkCbSynchronizeExecution` and `DxgkCbNotifyInterrupt` record
what the driver reports.

- `refused_fence_advances`: a completion below N is subsumed, and N+1 is
  reported.
- `refused_fence_monotonic`: never backwards, and modular across the wrap.
- `refused_fence_held`: with an older CPU-completed fence queued, no advance,
  and that fence is reported.
- `refused_fence_preempt`: a later `DxgkDdiPreemptCommand` acknowledgement
  reports `LastCompletedFenceId` = N.

## Baseline

The recorded boot-105 update can be replayed against the tree before the fix:

```
git archive aa53e1c drivers | tar -x -C /tmp/aa53e1c
python3 integration/agx-wddm-g17-paging/run.py --tree /tmp/aa53e1c --baseline \
  --output build/g17-paging-aa53e1c
```

There it is refused, with detail 11 and `STATUS_GRAPHICS_ALLOCATION_BUSY`. In
this tree it is applied.

## The receipt

`result.json` records:
- the sha256 of every source, header, tool, binary and output;
- every command;
- every case (`CASE PASS|FAIL name | row | detail`);
- the decoder check.

The other outputs are `console.log`, `journal.bin`, `journal.txt`,
`journal.json` and `registry.txt`.

## Limits

These are not hardware qualification:
- the identity-mapped kernel cannot gather scattered physical pages into one
  view, so a shadow of a scattered source is not exercised;
- the GPU, the firmware and VidMm's real call sequence are absent;
- the "next submit refused" check stops at the gate. A clean process's submit
  goes on to the next stage and is refused there by the replay's
  deliberately empty submit record.
