# Failure modes for the kernel memory model's rules (written before the tests)

Design decision 5. For each rule: the ways the code could break it, each with the Windows sequence (or the internal state) that would show it. The tests in this folder (cases.c) drive the real code of `km/AppleAgxWddmPaging.c` (functions taken from the file's text, unchanged) and `core/agxw_paging.c` through these sequences against a stand-in for VidMm. A line marked (desk) cannot be driven without the hardware or more of the kernel than the stand-in carries; it is read instead.

## Rule A. After an unmap, no GPU page-table entry keeps the old page

A page that Windows takes back (an aperture unmap, an eviction, a move) is never again reachable through any GPU page-table entry, any table pointer or any cached translation of ours.

- A1. VidMm unmaps an aperture range whose pages back user leaves without first sending UPDATE_PAGE_TABLE invalidations for those leaves. The leaves still name the old physical pages. Today the code relies on VidMm invalidating first (hand-over note, (e) 2). Sequence: map aperture range R for allocation X; UPDATE leaves of VA V to R's pages; UNMAP R; (no UPDATE of V); read the leaf for V.
- A2. An unmap detaches a table twin (AgxwDetachPageTableShadowsForUnmapLocked) while a parent entry or a root still points at that twin's hardware page. Sequence: table page T in aperture range R, its twin live, parent P points at the twin; UNMAP R; read P.
- A3. A partial unmap cuts a 16 KiB table page (four 4 KiB WDDM pages): one or more 4 KiB parts leave, the twin keeps entries made from them.
- A4. An UPDATE that Windows sends to move a leaf to new pages is dropped (AgxwUpdatePageTableDropLocked) and the old leaf is left valid instead of invalid.
- A5. A FLUSH_TLB after an invalidation targets the wrong ASID or none, and the GPU keeps a cached translation to the old page. (desk: the TLBI itself is hardware.)
- A6. A driver-private mapping (snapshot slot, DMA twin, driver range) still names pages of an allocation that Windows evicted or moved. (desk for the display side.)
- A7. A remap of the same aperture offset to a new MDL leaves the twin bound to the previous generation and the resolver still returns the old hardware page.

Added 2026-11-21 for ruling 1 (revoke a range), written before the cases a8-a10:

- A8. The revoke misses a leaf that names a page of the range: the leaf names the 16 KiB frame holding the page (any of its four 4 KiB pages), sits in another process's twin, in a twin made by copying VidMm's page (no write through UPDATE ever recorded it), or in a twin whose record of what its leaves name is stale.
- A9. The revoke invalidates an entry that does not name the range: a leaf of a neighbouring allocation that stays mapped, a table pointer (a twin), a driver page.
- A10. The revoke runs before the unmap is certain (an unmap refused afterwards has changed twins, against R4), or after the PFN snapshot is cleared (it has nothing to compare with).
- A11. The GPU's translation cache is not flushed after leaves were revoked, or the flush comes after the unmap has completed. On G17 the flush is the synchronous TLBI-all (AgxwG17RenderNoteFlushTlb); on G13/G14, every user ASID.
- A12. A revoked leaf leaves no trace: the process whose leaf it was is not marked (its VA space now has a hole VidMm does not know about), the event is not counted.
- A13 (desk). A revoked leaf comes back when VidMm evicts and restores that leaf table: the restored copy of VidMm's page still holds it, and a twin made for it by a non-initial UPDATE copies it.

## Rule B. No resolver path hands the GPU a raw page as a table page

Every table pointer the kernel writes for the GPU (parent entries, roots, the flush target) names a 16 KiB physically contiguous page that the kernel owns and fills: a twin. Never VidMm's 4 KiB page, never the first of four discontiguous pages.

- B1. System segment (SegmentId 0), 16 KiB request, no twin found for the canonical first PFN: AgxwResolveGpuPhysicalAddressLocked returns the raw address (Paging.c:1558).
- B2. Aperture segment, 16 KiB request, no twin bound, or bound to another aperture page, or another generation: the code journals "raw table page" and returns the first PFN if the four are contiguous (Paging.c:1643-1687).
- B3. SetRootPageTable or FLUSH_TLB names a root whose twin was never prepared.
- B4. A dummy page (UNMAP's 4 KiB filler) is asked for as a 16 KiB table: refused today (Paging.c:1616), correct; must stay so.
- B5. The twin reserve (4,096 twins) runs out and a new table page gets no twin.

Added 2026-11-21 for the coordinator's ruling 7 (an explicit TABLE or LEAF purpose from every caller; a TABLE request with no twin never yields an address), written before the cases b5, b6, r1-r3, f1 and f2:

- B6. The resolver decides "table or not" from the length alone (16 KiB means table). A caller that asks for a table pointer at another length, or with no stated purpose, gets the leaf rules (the raw page); a caller whose purpose is not one of the two is answered at all.
- B7. A LEAF request is answered with a twin. A 16 KiB system-segment leaf whose page is some twin's canonical page would hand the GPU a kernel-owned table page as data, which a user mapping could then write (its own page tables). A 16 KiB aperture leaf over a table page is journalled as a "raw table page" and, with a bound twin, answered with the twin. Sequence: a twin exists for canonical page X; resolve X (segment 0) and its aperture offset as LEAF at 16 KiB.
- B8. A directory entry whose table page has no twin to be had (the B1 or B2 shape through AgxwPrepareTableEntries, or the child path's twin cannot be made because the reserve is exhausted, B5) fails the whole UPDATE. Read in the code (979f2bf): AgxwPrepareTableEntries returns STATUS_CONFLICTING_ADDRESSES (or the child path's STATUS_INSUFFICIENT_RESOURCES with detail 188); AgxwUpdatePageTable aborts the table and leaf transactions and returns it with detail TABLE (18), or as is when the detail is already 181 or above; the dispatcher hands it to AgxwUpdatePageTableDropLocked, which keeps the failure because AgxwUpdateDroppableLocked admits level 0 only; AgxwPagingFailClosed answers STATUS_GRAPHICS_ALLOCATION_BUSY and dxgmms2 bugchecks. Wanted: that entry staged invalid (0, so 0 in VidMm's canonical copy and in the twin), every other entry as asked, success, the event counted and journalled after the commit, and the process marked (its VA space has a hole VidMm does not know about, as with a dropped leaf, FAILURE-MODES-singlepage.md D4).
  - Corrected after b6 ran against 979f2bf (commit ac022b1): the B2 shape over four contiguous pages does not fail the update. The resolver answers it with VidMm's raw first page, and AgxwPrepareTableEntries writes that page into the directory entry (b6 saw entry 0xd00000003: VidMm's page 0xd00000000 as a table pointer, only journalled). Over discontiguous pages, an unmapped offset or a dummy, and for the child path with the reserve exhausted, it fails as described above.
- B9. The invalidation is counted before the commit (an update that then fails for another reason still counts it), counted more than once per update, or not counted; or a valid entry next to it is lost.
- B10. SetRootPageTable names a root with no twin and no historical match. Read (979f2bf): the resolver returns the raw page (segment 0) or fails (aperture); the raw page never equals the process's desired root, so either way AgxwSetRootFail runs and AgxwPoisonPaging poisons the adapter: every later submit of every process is refused until reboot (REFUSALS-FATAL.md bug 4). Wanted: a fresh empty twin from the reserve published as that context's root (the GPU walks an empty table and faults), the adapter not poisoned, the process not marked.
- B11. The same with the reserve exhausted. Wanted: nothing published, the adapter not poisoned, the process marked so its devices' submits are refused (a per-device error).
- B12. The "empty" root twin is not empty (a reused record with old entries), is not owned by the process, is a second twin for an identity that already has one, or (an aperture root with no live PFN, which has no canonical identity) repeated SetRoots take a new twin each time and drain the reserve. A second context of the same process naming the same root gets another answer: it now resolves to that empty twin, which is not the process's desired root, and the RESOLVED_MISMATCH check poisons the adapter.
- B13. FLUSH_TLB's root has no twin. Read (979f2bf): the raw page (segment 0) becomes the flush target, which no VM has, so the targeted flush invalidates nothing. Wanted: never a raw page, every ASID invalidated, success; an empty twin bound for the root, or with the reserve exhausted the owner marked. On G17 (J813) FLUSH_TLB returns before the root is resolved (every ASID, always); this path runs on the G13/G14 backends only.

Added 2026-11-21 after the automated security review of c5fb2fd and the coordinator's ownership criteria (written before the cases o1-o6; two processes, A and B):

- B14. The root path publishes a twin that is not this request's own fresh one. Review finding 1, on c5fb2fd: AgxwBindEmptyRootTwinLocked returns whatever AgxwPageTableTransactionPrepareShadowLocked finds for the canonical page: an existing twin of the process that it rebinds (with whatever entries it holds), or an unowned twin it claims. SetRootPageTable then publishes it as the process's root. Sequence: B owns an unbound twin for an aperture table page that BindProvisional never binds (the page is mapped with an allocation handle); SetRoot B names that aperture page.
- B15. Review finding 2, on c5fb2fd: AgxwPageTableTwinEmptyLocked accepts any twin that merely looks empty, with no owner check. The owner-qualified lookup falls back to an unowned twin for any process, so an empty unowned table (one VidMm made with no process, or a recycled page) becomes B's root. Sequence: an unowned, all-invalid twin for page Y; SetRoot B names Y.
- B16. A twin found by address alone is accepted as a root, or as a table pointer, for a process that does not own it: the TABLE lookup's unowned fallback; a lookup with no process (hProcess NULL) takes a twin of any owner, a process's root among them; a FLUSH_TLB root resolved to an unowned or a non-root twin aims the targeted flush at it.
- B17. A process's root twin is released before that process's DestroyProcess: another process's prepare of the same canonical page reclaims it (agxw_page_table_shadow_owner_action answers RECLAIM when the owner has no device or VM reference), while the owner lives and its root record still names it. Sequence: A's root twin for page X, A without devices; SetRoot B (or FLUSH_TLB B) names X.
- B18. A root request that fails these checks changes the tables (a partial bind: the existing twin claimed, rebound or given a new generation, a reclaim applied), has an adapter-wide effect (AgxwPoisonPaging), or yields a raw address. Wanted: nothing changed, the requesting process's devices in error.
- B19. After A's DestroyProcess, A's root page is recycled (VidMm reuses X for a table of no process, made from the twin record A's twin had): a root request of B for X must not get that table, and nothing B gets may hold A's old entries.

Added 2026-11-21 for the coordinator's B-1 to B-3 (written before the cases b7, b8 and b9):

- B20. A new twin is reachable before its 16 KiB are cleared, or a reserve record that held entries is handed out again with them. Read at 8cee6d6: AgxwPageTableTransactionPrepareNewLocked (Paging.c:1172-1177) zeroes the twin when no VidMm content is given (the root and child paths) and otherwise copies VidMm's canonical page. AgxwPageTableTransactionPrepareShadowLocked makes a new twin only through it (1247). The commit makes it reachable afterwards (1417-1419). Release also zeroes (AgxwPageTableShadowDiscardBacking, 276). Sequence: an empty root twin taken from a record that held entries is checked at the moment SetRoot publishes it.
- B21. SetRoot of B publishes something of A's through the historical root record: the address is the aperture page where A's root twin was bound before an unmap, with A alive or after A's DestroyProcess.
- B22. B's directory entry points at a twin that still holds A's entries. Child path (B's parent entry names canonical page X, whose twin is A's ordinary non-root table): the lookup is owner-qualified, so B gets its own fresh twin, or A's twin is reclaimed (when A has no device or VM reference) and B's new twin is zeroed. CPU-shadow path: VidMm recycled X to B, and B's first UPDATE of the table at X makes B's twin by copying VidMm's canonical page, which still holds the hardware-format entries the driver wrote there for A; a later B parent entry naming X then points at a twin with A's entries. States: A alive with the table in use; A alive having dropped it; the page recycled to B (after A's DestroyProcess).

## Rule C. No paging request Windows is entitled to make is refused

dxgmms2 accepts only STATUS_SUCCESS and a genuine STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER from DxgkDdiBuildPagingBuffer; anything else bugchecks (0x10E or 0xB; Paging.c:4872-4880). Every non-success of the operation switch reaches AgxwPagingFailClosed.

- C1. MAP_APERTURE_SEGMENT after unmaps of neighbours (boot 166: operation 5, 0xC0000184). Believed fixed by 651cd1b; must stay fixed for every interleaving.
- C2. MAP refused because the new allocation's owner is busy (detail 200), a live overlap's owner is busy (202), an overlap is not an exact replay (203), a live overlap among others (204), the ledger is full (206).
- C3. UNMAP refused because a live entry's owner is busy (211), the display holds a live entry (212), the shadow preflight finds a table page cut or the transaction in use (213), the ledger is full (216).
- C4. UPDATE_PAGE_TABLE refused and not droppable.
- C5. FLUSH_TLB refused.
- C6. TRANSFER, VIRTUAL_TRANSFER or VIRTUAL_FILL refused (no process for the system context: STATUS_INVALID_HANDLE).
- C7. An operation the driver does not implement (anything not in the switch) returns STATUS_NOT_SUPPORTED.
- C8. A request without a DMA buffer that is not a CPU-virtual UPDATE (Paging.c:4939-4945).
- C9. The adapter is not ready (reset, stop, a poisoned paging state) when VidMm pages.
- C10. A request at raised IRQL (Paging.c:4901).

Added 2026-11-21 for ruling 2 (a busy owner), written before the cases c3b and c6b:

- C11. A map of a busy owner's allocation (detail 200) or an unmap of a busy owner's range (211) is refused: a bugcheck. Wanted: a wait at PASSIVE, outside DeviceLock, bounded by the firmware's own job timeout, the whole request re-run from its arguments after each wait.
- C12. The wait is unbounded, holds DeviceLock, or carries a decision across the unlock (the ledger, the twins or the owner may change while the lock is free).
- C13. The owner never clears (a quarantined primary after a GPU fault keeps its references for the boot, REFUSALS-FATAL.md bug 2): wanted, once the bound has passed, the adapter stops taking GPU work, an unmap revokes its range (rule A), the request completes, success.
- C14. The owner clears within the bound: the request completes as usual and the adapter is not stopped.

Added 2026-11-21 for ruling 3 (the display's hold), written before the case c7b:

- C15. An unmap of a range the display holds (a scan-out reference on the ledger entry, detail 212) is refused: a bugcheck. Wanted: a wait outside DeviceLock bounded by one frame (the active refresh's period, or one frame at 24 Hz when it is not known), the request re-run after each wait, then completion. Never a refusal.
- C16. Completing it leaves the display's later release decrementing some other mapping. The release finds its entry by the mapping generation, which a dummy never has (0) and no later map reuses, so a stale release must match nothing.
- C17. The cached mapping is not dropped: the scan-out surface cache keeps the surface mapped in the display's DART until the flip worker evicts it; the panel may show those pages until the next flip (a read, never a write). The cache belongs to the flip worker and is not touched from the paging path (desk).

## Which case drives which failure mode

- A1: a1_unmap_leaves_old_page. A2: a2_unmap_keeps_twin. A7: a7_remap_new_pages_same_offset. A3-A6: not driven (A3 is c8; A4 needs the UPDATE path; A5 and A6 are desk). A8, A9, A11, A12: a8_revoke_every_naming_leaf (two processes; a copied twin; a neighbour and a table pointer that must survive). A10: a9_revoke_only_when_unmap_completes. A11 on G14: a10_revoke_flushes_every_asid. A13: desk.
- B1: b1_system_table_without_twin. B2: b3_aperture_table_no_twin (b2_aperture_table_bound_twin is the good case). B4: b4_dummy_as_table. B6, B7: b5_leaf_16k_never_twin. B8, B9: b6_table_entry_written_invalid (the real AgxwPrepareTableEntries and the after-commit note; the commit between them, inside AgxwUpdatePageTable, is read until the UPDATE path joins the harness, ruling 8). B3, B10, B12: r2_set_root_no_twin (the real AgxwSetRootPageTable; r1_set_root_twin is the good case). B5, B11: r3_set_root_reserve_exhausted, and b6 for the child path. B13: f1_flush_root_no_twin, f2_flush_root_reserve_exhausted (the real AgxwFlushTlb on a G14 model). B14-B19, two processes: o1_set_root_other_process_twin (B17; A's empty root twin offered to B), o2_set_root_after_owner_destroyed (B19, B15), o3_set_root_unowned_table (B15, B16), o3_set_root_own_non_root_table (B16, B18), o3_set_root_rebound_twin (B14, B18); the same through FLUSH_TLB: o4_flush_root_other_process_twin, o5_flush_root_after_owner_destroyed, o6_flush_root_non_root_tables (B16, B18, B19). B20: b7_new_twin_zeroed. B21: b8_set_root_other_process_history. B22: b9_directory_names_other_process_table (the real AgxwPrepareTableEntries and AgxwPageTableTransactionPrepareCpuShadowLocked).
- C1: c1_map_after_unmaps, c2_random_legal_walk. C2: c3_map_owner_busy, c4_replay_owner_busy, c5_ledger_full. C3: c6_unmap_owner_busy, c7_unmap_display_holding, c8_unmap_cuts_table_page. C7: c9_operation_codes (recorded, not judged). C4-C6, C8-C10: not driven (stand-ins). C11, C13: c3_map_owner_busy, c6b_unmap_owner_never_clears. C12: the lock depth is checked after every request, and the model's owner changes only while the lock is free. C14: c3b_map_owner_clears. C15: c7_unmap_display_holding (never cleared), c7b_unmap_display_hold_clears. C16: c7's stale release. C17: desk.
