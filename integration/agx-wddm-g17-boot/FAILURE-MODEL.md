# J813 G17 two-processor startup: failure model

Written before the startup implementation, as the workspace rules require for
code tested in isolation. Baseline: AuroraSilicon `6650209` (G17 graph and
42-bit kernel UAT). The reference is public Linux
`e50ba38b24140fc0751b811ea093c8f843bcec76`, `drivers/gpu/drm/asahi/m5/live_boot.rs`
plus the mailbox, RTKit, register and MMU code it calls. The startup is
render-first: no display ownership, no interrupt, no dxgkrnl device creation.

Each item is a way the Windows port could go wrong. The offline replay must
show that each one fails closed, or that it cannot happen by construction.

## Ordering

1. Start GFX before GFX1. Linux starts GFX1 (role 1) first, then GFX (role 0).
2. Publish either initdata root before both RTKit boots finished, before the
   firmware roots were adopted, before the graph was mapped, before the
   secondary root was mirrored, or before G17 gating was enabled.
3. Publish initdata to GFX before GFX1 has acknowledged its own initdata.
4. Send the power-transition-end note (0x89) before both initdata ACKs, or in
   the wrong order (Linux: GFX, then GFX1), or more than once per role.
5. Send the idle-policy note (0x84...0x11) before both control openings
   retired (counters `[[1;3];2]`).
6. Start either ASC before both crash-log views (DATA + 0xa0000, 0x8000 bytes,
   GPU VA truncated to 40 bits) are mapped in the lower kernel VM.
7. Run any part of the G14 sequence on G17: the single-ASC start, the SGX
   start poke, the G14 handoff magic, or the G14 initdata publication.

## Identity and resources

8. Treat the registry profile request as hardware identity. Startup needs the
   Aura/Mu-produced identity (chip 0x8142, board 0x24, Mac17,3, firmware
   RTKit-3255.160.4) bound to the current boot, not a driver-key DWORD.
9. Use an ASC wrapper or IOP VBAR whose base or size differs from GFX
   `0x582600000/0x88000`, `0x582050000/8` or GFX1 `0x582e00000/0x88000`,
   `0x582850000/8`, or swap the two roles.
10. Accept firmware DATA regions whose size differs from GFX `0x134000` or
    GFX1 `0x130000`, or that are not 16 KiB aligned.
11. Map MMIO or touch hardware before all resources are admitted.
12. Assume guest physical equals host physical without proof. The GPU sees
    host physical addresses; a non-identity stage-2 mapping would point the
    firmware at the wrong memory.

## Transport

13. Treat a send that times out on a full FIFO as delivered, or retry it.
14. Accept an ACK on the wrong endpoint, from the wrong role, or with a
    payload other than `0x0009000000000000`.
15. Loop forever. Every wait is bounded: Linux uses 200 x 10 ms for each
    initdata ACK and 1000 x 1 ms for the control openings and idle policy.
16. Ignore a firmware crash report or a nonzero drained report while waiting.
17. Drop or reorder RTKit system-endpoint traffic (crash log, syslog,
    ioreport, oslog buffer requests) for one role while servicing the other.
18. Hand the firmware a buffer address in the wrong form (DVA vs physical,
    the 40-bit mask) or a buffer that is not mapped for the firmware.

## UAT

19. Overwrite the firmware-published roots instead of adopting them, or
    adopt roots that changed between adopt and confirm.
20. Forget to mirror the secondary root (0x40000 into the page-table area),
    or mirror it before the graph is mapped.
21. Publish a PTE without the cache-visibility step, or leave a stale TLB.

## Lifetime

22. Free, unmap or reuse anything the firmware may still read after either
    CPU started. A stop request, RUN clearing, an ACK or a timeout does not
    prove DMA quiescence: on any failure after the first CPU start, retain
    every allocation, mapping and transport until reboot.
23. Let the driver image unload while firmware can still write retained
    memory, or report success after a partial startup.
24. Restart the startup in the same boot. A second attempt needs a reboot.
25. Record success without the full evidence trail: every stage, both roles,
    the counters, and the first failure if any, persisted before return.

## Out of scope for this slice

Interrupt routing, scheduling, job submission, completion, display, UMD,
dxgkrnl device creation and TDR recovery. The adapter stays inert toward
dxgkrnl apart from the startup result.

## No-boost performance policy (2026-11-09, after boot 63)

On J813 under Windows, GFX1's utilization controller boosts around the job
(0x3000209 state 4-25, 0x300021d logging its 74 % target) and the fragment
pass then never reaches end-of-render; Linux never boosted. Laid against
Asahi's named G13 HwDataA fields, shared +0x5d68 is perf_tgt_utilization
(74), +0x5d70 perf_boost_min_util (90), +0x5dcc perf_tgt_utilization_2
(74). An opt-in policy raises all three to 100 so the controller has no
reason to leave the base state. Written before the code.

P1. Patch any other word (performance tables, thermal or power limits), or
    these words unless they hold exactly the generated 74, 90 and 74
    (refuse the startup otherwise).
P2. Patch after the firmware may have read them: only between the graph
    build and the first initdata doorbell, as the trace flags are.
P3. Accept a policy value other than native (0) or no-boost (1), or lose
    which one was applied.

## Submission trace classes (2026-11-09, after boot 65)

Boot 65 held the CLPC DCS 7 / fabric 4 floor (honoured by the PMC; before
it, no agent was enabled on any rail), and GFX1 did not boost, yet the
fragment stage again drew every pixel and never reached end-of-render. The
boost was a consequence of the stall. Linux traced its first correct
triangle with m5_fw_trace=515 (0x203): queue setup 0x40, per stage 0x47
start, 0x43 dispatch, 0x2a/0x2b hardware event, 0x10a, 0x48 return. The
same classes on J813 show where the fragment stops.

T1. Accept trace bits other than power (0x1), submission (0x2) and
    recovery (0x200), or the power/submission classes outside an armed job
    probe (they need continuous draining, which only the probe does).
T2. Lose the sequence to the periodic records: 0x105 / 0x106 (processing
    loop) and 0x3000247 (GFX1 tick) are counted, not kept, so the channel-1
    ring (now 256) holds one job's flow; every record is still counted.
