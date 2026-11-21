# The kernel memory model, as the code is

Design decision 5 (2026-11-21). This states what `km/AppleAgxWddmPaging.c`, the paging core `core/agxw_paging.c` and the parts of `km/AppleAgxWddmMemory.c` they call do today (one tree, commit 74eea55), not what they should do. Tests: `integration/j813-paging-model/` (failure modes in its FAILURE-MODES.md); run with `python3 -I integration/j813-paging-model/run.py --out NEW_FOLDER`.

## Where GPU memory lives

- **Aperture segment** (segment 1, 1 GiB, 262,144 pages of 4 KiB). VidMm backs it with system pages and tells the kernel with MAP_APERTURE_SEGMENT (an MDL) and UNMAP_APERTURE_SEGMENT (a dummy page). The kernel keeps two things. The first is a PFN snapshot, one entry per aperture page, copied from the MDL at map time and set INVALID at unmap. The second is a ledger of at most 4,096 entries, each either live (device, allocation, MDL offset, generation, display reference count) or dummy (a range VidMm took back, with its dummy page). Live entries never overlap. The interval decisions are in the core (`agxw_aperture_map_plan`, `_unmap_plan`, `_apply`); the kernel applies them only after every check has passed.
- **Local segment** (segment 2): the backing-pool partition, translated by `agxw_backing_pool_local_physical`.
- **System memory** (segment 0 in physical addresses): where VidMm places page-table pages that are not in the aperture.

## How GPU virtual memory is mapped

- GpuMmu with CPU-virtual updates. VidMm owns the page-table layout and asks for every entry with UPDATE_PAGE_TABLE in Windows' DXGK_PTE form, always in 4 KiB units. The GPU walks 16 KiB pages, so four Windows entries become one UAT leaf, once the core has proved they are physically contiguous with equal attributes. An upper level is one entry per table pointer.
- **Every table page the GPU walks is a twin.** A twin is a 16 KiB, physically contiguous page that the kernel owns, taken from a fixed reserve of 4,096 (16 slabs of 4 MiB). VidMm's own page is the twin's canonical identity, recorded by its first physical address while VidMm's CPU alias is valid. A parent entry, a root (SetRootPageTable) and a flush target name the canonical address, and the resolver (`AgxwResolveGpuPhysicalAddressLocked`) turns it into the twin.
- An update is a transaction. Every source entry is converted into staging before the first descriptor changes, then committed with aligned 64-bit stores, so a failure never exposes a half-written table. FLUSH_TLB does the per-ASID invalidation after a barrier.

## How it is moved and released

- TRANSFER is a CPU copy (`AgxwMemoryPagingTransferLocked`). VIRTUAL_TRANSFER and VIRTUAL_FILL run on the adapter-global paging context, resolved through the allocation. DISCARD_CONTENT and NOTIFY_RESIDENCY have nothing to do and succeed.
- UNMAP turns the range into a dummy and sets its PFNs to INVALID. A twin whose backing lies wholly inside the range is detached (unbound) but kept in use, because a root or parent may still reach it. A twin whose 16 KiB backing the range cuts makes the unmap refuse before anything changes.
- Neither the unmap nor anything else touches entries that the twins already hold. A leaf written while a range was mapped keeps naming that range's old pages until VidMm sends an UPDATE that invalidates it.
- Standard primaries also have a GPU shadow, copied out to the CPU backing when the job that drew them retires, and two driver-owned snapshot slots for scan-out. Their readiness (`AgxwStandardBackingMutationReadyLocked`) is what "owner busy" means below.

## Who owns each page-table page

- VidMm owns the canonical page and its aperture mapping, from its map to its unmap.
- The kernel owns each twin from the UPDATE that creates it until DestroyProcess of its owner, which happens only after every device and VM reference to it is gone. The one exception: when VidMm recycles a canonical PFN for another process, an unbound twin with no device or VM reference is reclaimed (`agxw_page_table_shadow_owner_action`).
- The GPU only ever walks twins (rule B), never VidMm's pages.

## The rules, and where they stand

- **R1 (rule A). After an unmap, no GPU page-table entry keeps the old page.** FIXED by the revoke (ruling 1); called HOLDS only once the UPDATE path is in the harness (ruling 8).
  - Twins are kept across an unmap and resolve to themselves (a2 PASS). A reused aperture offset never resolves to the old twin (a7 PASS).
  - An unmap, once certain and before its PFN snapshot is cleared, revokes every valid entry of every live twin that names a 16 KiB frame holding one of its pages, flushes the GPU's translation cache (G17: the synchronous TLBI-all; G13/G14: every user ASID), and only then completes; each process that lost a leaf is marked and the leaves are counted (`PagingRevokedLeaves`). A twin whose recorded frame summary shares no bit with the range is skipped; any other live twin is scanned, so the work is bounded by the twins in use (a1, a8, a9, a10 PASS; before the fix a1 kept the old page).
  - The summary is kept by every writer of twin entries: the UPDATE commit and a twin's creation record what they write; the drop path and the revoke write zeros. G17's driver-range writers name driver pages, never aperture pages.
  - Open (desk): a revoked leaf comes back if VidMm evicts and restores that leaf table and a twin is made for it by copying the restored page (FAILURE-MODES A13).
- **R2 (rule B). No resolver path hands the GPU a raw page as a table page.** FIXED in the resolver and its callers (ruling 7, the commit after ac022b1); it is called HOLDS only once the UPDATE path is in the harness (ruling 8).
  - Every caller states its purpose: `AGXW_RESOLVE_LEAF`, `AGXW_RESOLVE_TABLE` (parent entries; 16 KiB only) or `AGXW_RESOLVE_ROOT` (SetRootPageTable and the FLUSH_TLB root). A TABLE request is answered only with a twin, never one recorded as another process's root; with none there is no address (b1, b3 PASS; before the fix b1 returned the raw address and b3 the first PFN). A ROOT request is answered only with a twin that is a root of exactly the requesting process: owned by it and recorded as its root (the twin's `RootOwner`), or the twin its own root record names; a twin found by address alone never is. A LEAF request never looks for a twin and is never journalled as a raw table page (b5 PASS). A bound twin resolves correctly (b2 PASS); the dummy page is never a table (b4 PASS).
  - Root ownership is explicit: a twin becomes a root of exactly one process when the root path binds it for that process or a level-2 update publishes it as that process's root, and it is then released only at that process's DestroyProcess (no other process's prepare reclaims it). Two-process cases, each failing on c5fb2fd: B naming A's root page gets its own fresh twin and A's stays A's (o1, o4); A's root page recycled after A's DestroyProcess as a table of no process is never B's root (o2, o5); an unowned table, B's own non-root table and B's existing twin that a bind would rebind are never published or aimed at, nothing in them changes, and B's devices go into error (o3 three cases, o6); a flush of B's own root targets B's ASID (f4 PASS).
  - A directory entry whose table page has no twin, or whose new child cannot get one because the reserve is exhausted, is written invalid; the other entries are written as asked and the update succeeds; after the commit the event is counted with the drops (`PagingDroppedUpdates`), journalled (detail 25) and the process marked, so its devices' submits are refused (b6 PASS; the commit inside `AgxwUpdatePageTable` between the two is read). Before the fix the contiguous shape wrote VidMm's raw page into the entry and every other shape failed the update (a bugcheck).
  - SetRootPageTable on a root with no twin of the process and no historical match publishes a fresh empty twin, taken from the reserve for that process, zeroed and recorded as its root before it is reachable, and does not poison the adapter. Only a twin freshly made for the request is taken: when the page already has a twin that is not this process's root (one a bind would rebind, an unowned one it would claim), the transaction is aborted. The twin is keyed by the root's canonical page, so VidMm's own UPDATE of that table later fills it; an aperture root with no live page has no canonical page and gets one recorded twin per process keyed by its own address. A later context naming that root gets the same twin because it is recorded as the process's root (no "looks empty" test). A root twin that is neither the desired root nor recorded as the process's root fails closed: nothing published, the process's devices in error. With the reserve exhausted nothing is published and the process is marked instead (r1, r2, r3 PASS).
  - A new twin starts zeroed (AgxwPageTableTransactionPrepareNewLocked, when no VidMm content is given: the root and child paths) or as a copy of VidMm's page (the CPU-shadow path, so an evicted and restored table stays lossless). On an InitialUpdate it is zeroed too: VidMm may have recycled the page from another process, whose entries the driver wrote there; that page is then cleared outside the range the update writes (b7, b8, b9 PASS; before the fix b9 copied the other process's entries into the new twin).
  - FLUSH_TLB on a root that is no root twin of its process invalidates every ASID, binds a fresh empty twin for that root or marks the process, and succeeds (f1, f2 PASS). On G17 (J813) FLUSH_TLB never resolves its root (f3 PASS).
  - Open: every other SetRootFail stage still poisons the adapter (`REFUSALS-FATAL.md` bug 4). The process mark refuses submits on the G17 backend only.
- **R3 (rule C). No paging request Windows is entitled to make is refused.** BROKEN.
  - Every non-success inside BuildPagingBuffer becomes STATUS_GRAPHICS_ALLOCATION_BUSY (Paging.c:4880), on which dxgmms2 bugchecks.
  - Fixed and holding: boot 166's shape, a map after unmaps (c1 PASS); 3,000 random legal maps, unmaps and replays (c2 PASS, snapshot equal to VidMm's view after every step).
  - Refused, each a Windows crash:
    - (fixed, ruling 2: a map or unmap of a busy owner waits at PASSIVE outside DeviceLock, at most 11 s, the firmware's own job timeout (compute install 1 s + dispatch 10 s, core/agxw_g17_compute.h; a later render generation 10 s), re-running the request after each 10 ms wait; if the owner has not cleared, the adapter stops taking GPU work (PagingPoisoned), an unmap revokes its range, and the request completes; c3, c3b, c6, c6b PASS);
    - (fixed in the commit after 909dca9: an exact replay of a live map whose owner is busy is now answered before any owner is asked; c4 PASS);
    - the 4,097th live mapping, because the ledger is full (c5, detail 206);
    - an unmap while the display holds the range (c7, detail 212);
    - an unmap that cuts a 16 KiB table page (c8, detail 213).
  - Operation codes the dispatcher does not handle answer the same fatal status (c9 NOTE lines). Whether Windows sends any of them to this driver is in `REFUSALS-FATAL.md`.
- **R4. An update or unmap that fails changes nothing.** HOLDS where tested: every refused case above leaves the ledger and the snapshot as they were (c2's views stay equal).
- **R5. A twin is never freed while a root or parent can reach it.** HOLDS by construction: detach at unmap, free only at DestroyProcess or by reclaim with no references (a2 PASS; reclaim not driven here).
- **R6. The PFN snapshot equals VidMm's view after every successful map and unmap.** HOLDS (c1, c2).

## Not covered by these tests

The UPDATE_PAGE_TABLE path itself (`AgxwUpdatePageTable`, about 660 lines: leaf preparation, the commit, the drop path that turns a droppable refusal into an invalidation), TRANSFER and the standard-primary copy machinery run as stand-ins in this harness; their rules are read in the code, not tested here. The real `AgxwPrepareTableEntries`, `AgxwFlushTlb` (on a G14 model; on G17 it only notes the flush) and `AgxwSetRootPageTable` (from `km/AppleAgxWddmProcess.c`) are in it since ruling 7.
