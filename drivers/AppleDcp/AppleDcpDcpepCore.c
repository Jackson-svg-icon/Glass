/* SPDX-License-Identifier: MIT */
#include "AppleDcpDcpepCore.h"

#include <string.h>

/*
 * Little-endian byte marshaling helpers, mirroring apple_afk.c /
 * apple_dcp_iboot.c: the wire struct in apple_dcp_dcpep.h exists for
 * compile-time _Static_assert of sizeof()/offsetof() against dcpep.py's
 * struct.pack("<II", ...) layout; the functions below write/read explicit LE
 * bytes through those offsets instead of memcpy-ing the struct, so output
 * does not depend on host endianness or compiler struct-layout ABI.
 */

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ---- Message word pack/parse ---- */

uint8_t ntasi_dcpep_msg_type(uint64_t msg)
{
    return (uint8_t)(msg & NTASI_DCPEP_TYPE_MASK);
}

uint64_t ntasi_dcpep_msg_set_shmem(uint64_t dva)
{
    uint64_t v = 0;
    v |= (dva << NTASI_DCPEP_SETSHMEM_DVA_SHIFT) & NTASI_DCPEP_SETSHMEM_DVA_MASK;
    /* FLAG left 0 -- dcpep.py:164 never sets it. */
    v |= (uint64_t)NTASI_DCPEP_TYPE_SET_SHMEM;
    return v;
}

int ntasi_dcpep_msg_set_shmem_parse(uint64_t msg, uint64_t *dva, uint8_t *flag)
{
    if (dva == NULL || flag == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if (ntasi_dcpep_msg_type(msg) != NTASI_DCPEP_TYPE_SET_SHMEM)
        return NTASI_DCPEP_ERR_TYPE;

    *dva = (msg & NTASI_DCPEP_SETSHMEM_DVA_MASK) >> NTASI_DCPEP_SETSHMEM_DVA_SHIFT;
    *flag = (uint8_t)((msg & NTASI_DCPEP_SETSHMEM_FLAG_MASK) >> NTASI_DCPEP_SETSHMEM_FLAG_SHIFT);
    return NTASI_DCPEP_OK;
}

uint64_t ntasi_dcpep_msg_init_complete(void)
{
    return (uint64_t)NTASI_DCPEP_TYPE_INIT_COMPLETE;
}

bool ntasi_dcpep_msg_is_init_complete(uint64_t msg)
{
    return ntasi_dcpep_msg_type(msg) == NTASI_DCPEP_TYPE_INIT_COMPLETE;
}

uint64_t ntasi_dcpep_msg(uint8_t ctx, bool ack, uint16_t off, uint32_t len)
{
    uint64_t v = 0;
    v |= ((uint64_t)len << NTASI_DCPEP_MSG_LEN_SHIFT) & NTASI_DCPEP_MSG_LEN_MASK;
    v |= ((uint64_t)off << NTASI_DCPEP_MSG_OFF_SHIFT) & NTASI_DCPEP_MSG_OFF_MASK;
    v |= ((uint64_t)ctx << NTASI_DCPEP_MSG_CTX_SHIFT) & NTASI_DCPEP_MSG_CTX_MASK;
    if (ack)
        v |= (uint64_t)1u << NTASI_DCPEP_MSG_ACK_BIT;
    v |= (uint64_t)NTASI_DCPEP_TYPE_MSG;
    return v;
}

int ntasi_dcpep_msg_parse(uint64_t msg, uint8_t *ctx, bool *ack, uint16_t *off, uint32_t *len)
{
    if (ctx == NULL || ack == NULL || off == NULL || len == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if (ntasi_dcpep_msg_type(msg) != NTASI_DCPEP_TYPE_MSG)
        return NTASI_DCPEP_ERR_TYPE;

    *len = (uint32_t)((msg & NTASI_DCPEP_MSG_LEN_MASK) >> NTASI_DCPEP_MSG_LEN_SHIFT);
    *off = (uint16_t)((msg & NTASI_DCPEP_MSG_OFF_MASK) >> NTASI_DCPEP_MSG_OFF_SHIFT);
    *ctx = (uint8_t)((msg & NTASI_DCPEP_MSG_CTX_MASK) >> NTASI_DCPEP_MSG_CTX_SHIFT);
    *ack = (msg & ((uint64_t)1u << NTASI_DCPEP_MSG_ACK_BIT)) != 0;
    return NTASI_DCPEP_OK;
}

/* ---- Channel geometry / index math ---- */

int ntasi_dcpep_channel_base(uint8_t ctx, uint32_t *base, uint32_t *size)
{
    if (base == NULL || size == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    switch (ctx) {
    case NTASI_DCPEP_CTX_CB:
        *base = NTASI_DCPEP_CH_CB_BASE;
        break;
    case NTASI_DCPEP_CTX_CMD:
        *base = NTASI_DCPEP_CH_CMD_BASE;
        break;
    case NTASI_DCPEP_CTX_ASYNC:
        *base = NTASI_DCPEP_CH_ASYNC_BASE;
        break;
    case NTASI_DCPEP_CTX_OOBCB:
        *base = NTASI_DCPEP_CH_OOBCB_BASE;
        break;
    case NTASI_DCPEP_CTX_OOBCMD:
        *base = NTASI_DCPEP_CH_OOBCMD_BASE;
        break;
    case NTASI_DCPEP_CTX_OOBASYNC:
        *base = NTASI_DCPEP_CH_OOBASYNC_BASE;
        break;
    default:
        return NTASI_DCPEP_ERR_ARGUMENT;
    }
    *size = NTASI_DCPEP_CHANNEL_SIZE;
    return NTASI_DCPEP_OK;
}

int ntasi_dcpep_channel_addr(uint64_t shmem_dva, uint8_t ctx, uint32_t off, uint64_t *addr)
{
    uint32_t base = 0, size = 0;
    int rc;

    if (addr == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    rc = ntasi_dcpep_channel_base(ctx, &base, &size);
    if (rc != NTASI_DCPEP_OK)
        return rc;

    *addr = shmem_dva + base + off;
    return NTASI_DCPEP_OK;
}

bool ntasi_dcpep_channel_offset_valid(uint32_t off, uint32_t data_size)
{
    uint64_t end = (uint64_t)off + (uint64_t)data_size; /* dcpep.py:66 */
    return end <= NTASI_DCPEP_CHANNEL_SIZE;
}

/* ---- Rx dispatch classification (dcpep.py:133-153) ---- */

int ntasi_dcpep_rx_classify(uint8_t ctx, bool ack, enum ntasi_dcpep_rx_route *route)
{
    if (route == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    if (ack) {
        if (ctx == NTASI_DCPEP_CTX_CMD || ctx == NTASI_DCPEP_CTX_CB) {
            *route = NTASI_DCPEP_RX_ACK_CMD;
            return NTASI_DCPEP_OK;
        }
        if (ctx == NTASI_DCPEP_CTX_OOBCMD || ctx == NTASI_DCPEP_CTX_OOBCB) {
            *route = NTASI_DCPEP_RX_ACK_OOBCMD;
            return NTASI_DCPEP_OK;
        }
        return NTASI_DCPEP_ERR_TYPE; /* dcpep.py:141 */
    }

    if (ctx == NTASI_DCPEP_CTX_CB) {
        *route = NTASI_DCPEP_RX_CB;
        return NTASI_DCPEP_OK;
    }
    if (ctx == NTASI_DCPEP_CTX_OOBCMD) {
        *route = NTASI_DCPEP_RX_OOBCB; /* dcpep.py:145-146, see header note */
        return NTASI_DCPEP_OK;
    }
    if (ctx == NTASI_DCPEP_CTX_ASYNC) {
        *route = NTASI_DCPEP_RX_ASYNC;
        return NTASI_DCPEP_OK;
    }
    if (ctx == NTASI_DCPEP_CTX_OOBASYNC) {
        *route = NTASI_DCPEP_RX_OOBASYNC;
        return NTASI_DCPEP_OK;
    }
    return NTASI_DCPEP_ERR_TYPE; /* dcpep.py:152 */
}

int ntasi_dcpep_route_channel_base(enum ntasi_dcpep_rx_route route, uint32_t *base, uint32_t *size)
{
    if (base == NULL || size == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    switch (route) {
    case NTASI_DCPEP_RX_CB:
        *base = NTASI_DCPEP_CH_CB_BASE;
        break;
    case NTASI_DCPEP_RX_OOBCB:
        *base = NTASI_DCPEP_CH_OOBCB_BASE; /* not OOBCMD's base -- see header note */
        break;
    case NTASI_DCPEP_RX_ASYNC:
        *base = NTASI_DCPEP_CH_ASYNC_BASE;
        break;
    case NTASI_DCPEP_RX_OOBASYNC:
        *base = NTASI_DCPEP_CH_OOBASYNC_BASE;
        break;
    case NTASI_DCPEP_RX_ACK_CMD:
    case NTASI_DCPEP_RX_ACK_OOBCMD:
    default:
        return NTASI_DCPEP_ERR_ARGUMENT;
    }
    *size = NTASI_DCPEP_CHANNEL_SIZE;
    return NTASI_DCPEP_OK;
}

/* ---- Tag encode/decode ---- */

void ntasi_dcpep_tag_encode(const char tag[4], uint8_t out[4])
{
    out[0] = (uint8_t)tag[3];
    out[1] = (uint8_t)tag[2];
    out[2] = (uint8_t)tag[1];
    out[3] = (uint8_t)tag[0];
}

void ntasi_dcpep_tag_decode(const uint8_t in[4], char tag_out[4])
{
    tag_out[0] = (char)in[3];
    tag_out[1] = (char)in[2];
    tag_out[2] = (char)in[1];
    tag_out[3] = (char)in[0];
}

bool ntasi_dcpep_tag_is_call(const char tag[4])
{
    return tag[0] == 'A';
}

bool ntasi_dcpep_tag_is_callback(const char tag[4])
{
    return tag[0] == 'D'; /* manager.py:53 */
}

int ntasi_dcpep_tag_parse_num(const char tag[4], char *kind, uint16_t *num)
{
    int i;

    if (tag == NULL || kind == NULL || num == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if (tag[0] != 'A' && tag[0] != 'D')
        return NTASI_DCPEP_ERR_ARGUMENT;
    for (i = 1; i < 4; i++) {
        if (tag[i] < '0' || tag[i] > '9')
            return NTASI_DCPEP_ERR_ARGUMENT;
    }

    *kind = tag[0];
    *num = (uint16_t)((tag[1] - '0') * 100 + (tag[2] - '0') * 10 + (tag[3] - '0'));
    return NTASI_DCPEP_OK;
}

int ntasi_dcpep_tag_format(char kind, uint16_t num, char tag_out[4])
{
    if (tag_out == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if ((kind != 'A' && kind != 'D') || num > 999u)
        return NTASI_DCPEP_ERR_ARGUMENT;

    tag_out[0] = kind;
    tag_out[1] = (char)('0' + (num / 100) % 10);
    tag_out[2] = (char)('0' + (num / 10) % 10);
    tag_out[3] = (char)('0' + num % 10);
    return NTASI_DCPEP_OK;
}

/* ---- 12-byte call header pack/parse ---- */

int ntasi_dcpep_call_hdr_pack(const char tag[4], uint32_t in_len, uint32_t out_len,
                               uint8_t out[NTASI_DCPEP_CALL_HDR_SIZE])
{
    if (tag == NULL || out == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    ntasi_dcpep_tag_encode(tag, out + offsetof(struct ntasi_dcpep_call_hdr, tag));
    put_u32le(out + offsetof(struct ntasi_dcpep_call_hdr, in_len), in_len);
    put_u32le(out + offsetof(struct ntasi_dcpep_call_hdr, out_len), out_len);
    return NTASI_DCPEP_OK;
}

int ntasi_dcpep_call_hdr_parse(const uint8_t in[NTASI_DCPEP_CALL_HDR_SIZE], char tag_out[4],
                                uint32_t *in_len, uint32_t *out_len)
{
    if (in == NULL || tag_out == NULL || in_len == NULL || out_len == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    ntasi_dcpep_tag_decode(in + offsetof(struct ntasi_dcpep_call_hdr, tag), tag_out);
    *in_len = get_u32le(in + offsetof(struct ntasi_dcpep_call_hdr, in_len));
    *out_len = get_u32le(in + offsetof(struct ntasi_dcpep_call_hdr, out_len));
    return NTASI_DCPEP_OK;
}

uint32_t ntasi_dcpep_call_data_size(uint32_t in_len, uint32_t out_len)
{
    return NTASI_DCPEP_CALL_HDR_SIZE + in_len + out_len; /* dcpep.py:65 */
}

uint32_t ntasi_dcpep_call_stride(uint32_t in_len, uint32_t out_len)
{
    uint32_t size = ntasi_dcpep_call_data_size(in_len, out_len);
    return (size + (NTASI_DCPEP_STRIDE_ALIGN - 1)) & ~(NTASI_DCPEP_STRIDE_ALIGN - 1); /* dcpep.py:73 */
}

uint32_t ntasi_dcpep_call_out_off(uint32_t off, uint32_t in_len)
{
    return off + NTASI_DCPEP_CALL_HDR_SIZE + in_len; /* dcpep.py:71, 105 */
}

int ntasi_dcpep_call_pack(const char tag[4], const void *in, uint32_t in_len, uint32_t out_len,
                           uint8_t *out, size_t out_cap, uint32_t *data_size)
{
    size_t written;

    if (tag == NULL || out == NULL || data_size == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if (in_len > 0 && in == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    written = (size_t)NTASI_DCPEP_CALL_HDR_SIZE + in_len;
    if (out_cap < written)
        return NTASI_DCPEP_ERR_RANGE;

    ntasi_dcpep_call_hdr_pack(tag, in_len, out_len, out);
    if (in_len > 0)
        memcpy(out + NTASI_DCPEP_CALL_HDR_SIZE, in, in_len);

    *data_size = ntasi_dcpep_call_data_size(in_len, out_len);
    return NTASI_DCPEP_OK;
}

int ntasi_dcpep_cb_parse(const uint8_t *chan_buf, size_t chan_buf_len, uint32_t off, uint32_t len,
                          char tag_out[4], uint32_t *in_len, uint32_t *out_len, size_t *in_data_off,
                          uint32_t *out_off)
{
    uint32_t il = 0, ol = 0;
    char tag[4];
    uint64_t end;

    if (chan_buf == NULL || tag_out == NULL || in_len == NULL || out_len == NULL ||
        in_data_off == NULL || out_off == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;
    if (len < NTASI_DCPEP_CALL_HDR_SIZE)
        return NTASI_DCPEP_ERR_RANGE;

    end = (uint64_t)off + (uint64_t)len;
    if (end > (uint64_t)chan_buf_len)
        return NTASI_DCPEP_ERR_RANGE;

    ntasi_dcpep_call_hdr_parse(chan_buf + off, tag, &il, &ol);
    if ((uint64_t)NTASI_DCPEP_CALL_HDR_SIZE + il > len)
        return NTASI_DCPEP_ERR_RANGE; /* in_data must fit inside [off, off+len) */

    memcpy(tag_out, tag, 4);
    *in_len = il;
    *out_len = ol;
    *in_data_off = (size_t)off + NTASI_DCPEP_CALL_HDR_SIZE;
    *out_off = ntasi_dcpep_call_out_off(off, il);
    return NTASI_DCPEP_OK;
}

/* ---- Pinned methods (framing-level only; ipc.py, drivers/AppleDcp/README.md SS2.6) ---- */

const struct ntasi_dcpep_method ntasi_dcpep_pinned_methods[NTASI_DCPEP_PINNED_METHODS_COUNT] = {
    {"A000", "late_init_signal", true}, /* ipc.py:595; payload Ver-gated (README UNKNOWN) */
    {"D000", "did_boot_signal", false}, /* ipc.py:603 */
    {"A407", "swap_start", true},       /* ipc.py:750 */
    {"A408", "swap_submit_dcp", true},  /* ipc.py:751; 7->14 params at V13_5, ipc.py:724,733 */
};

int ntasi_dcpep_lookup_pinned(const char tag[4], const struct ntasi_dcpep_method **out)
{
    size_t i;

    if (tag == NULL || out == NULL)
        return NTASI_DCPEP_ERR_ARGUMENT;

    for (i = 0; i < NTASI_DCPEP_PINNED_METHODS_COUNT; i++) {
        if (memcmp(tag, ntasi_dcpep_pinned_methods[i].tag, 4) == 0) {
            *out = &ntasi_dcpep_pinned_methods[i];
            return NTASI_DCPEP_OK;
        }
    }
    return NTASI_DCPEP_ERR_NOT_FOUND;
}
