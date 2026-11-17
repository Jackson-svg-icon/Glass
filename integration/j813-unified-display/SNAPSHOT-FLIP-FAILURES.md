# Standard-primary snapshot flips: failure list (fix (b), before code)

Written 2026-11-17, before any code for the fix. Scope: the J813 unified owner's
standard (CPU-written) primary on the DCP v3 path. Ruled design (b): the two
snapshot slots are each mapped into the scanout DART once. On every present,
the primary is recopied into the slot that is neither on screen nor pending,
and that slot is presented. D590 frees the other slot. No DART work per present.

## What today's code does (the defect)

DWM on WARP presents by blt into one shared primary. The address never
changes (Display.c:3874-3892). After each executed blt,
AgxwDisplayQueueFlipForBlt queues a flip of the same allocation, called from
Completion.c:4123, Submit.c:6888, Display.c:1233 and Display.c:3163. The flip
worker resolves it in AgxwDisplayGetOrMapSurface (Display.c:2788). That
function's 8-entry cache is keyed on (allocation, primary address)
(Display.c:2036-2071), and a hit skips MapScanout and
AgxwReferenceDisplayPhysicalPagesLocked. The standard snapshot copy
(AgxwStandardSnapshotAcquireLocked, Memory.c:12808) therefore runs only on a
miss, and a hit re-presents the old snapshot. The hit path resyncs only
FallbackBacked surfaces, and that resync writes into the one backing the panel
is scanning. Each cached surface also keeps its slot until it is evicted.
AgxwDisplayAllocationNeedsSnapshot (Memory.c:12797) has no caller.

## Failures

SF1. Stale re-present. A same-allocation flip after a blt shows the frame
     copied at the first map. Required: every present of a standard primary
     shows the primary's bytes as of that present.
SF2. Slots tied to allocations. With two slots, a third standard allocation
     (a three-buffer chain) gets STATUS_DEVICE_BUSY forever. Required: slots
     belong to the cache, not to allocations. Any number of standard primaries
     alternate over the two slots.
SF3. A copy into a slot the DCP may be scanning. Required: refill only a slot
     whose v3 token QuerySurfaceRetired reports retired. The scanout core's
     rule (ScanoutCore.c:257-268) is: retired, not current, and not the
     previous or target of a pending present. The slot must also not be the
     KMD's DisplayPendingPresent.Surface. Both checks apply. Otherwise
     STATUS_DEVICE_BUSY with nothing copied.
SF4. D590 late or never. With no free slot the present is refused BUSY:
     nothing is copied, nothing is released by time, and no third slot is
     taken. The current frame holds, and the next present after the D590
     proceeds. The 40 ms flip wait is unchanged.
SF5. DART work per present. Required: MapScanout runs once per slot, on first
     use; a refill calls neither MapScanout nor UnmapScanout. Present itself
     does no DART work (ScanoutCore.c:204-256). Steady state for any number of
     presents: exactly 2 MapScanout and 0 UnmapScanout, so dart_moved is
     evaluated only at those two maps.
SF6. First presents before both slots are mapped. Present 1 maps slot A on
     the miss path. Present 2 (A on screen) maps slot B. Present 3 refills
     whichever of A and B is retired. If mapping B fails, the present fails
     with the map status and A stays on screen.
SF7. Partial copy (a source span fails to map mid-copy). The slot is retired,
     so partial bytes are never presented. The present fails and the slot's
     owner and references stay as they were: ownership moves only after every
     byte is copied.
SF8. Lease accounting on refill. The new allocation's display reference and
     snapshot owner lease are taken, and the old ones released, exactly once
     each. The old allocation stays valid until its lease is released. No
     leak and no double release across many refills.
SF9. Destroyed allocation whose bytes sit in a slot. The destroy reaper does
     not unmap slot surfaces (that would be DART work and a third map). The
     destroyed allocation's reference and lease are released at that slot's
     next refill, or at flip finalize or eviction, so at most two destroyed
     primaries are deferred. A destroyed allocation is never read: the copy
     reads only the allocation being presented, whose view reference refuses
     DestroyPending.
SF10. LRU eviction of a slot surface (when non-standard surfaces need cache
     entries). This follows the existing rule: only when retired. It unmaps
     and frees the slot, and the next standard present maps it again. Not
     expected in H1, where every primary is standard; counted, not refused.
SF11. A standard primary taking the ordinary cache-hit path. Required: the
     snapshot decision runs before the hit loop, so a standard primary never
     matches by (allocation, address).
SF12. Byte exactness. The slot holds exactly the primary's first length bytes
     (stride x height) at copy time; nothing from the previous owner remains
     within length.
SF13. Size mismatch. A slot's page count is fixed when the pool is provisioned
     (Memory.c:1835-1852). A present whose length needs more pages than the
     slot holds is refused with STATUS_INVALID_PARAMETER and nothing copied.
     A smaller length refills only its own pages.
SF14. Stale references. Each refill gets a new snapshot generation, and a
     reference from an older generation can never release the slot
     (Memory.c:14165-14170 rule kept).
SF15. Locking. The refill runs under DeviceLock at PASSIVE in the flip worker,
     as the acquire does. QuerySurfaceRetired runs outside DeviceLock, as in
     AgxwDisplayEvictRetiredSurface.
SF16. Mode or stop teardown. Slot surfaces are released by the existing
     teardown (flip finalize: unmap after exact retirement, then release
     pages), which returns both slots to free.

## Evidence correction

FP9's first evidence (run-standard-scanout.py, standard-scanout-00) did not
exercise the real flip worker or its surface cache: its glue mapped and
unmapped a snapshot per present, which the driver never does. The acceptance
workflow for this fix drives the real AgxwDisplayGetOrMapSurface and flip
worker with a modelled DCP. It is written by another worker in its own
worktree, against this list.
