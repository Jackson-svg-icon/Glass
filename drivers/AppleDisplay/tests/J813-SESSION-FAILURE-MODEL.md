# J813 DCP session (stage 2): failure model

Written before the RTKit compatibility flags and the J813 session core. The
session wakes the live DCP and runs, in Linux's order: RTKit WAKE (INIT,
HELLO, EPMAP, STARTEP of the system endpoints, IOP power, AP power), the 0x20
system endpoint (AFK rings, drained, no EPIC traffic sent), STARTEP 0x2d,
STARTEP 0x37, SET_SHMEM, InitComplete, then the H17G IOMFB client. Reference:
Linux e50ba38 via linux-j813-dcp-startup-spec.md sections 1-2.

## RTKit layer (shared runtime; J813 behaviour behind NTASI_RTKIT_COMPAT_*)

1. Answering a firmware-placed buffer. Linux's DCP rtkit_ops have no
   COPROC_PLACES_BUFFERS flag, so a buffer request carrying an IOVA gets no
   reply on J813. The existing runtime replies (m1n1/J414s behaviour). With the
   flag: record the IOVA and size, send nothing.
2. Rejecting a placed OSLog buffer. Today any OSLog request with an IOVA is
   ERR_BUFFER. With the flag it is recorded like the others.
3. Acking or failing on OSLog log messages. On t8142 Linux deliberately sends
   no ack for OSLog type 2 and ignores types 3..5; the runtime returns
   ERR_PROTOCOL, which would end the session. With the flag: ignore silently.
4. Failing on an unknown syslog/ioreport/crashlog type. Linux only warns.
   With the flag: count and continue. A second crashlog buffer request is
   still a crash.
5. Answering a repeated buffer request with a smaller buffer. Linux replies
   again only for identical geometry and otherwise sends nothing; replying
   with the old, smaller buffer lets the firmware overrun it. With the flag a
   larger repeat is refused without a reply.
6. STARTEP order. Linux starts the advertised system endpoints in ascending
   order (1, 2, 3, 4, 8, 0xa). With the flag the runtime does the same.
7. Layout. ntasi_rtkit_runtime is embedded (through AppleDisplay) in
   AGXW_ADAPTER, whose size and crash-decoder offsets are pinned. The flags
   live in existing padding; the full AppleAgxWddm build proves nothing moved.
8. Existing callers. With the flags zero every existing behaviour is
   unchanged; the existing RTKit tests must pass untouched.

## Session layer

9. CPU_CONTROL written or the CPU stopped: WAKE mode only; no abort path that
   stops the ASC (the J414s fail-stop helper must never be called). The replay
   fails on any CPU_CONTROL write.
10. Application endpoints started out of order or early: 0x20 first, then
    0x2d, then 0x37, and only after both power states are ON.
11. SET_SHMEM word wrong: (dva << 16) | 0x40, DVA from the arena, 1 MiB.
12. The remote allocator (0x2d) answered. Linux never answers it; the
    session drops its messages.
13. AFK rings: GETBUF answered with an arena DVA, INIT_TX/RX accepted, START
    sent once both rings exist; received entries are consumed (rptr advanced)
    so the firmware never blocks on a full ring.
14. A deadline missed: every wait is bounded (1 s per RTKit step and for the
    AFK start ack, as Linux), and the step that timed out is recorded.
15. Any failure after a buffer was handed to the firmware leaves that buffer
    allocated and mapped (never freed while the DCP may use it).

Found while writing the session (added before its code):

16. AFK ring stride. Linux derives the ring header stride from the INIT_TX/RX
    size, (size - bufsz) / 3 (afk_ring_stride, afk.h:120-133), because 26.x
    firmware uses 0x80 on some endpoints; the shared AFK runtime assumed 0x40
    and would refuse the rings. The runtime now takes the stride from the
    firmware (stored in existing padding, layout unchanged), places rptr,
    wptr and data at 1, 2 and 3 strides and rounds entries to it. A 0x40 ring
    behaves exactly as before. Transmit stays limited to 0x40 rings (refused
    otherwise); the J813 system endpoint never transmits.
17. GETBUF before INIT_ACK. Linux ignores RBEP_INIT_ACK and serves GETBUF in
    any state; the shared runtime requires the ack first. The session accepts
    a GETBUF that arrives without it and counts that it did.
18. Buffers the firmware asks for (D451, D452) mapped somewhere other than
    where the reply says, a D201 PIODMA map at a different DVA or onto other
    pages, a D452 DVA without the offset inside its first page, or a D454 /
    D202 that leaves a mapping behind.

## Tests

The RTKit flags are tested in AppleRtkitRuntimeCoreTests.c next to the
existing cases. The session is replayed end to end against a simulated DCP
in tests/AppleDisplayDirectSessionCoreTests.c: the simulated firmware decodes
every mailbox word with its own layouts from the Linux notes, reaches memory
only by walking the T8110 tables the driver wrote (TTBR, L1, L2, L3 and the
subpage window), uses scattered physical pages above bit 40, and starts from
iBoot's tables (boot framebuffer, firmware-placed crashlog and OSLog). Runs:
stride 0x40 with INIT_ACK; stride 0x80 without INIT_ACK; no AFK start ack
(start still completes, as in Linux); no INITIALIZED (bounded failure, every
buffer kept); a busy arena slot in each of the three streams (refused before
any mailbox word). Each full run writes a JSONL transcript of every mailbox
word and IOMFB call when J813_SESSION_REPLAY_DIR is set.

Injected faults, each caught by the replay (2026-11-09, 20 of 20): compat
flags off; placed buffers answered; OSLog not silent; historical STARTEP
order; M1N1 boot (CPU write); 0x37 started before 0x2d; 0x2d answered;
SET_SHMEM DVA off by a page; AFK ring not drained; INIT_ACK required; AFK
stride fixed at 0x40; AFK rptr at +0x40; AFK rptr advanced by 0x40; PIODMA at
another DVA; D452 page offset dropped; D454 leaves the DCP mapping; D202
ignored; arena check skipped; failed start frees the shared memory; an
application endpoint started before the power check.

Not covered offline: the real firmware's timing, which RTKit buffers it
places on J813 (Linux does not record it), the real ring stride, and the
DART TLB flush itself (the simulator counts FLUSH_SID per stream only).
