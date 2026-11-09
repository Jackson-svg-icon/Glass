# agx-wddm-g17-va: the J813 client VA layout against Linux

Offline differential for the J813 (M5, T8142, G17G) WDDM KMD's client GPU VA
rules. Linux e50ba38's M5 rules come from `reference.rs`: verbatim excerpts of
`drivers/gpu/drm/asahi/{pgtable,util,file}.rs` and
`m5/{drm,command,vm_layout,live_boot}.rs`, SHA-pinned and compared line by
line with `git show e50ba38:<path>`. The KMD's verdicts come from the
production C: the GET_PARAMS builder, the J813 profile, the contract core the
D3DKMT winsys compiles, the paging guard and the job's `translate_covers`.

```
python3 integration/agx-wddm-g17-va/run.py --output build/agx-wddm-g17-va
```

Needs `clang`, `rustc` and the local Linux tree (`--linux`, default
`/Volumes/Untitled/aurora-silicon/linux`; only `git show` is used). Writes
`result.json` (the receipt: source hashes, every case class, mutants) and
`kmd-owned-ranges.txt` (every range the KMD owns in a client device VM, the
probes sent at it and how many were refused).

## The layout

| | Linux e50ba38 (M5) | KMD before | KMD now |
|---|---|---|---|
| vm_start | 0x4000 | 0x10_0000_0000 | 0x4000 |
| vm_end | 2^42 - 0x8000 | 2^42 - 0x8000 | 2^42 - 0x8000 |
| vm_kernel_min_size | 0x2000_0000 | 0x7_ffc0_0000 | 0x2000_0000 |
| binds, read ranges, DMA buffers | user range minus the client's VM_CREATE range | [0x10_0000_0000, USER_END) minus the driver range | [0x4000, USER_END) minus the driver range |
| command pointers | [DRIVER_BASE, USER_END) minus the VM_CREATE range | [0, USER_END) minus the driver range | [DRIVER_BASE, USER_END) minus the driver range |
| USC window | 4 GiB aligned, from DRIVER_BASE | page aligned, from 0x10_0000_0000, not over the driver range | 4 GiB aligned, from DRIVER_BASE, not over the driver range |

The driver range is fixed: `[0x10_0040_0000, 0x18_0000_0000)`, the J813 first
job's VM_CREATE range, which the `vmcreate` cases prove Linux accepts. The
contract core names it (`AGXW_J813_DRIVER_START/END`) instead of deriving it
from `vm_kernel_min_size`, so the winsys's validator and the KMD agree whatever
that field says.

## Checks

- GET_PARAMS `vm_start`, `vm_end`, `vm_kernel_min_size` equal Linux's.
- Every case's KMD verdict equals Linux's: binds (winsys validator, and the
  paging guard keeps exactly the driver-range pages from the hardware twin, in
  4 KiB and 64 KiB leaf updates), the pages a byte range touches (v3 and v5
  submit records through the profile, v3 through the winsys, the DMA buffer
  range), command pointers, and USC bases.
- Every KMD-owned range (the driver range, its compact and USC-pool parts, the
  per-process reservation and the guarded head, each of the 35 job objects,
  its guard pages, and both together) is refused at its first byte, its last
  byte, straddling either edge and whole, as a bind, a read range, a v5 clean
  range, a DMA buffer, a command pointer and a USC window.
- Mutants, each weakening one check, must change a verdict.

## Documented differences

- A USC window over the driver range (bases 0x10..0x17_0000_0000): Linux
  admits it at queue creation and refuses every command pointer into the
  overlap; the KMD refuses it at CreateContext.
- The paging guard does not refuse VidMm PTEs in `[0, 0x4000)` or
  `[2^42 - 0x8000, 2^42)`. Nothing the KMD owns is there, and every validator
  refuses those pages.
- Linux refuses command pointers in the client's whole VM_CREATE range (Mesa:
  `[0x10_0000_0000, 0x18_0000_0000)`); the KMD's range is fixed from
  `0x10_0040_0000`, so `[0x10_0000_0000, 0x10_0040_0000)` stays the client's,
  as with the J813 reference's VM_CREATE.

Last run (rustc 1.99.1, Apple clang 21.0.0, arm64 macOS): PASS, 18325 cases
(binds 604 accepted / 3785 refused, byte ranges 1814 / 3027, command pointers
1252 / 3628, USC bases 1117 / 3091, every verdict equal to Linux's but the 8
documented USC bases), 14/14 excerpts verbatim, 6/6 replay checks; 110
KMD-owned ranges, 2643 probes, 2643 refused; 21/21 mutants killed.
