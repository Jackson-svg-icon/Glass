/* SPDX-License-Identifier: MIT */
#include "../AppleDcpDcpepCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dcp-dcpep: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t len, const char *what)
{
    if (memcmp(got, want, len) != 0) {
        printf("apple-dcp-dcpep: FAIL: %s (byte mismatch)\n", what);
        for (size_t i = 0; i < len; i++)
            printf("  [%2zu] got 0x%02x want 0x%02x%s\n", i, got[i], want[i],
                   got[i] != want[i] ? "  <--" : "");
        exit(1);
    }
}

/* ---- Constants ---- */

static void test_constants(void)
{
    check(NTASI_DCPEP_ENDPOINT == 0x37u, "endpoint 0x37 (client.py:11)");

    check(NTASI_DCPEP_TYPE_SET_SHMEM == 0, "TYPE SetShmem");
    check(NTASI_DCPEP_TYPE_INIT_COMPLETE == 1, "TYPE InitComplete");
    check(NTASI_DCPEP_TYPE_MSG == 2, "TYPE Msg");

    check(NTASI_DCPEP_CTX_CB == 0, "CTX CB");
    check(NTASI_DCPEP_CTX_CMD == 2, "CTX CMD");
    check(NTASI_DCPEP_CTX_ASYNC == 3, "CTX ASYNC");
    check(NTASI_DCPEP_CTX_OOBCB == 4, "CTX OOBCB");
    check(NTASI_DCPEP_CTX_OOBCMD == 6, "CTX OOBCMD");
    check(NTASI_DCPEP_CTX_OOBASYNC == 7, "CTX OOBASYNC");

    check(NTASI_DCPEP_SHMEM_SIZE == 0x100000u, "shmem region size (dcpep.py:162)");
    check(NTASI_DCPEP_CHANNEL_SIZE == 0x8000u, "channel size (dcpep.py:126-131)");
    check(NTASI_DCPEP_CALL_HDR_SIZE == 12u, "call header size (dcpep.py:64)");
    check(NTASI_DCPEP_STRIDE_ALIGN == 0x40u, "stride alignment (dcpep.py:73)");
    check(NTASI_DCPEP_MSG_ACK_BIT == 6u, "ACK bit 6 (dcpep.py:34)");
}

/* ---- Message TYPE discrimination ---- */

static void test_msg_type(void)
{
    check(ntasi_dcpep_msg_type(0) == 0, "type of 0");
    check(ntasi_dcpep_msg_type(0xABCDEF1234567895ull) == 5, "type extracts low nibble regardless of rest");
    check(ntasi_dcpep_msg_type(0xFFFFFFFFFFFFFFF2ull) == 2, "type 2 with all other bits set");
}

/* ---- SetShmem (TYPE=0) ---- */

static void test_set_shmem(void)
{
    /* dcp-display-contract.md SS5.4: (0xF00000000 << 16) | 0. */
    uint64_t want = ((uint64_t)0xF00000000ull << 16);
    check(ntasi_dcpep_msg_set_shmem(0xF00000000ull) == want, "set_shmem worked vector");

    uint64_t msg = ntasi_dcpep_msg_set_shmem(0x1234ull);
    check(ntasi_dcpep_msg_type(msg) == NTASI_DCPEP_TYPE_SET_SHMEM, "set_shmem TYPE field");

    uint64_t dva = 0;
    uint8_t flag = 0xff;
    check(ntasi_dcpep_msg_set_shmem_parse(msg, &dva, &flag) == NTASI_DCPEP_OK, "set_shmem_parse ok");
    check(dva == 0x1234ull, "set_shmem_parse dva round trip");
    check(flag == 0, "set_shmem_parse flag defaults 0 (dcpep.py:164 never sets it)");

    /* Wrong TYPE is rejected. */
    check(ntasi_dcpep_msg_set_shmem_parse(ntasi_dcpep_msg_init_complete(), &dva, &flag) ==
              NTASI_DCPEP_ERR_TYPE,
          "set_shmem_parse rejects TYPE=1");
    check(ntasi_dcpep_msg_set_shmem_parse(msg, NULL, &flag) == NTASI_DCPEP_ERR_ARGUMENT,
          "set_shmem_parse null dva");
}

/* ---- InitComplete (TYPE=1) ---- */

static void test_init_complete(void)
{
    uint64_t msg = ntasi_dcpep_msg_init_complete();
    check(msg == 1, "init_complete word == TYPE 1, no other fields (dcpep.py:19-20)");
    check(ntasi_dcpep_msg_is_init_complete(msg), "is_init_complete true");
    check(!ntasi_dcpep_msg_is_init_complete(ntasi_dcpep_msg_set_shmem(0)), "is_init_complete false for SetShmem");
    check(!ntasi_dcpep_msg_is_init_complete(ntasi_dcpep_msg(0, false, 0, 0)), "is_init_complete false for Msg");
}

/* ---- Msg (TYPE=2), the ACK bit, and the worked vectors ---- */

static void test_msg_word(void)
{
    /* drivers/AppleDcp/README.md SS5.4: LEN=16, OFF=0, CTX=CMD(2), ACK=0. */
    uint64_t call = ntasi_dcpep_msg(NTASI_DCPEP_CTX_CMD, false, 0, 16);
    check(call == 0x0000001000000202ull, "dcpep msg worked vector 0x0000001000000202");

    /* Callback ack, CTX=CB(0): 0x42. */
    uint64_t ack = ntasi_dcpep_msg(NTASI_DCPEP_CTX_CB, true, 0, 0);
    check(ack == 0x42ull, "dcpep ack worked vector 0x42");
    check((ack & (1ull << NTASI_DCPEP_MSG_ACK_BIT)) != 0, "ACK bit 6 is set in the ack word");
    check((call & (1ull << NTASI_DCPEP_MSG_ACK_BIT)) == 0, "ACK bit 6 is clear in the call word");

    /* Round trip through the parser. */
    uint8_t ctx = 0xff;
    bool ackf = true;
    uint16_t off = 0xffff;
    uint32_t len = 0xffffffffu;
    check(ntasi_dcpep_msg_parse(call, &ctx, &ackf, &off, &len) == NTASI_DCPEP_OK, "msg_parse ok");
    check(ctx == NTASI_DCPEP_CTX_CMD && !ackf && off == 0 && len == 16, "msg_parse fields round trip");

    /* A large OFF/LEN combination, to exercise the full field width. */
    uint64_t big = ntasi_dcpep_msg(NTASI_DCPEP_CTX_OOBASYNC, true, 0x7ff0, 0x12345678u);
    check(ntasi_dcpep_msg_parse(big, &ctx, &ackf, &off, &len) == NTASI_DCPEP_OK, "msg_parse big ok");
    check(ctx == NTASI_DCPEP_CTX_OOBASYNC, "msg_parse big ctx");
    check(ackf, "msg_parse big ack");
    check(off == 0x7ff0, "msg_parse big off");
    check(len == 0x12345678u, "msg_parse big len");

    /* Wrong TYPE rejected. */
    check(ntasi_dcpep_msg_parse(ntasi_dcpep_msg_set_shmem(0), &ctx, &ackf, &off, &len) ==
              NTASI_DCPEP_ERR_TYPE,
          "msg_parse rejects TYPE=0");
    check(ntasi_dcpep_msg_parse(call, NULL, &ackf, &off, &len) == NTASI_DCPEP_ERR_ARGUMENT,
          "msg_parse null ctx");
}

/* ---- Channel geometry / index math ---- */

static void test_channel_geometry(void)
{
    uint32_t base = 0, size = 0;

    /* dcpep.py:126-131 channel table. */
    struct {
        uint8_t ctx;
        uint32_t want_base;
    } table[] = {
        {NTASI_DCPEP_CTX_CMD, 0x00000u},      {NTASI_DCPEP_CTX_OOBCMD, 0x08000u},
        {NTASI_DCPEP_CTX_ASYNC, 0x40000u},    {NTASI_DCPEP_CTX_OOBASYNC, 0x48000u},
        {NTASI_DCPEP_CTX_CB, 0x60000u},       {NTASI_DCPEP_CTX_OOBCB, 0x68000u},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        check(ntasi_dcpep_channel_base(table[i].ctx, &base, &size) == NTASI_DCPEP_OK,
              "channel_base ok");
        check(base == table[i].want_base, "channel_base value");
        check(size == NTASI_DCPEP_CHANNEL_SIZE, "channel_base size");
    }

    /* The gaps (1, 5) and out-of-range values have no channel. */
    check(ntasi_dcpep_channel_base(1, &base, &size) == NTASI_DCPEP_ERR_ARGUMENT, "channel_base gap 1");
    check(ntasi_dcpep_channel_base(5, &base, &size) == NTASI_DCPEP_ERR_ARGUMENT, "channel_base gap 5");
    check(ntasi_dcpep_channel_base(8, &base, &size) == NTASI_DCPEP_ERR_ARGUMENT, "channel_base ctx 8");
    check(ntasi_dcpep_channel_base(NTASI_DCPEP_CTX_CMD, NULL, &size) == NTASI_DCPEP_ERR_ARGUMENT,
          "channel_base null base");

    uint64_t addr = 0;
    check(ntasi_dcpep_channel_addr(0x1000000000ull, NTASI_DCPEP_CTX_OOBCMD, 0x40, &addr) ==
              NTASI_DCPEP_OK,
          "channel_addr ok");
    check(addr == 0x1000000000ull + 0x08000u + 0x40u, "channel_addr value");
    check(ntasi_dcpep_channel_addr(0, 1, 0, &addr) == NTASI_DCPEP_ERR_ARGUMENT,
          "channel_addr rejects invalid ctx");

    /* dcpep.py:66: assert (self.off + data_size) <= self.bufsize. */
    check(ntasi_dcpep_channel_offset_valid(0x7fc0u, 0x40u), "channel_offset_valid exact fit");
    check(!ntasi_dcpep_channel_offset_valid(0x7fc0u, 0x41u), "channel_offset_valid overflow by 1");
    check(ntasi_dcpep_channel_offset_valid(0, NTASI_DCPEP_CHANNEL_SIZE), "channel_offset_valid whole channel");
    check(!ntasi_dcpep_channel_offset_valid(0xffffffffu, 1u), "channel_offset_valid does not wrap 32-bit");
}

/* ---- Rx dispatch classification (dcpep.py:133-153) ---- */

static void test_rx_classify(void)
{
    enum ntasi_dcpep_rx_route route;

    /* ACK branch (dcpep.py:135-141). */
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_CMD, true, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_ACK_CMD,
          "rx_classify ack CMD");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_CB, true, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_ACK_CMD,
          "rx_classify ack CB routes to ACK_CMD too");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_OOBCMD, true, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_ACK_OOBCMD,
          "rx_classify ack OOBCMD");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_OOBCB, true, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_ACK_OOBCMD,
          "rx_classify ack OOBCB routes to ACK_OOBCMD too");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_ASYNC, true, &route) == NTASI_DCPEP_ERR_TYPE,
          "rx_classify ack on ASYNC is unknown (dcpep.py:141)");

    /* Non-ACK (new callback) branch (dcpep.py:143-152). */
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_CB, false, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_CB,
          "rx_classify cb CB");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_ASYNC, false, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_ASYNC,
          "rx_classify cb ASYNC");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_OOBASYNC, false, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_OOBASYNC,
          "rx_classify cb OOBASYNC");
    /* The gotcha: ctx==OOBCMD with ack=0 reads from the OOBCB channel, not
     * the OOBCMD channel (dcpep.py:145-146). */
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_OOBCMD, false, &route) == NTASI_DCPEP_OK &&
              route == NTASI_DCPEP_RX_OOBCB,
          "rx_classify cb OOBCMD ctx routes to OOBCB channel");
    /* CMD and OOBCB have no meaning in the non-ack branch. */
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_CMD, false, &route) == NTASI_DCPEP_ERR_TYPE,
          "rx_classify cb on CMD is unknown (dcpep.py:152)");
    check(ntasi_dcpep_rx_classify(NTASI_DCPEP_CTX_OOBCB, false, &route) == NTASI_DCPEP_ERR_TYPE,
          "rx_classify cb on OOBCB is unknown (dcpep.py:152)");

    check(ntasi_dcpep_rx_classify(0, false, NULL) == NTASI_DCPEP_ERR_ARGUMENT, "rx_classify null route");

    /* route -> actual channel buffer base. */
    uint32_t base = 0, size = 0;
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_CB, &base, &size) == NTASI_DCPEP_OK &&
              base == NTASI_DCPEP_CH_CB_BASE,
          "route_channel_base RX_CB");
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_OOBCB, &base, &size) == NTASI_DCPEP_OK &&
              base == NTASI_DCPEP_CH_OOBCB_BASE,
          "route_channel_base RX_OOBCB is 0x68000, not OOBCMD's 0x8000");
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_ASYNC, &base, &size) == NTASI_DCPEP_OK &&
              base == NTASI_DCPEP_CH_ASYNC_BASE,
          "route_channel_base RX_ASYNC");
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_OOBASYNC, &base, &size) == NTASI_DCPEP_OK &&
              base == NTASI_DCPEP_CH_OOBASYNC_BASE,
          "route_channel_base RX_OOBASYNC");
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_ACK_CMD, &base, &size) ==
              NTASI_DCPEP_ERR_ARGUMENT,
          "route_channel_base has no buffer for an ack route (ACK_CMD)");
    check(ntasi_dcpep_route_channel_base(NTASI_DCPEP_RX_ACK_OOBCMD, &base, &size) ==
              NTASI_DCPEP_ERR_ARGUMENT,
          "route_channel_base has no buffer for an ack route (ACK_OOBCMD)");
}

/* ---- Tag encode/decode, the A###/D### namespace ---- */

static void test_tags(void)
{
    /* "A000" reversed -> bytes 30 30 30 41 (dcpep.py:64, worked vector). */
    uint8_t out[4];
    ntasi_dcpep_tag_encode("A000", out);
    uint8_t want[4] = {0x30, 0x30, 0x30, 0x41};
    check_bytes(out, want, 4, "tag_encode A000 worked vector");

    char back[4];
    ntasi_dcpep_tag_decode(out, back);
    check(memcmp(back, "A000", 4) == 0, "tag_decode round trip");

    /* A second tag, exercising a non-symmetric byte pattern. */
    uint8_t out2[4];
    ntasi_dcpep_tag_encode("A407", out2);
    uint8_t want2[4] = {0x37, 0x30, 0x34, 0x41}; /* "7","0","4","A" */
    check_bytes(out2, want2, 4, "tag_encode A407");

    check(ntasi_dcpep_tag_is_call("A407"), "tag_is_call A407");
    check(!ntasi_dcpep_tag_is_call("D000"), "tag_is_call rejects D000");
    check(ntasi_dcpep_tag_is_callback("D000"), "tag_is_callback D000 (manager.py:53)");
    check(!ntasi_dcpep_tag_is_callback("A000"), "tag_is_callback rejects A000");

    char kind = 0;
    uint16_t num = 0xffff;
    check(ntasi_dcpep_tag_parse_num("A407", &kind, &num) == NTASI_DCPEP_OK, "tag_parse_num A407 ok");
    check(kind == 'A' && num == 407, "tag_parse_num A407 fields");
    check(ntasi_dcpep_tag_parse_num("D208", &kind, &num) == NTASI_DCPEP_OK, "tag_parse_num D208 ok");
    check(kind == 'D' && num == 208, "tag_parse_num D208 fields");
    check(ntasi_dcpep_tag_parse_num("A000", &kind, &num) == NTASI_DCPEP_OK && num == 0,
          "tag_parse_num A000 num 0");

    check(ntasi_dcpep_tag_parse_num("X000", &kind, &num) == NTASI_DCPEP_ERR_ARGUMENT,
          "tag_parse_num rejects non-A/D kind");
    check(ntasi_dcpep_tag_parse_num("A0X0", &kind, &num) == NTASI_DCPEP_ERR_ARGUMENT,
          "tag_parse_num rejects non-digit");

    char fmt[4];
    check(ntasi_dcpep_tag_format('A', 407, fmt) == NTASI_DCPEP_OK, "tag_format A407 ok");
    check(memcmp(fmt, "A407", 4) == 0, "tag_format A407 bytes");
    check(ntasi_dcpep_tag_format('D', 8, fmt) == NTASI_DCPEP_OK, "tag_format D008 ok");
    check(memcmp(fmt, "D008", 4) == 0, "tag_format D008 zero pads");
    check(ntasi_dcpep_tag_format('A', 1000, fmt) == NTASI_DCPEP_ERR_ARGUMENT,
          "tag_format rejects num > 999");
    check(ntasi_dcpep_tag_format('B', 1, fmt) == NTASI_DCPEP_ERR_ARGUMENT,
          "tag_format rejects kind other than A/D");
}

/* ---- 12-byte call header ---- */

static void test_call_hdr(void)
{
    uint8_t out[NTASI_DCPEP_CALL_HDR_SIZE];
    check(ntasi_dcpep_call_hdr_pack("A000", 0, 4, out) == NTASI_DCPEP_OK, "call_hdr_pack ok");
    uint8_t want[12] = {0x30, 0x30, 0x30, 0x41, 0, 0, 0, 0, 4, 0, 0, 0};
    check_bytes(out, want, 12, "call_hdr_pack A000 in=0 out=4");

    char tag[4];
    uint32_t in_len = 0xff, out_len = 0xff;
    check(ntasi_dcpep_call_hdr_parse(out, tag, &in_len, &out_len) == NTASI_DCPEP_OK,
          "call_hdr_parse ok");
    check(memcmp(tag, "A000", 4) == 0 && in_len == 0 && out_len == 4, "call_hdr_parse round trip");

    check(ntasi_dcpep_call_hdr_pack(NULL, 0, 0, out) == NTASI_DCPEP_ERR_ARGUMENT,
          "call_hdr_pack null tag");
    check(ntasi_dcpep_call_hdr_parse(out, NULL, &in_len, &out_len) == NTASI_DCPEP_ERR_ARGUMENT,
          "call_hdr_parse null tag_out");
}

/* ---- data_size / stride / out_off ---- */

static void test_stride_math(void)
{
    /* drivers/AppleDcp/README.md SS5.4: call_stride(0,4) == 0x40. */
    check(ntasi_dcpep_call_data_size(0, 4) == 16, "call_data_size(0,4) == 16 worked vector");
    check(ntasi_dcpep_call_stride(0, 4) == 0x40u, "call_stride(0,4) == 0x40 worked vector");

    /* A non-trivial alignment: data_size 112 -> stride 128. */
    check(ntasi_dcpep_call_data_size(100, 0) == 112, "call_data_size(100,0)");
    check(ntasi_dcpep_call_stride(100, 0) == 128u, "call_stride(100,0) rounds up to 0x80");

    /* Exactly on a 0x40 boundary already. */
    check(ntasi_dcpep_call_stride(52, 0) == 64u, "call_stride(52,0) exact 0x40 boundary (12+52=64)");

    check(ntasi_dcpep_call_out_off(0, 0) == 12, "call_out_off(0,0)");
    check(ntasi_dcpep_call_out_off(0x40, 17) == 0x40 + 12 + 17, "call_out_off(0x40,17)");
}

/* ---- Full call pack ---- */

static void test_call_pack(void)
{
    uint8_t out[64];
    uint32_t data_size = 0;

    /* drivers/AppleDcp/README.md SS5.4 worked vector. */
    check(ntasi_dcpep_call_pack("A000", NULL, 0, 4, out, sizeof(out), &data_size) == NTASI_DCPEP_OK,
          "call_pack A000 ok");
    uint8_t want[12] = {0x30, 0x30, 0x30, 0x41, 0, 0, 0, 0, 4, 0, 0, 0};
    check_bytes(out, want, 12, "call_pack A000 bytes");
    check(data_size == 16, "call_pack A000 data_size worked vector");

    /* With real input bytes. */
    uint8_t in[3] = {0xAA, 0xBB, 0xCC};
    check(ntasi_dcpep_call_pack("A407", in, sizeof(in), 8, out, sizeof(out), &data_size) ==
              NTASI_DCPEP_OK,
          "call_pack A407 ok");
    uint8_t want2[15] = {0x37, 0x30, 0x34, 0x41, 3, 0, 0, 0, 8, 0, 0, 0, 0xAA, 0xBB, 0xCC};
    check_bytes(out, want2, 15, "call_pack A407 bytes (header + input, no output region written)");
    check(data_size == 12 + 3 + 8, "call_pack A407 data_size == 12+in_len+out_len");

    /* Bounds / argument checks. */
    check(ntasi_dcpep_call_pack("A407", in, sizeof(in), 8, out, 14, &data_size) ==
              NTASI_DCPEP_ERR_RANGE,
          "call_pack rejects out_cap smaller than header+input");
    check(ntasi_dcpep_call_pack("A407", in, sizeof(in), 8, out, 15, &data_size) == NTASI_DCPEP_OK,
          "call_pack accepts out_cap exactly header+input");
    check(ntasi_dcpep_call_pack(NULL, in, sizeof(in), 8, out, sizeof(out), &data_size) ==
              NTASI_DCPEP_ERR_ARGUMENT,
          "call_pack null tag");
    check(ntasi_dcpep_call_pack("A407", NULL, sizeof(in), 8, out, sizeof(out), &data_size) ==
              NTASI_DCPEP_ERR_ARGUMENT,
          "call_pack null in with nonzero in_len");
    check(ntasi_dcpep_call_pack("A000", NULL, 0, 4, out, sizeof(out), NULL) ==
              NTASI_DCPEP_ERR_ARGUMENT,
          "call_pack null data_size out");
}

/* ---- Inbound callback parse ---- */

static void test_cb_parse(void)
{
    uint8_t chan_buf[128];
    memset(chan_buf, 0, sizeof(chan_buf));

    uint32_t off = 0x20;
    uint8_t hdr[NTASI_DCPEP_CALL_HDR_SIZE];
    check(ntasi_dcpep_call_hdr_pack("D208", 5, 10, hdr) == NTASI_DCPEP_OK, "cb build: hdr_pack");
    memcpy(chan_buf + off, hdr, sizeof(hdr));
    uint8_t indata[5] = {0x01, 0x02, 0x03, 0x04, 0x05};
    memcpy(chan_buf + off + NTASI_DCPEP_CALL_HDR_SIZE, indata, sizeof(indata));

    uint32_t len = ntasi_dcpep_call_data_size(5, 10); /* 27: DCP reserves the out_len region too */
    check(len == 27, "cb build: data_size");

    char tag[4];
    uint32_t in_len = 0, out_len = 0, out_off = 0;
    size_t in_data_off = 0;
    check(ntasi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, len, tag, &in_len, &out_len,
                               &in_data_off, &out_off) == NTASI_DCPEP_OK,
          "cb_parse ok");
    check(memcmp(tag, "D208", 4) == 0, "cb_parse tag");
    check(in_len == 5 && out_len == 10, "cb_parse in_len/out_len");
    check(in_data_off == (size_t)off + NTASI_DCPEP_CALL_HDR_SIZE, "cb_parse in_data_off");
    check(memcmp(chan_buf + in_data_off, indata, sizeof(indata)) == 0, "cb_parse in_data bytes");
    check(out_off == off + NTASI_DCPEP_CALL_HDR_SIZE + 5, "cb_parse out_off");

    /* len shorter than the 12-byte header. */
    check(ntasi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, 11, tag, &in_len, &out_len,
                               &in_data_off, &out_off) == NTASI_DCPEP_ERR_RANGE,
          "cb_parse rejects len < 12");

    /* off+len overruns the supplied buffer. */
    check(ntasi_dcpep_cb_parse(chan_buf, 40, off, len, tag, &in_len, &out_len, &in_data_off,
                               &out_off) == NTASI_DCPEP_ERR_RANGE,
          "cb_parse rejects off+len > chan_buf_len");

    /* A header claiming more input than len actually covers. */
    uint8_t bad[NTASI_DCPEP_CALL_HDR_SIZE];
    check(ntasi_dcpep_call_hdr_pack("D000", 20, 0, bad) == NTASI_DCPEP_OK, "cb build: bad hdr_pack");
    memcpy(chan_buf + off, bad, sizeof(bad));
    check(ntasi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, 17 /* 12+5, not enough for in_len=20 */,
                               tag, &in_len, &out_len, &in_data_off, &out_off) == NTASI_DCPEP_ERR_RANGE,
          "cb_parse rejects in_len overrunning len (stricter than dcpep.py's silent slice truncation)");

    check(ntasi_dcpep_cb_parse(NULL, sizeof(chan_buf), off, len, tag, &in_len, &out_len, &in_data_off,
                               &out_off) == NTASI_DCPEP_ERR_ARGUMENT,
          "cb_parse null chan_buf");
}

/* ---- Pinned methods ---- */

static void test_pinned_methods(void)
{
    check(NTASI_DCPEP_PINNED_METHODS_COUNT == 4, "pinned methods count");

    const struct ntasi_dcpep_method *m = NULL;
    check(ntasi_dcpep_lookup_pinned("A000", &m) == NTASI_DCPEP_OK, "lookup A000");
    check(strcmp(m->name, "late_init_signal") == 0 && m->is_call, "A000 late_init_signal (ipc.py:595)");

    check(ntasi_dcpep_lookup_pinned("D000", &m) == NTASI_DCPEP_OK, "lookup D000");
    check(strcmp(m->name, "did_boot_signal") == 0 && !m->is_call, "D000 did_boot_signal (ipc.py:603)");

    check(ntasi_dcpep_lookup_pinned("A407", &m) == NTASI_DCPEP_OK, "lookup A407");
    check(strcmp(m->name, "swap_start") == 0 && m->is_call, "A407 swap_start (ipc.py:750)");

    check(ntasi_dcpep_lookup_pinned("A408", &m) == NTASI_DCPEP_OK, "lookup A408");
    check(strcmp(m->name, "swap_submit_dcp") == 0 && m->is_call, "A408 swap_submit_dcp (ipc.py:751)");

    check(ntasi_dcpep_lookup_pinned("A999", &m) == NTASI_DCPEP_ERR_NOT_FOUND, "lookup unknown tag");
    check(ntasi_dcpep_lookup_pinned(NULL, &m) == NTASI_DCPEP_ERR_ARGUMENT, "lookup null tag");

    /* Cross-check every pinned entry's is_call flag against the A/D naming
     * convention it's also expected to satisfy. */
    for (unsigned i = 0; i < NTASI_DCPEP_PINNED_METHODS_COUNT; i++) {
        const struct ntasi_dcpep_method *e = &ntasi_dcpep_pinned_methods[i];
        check(ntasi_dcpep_tag_is_call(e->tag) == e->is_call, "pinned method is_call matches tag prefix");
        char kind = 0;
        uint16_t num = 0;
        check(ntasi_dcpep_tag_parse_num(e->tag, &kind, &num) == NTASI_DCPEP_OK,
              "pinned method tag follows the A###/D### convention");
    }
}

int main(void)
{
    test_constants();
    test_msg_type();
    test_set_shmem();
    test_init_complete();
    test_msg_word();
    test_channel_geometry();
    test_rx_classify();
    test_tags();
    test_call_hdr();
    test_stride_math();
    test_call_pack();
    test_cb_parse();
    test_pinned_methods();

    printf("apple-dcp-dcpep: classic dcpep full-RPC endpoint codec contract passed\n");
    return 0;
}
