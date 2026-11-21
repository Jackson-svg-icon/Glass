# Failure modes: SetRootPageTable charges one process, not the adapter (REFUSALS-FATAL bug 4, boot 178)

Written 2026-11-21 13:56 EST, before the cases (`setroot-cases.c`) and before the code.

## What is being changed

On boot 178 (GPU work off) dwm and the off-screen test both reach DxgkDdiSetRootPageTable for every context. Any of the poisoning stages of `AgxwSetRootPageTable` (km/AppleAgxWddmProcess.c) latches `PagingPoisoned` through `AgxwSetRootFail`. Poisoned, the adapter refuses user flips (Render.c:489-491), context-switch fences (Submit.c:6510-6518), K4 submits (Submit.c:8396) and new contexts (Context.c:141). One process's root then costs every process its device, and dwm loops through TDRs.

The three stages boot 178 did not exclude:

- desired-empty: a SetRoot before the process's first level-2 publish (`process->RootPhysicalAddress == 0`);
- entry count: `NumEntries` other than the root's own entry count;
- backend: `AgxwG17RenderSetRootLocked` refusing NOT_READY (the VM has no assigned TTBAT slot, context or empty root) or PUBLISH_FAILED (the first publication finds the TTBAT slot taken).

The required shape (the coordinator): a failure about one process's root costs that process its device, not the adapter. Desired-empty binds the empty root twin. An entry count other than ours, a backend NOT_READY and a PUBLISH_FAILED mark the process. Adapter poison stays only where the adapter's own state is broken. Every converted refusal keeps a counter that survives to the end-of-boot read.

DxgkDdiSetRootPageTable returns nothing (Microsoft: "Return value: None"), and the targeted context is idle while its root is updated. A failure the driver cannot report has to show later, on that context's own work: its submits are refused with the per-device error. That is the existing process mark (`AgxwProcessNoteDroppedUpdateLocked`), which `AgxwG17RenderBindsDroppedLocked` reads at every G17 submit.

The order of badness (R0): 1. GPU, display or CPU access to memory Windows took back or gave to someone else; 2. a system stop; 3. one process losing its device; 4. an unnecessary refusal.

## S. Ways the change can fail

### Desired-empty (S1-S7)

- S1. The SetRoot still poisons the adapter (today's behaviour), or it is ignored: nothing published, the process not marked, and the GPU later walks whatever TTBAT held. Wanted: the empty root twin bound and published, success, the adapter not poisoned.
- S2. VidMm's raw root page is published instead of a twin. The GPU then walks a page Windows may reuse for anything (R0 1). Wanted: what is published is a driver-owned twin from the reserve, zeroed, owned by and recorded as the root of exactly this process.
- S3. The empty twin is taken twice for the same root: a second SetRoot (another context of the process, or the same one again) takes a second reserve record, and a later level-2 UPDATE fills only one of them. Wanted: the second SetRoot publishes the same twin, the reserve's use unchanged.
- S4. The empty root names a page that already has a twin of another process (that process's root, or a recycled page). The other process's twin is published for this one, rebound or claimed (R0 1, and the other process's root touched). Wanted (corrected 2026-11-21 14:05 EST to rule B's established answer, cases.c o1, which the first version of this line contradicted): what this process gets is its own fresh empty twin, never the other's; the other twin unchanged; the adapter not poisoned; this process not marked.
- S5. No empty twin can be had (the reserve exhausted): the adapter is poisoned, or something is published anyway. Wanted: nothing published, the process marked (rule B's existing outcome), the adapter not poisoned.
- S6. The geometry check (`process->RootEntries != root_entries`, alignment of the desired root) runs on the empty desired root and poisons it, since a process before its first level-2 publish has `RootEntries == 0` as well.
- S7. The bound is not counted, or counted where the end-of-boot read cannot find it.

### Entry count (S8-S12)

- S8. A NumEntries other than ours still poisons the adapter.
- S9. The process is not marked: its later submits run against a root whose size VidMm and the driver disagree on. Microsoft: "GPU should generate invalid fault when a virtual address has a top level page table entry index, which is greater or equal this value"; the J813 root decodes a fixed count, so a smaller count cannot be honoured and a larger one names entries it cannot decode.
- S10. Something is published before the mark (a partial publication), or the root of the process's other VM is changed.
- S11. The wrong process is marked: the check runs before the context's VM and process are known, so no process can be named; or it marks by a stale or guessed VM.
- S12. The mark is not counted, or the counter or its journal line is lost before the end-of-boot read.

### Backend NOT_READY and PUBLISH_FAILED (S13-S19)

- S13. Process.c cannot tell NOT_READY or a taken slot from the adapter-wide failures: today `AgxwG17RenderSetRootLocked` returns STATUS_INVALID_DEVICE_STATE for "no G17 state" and for NOT_READY alike, and STATUS_DEVICE_HARDWARE_ERROR for "session lost" and for PUBLISH_FAILED alike. Either everything is charged to the process (a lost session then looks like one process's problem while every other process keeps submitting into a dead session), or everything poisons (today).
- S14. NOT_READY or a taken slot still poisons the adapter.
- S15. The process is not marked, so its later submits run with TTBAT naming nothing, an old root, or a slot that is not its own.
- S16. A taken slot is overwritten (the first publication replaces what is there). The slot may name another live VM's root or a destroyed device's empty root that a retained job still walks (R0 1). Wanted: the slot unchanged.
- S17. PUBLISH_FAILED is taken as one reason. `agxw_g17_boot_publish_context` and `agxw_g17_boot_replace_context` fail for three causes: the slot taken (ERR_BUSY: one VM's slot), the session not usable (not running, faulted, a CPU crashed: the adapter's own state) and the firmware not releasing the handoff lock (the adapter's own state; the boot session is faulted by it). Charging the last two to the process leaves the adapter running GPU work into a dead session.
- S18. The status that separates the classes collides with another return of the backend, so a lost session is classified as one process's.
- S19. The two marks are not counted separately, or their counters or lines are lost before the end-of-boot read.

### A marked process, and every other process (S20-S25)

- S20. The marked process's next submit is not refused, or is refused with an adapter-wide status, or the refusal path can bugcheck. Wanted: `AgxwG17RenderBindsDroppedLocked` refuses it with STATUS_INVALID_DEVICE_STATE (the per-device error the dropped-update mark already uses).
- S21. Another process's submit is refused (the mark lands on the wrong process, or on the adapter).
- S22. Another process's root changes: its TTBAT slot written, its root twin rebound, released or published for the marked process (R0 1).
- S23. A marked process's in-flight work is faulted or the session lost (an unnecessary refusal of other work, R0 4). The context is idle by the DDI's contract, and a refused SetRoot leaves TTBAT as it was.
- S24. A converted path leaves the device lock held, or returns without its trace terminal (SetRootLastStage stays ENTRY).
- S25. The success counter `SetRootSuccesses` counts a mark, or `SetRootFailures` does not count it.

### What must still poison (S26-S28)

- S26. A broken adapter state stops poisoning: the G17 session lost, the session unusable at a first publication, the context's VM not in the VM table, the VM's process not in the process list. Each is the adapter's own bookkeeping or hardware, not one process's root; with no poison every process keeps submitting into it.
- S27. The kept poison stages are reported without the reason they are the adapter's (each needs one line in the report).
- S28. A kept stage is reachable on the boot-178 path after the change (the report says which are excluded and why).

### Counters and the end-of-boot read (S29-S31)

- S29. The counters live in the adapter structure, whose size is pinned (`_Static_assert(sizeof(AGXW_ADAPTER) == ...)`) and which another worker is changing: the build breaks or two branches collide. Wanted: the counters in the G17 render state, which has no pinned layout.
- S30. The counters are written only to the 64-entry journal ring, and a long boot pushes the lines out before the end-of-boot read. Wanted: the counts written as driver-key values by the journal's own writer (`AgxwG17RenderFlushJournal`), and the marks also journalled at counts 1, 2, 4, ... (desk for the registry write; the harness reads the counters and the journal lines).
- S31. A journal line is written with the device lock held in a way that does registry I/O under the lock. `AgxwG17rRecord` defers the write to a worker when APCs are disabled (desk).

Lines marked (desk) cannot be driven by the harness; they are read.

## Cases (setroot-cases.c, the fifth program `setroot`)

The program compiles the paging program's code (the real Paging.c and Process.c functions) with the real `AgxwG17RenderSetRootLocked`, `AgxwG17RenderBindsDroppedLocked` and `AgxwG17rState` of km/AppleAgxWddmG17Render.c, copied by name. The G17 render state and the boot session's TTBAT are stand-ins carrying the members those functions read; model.c's stand-ins of the two G17 functions are renamed away for this program only.

- s1 desired-empty, a system-memory root page with no twin: S1, S2, S6, S7, S24, S25.
- s2 desired-empty, a second SetRoot of the same root: S3.
- s3 desired-empty on another process's root page: S4, S22.
- s4 desired-empty with the reserve exhausted: S5.
- s5 entry count one more and one fewer than ours: S8-S12, S20-S22, S24, S25.
- s6 backend NOT_READY: S13-S15, S19-S22.
- s7 PUBLISH_FAILED, the slot taken: S13, S14, S16, S19-S22.
- s8 the adapter's own state broken: the session lost, the session unusable at a first publication, the VM not in the table: S17, S18, S26.
