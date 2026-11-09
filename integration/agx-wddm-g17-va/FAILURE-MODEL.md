# J813 G17 client VA layout: failure model

Written before the code. The change: the J813 KMD's client window becomes
Linux e50ba38's M5 user range `[0x4000, 2^42 - 0x8000)` (`m5/drm.rs`
`user_range`), GET_PARAMS publishes it with Linux's `vm_kernel_min_size`
(512 MiB), and every range the KMD owns in a client device VM stays refused.
Each mode below names the check in `run.py` that catches it.

## What the KMD owns in a client device VM

The device VM is VidMm's process root (TTBR0) plus a per-VM empty upper root
(TTBR1). The only pages the KMD maps into it are the job core's driver objects
(`agxw_g17_job.c` `user_object`, the hand-off `agxw_g17_job_rebind`), all in
the fixed driver range `[0x10_0040_0000, 0x18_0000_0000)`: the compact objects
in `[0x10_0040_0000, 0x11_0000_0000)`, the USC pool in
`[0x11_0000_0000, 0x18_0000_0000)`, each followed by unmapped guard pages. The
firmware graph, queues and rings live in contexts 0/1 (`map_kernel`), never in
a client VM. The KMD protects the range three ways: a per-process
`DxgkCbReserveGpuVirtualAddressRange` of its leaf-aligned part
`[0x10_0200_0000, 0x18_0000_0000)`, the paging guard (no VidMm leaf write
reaches the hardware twin inside the range), and the validators below.

## Failure modes

1. **vm_start/vm_end/vm_kernel_min_size differ from Linux.** Mesa then reserves
   and binds differently on Windows (the zero and scratch pages at 4 GiB were
   refused), and command-stream comparisons stop being clean. Caught by: the
   reference's `get_params` values against the C builder's bytes, and the
   params suite (no documented difference left for these three fields).
2. **A client page Linux admits is refused.** The zero/scratch pages
   `[0x1_0000_0000, 0x1_0002_0000)`, `vm_start`'s page, the last page below
   the driver range, the data and USC windows: refused by the winsys bind
   validator (`agxw_va_layout_range_is_user` over the published params), a
   read range (`agxw_profile_submit_private_validate` v3/v5, the winsys's
   `agxw_submit_private_validate_layout`), the DMA buffer fetch range
   (`agxw_profile_user_range`), or skipped by the paging guard. Caught by: the
   differential (every C verdict equals Linux's VM_BIND verdict on page-rounded
   ranges) and the guard check (pages skipped == pages inside the driver range).
3. **A KMD-owned range is admitted.** The driver range, any job object, any
   object's guard pages: admitted as a bind, a read or clean range, a DMA
   buffer, a command pointer (`translate_covers`), part of a USC window, or
   written to the hardware twin by the guard. Caught by: the walk (every
   KMD-owned range, probed at its first byte, its last byte, straddling each
   edge, and whole; byte and page granular) and by the differential.
4. **Edge off-by-one.** `<` for `<=` on a half-open interval admits the first
   or last page, or refuses the neighbour outside. Caught by: the walk's edge
   probes plus the differential's grid, which steps one byte and one page
   either side of every boundary.
5. **The winsys's driver range and the KMD's disagree.** Deriving the
   contract's internal range from `vm_kernel_min_size` (the 0698d39 rule) with
   Linux's 512 MiB gives `[0x17_e000_0000, 0x18_0000_0000)`, so the winsys
   would bind into `[0x10_0040_0000, 0x17_e000_0000)`. Caught by: the walk (the
   winsys verdict on every KMD-owned range) and a check that the layout from
   the published params equals the profile's private range; the earlier
   reply (`vm_start 0x10_0000_0000`, `vm_kernel_min_size 0x7_ffc0_0000`) must
   name the same range.
6. **The USC window widens with the user window.** With `user_start` at 0x4000
   a base at 4 GiB, or one off 4 GiB alignment, would pass where Linux's
   `QueueUscWindow::validate` refuses (base from `DRIVER_BASE`, 4 GiB
   aligned). Caught by: the USC differential over every 4 GiB-aligned base and
   off-alignment neighbours. One documented difference: a window overlapping
   the driver range (bases 0x10..0x17_0000_0000) is refused at CreateContext;
   Linux admits it at queue creation and refuses every command pointer into
   the overlap.
7. **Command pointers below DRIVER_BASE.** `translate_covers` lacked
   `user_range_contains`'s lower bound; with client pages now legal at 4 GiB a
   command could point there where Linux refuses. Caught by: the command
   differential (byte granular, against `user_range_contains` with the driver
   range as the reservation).
8. **The window's ends and wrap-around.** `[0, 0x4000)`, `[2^42 - 0x8000,
   2^42)`, and ranges whose end wraps past 2^64 admitted. Caught by: the grid
   (boundaries 0, 0x4000, USER_END, 2^42, 2^64 - page with sizes up to 4 GiB).
   The paging guard does not refuse client PTEs outside the user window; none
   of those pages is KMD-owned, and the walk says so.
9. **The reservation covers a client page or leaves a hole.** Caught by: the
   reservation plus the guard-covered head equals the driver range exactly and
   contains none of the zero/scratch pages.
10. **Mesa refuses the new params.** `agx_m5_va_layout` (Mesa ab5e5ac02dc's
    rule, held in `run.py` as a transcription) must accept them and its driver
    window must contain the KMD's range. Caught by the params suite (Mesa
    header compiled) and by the Honeykrisp port host test (device open with
    the zero/scratch binds at 4 GiB).
11. **A KMD object moved.** Hardware evidence for the hand-off and scrub is
    only valid for the placements it ran with. Caught by: the walk reads the
    placements the job suite proves the core produces and compares them with
    the J813 hardware log's (`LOGGED_PLACEMENTS` in this run.py).
12. **The verbatim Linux text drifted.** Caught by: each excerpt's lines and
    each file's SHA-256 pinned against `git show e50ba38:<path>`.
13. **A weakened check survives.** Caught by: mutants, each weakening one check
    in the C, each of which must change a verdict.
