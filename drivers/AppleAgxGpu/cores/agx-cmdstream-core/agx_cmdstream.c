/* SPDX-License-Identifier: MIT */
#include "agx_cmdstream.h"

#include <string.h>

const struct ntasi_agx_ver ntasi_agx_ver_g13 = {13, false, 12, 3};
const struct ntasi_agx_ver ntasi_agx_ver_g14_pre13_2 = {14, false, 13, 0};
const struct ntasi_agx_ver ntasi_agx_ver_g14_13_2 = {14, false, 13, 2};
const struct ntasi_agx_ver ntasi_agx_ver_g14x = {14, true, 13, 5};

/* ---- little-endian byte stores (wire format is LE regardless of host) --- */

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_u64le(uint8_t *p, uint64_t v)
{
    put_u32le(p, (uint32_t)v);
    put_u32le(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- version predicates (drivers/AppleAgxGpu/README.md SS6.2) ---- */

/* fw >= major.minor (major.minor granularity only; see agx_cmdstream.h). */
static bool fw_ge(const struct ntasi_agx_ver *v, uint16_t major, uint16_t minor)
{
    if (v->fw_major != major)
        return v->fw_major > major;
    return v->fw_minor >= minor;
}

static bool is_gen14_nonx(const struct ntasi_agx_ver *v)
{
    return v->gen == 14 && !v->x;
}

/* G >= G14X, i.e. strictly newer than plain G14: the G14X variant itself
 * (gen==14 && x) or any later generation. cmdqueue.py:26. */
static bool is_g14x_or_later(const struct ntasi_agx_ver *v)
{
    return (v->gen == 14 && v->x) || v->gen > 14;
}

/* Shared by RunCmdQueueSize (channels.py:11-13: "G >= G14 && V >= V13_2 && G
 * < G14X") and DeviceControlSize (channels.py:160-161: "G == G14 && V >=
 * V13_2"). Both predicates reduce, in the {gen,x} model above, to exactly
 * "gen==14 && !x && fw>=13.2": G>=G14 with G<G14X leaves only plain G14, and
 * G==G14 in the Ver ordering already excludes G14X. */
static bool wide_pipe_msg(const struct ntasi_agx_ver *v)
{
    return is_gen14_nonx(v) && fw_ge(v, 13, 2);
}

/*
 * DeviceControlMsg discriminants shift by one from firmware 13.3 onward,
 * because `Unk0d` is inserted into the variant list at `#[ver(V >= V13_3)]`
 * (linux-asahi drivers/gpu/drm/asahi/fw/channels.rs:176-177) and `#[repr(C,
 * u32)]` numbers the *included* variants sequentially.
 *
 * VERIFIED against two independent sources that agree exactly:
 *   - m1n1 proxyclient/m1n1/fw/agx/channels.py:45-48,60-63,87-90 carries the
 *     three explicitly version-gated msg_type constants
 *       DestroyContext 0x17 -> 0x18, Write32 0x18 -> 0x19, Init 0x19 -> 0x1a
 *     across the V13_3 boundary.
 *   - Counting the Rust variant list for V >= V13_3 reproduces the same three
 *     numbers, which fixes the whole enumeration:
 *       Unk00..Unk0c = 0x00..0x0c, Unk0d = 0x0d, GrowTVBAck = 0x0e,
 *       RecoverChannel = 0x0f, IdlePowerOff = 0x10, ... DestroyContext = 0x18,
 *       Unk18(=Write32) = 0x19, Initialize = 0x1a.
 *
 * This matters on the firmware-boot critical path: the J414s/T6020 target runs
 * G14X + firmware 13.5, so Initialize is 0x1a. Sending 0x19 there is Write32,
 * an arbitrary-address 32-bit store, not "initialize RegionC".
 *
 * NB: m1n1's *un*gated DevCtrl constants (e.g. DC_GrowTVBAck 0x0d,
 * DC_Write32B 0x13) are stale for >= 13.3 and must not be used as anchors;
 * only the three Ver()-gated ones are maintained.
 */
static bool devctrl_shifted(const struct ntasi_agx_ver *v)
{
    return fw_ge(v, 13, 3);
}

/* channels.py:319-322 "if V < V13_0B4: StatsSize = 0x30 else 0x40". V13_0B4
 * is a beta of 13.0 and not representable at major.minor granularity;
 * approximated here as fw_major >= 13 (see agx_cmdstream.h doc comment on
 * struct ntasi_agx_ver). */
static bool stats_wide(const struct ntasi_agx_ver *v)
{
    return v->fw_major >= 13;
}

/* ---- RTKit GPU messages ---- */

#define NTASI_AGX_INITDATA_DVA_MASK (((uint64_t)1 << 44) - 1)

uint64_t ntasi_agx_msg_init(uint64_t initdata_dva)
{
    return ((uint64_t)0x81u << 48) | (initdata_dva & NTASI_AGX_INITDATA_DVA_MASK);
}

uint64_t ntasi_agx_msg_doorbell(uint16_t channel)
{
    return ((uint64_t)0x83u << 48) | channel;
}

uint64_t ntasi_agx_msg_fwctl(void)
{
    return (uint64_t)0x84u << 48;
}

bool ntasi_agx_msg_is_rx_doorbell(uint64_t msg)
{
    return msg == ((uint64_t)0x42u << 48);
}

uint16_t ntasi_agx_doorbell_pipe(uint8_t pipe, uint8_t prio)
{
    return (uint16_t)(pipe | ((uint16_t)prio << 2));
}

/* ---- channel ring index math ---- */

uint32_t ntasi_agx_ring_next(const struct ntasi_agx_ring *r, uint32_t idx)
{
    if (r == NULL || r->count == 0)
        return idx;
    return (idx + 1u) % r->count;
}

bool ntasi_agx_ring_full(const struct ntasi_agx_ring *r, uint32_t wptr, uint32_t rptr)
{
    if (r == NULL || r->count == 0)
        return true;
    return ntasi_agx_ring_next(r, wptr) == rptr;
}

bool ntasi_agx_ring_empty(uint32_t wptr, uint32_t rptr)
{
    return wptr == rptr;
}

uint64_t ntasi_agx_ring_msg_off(const struct ntasi_agx_ring *r, uint32_t idx)
{
    if (r == NULL)
        return 0;
    return (uint64_t)idx * (uint64_t)r->msg_size;
}

uint64_t ntasi_agx_chanstate_off(uint32_t subchan)
{
    return (uint64_t)subchan * (uint64_t)NTASI_AGX_CHANSTATE_SIZE;
}

/* ---- 17-channel + FWCtl catalog ---- */

int ntasi_agx_channel_geom(const struct ntasi_agx_ver *v, unsigned chan,
                            struct ntasi_agx_ring *out, unsigned *subrings)
{
    uint32_t msg_size;
    uint32_t count;
    unsigned sub = 1u;

    if (v == NULL || out == NULL)
        return NTASI_AGX_ERR_ARGUMENT;

    if (chan <= NTASI_AGX_CHAN_DEVCTRL) {
        /* TA/3D/CL pipe channels (0-11) and DevCtrl (12) share the wide-msg
         * predicate; channels.py:11-14 (pipes), 160-163 (DevCtrl). */
        msg_size = wide_pipe_msg(v) ? 0x40u : 0x30u;
        count = 0x100u;
    } else if (chan == NTASI_AGX_CHAN_EVENT) {
        msg_size = 0x38u; /* channels.py:469-485 channelRings entry 13 */
        count = 0x100u;
    } else if (chan == NTASI_AGX_CHAN_FWLOG) {
        /* Current Linux Asahi uses a compact RawFwLogMsg index entry
         * (fw/channels.rs:305-312); the separate payload is 0xd8 bytes. */
        msg_size = 0x38u;
        count = 0x100u;
        sub = 6u;
    } else if (chan == NTASI_AGX_CHAN_KTRACE) {
        msg_size = 0x38u; /* channels.py:481 */
        count = 0x200u;
    } else if (chan == NTASI_AGX_CHAN_STATS) {
        msg_size = stats_wide(v) ? 0x40u : 0x30u; /* channels.py:319-322 */
        count = 0x100u;
    } else if (chan == NTASI_AGX_CHAN_FWCTL) {
        msg_size = 0x14u; /* channels.py:483 */
        count = 0x100u;
    } else {
        return NTASI_AGX_ERR_UNKNOWN_CHANNEL;
    }

    out->msg_size = msg_size;
    out->count = count;
    if (subrings != NULL)
        *subrings = sub;
    return NTASI_AGX_OK;
}

/* ---- stamps / fences ---- */

uint32_t ntasi_agx_stamp_init(uint8_t slot)
{
    return (uint32_t)slot << 24;
}

uint32_t ntasi_agx_stamp_next(uint32_t v)
{
    return v + 0x100u; /* wraps naturally in uint32_t arithmetic */
}

int32_t ntasi_agx_stamp_delta(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) >> 8;
}

bool ntasi_agx_stamp_reached(uint32_t cur, uint32_t want)
{
    return ntasi_agx_stamp_delta(cur, want) >= 0;
}

/* ---- byte packings ---- */

int ntasi_agx_pack_run_cmdqueue(const struct ntasi_agx_ver *v, uint8_t queue_type,
                                 uint64_t cmdqueue_dva, uint32_t head, uint32_t event_number,
                                 bool new_queue, uint8_t *buf, size_t *len)
{
    size_t need;

    if (v == NULL || buf == NULL || len == NULL)
        return NTASI_AGX_ERR_ARGUMENT;

    need = wide_pipe_msg(v) ? 0x40u : 0x30u;
    if (*len < need) {
        *len = need;
        return NTASI_AGX_ERR_RANGE;
    }

    memset(buf, 0, need);
    put_u32le(buf + 0x00, queue_type);
    put_u64le(buf + 0x04, cmdqueue_dva);
    put_u32le(buf + 0x0c, head);
    put_u32le(buf + 0x10, event_number);
    put_u32le(buf + 0x14, new_queue ? 1u : 0u);
    /* +0x18 timestamp (u64) and +0x20.. pad are left as the zero fill above;
     * timestamp is not exposed by this signature (see agx_cmdstream.h). */

    *len = need;
    return NTASI_AGX_OK;
}

int ntasi_agx_pack_device_control_initialize(
    const struct ntasi_agx_ver *v, uint8_t *buf, size_t *len)
{
    size_t need;

    if (v == NULL || buf == NULL || len == NULL)
        return NTASI_AGX_ERR_ARGUMENT;
    need = wide_pipe_msg(v) ? 0x40u : 0x30u;
    if (*len < need) {
        *len = need;
        return NTASI_AGX_ERR_RANGE;
    }
    memset(buf, 0, need);
    put_u32le(buf, ntasi_agx_devctrl_opcode_initialize(v));
    *len = need;
    return NTASI_AGX_OK;
}

uint32_t ntasi_agx_devctrl_opcode_initialize(const struct ntasi_agx_ver *v)
{
    return devctrl_shifted(v) ? 0x1au : 0x19u;
}

uint32_t ntasi_agx_devctrl_opcode_recover_channel(const struct ntasi_agx_ver *v)
{
    return devctrl_shifted(v) ? 0x0fu : 0x0eu;
}

int ntasi_agx_pack_device_control_recover_channel(
    const struct ntasi_agx_ver *v, uint32_t pipe_type,
    uint64_t work_queue_dva, uint32_t event_value, uint8_t *buf, size_t *len)
{
    size_t need;

    if (v == NULL || buf == NULL || len == NULL)
        return NTASI_AGX_ERR_ARGUMENT;
    /*
     * `work_queue` is a GpuWeakPointer (object.rs:168, a NonZeroU64), so zero
     * is not a representable value. `pipe_type` is a PipeType and only
     * Vertex/Fragment/Compute exist (fw/channels.rs:118-123). Reject both
     * rather than letting the firmware dereference a null queue pointer or
     * select an undefined pipe during recovery.
     */
    if (work_queue_dva == 0 || pipe_type > NTASI_AGX_PIPE_COMPUTE)
        return NTASI_AGX_ERR_ARGUMENT;
    need = wide_pipe_msg(v) ? 0x40u : 0x30u;
    if (*len < need) {
        *len = need;
        return NTASI_AGX_ERR_RANGE;
    }
    memset(buf, 0, need);
    put_u32le(buf, ntasi_agx_devctrl_opcode_recover_channel(v));
    put_u32le(buf + 4, pipe_type);
    put_u64le(buf + 8, work_queue_dva);
    put_u32le(buf + 0x10, event_value);
    *len = need;
    return NTASI_AGX_OK;
}

int ntasi_agx_pack_barrier(const struct ntasi_agx_ver *v, uint64_t stamp_dva, uint32_t wait_value,
                            uint32_t event_slot, uint32_t stamp_self, uint32_t uuid, uint8_t *buf,
                            size_t *len)
{
    size_t need;

    if (v == NULL || buf == NULL || len == NULL)
        return NTASI_AGX_ERR_ARGUMENT;

    need = is_g14x_or_later(v) ? 0x40u : 0x20u;
    if (*len < need) {
        *len = need;
        return NTASI_AGX_ERR_RANGE;
    }

    memset(buf, 0, need);
    put_u32le(buf + 0x00, 4u); /* magic */
    put_u64le(buf + 0x04, stamp_dva);
    put_u32le(buf + 0x0c, wait_value);
    put_u32le(buf + 0x10, event_slot);
    put_u32le(buf + 0x14, stamp_self);
    put_u32le(buf + 0x18, uuid);
    put_u32le(buf + 0x1c, 0u); /* unk = 0 */
    /* +0x20..+0x40 zero pad, only present when need == 0x40, already zeroed
     * by memset above. */

    *len = need;
    return NTASI_AGX_OK;
}

uint32_t ntasi_agx_microseq_end_word(void)
{
    return 0x40000018u;
}

uint32_t ntasi_agx_microseq_waitidle_word(uint8_t pipe)
{
    static const uint32_t pipe_bit[3] = {1u << 0, 1u << 8, 1u << 15}; /* Vertex, Fragment, Compute */
    uint32_t bit = (pipe < 3u) ? pipe_bit[pipe] : 0u;
    return 0x01u | (bit << 8);
}

unsigned ntasi_agx_event_flag_slots(const uint32_t firing[4], uint8_t slots_out[128])
{
    unsigned n = 0;
    unsigned word;

    for (word = 0; word < 4; word++) {
        unsigned bit;
        for (bit = 0; bit < 32; bit++) {
            if ((firing[word] >> bit) & 1u)
                slots_out[n++] = (uint8_t)(word * 32u + bit);
        }
    }
    return n;
}

int ntasi_agx_decode_event_message(const uint8_t *message, size_t length,
                                    struct ntasi_agx_event_message *out)
{
    uint32_t kind;

    if (message == NULL || out == NULL)
        return NTASI_AGX_ERR_ARGUMENT;
    if (length < NTASI_AGX_EVENT_MSG_SIZE)
        return NTASI_AGX_ERR_RANGE;

    memset(out, 0, sizeof(*out));
    kind = get_u32le(message);
    switch (kind) {
    case NTASI_AGX_EVENT_FAULT:
        out->kind = NTASI_AGX_EVENT_FAULT;
        break;
    case NTASI_AGX_EVENT_FLAG:
        out->kind = NTASI_AGX_EVENT_FLAG;
        out->firing[0] = get_u32le(message + 0x04);
        out->firing[1] = get_u32le(message + 0x08);
        out->firing[2] = get_u32le(message + 0x0c);
        out->firing[3] = get_u32le(message + 0x10);
        break;
    case NTASI_AGX_EVENT_TIMEOUT:
        out->kind = NTASI_AGX_EVENT_TIMEOUT;
        out->timeout_counter = get_u32le(message + 0x04);
        out->timeout_unk = get_u32le(message + 0x08);
        out->timeout_slot = (int32_t)get_u32le(message + 0x0c);
        break;
    case NTASI_AGX_EVENT_GROW_TVB:
        out->kind = NTASI_AGX_EVENT_GROW_TVB;
        out->grow_vm_id = get_u32le(message + 0x04);
        out->grow_buffer_id = get_u32le(message + 0x08);
        out->grow_counter = get_u32le(message + 0x0c);
        break;
    case NTASI_AGX_EVENT_CHANNEL_ERROR:
        out->kind = NTASI_AGX_EVENT_CHANNEL_ERROR;
        out->channel_error_type = get_u32le(message + 0x04);
        out->channel_pipe_type = get_u32le(message + 0x08);
        out->channel_event_slot = get_u32le(message + 0x0c);
        out->channel_event_value = get_u32le(message + 0x10);
        break;
    default:
        return NTASI_AGX_ERR_UNKNOWN_MESSAGE;
    }
    return NTASI_AGX_OK;
}
