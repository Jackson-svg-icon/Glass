# Failure modes for boot 178's list: Paging.c and the core (part 8)

The coordinator's items (a) to (d), on the verdicts of FINDINGS-VERDICTS-36685988.md. Each is written before its case in cases-178-paging.c, or names the case in cases.c that already drives it. Each case is committed red before its fix.

The shape of the fixes, as ruled: "One exit, not eight special cases. Where a system-process or directory-level request meets a refusal the code cannot show impossible, the request succeeds, the range is recorded as not established, a later VIRTUAL op on it takes the existing 'left' path (no byte moved, success), and whoever owns the content is marked. Where nobody can be marked, the adapter goes dead by the confirmed-off path. Never a failure returned to VidMm, never a byte moved through a leaf that was not established."

## (a) No VIRTUAL op moves a byte through a leaf that is not established

Verbatim, the coordinator: "no VIRTUAL op moves a byte through a leaf that is not established, now, for the allocation and address the op names." It is REACHABLE on boot 178 (PART8-A-VIRTUAL-REACHABLE.md): the lift gates only submits, and the VIRTUAL ops are CPU work.

- V1. A VIRTUAL op walks the paging process's leaf at the address it names to a frame that is mapped now, but for another allocation, and writes it. The leaf was rebuilt from VidMm's stale page (the review's C2 in the paging process) or reused as it was (C1). The resolver's rule, "every 4 KiB part is mapped by anyone now", lets it through. Wanted: every frame of the op is mapped now by the op's own allocation (all four 4 KiB parts in live ledger entries of that allocation), or no byte moves. The op takes the "left" path (success, counted), and the owner of the op's allocation (its device's process) is marked. Case p8_virtual_frame_of_another_allocation.
