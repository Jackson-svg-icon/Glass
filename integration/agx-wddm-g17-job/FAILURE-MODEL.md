# J813 G17 first render job (native triangle): failure model

Written before the job runtime, as the workspace rules require. Reference:
public Linux `e50ba38b24140fc0751b811ea093c8f843bcec76` (m5/live_boot.rs
submit_application, m5/resources.rs 250-492, m5/resources/*, mmu/m5_context.rs)
and the J813 hardware log of 2026-09-12 (first job of a fresh session, native
triangle, RGBA SHA-256 `ce4e527e…a13`). The job runs once, synchronously,
inside the armed probe after the startup reached RUNNING.

## Input (private bundle, local only)

1. Load a bundle that is not the expected one: wrong size, magic, version,
   page size, dimensions, stride, pixel VA, FNV-1a-64 or SHA-256. The driver
   must also check the SHA-256 the operator armed it with.
2. Accept a page outside the two user windows, a misaligned or duplicate VA,
   a permission other than read-only/read-write, or output pages that are not
   read-write and pre-filled with 0xa5.
3. Compile the bundle into the driver, commit it, or leave a copy in any
   repository. It is read from a local file at test time only.

## User VM and context 5

4. Use a TTBAT context other than the lowest free application slot (5), or
   point its upper root at the kernel root instead of a private empty page.
5. Map user pages global, or with protections other than the Linux user
   leaves (read-only `pa | 0x0080_0000_0000_0C8B`, read-write
   `pa | 0x00C0_0000_0000_0C8B`).
6. Place driver objects without 0x8000 alignment or without their unmapped
   trailing guard pages, or overlap the bundle's pages.
7. Publish TTBAT[5] before the queues are installed, or after the draw
   producer moved; skip `dsb sy; tlbi aside1os (5 << 48); dsb sy`.
8. Add lower-root aliases (job graph, SKSM rings) without invalidating every
   context that names the lower root (contexts 0 and 1).

## Records

9. Encode any firmware record differently from Linux. The encoders are
   checked byte for byte against the unchanged public Rust separately; the
   runtime must feed them exactly the triangle parameters plus the
   drm.rs:331-359 adjustments and the graphics_job.rs overrides.
10. Point the TA and fragment queue states at different job lists.
11. Reuse a non-zero SKSM entry slot or command-pointer item.

## Sequence and completion

12. Install before the job graph and descriptor tables exist, or publish the
    draw before install completed (outer `[2,2,2]`, inner `[[1,1,1],[1,1,1]]`,
    registration in the firmware DATA view as logged on J813).
13. Treat counters alone as completion. Completion also needs submitted and
    completed 2/2, linked 0, job list `[0, list]`, stamps 0x100/0x100 and the
    0xc00 event bits from role-0 report channel 0, type 1.
14. Ignore a type-4 report, a crash notification or a timeout while waiting;
    loop without a bound (install 1 s, draw generation 1 up to 200 s at 1 ms).
15. Mistake the unsolicited EP 0x20 `0x0042000000000000` for an error.

## Lifetime and evidence

16. Free, unmap or remap anything after publication. Any failure after
    publication stops both CPUs (GFX then GFX1) and retains everything.
17. Run the job twice in one boot, or from an unarmed start.
18. Report success without the pixel oracle (18,432 foreground, 47,104
    background, 0 unexpected, 0 wrong) and the RGBA SHA-256 matching the
    Linux hardware output.
