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

## Which case drives which failure mode

- A1: a1_unmap_leaves_old_page. A2: a2_unmap_keeps_twin. A7: a7_remap_new_pages_same_offset. A3-A6: not driven (A3 is c8; A4 needs the UPDATE path; A5 and A6 are desk).
- B1: b1_system_table_without_twin. B2: b3_aperture_table_no_twin (b2_aperture_table_bound_twin is the good case). B4: b4_dummy_as_table. B6, B7: b5_leaf_16k_never_twin. B8, B9: b6_table_entry_written_invalid (the real AgxwPrepareTableEntries and the after-commit note; the commit between them, inside AgxwUpdatePageTable, is read until the UPDATE path joins the harness, ruling 8). B3, B10, B12: r2_set_root_no_twin (the real AgxwSetRootPageTable; r1_set_root_twin is the good case). B5, B11: r3_set_root_reserve_exhausted, and b6 for the child path. B13: f1_flush_root_no_twin, f2_flush_root_reserve_exhausted (the real AgxwFlushTlb on a G14 model).
- C1: c1_map_after_unmaps, c2_random_legal_walk. C2: c3_map_owner_busy, c4_replay_owner_busy, c5_ledger_full. C3: c6_unmap_owner_busy, c7_unmap_display_holding, c8_unmap_cuts_table_page. C7: c9_operation_codes (recorded, not judged). C4-C6, C8-C10: not driven (stand-ins).
