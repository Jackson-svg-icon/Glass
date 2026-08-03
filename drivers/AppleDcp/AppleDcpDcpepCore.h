/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DCP_DCPEP_H
#define NTASI_APPLE_DCP_DCPEP_H

/*
 * Classic Apple DCP "dcpep" full-RPC endpoint, host-testable codec.
 *
 * dcpep is RTKit application endpoint 0x37 (proxyclient/m1n1/fw/dcp/client.py:11
 * `0x37: DCPEndpoint`). Unlike the AFK/EPIC endpoints (0x20-0x2f, modeled in
 * src/apple-afk-core) and the "iboot" swap interface built on top of AFK
 * (endpoint 0x23, src/apple-dcp-iboot-core), dcpep has **no C implementation
 * in m1n1** -- it exists only in the MIT-licensed Python proxyclient tooling
 * (repos/m1n1/proxyclient/m1n1/fw/dcp/dcpep.py, ipc.py, manager.py, client.py).
 * This module is a byte-exact port of dcpep.py's wire encoding, pinned
 * against drivers/AppleDcp/README.md SS2.6 and SS5.4 (worked test vectors).
 * All source citations below are `dcpep.py:NN` unless another file is named.
 *
 * ---- Two message layers ----
 *
 *  1. A 64-bit RTKit doorbell payload (the same "one message = 64-bit
 *     payload + endpoint byte" RTKit model every other endpoint uses,
 *     src/apple-rtkit-core), with a 4-bit TYPE field in bits[3:0]
 *     (`class DCPMessage(Register64): TYPE = 3, 0`, dcpep.py:11-12) selecting
 *     one of three sub-formats: SetShmem (TYPE=0, sent once at init to hand
 *     DCP the shared-memory region's DVA), InitComplete (TYPE=1, DCP->AP),
 *     and Msg (TYPE=2, every call/callback/ack after that).
 *  2. Inside the shared-memory region the SetShmem message points at
 *     (0x100000 bytes, dcpep.py:162), six fixed-offset, fixed-size (0x8000
 *     byte) channels (dcpep.py:126-131). A Msg's OFF/LEN fields address a
 *     byte range *within* whichever channel its CTX field selects
 *     (`CallContext`, dcpep.py:22-28). At that byte range sits a 12-byte call
 *     header -- `tag[4] (byte-reversed ASCII) | in_len u32 LE | out_len u32
 *     LE`, dcpep.py:64 -- followed immediately by `in_len` bytes of input
 *     argument data. `out_len` bytes are *reserved* right after the input
 *     (not written by the caller) for the callee to fill in later at the
 *     same offset (dcpep.py:65,71,105).
 *
 * ---- Inline arguments, not OOL (contrast with AFK/EPIC) ----
 *
 * AFK/EPIC commands (src/apple-afk-core's `ntasi_epic_cmd_pack`) never
 * inline their arguments: the 70-byte QE payload is a fixed-size descriptor
 * of {rxbuf DVA, txbuf DVA, rxlen, txlen} pointing at two pre-mapped,
 * per-endpoint DMA buffers reused across every command (afk.c:75-83,
 * 517-520) -- this is out-of-line (OOL) argument passing. Classic dcpep is
 * the opposite: there is no separate argument buffer or DVA descriptor at
 * all. The call header and the input bytes are written directly into the
 * fixed shared-memory call channel at a computed offset (dcpep.py:62-68,
 * `writemem(shmem + buf + off, data)`), and the reply bytes are written back
 * in place at `off + 12 + in_len` in that same channel (dcpep.py:83,
 * 109-110). `ntasi_dcpep_call_pack` reflects this directly: it takes the
 * argument bytes themselves (not a DVA), matching the wire format's
 * inline-only design.
 *
 * ---- What this module does NOT model ----
 *
 * Per-method argument/return *payload* structs (what actually lives in the
 * `in_len`/`out_len` byte ranges for a given tag, e.g. `swap_submit_dcp`'s
 * parameter list) are firmware-version-fluid -- `ipc.py` gates dozens of
 * them on `Ver.check(...)` (V13_5 in particular reshapes many calls: e.g.
 * `late_init_signal` gains an argument, `swap_submit_dcp` grows from 7 to 14
 * parameters, callback tags D208/D209/D211 renumber -- ipc.py:588-760,
 * 709-733; drivers/AppleDcp/README.md SS6 point 2). T6050's macOS-26-era
 * DCP firmware is newer than anything m1n1's tooling tables cover, so this
 * module intentionally stops at the framing layer: message words, channel
 * geometry, the 12-byte call header, and the tag namespace. See README.md
 * "UNKNOWN" for the exhaustive list of what is deliberately left unmodeled.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Endpoint constant ---- */

#define NTASI_DCPEP_ENDPOINT 0x37u /* client.py:11 */

/* ---- GENMASK helper (mirrors apple-afk-core's, kept local: this module has
 * no dependency on src/apple-afk-core, matching apple-dcp-iboot-core's
 * precedent of standing alone). ---- */
#define NTASI_DCPEP_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & (((uint64_t)~0ull) >> (63 - (h))))

/* ---- Message TYPE field, bits[3:0] (dcpep.py:11-12) ---- */

#define NTASI_DCPEP_TYPE_MASK NTASI_DCPEP_GENMASK(3, 0)

enum ntasi_dcpep_msg_type {
    NTASI_DCPEP_TYPE_SET_SHMEM = 0,     /* dcpep.py:14-17 */
    NTASI_DCPEP_TYPE_INIT_COMPLETE = 1, /* dcpep.py:19-20 */
    NTASI_DCPEP_TYPE_MSG = 2,           /* dcpep.py:30-35 */
};

/* ---- SetShmem fields (TYPE=0, dcpep.py:14-17) ---- */

#define NTASI_DCPEP_SETSHMEM_DVA_MASK NTASI_DCPEP_GENMASK(63, 16)
#define NTASI_DCPEP_SETSHMEM_DVA_SHIFT 16u
#define NTASI_DCPEP_SETSHMEM_FLAG_MASK NTASI_DCPEP_GENMASK(7, 4)
#define NTASI_DCPEP_SETSHMEM_FLAG_SHIFT 4u

/* ---- Msg fields (TYPE=2, dcpep.py:30-35) ---- */

#define NTASI_DCPEP_MSG_LEN_MASK NTASI_DCPEP_GENMASK(63, 32)
#define NTASI_DCPEP_MSG_LEN_SHIFT 32u
#define NTASI_DCPEP_MSG_OFF_MASK NTASI_DCPEP_GENMASK(31, 16)
#define NTASI_DCPEP_MSG_OFF_SHIFT 16u
#define NTASI_DCPEP_MSG_CTX_MASK NTASI_DCPEP_GENMASK(11, 8)
#define NTASI_DCPEP_MSG_CTX_SHIFT 8u
#define NTASI_DCPEP_MSG_ACK_BIT 6u /* dcpep.py:34 */

/* ---- CallContext, the Msg.CTX enum (dcpep.py:22-28). Values 1 and 5 are
 * intentionally unused gaps in the source enum -- not a typo here. ---- */
enum ntasi_dcpep_ctx {
    NTASI_DCPEP_CTX_CB = 0,
    NTASI_DCPEP_CTX_CMD = 2,
    NTASI_DCPEP_CTX_ASYNC = 3,
    NTASI_DCPEP_CTX_OOBCB = 4,
    NTASI_DCPEP_CTX_OOBCMD = 6,
    NTASI_DCPEP_CTX_OOBASYNC = 7,
};

/* ---- Shared-memory region and channel geometry (dcpep.py:126-131, 162) ---- */

#define NTASI_DCPEP_SHMEM_SIZE 0x100000u  /* ioalloc'd once at init, dcpep.py:162 */
#define NTASI_DCPEP_CHANNEL_SIZE 0x8000u  /* every channel is this size */

#define NTASI_DCPEP_CH_CMD_BASE 0x00000u
#define NTASI_DCPEP_CH_OOBCMD_BASE 0x08000u
#define NTASI_DCPEP_CH_ASYNC_BASE 0x40000u
#define NTASI_DCPEP_CH_OOBASYNC_BASE 0x48000u
#define NTASI_DCPEP_CH_CB_BASE 0x60000u
#define NTASI_DCPEP_CH_OOBCB_BASE 0x68000u

/* ---- 12-byte call/callback header (dcpep.py:64, 101) ---- */

#define NTASI_DCPEP_CALL_HDR_SIZE 12u
#define NTASI_DCPEP_STRIDE_ALIGN 0x40u /* align_up(data_size, 0x40), dcpep.py:73 */

/*
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * ntasi_dcpep_call_hdr below is a dcpep wire-ABI layout and must be
 * byte-exact. GCC/Clang express that with `__attribute__((packed))`; MSVC's
 * cl.exe cannot parse that syntax at all (it previously blocked the entire
 * `gpu/agxkmd` Windows kernel driver build the same way -- see
 * src/agx-initdata-core/agx_initdata.h for that precedent and the fix this
 * mirrors), which matters here because a Windows DCP display driver built
 * with cl.exe would include this header.
 *
 * So: the attribute becomes NTASI_DCPEP_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the struct.
 *
 * WHY A REGION AND NOT THE WHOLE FILE: this header also contains
 * `struct ntasi_dcpep_method` (further down, the pinned-method lookup table
 * entry), which is deliberately NOT packed -- it holds a `const char *name`
 * pointer and a `bool`, not wire bytes. Checked with
 * `grep -n "^struct \|NTASI_DCPEP_PACKED\|^};" apple_dcp_dcpep.h`:
 * ntasi_dcpep_call_hdr is the ONLY PACKED struct in this file, so the region
 * below scopes to exactly that one struct rather than spanning to
 * ntasi_dcpep_method.
 *
 * This is verified, not asserted: the struct in the region carries a
 * `_Static_assert(sizeof(...) == N)` and per-field `offsetof` checks below,
 * so if MSVC's packing ever disagreed with the GCC/Clang layout the build
 * would fail rather than emit a driver with a silently wrong dcpep header.
 */
#if defined(_MSC_VER)
#  define NTASI_DCPEP_PACKED
#  pragma pack(push, 1)
#else
#  define NTASI_DCPEP_PACKED __attribute__((packed))
#endif

/* Wire layout of the 12-byte call header. Exists so its sizeof()/offsetof()
 * can be _Static_assert'd against dcpep.py's `struct.pack("<II", in_len,
 * out_len)` layout at compile time (mirrors apple_afk.h/apple_dcp_iboot.h's
 * approach); the pack/parse functions below still marshal explicit
 * little-endian bytes rather than relying on memcpy of this struct, so
 * output does not depend on host endianness or struct-layout ABI. */
struct ntasi_dcpep_call_hdr {
    uint8_t tag[4];    /* ASCII tag, byte-reversed on the wire */
    uint32_t in_len;
    uint32_t out_len;
} NTASI_DCPEP_PACKED;

_Static_assert(sizeof(struct ntasi_dcpep_call_hdr) == NTASI_DCPEP_CALL_HDR_SIZE,
               "dcpep call header size 12 (dcpep.py:64)");
_Static_assert(offsetof(struct ntasi_dcpep_call_hdr, tag) == 0, "call_hdr.tag offset");
_Static_assert(offsetof(struct ntasi_dcpep_call_hdr, in_len) == 4, "call_hdr.in_len offset");
_Static_assert(offsetof(struct ntasi_dcpep_call_hdr, out_len) == 8, "call_hdr.out_len offset");

/* NTASI_DCPEP_PACK_POP -- end of the byte-exact wire-ABI region opened
 * above. ntasi_dcpep_method (below, a name/pointer lookup-table entry) is NOT
 * packed and must stay outside the pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* ---- Status codes ---- */

enum ntasi_dcpep_status {
    NTASI_DCPEP_OK = 0,
    NTASI_DCPEP_ERR_ARGUMENT = -1,  /* NULL pointer, or a malformed tag/ctx value */
    NTASI_DCPEP_ERR_RANGE = -2,     /* offset/length outside the supplied buffer */
    NTASI_DCPEP_ERR_TYPE = -3,      /* wrong Msg TYPE, or a ctx/ack combo the Rx
                                      * dispatcher (dcpep.py:133-153) rejects */
    NTASI_DCPEP_ERR_NOT_FOUND = -4, /* tag not in ntasi_dcpep_pinned_methods */
};

/* ---- Message word pack/parse (64-bit RTKit payload, endpoint 0x37) ---- */

/* TYPE field, bits[3:0]. Always defined for any 64-bit value. */
uint8_t ntasi_dcpep_msg_type(uint64_t msg);

/* AP->DCP once at init: SetShmem(DVA=dva, FLAG=0) -- FLAG is a real wire
 * field (dcpep.py:16) but is never set to anything but its zero default
 * anywhere in the source tree; ntasi_dcpep_msg_set_shmem_parse below still
 * decodes it in case a future capture shows otherwise. */
uint64_t ntasi_dcpep_msg_set_shmem(uint64_t dva);

/* Parse a SetShmem message. Rejects (NTASI_DCPEP_ERR_TYPE) anything whose
 * TYPE isn't NTASI_DCPEP_TYPE_SET_SHMEM. */
int ntasi_dcpep_msg_set_shmem_parse(uint64_t msg, uint64_t *dva, uint8_t *flag);

/* DCP->AP: InitComplete, no payload fields (dcpep.py:19-20, 165-166). */
uint64_t ntasi_dcpep_msg_init_complete(void);
bool ntasi_dcpep_msg_is_init_complete(uint64_t msg);

/* Pack/parse a Msg word (dcpep.py:30-35). `ctx` is an ntasi_dcpep_ctx value
 * (or any 4-bit value on the wire -- ntasi_dcpep_msg does not itself
 * validate `ctx` against the enum, matching that CTX is an unconstrained
 * bitfield on the wire; validate separately with ntasi_dcpep_rx_classify if
 * the value came from an untrusted peer). */
uint64_t ntasi_dcpep_msg(uint8_t ctx, bool ack, uint16_t off, uint32_t len);

/* Rejects (NTASI_DCPEP_ERR_TYPE) anything whose TYPE isn't
 * NTASI_DCPEP_TYPE_MSG. */
int ntasi_dcpep_msg_parse(uint64_t msg, uint8_t *ctx, bool *ack, uint16_t *off, uint32_t *len);

/* ---- Channel geometry / index math ---- */

/* Base offset + size (always NTASI_DCPEP_CHANNEL_SIZE) of the channel a
 * given CallContext names for the AP's *own* traffic on that context (i.e.
 * the DCPCallChannel/DCPCallbackChannel each CallContext value was
 * constructed with, dcpep.py:126-131). NOTE: this is NOT always the buffer
 * to read from when classifying an *inbound* message -- see
 * ntasi_dcpep_route_channel_base and the OOBCMD/OOBCB gotcha documented
 * there. Rejects (NTASI_DCPEP_ERR_ARGUMENT) any ctx with no channel (the
 * gaps at 1 and 5, or ctx > 7). */
int ntasi_dcpep_channel_base(uint8_t ctx, uint32_t *base, uint32_t *size);

/* shmem_dva + channel_base(ctx) + off. Returns NTASI_DCPEP_ERR_ARGUMENT for
 * an invalid ctx (see ntasi_dcpep_channel_base); does not itself bounds-check
 * off against the channel size (use ntasi_dcpep_channel_offset_valid). */
int ntasi_dcpep_channel_addr(uint64_t shmem_dva, uint8_t ctx, uint32_t off, uint64_t *addr);

/* off + data_size <= NTASI_DCPEP_CHANNEL_SIZE (dcpep.py:66's
 * `assert (self.off + data_size) <= self.bufsize`). Overflow-safe. */
bool ntasi_dcpep_channel_offset_valid(uint32_t off, uint32_t data_size);

/* ---- Rx dispatch classification (mirrors DCPEndpoint.Rx, dcpep.py:133-153) ----
 *
 * dcpep's incoming-message routing is NOT a simple "ctx selects one of six
 * channels" table: an ACK (completion notice) for an AP-initiated CMD call
 * arrives with CTX equal to *either* CMD or CB; an ACK for OOBCMD arrives
 * with CTX equal to *either* OOBCMD or OOBCB; and, most surprisingly, a
 * brand-new unsolicited callback signalled with CTX==OOBCMD (ACK=0) is read
 * from the **OOBCB** channel buffer (0x68000), not the OOBCMD buffer
 * (0x8000) that ctx value's own channel_base would suggest (dcpep.py:145-146
 * `elif msg.CTX == CallContext.OOBCMD: self.ch_oobcb.cb(msg)` -- `ch_oobcb`
 * is the DCPCallbackChannel built with buf=0x68000, dcpep.py:130). This is
 * reproduced exactly, not simplified or "corrected".
 */
enum ntasi_dcpep_rx_route {
    NTASI_DCPEP_RX_ACK_CMD,    /* ack for the AP's own CMD call (ctx CMD or CB, ack=1) */
    NTASI_DCPEP_RX_ACK_OOBCMD, /* ack for the AP's own OOBCMD call (ctx OOBCMD or OOBCB, ack=1) */
    NTASI_DCPEP_RX_CB,         /* new callback, read from the CB channel (ctx CB, ack=0) */
    NTASI_DCPEP_RX_OOBCB,      /* new callback, read from the OOBCB channel (ctx OOBCMD, ack=0) */
    NTASI_DCPEP_RX_ASYNC,      /* new callback, read from the ASYNC channel (ctx ASYNC, ack=0) */
    NTASI_DCPEP_RX_OOBASYNC,   /* new callback, read from the OOBASYNC channel (ctx OOBASYNC, ack=0) */
};

/* Classify an incoming Msg's (ctx, ack) pair. Rejects (NTASI_DCPEP_ERR_TYPE)
 * any combination outside the table above (dcpep.py:141, 152 `raise
 * Exception(f"Unknown RX ... channel {msg.CTX}")`). */
int ntasi_dcpep_rx_classify(uint8_t ctx, bool ack, enum ntasi_dcpep_rx_route *route);

/* The channel buffer base a given route actually reads from -- see the
 * OOBCMD/OOBCB note above. Only defined for the four non-ACK routes (a
 * completion ACK touches no channel buffer, it only flips a pending-call
 * flag: dcpep.py:56-60); returns NTASI_DCPEP_ERR_ARGUMENT for
 * NTASI_DCPEP_RX_ACK_CMD/NTASI_DCPEP_RX_ACK_OOBCMD. */
int ntasi_dcpep_route_channel_base(enum ntasi_dcpep_rx_route route, uint32_t *base, uint32_t *size);

/* ---- Tag encode/decode (the A###/D### method-tag namespace) ---- */

/* Reverse a 4-byte ASCII tag ("A000" -> bytes 30 30 30 41), matching
 * `tag.encode("ascii")[::-1]` (dcpep.py:64). */
void ntasi_dcpep_tag_encode(const char tag[4], uint8_t out[4]);

/* Inverse of ntasi_dcpep_tag_encode, matching `data[:4][::-1].decode("ascii")`
 * (dcpep.py:100). tag_out is NOT NUL-terminated (exactly 4 bytes written). */
void ntasi_dcpep_tag_decode(const uint8_t in[4], char tag_out[4]);

/* AP->DCP call vs DCP->AP callback, by convention the first tag character
 * ('A'/'D'). manager.py's dispatcher uses exactly this test to reject
 * callback tags from the AP-call name lookup (manager.py:53
 * `tag.startswith("D")`). */
bool ntasi_dcpep_tag_is_call(const char tag[4]);
bool ntasi_dcpep_tag_is_callback(const char tag[4]);

/* Parse/format the "A###"/"D###" convention (kind = 'A' or 'D', num =
 * 0..999) every tag in ipc.py follows (e.g. A000, A407, D208). This is a
 * *naming* convention observed in ipc.py's method tables, not a constraint
 * dcpep.py's wire format itself enforces -- dcpep.py treats a tag as an
 * arbitrary 4-byte ASCII string (dcpep.py:64, 100). Rejects
 * (NTASI_DCPEP_ERR_ARGUMENT) a tag/kind/num outside that convention. */
int ntasi_dcpep_tag_parse_num(const char tag[4], char *kind, uint16_t *num);
int ntasi_dcpep_tag_format(char kind, uint16_t num, char tag_out[4]);

/* ---- 12-byte call header pack/parse ---- */

int ntasi_dcpep_call_hdr_pack(const char tag[4], uint32_t in_len, uint32_t out_len,
                               uint8_t out[NTASI_DCPEP_CALL_HDR_SIZE]);
int ntasi_dcpep_call_hdr_parse(const uint8_t in[NTASI_DCPEP_CALL_HDR_SIZE], char tag_out[4],
                                uint32_t *in_len, uint32_t *out_len);

/* 12 + in_len + out_len (dcpep.py:65) -- the value carried in a Msg's LEN
 * field for this call, NOT the number of bytes actually written to shared
 * memory (the trailing out_len region is reserved, not written). */
uint32_t ntasi_dcpep_call_data_size(uint32_t in_len, uint32_t out_len);

/* align_up(ntasi_dcpep_call_data_size(in_len, out_len), 0x40) (dcpep.py:73)
 * -- how far a channel's stacking `off` cursor advances past this call. */
uint32_t ntasi_dcpep_call_stride(uint32_t in_len, uint32_t out_len);

/* off + 12 + in_len (dcpep.py:71 for an AP-initiated call, dcpep.py:105 for
 * an inbound DCP callback) -- where the out_len-byte reply/output lands. */
uint32_t ntasi_dcpep_call_out_off(uint32_t off, uint32_t in_len);

/*
 * Pack an AP->DCP call's on-wire bytes: the 12-byte header followed by
 * `in_len` bytes copied from `in` (mirrors dcpep.py:62-68's `data = tag[::-1]
 * + pack("<II", in_len, out_len) + inbuf`; `writemem` then writes exactly
 * those `12 + in_len` bytes -- the `out_len` reservation is not written).
 * Writes `12 + in_len` bytes to `out` (out_cap must be at least that) and
 * sets `*data_size` to `ntasi_dcpep_call_data_size(in_len, out_len)` -- the
 * value to put in the Msg word's LEN field and to feed to
 * ntasi_dcpep_call_stride. Rejects (NTASI_DCPEP_ERR_ARGUMENT) NULL
 * tag/out/data_size, or NULL `in` with in_len > 0; rejects
 * (NTASI_DCPEP_ERR_RANGE) out_cap too small.
 */
int ntasi_dcpep_call_pack(const char tag[4], const void *in, uint32_t in_len, uint32_t out_len,
                           uint8_t *out, size_t out_cap, uint32_t *data_size);

/*
 * Parse an inbound DCP->AP callback's header + locate its input/output byte
 * ranges (mirrors dcpep.py:98-105's `cb()`). `chan_buf`/`chan_buf_len` is the
 * callback channel's own buffer (index 0 == that channel's base, i.e. already
 * relative to whichever base ntasi_dcpep_route_channel_base returned);
 * `off`/`len` are the incoming Msg word's OFF/LEN fields. Unlike dcpep.py
 * (which silently truncates via Python slicing if `len` undershoots
 * `12 + in_len`), this rejects (NTASI_DCPEP_ERR_RANGE) that case explicitly,
 * and rejects `off + len` overrunning `chan_buf_len`. `*in_data_off` is the
 * byte offset (within chan_buf) of the `in_len` input bytes;
 * `*out_off = ntasi_dcpep_call_out_off(off, *in_len)` is where the reply
 * must be written.
 */
int ntasi_dcpep_cb_parse(const uint8_t *chan_buf, size_t chan_buf_len, uint32_t off, uint32_t len,
                          char tag_out[4], uint32_t *in_len, uint32_t *out_len, size_t *in_data_off,
                          uint32_t *out_off);

/* ---- Pinned methods (framing-level only) ----
 *
 * The only per-method facts drivers/AppleDcp/README.md pins with a source
 * citation (SS2.6): these four tags exist, their direction (A=call/
 * D=callback), and their name. Their argument/return *payload* layouts are
 * explicitly out of scope -- see the header comment and README.md
 * "UNKNOWN".
 */
struct ntasi_dcpep_method {
    const char tag[5]; /* NUL-terminated for convenience */
    const char *name;
    bool is_call; /* true: A### (AP->DCP); false: D### (DCP->AP) */
};

#define NTASI_DCPEP_PINNED_METHODS_COUNT 4u
extern const struct ntasi_dcpep_method ntasi_dcpep_pinned_methods[NTASI_DCPEP_PINNED_METHODS_COUNT];

/* Linear lookup by tag. Returns NTASI_DCPEP_ERR_NOT_FOUND if `tag` isn't one
 * of ntasi_dcpep_pinned_methods. */
int ntasi_dcpep_lookup_pinned(const char tag[4], const struct ntasi_dcpep_method **out);

#endif
