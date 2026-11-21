# Failure modes for boot 178's list: Paging.c and the core (part 8)

The coordinator's items (a) to (d), on the verdicts of FINDINGS-VERDICTS-36685988.md. Each is written before its case in cases-178-paging.c, or names the case in cases.c that already drives it. Each case is committed red before its fix.

The shape of the fixes, as ruled: "One exit, not eight special cases. Where a system-process or directory-level request meets a refusal the code cannot show impossible, the request succeeds, the range is recorded as not established, a later VIRTUAL op on it takes the existing 'left' path (no byte moved, success), and whoever owns the content is marked. Where nobody can be marked, the adapter goes dead by the confirmed-off path. Never a failure returned to VidMm, never a byte moved through a leaf that was not established."

## (a) No VIRTUAL op moves a byte through a leaf that is not established

Verbatim, the coordinator: "no VIRTUAL op moves a byte through a leaf that is not established, now, for the allocation and address the op names." It is REACHABLE on boot 178 (PART8-A-VIRTUAL-REACHABLE.md): the lift gates only submits, and the VIRTUAL ops are CPU work.

- V1. A VIRTUAL op walks the paging process's leaf at the address it names to a frame that is mapped now, but for another allocation, and writes it. The leaf was rebuilt from VidMm's stale page (the review's C2 in the paging process) or reused as it was (C1). The resolver's rule, "every 4 KiB part is mapped by anyone now", lets it through. Wanted: every frame of the op is mapped now by the op's own allocation (all four 4 KiB parts in live ledger entries of that allocation), or no byte moves. The op takes the "left" path (success, counted), and the owner of the op's allocation (its device's process) is marked. Case p8_virtual_frame_of_another_allocation.

## (b) H1 and M5: a VIRTUAL op fails before its first byte or succeeds

Verbatim, the coordinator: "a VIRTUAL op fails before its first byte or succeeds. It never fails for a leaf our own revoke removed, and never sends an allocation it cannot resolve to a refusing path."

- V2 (H1). The walk of the paging process's tables finds no leaf at an address the op names: our own revoke removed it (VidMm unmapped the aperture range without an invalidating UPDATE for its own VA, then mapped new pages at the same offsets), and today the op is refused (INVALID_ADDRESS, then fatal). Wanted: the range is not established, so the op leaves (success, counted in PagingVirtualNoLeaf) and the content's owner is marked. Cases c16_virtual_op_after_revoke (cases.c, red at a254ea6f) and p8_virtual_no_leaf_marks_owner.
- V3 (M5, point 2). An op names an allocation the driver cannot resolve (no handle, or one it does not know), and the dispatcher sends it to the local-segment path, which refuses it. Wanted: it leaves (success, counted in PagingVirtualUnresolved). Nobody can be marked, so the G17 adapter goes dead by the confirmed-off path. Case p8_virtual_unresolved_allocation.
- V4 (M5, point 1). A chunk after the first fails (its frame mapping) once earlier chunks have moved bytes, and today the op returns that failure (then fatal). Wanted: the op succeeds, the failure is counted (PagingVirtualMidwayFailures) and the content's owner is marked. Case p8_virtual_midway_failure.

## (c) and (d): UPDATE refusals at the system process and the directory levels take the one exit

The verdicts' REACHABLE items on boot 178's path (FINDINGS-VERDICTS-36685988.md, part 2):
- 2.1, INITIAL_PTE;
- 2.2, the leaf and table preparation details at directory level and for the system process;
- 2.3, SPAN and VA for the system process;
- 2.4, SHADOW, CHILD_SHADOW and INITIAL_ENCODE, with 191 and 192.

H2's detail 192 is closed by C1 (the system lookup adopts no process's twin; case c16b).

- U1 (2.1, the coordinator: "segment 1 is our normal segment, so `segment != 0` is a wrong check, not a refusal to convert. Accept what AgxwNormalizeDxgkPteLocked accepts"). The paging process's construction shape names its table page by aperture offset (segment 1), and it is refused INITIAL_PTE, then fatal. Wanted: the entry is normalized (the aperture page's physical page) and admitted. Only a PTE the normalization cannot resolve is refused, and that refusal takes the one exit. Case p8_initial_pte_segment_one.
- U2 (2.3). A system-process UPDATE is refused SPAN or VA, then fatal. Wanted: the one exit. The request succeeds, the touched range is written invalid where it can be placed, and the refusal is counted by its class (PagingNotEstablished). Nobody can be marked, so the adapter goes dead by the confirmed-off path. Case p8_system_va_one_exit.
- U3 (2.2). A directory-level UPDATE of a client process is refused by the table preparation (here detail 186: a valid table entry naming page 0), then fatal: directory levels are never dropped. Wanted: the one exit. The request succeeds, the touched entries are written invalid in the twin and in VidMm's page, the refusal is counted by its class, and the process is marked. Case p8_directory_refusal_one_exit.
- U4. What stays a refusal, because the code shows it impossible or it is the one stop:
  - HEADER, PROCESS, FLAGS and 64K_LEVEL (class 1 by the header and our caps);
  - the level-2 root preflight (NOT REACHABLE, verdicts 2.5);
  - detail 197 (the GPU off not confirmed).

## The counters the end-of-boot read finds

Every converted refusal, every VIRTUAL op that left, every twin zeroed on reuse, and the operation census (VIRTUAL_TRANSFER, VIRTUAL_FILL, and every other operation code with the last one seen) are registry evidence DWORDs under the driver's key. They are written by AgxwWritePagingEvidence (km/AppleAgxWddmProbe.c) on the next paging call at PASSIVE. The names are in PART8-REPORT.md.

## The review of (b): the one exit must not leave a destination's old content reachable

The automated review (MEDIUM, AgxwVirtualApertureNotEstablishedLocked), in the coordinator's relay: "It is fail-open and leaks uninitialized memory. The new exit returns success when the paging root is missing, or after a midway failure (PagingVirtualMidwayFailures), without the bytes being moved. For a VIRTUAL_FILL that VidMm uses to clear an allocation, or a TRANSFER into it, 'success, no byte moved' leaves the destination holding whatever its pages held before: possibly another process's data. The owner mark refuses that process's GPU submits, but not its CPU access. A CPU Lock of the allocation can still read the old contents." It also says that on non-G17, or with no owner to mark, the success is paired with no enforcement at all.

- V5. A FILL or a TRANSFER that is not established reports success, and the allocation's range keeps its old content. The CPU reaches it: this driver has no DxgkDdiLock, so VidMm maps the allocation's own pages for a CPU Lock and no mark of ours can refuse it. Wanted: the range is written through the allocation's own backing pages, never through the unestablished leaf. Those pages are the PFNs of its live ledger entries, placed by each entry's AllocationPageOffset. A FILL writes its own pattern; a TRANSFER writes zero. A page no live entry of the allocation maps is counted (PagingVirtualClearUncovered). Case p8_virtual_left_fill_clears.
- V6. A failure after the first byte reports success with the rest of the range holding old data. Wanted: the rest is written the same way. Case p8_virtual_midway_clears_rest.
- V7. The conversion reaches the legacy (non-G17) backend. Wanted: there it keeps its old behaviour. A missing leaf, an unresolvable allocation, no root and a failure after the first byte stay the refusals they were; no frame-ownership check, no mark, no clear. Case p8_virtual_legacy_unchanged.
- V8. With nobody to mark, the exit must really take the adapter dead by the confirmed-off path, and a destination must still be cleared. Case p8_virtual_unresolved_allocation, which checks the off.

### The coordinator's conditions on V5-V8 (verbatim, in order of weight)

"1. The worst class still outranks the leak. 'The allocation's own backing pages' may be written only while they are the allocation's now: named by a MAP the driver holds at this moment, not unmapped and not under revocation, found through that allocation's own ledger entries and never by a search for the frame. If they are not live, no byte is written anywhere [...] 2. Where the backing is live, do the op itself through that path instead of clearing: the requested pattern for a FILL. Then the FILL really happened and nobody needs marking. Zeros plus the owner mark are for what cannot be done: a TRANSFER-into whose source cannot be read, and the rest of an op that failed midway. 3. Do not rest anything on 'CPU Lock is refused' until the worker shows [...] that our driver is called for a CPU lock of such an allocation at all [...] If it does not, that fallback does not exist, and the midway failure has to be made impossible instead of handled: a mapping window reserved once at adapter start."

How the cases read now:
- V5 (backing live): the FILL is done through the allocation's own live pages, and nobody is marked (p8_virtual_frame_of_another_allocation, p8_virtual_no_leaf_marks_owner).
- V5 (backing unmapped): no byte is written anywhere (p8_virtual_fill_backing_unmapped).
- V5 (TRANSFER not established, at the destination or at the source): the allocation's live pages are zeroed and its owner marked (p8_virtual_transfer_to_another_allocation, p8_virtual_transfer_source_unreadable).
- V6 (a midway failure): it is made impossible in the kernel by a reserved mapping window. What is left is defensive: the rest is zeroed through the backing and the owner marked (p8_virtual_midway_failure).
- V7 (the legacy backend): p8_virtual_legacy_unchanged.
- V8 (with nobody to mark, the adapter goes dead): p8_virtual_unresolved_allocation. Its FILL writes nothing and needs no mark; its TRANSFER takes the adapter dead.
