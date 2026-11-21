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
- B1: b1_system_table_without_twin. B2: b3_aperture_table_no_twin (b2_aperture_table_bound_twin is the good case). B4: b4_dummy_as_table. B3, B5: not driven.
- C1: c1_map_after_unmaps, c2_random_legal_walk. C2: c3_map_owner_busy, c4_replay_owner_busy, c5_ledger_full. C3: c6_unmap_owner_busy, c7_unmap_display_holding, c8_unmap_cuts_table_page. C7: c9_operation_codes (recorded, not judged). C4-C6, C8-C10: not driven (stand-ins).
