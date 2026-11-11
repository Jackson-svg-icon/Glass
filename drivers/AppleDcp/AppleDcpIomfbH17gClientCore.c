/* SPDX-License-Identifier: MIT */
/* Behaviour derived from the MIT option of the Asahi Linux DCP driver
 * (iomfb_template.c, iomfb_h17p.c at aurora-silicon/linux e50ba38); line
 * references are to that tree. Copyright The Asahi Linux Contributors */
#include "AppleDcpIomfbH17gClientCore.h"
#include <string.h>

#define ALIGN_UP(v, a) (((v) + ((a) - 1u)) & ~((uint64_t)(a) - 1u))

static const struct asi_dcp_h17g_call_info calls[ASI_DCP_H17G_CALL_COUNT] = {
    [ASI_DCP_H17G_A000_LATE_INIT_SIGNAL] = {"late_init_signal", "A000", "A000", 4, 4},
    [ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS] = {"setup_video_limits", "A025", "A029", 0, 0},
    [ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS] = {"update_notify_clients_dcp", "A031", "A035", 0x6c, 0},
    [ASI_DCP_H17G_A037_DFB_QUERY] = {"dfb_query", "A033", "A037", 0, 4},
    [ASI_DCP_H17G_A038_GET_DFB_INFO] = {"get_dfb_info", "A034", "A038", 0x2c, 0x2c},
    [ASI_DCP_H17G_A039_GET_DFB_COMPRESSION] = {"get_dfb_compression_info", "A035", "A039", 8, 8},
    [ASI_DCP_H17G_A103_GET_DFB_LAYOUT] = {"get_dfb_layout", "A103", "A103", 0xc, 8},
    [ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS] = {"set_dfb_dimensions", "A104", "A104", 8, 0},
    [ASI_DCP_H17G_A105_COMMIT_DFB_INFO] = {"commit_dfb_info", "A105", "A105", 0, 0},
    [ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED] = {"pmu_service_matched", "A131", "A131", 0, 4},
    [ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED] = {"backlight_service_matched", "A132", "A132", 0, 4},
    [ASI_DCP_H17G_A380_DFB_READY_QUERY] = {"dfb_ready_query", "A380", "A380", 0, 4},
    [ASI_DCP_H17G_A385_SET_CREATE_DFB] = {"set_create_dfb", "A385", "A385", 0, 0},
    [ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT] = {"vi_set_temperature_hint", "A386", "A386", 0, 4},
    [ASI_DCP_H17G_A401_START_SIGNAL] = {"start_signal", "A401", "A401", 0, 4},
    [ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE] = {"set_display_device", "A411", "A411", 4, 4},
    [ASI_DCP_H17G_A412_IS_MAIN_DISPLAY] = {"is_main_display", "A412", "A412", 0, 4},
    [ASI_DCP_H17G_A414_PIPE_CFG_414] = {"pipe_cfg_414", "A414", "A414", 8, 8},
    [ASI_DCP_H17G_A415_PIPE_CFG_415] = {"pipe_cfg_415", "A415", "A415", 0xc, 0xc},
    [ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE] = {"get_color_remap_mode", "A427", "A427", 8, 8},
    [ASI_DCP_H17G_A445_GET_DFB_STATE] = {"get_dfb_state", "A445", "A445", 4, 8},
    [ASI_DCP_H17G_A446_CREATE_DEFAULT_FB] = {"create_default_fb", "A446", "A446", 0, 4},
    [ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS] = {"enable_disable_video_power_savings", "A450", "A450", 4, 4},
    [ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN] = {"first_client_open", "A457", "A457", 0, 0},
    [ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES] = {"set_display_refresh_properties", "A465", "A465", 0, 4},
    [ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER] = {"flush_supports_power", "A468", "A468", 4, 0},
    [ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE] = {"register_dfb_surface", "A472", "A472", 0x230, 4},
    [ASI_DCP_H17G_A474_PIPE_QUERY_474] = {"pipe_query_474", "A474", "A474", 0, 4},
    [ASI_DCP_H17G_A476_PIPE_SET_476] = {"pipe_set_476", "A476", "A476", 4, 0},
    [ASI_DCP_H17G_A478_PIPE_QUERY_478] = {"pipe_query_478", "A478", "A478", 0, 4},
};

const struct asi_dcp_h17g_call_info *asi_dcp_h17g_call_info(
    enum asi_dcp_h17g_call call)
{
    if ((unsigned int)call >= ASI_DCP_H17G_CALL_COUNT)
        return NULL;
    return &calls[call];
}

/* h17p.c cb_handlers (639-710): the 70 handled numbers. */
static const uint16_t handled[] = {
    0, 1, 2, 3, 6, 100, 101, 102, 104, 107, 108, 109, 110, 111, 112, 113,
    114, 117, 118, 119, 120, 121, 122, 123, 124, 125, 127, 128, 129, 130,
    201, 202, 206, 207, 208, 209, 300, 400, 401, 404, 406, 408, 411, 413,
    414, 415, 451, 452, 454, 552, 561, 563, 565, 567, 572, 574, 575, 576,
    582, 583, 584, 585, 590, 592, 593, 594, 595, 597, 598, 599,
};

bool asi_dcp_h17g_callback_handled(unsigned int number)
{
    for (size_t i = 0; i < sizeof(handled) / sizeof(handled[0]); ++i)
        if (handled[i] == number)
            return true;
    return false;
}

/* ---- bounded little-endian access ---- */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

struct reply {
    struct asi_dcp_h17g_client *client;
    unsigned int number;
    uint8_t *out;
    uint32_t len;
    uint8_t buf[0x50]; /* staging for the fixed-size replies below */
};

/* Commit `size` staged bytes, truncated to the real reply area. */
static void reply_commit(struct reply *r, const uint8_t *data, uint32_t size)
{
    uint32_t n = size < r->len ? size : r->len;
    if (n < size) {
        r->client->short_replies++;
        r->client->last_short = r->number;
    }
    if (n)
        memcpy(r->out, data, n);
}

static void reply_u8(struct reply *r, uint8_t v)
{
    reply_commit(r, &v, 1);
}

static bool need(struct asi_dcp_h17g_client *c, unsigned int number,
                 uint32_t in_len, uint32_t want)
{
    if (in_len >= want)
        return true;
    c->short_requests++;
    c->last_short = number;
    return false;
}

static void note(struct asi_dcp_h17g_client *c, uint32_t chain, uint32_t step)
{
    if (c->ops.note)
        c->ops.note(c->opaque, chain, step);
}

static int call(struct asi_dcp_h17g_client *c, enum asi_dcp_h17g_call which,
                const void *input, uint8_t *output)
{
    const struct asi_dcp_h17g_call_info *info = &calls[which];
    return c->ops.call(c->opaque, info->wire_tag, input, info->in_len,
                       info->out_len, output) == 0
               ? ASI_DCP_H17G_CLIENT_OK
               : ASI_DCP_H17G_CLIENT_ERR_CALL;
}

/* ---- D121 start_hardware_boot (tmpl.c:1562-1732) ---- */

static void boot_chain(struct asi_dcp_h17g_client *c, struct reply *r)
{
    static const enum asi_dcp_h17g_call order[] = {
        ASI_DCP_H17G_A385_SET_CREATE_DFB, ASI_DCP_H17G_A446_CREATE_DEFAULT_FB,
        ASI_DCP_H17G_A039_GET_DFB_COMPRESSION, ASI_DCP_H17G_A038_GET_DFB_INFO,
        ASI_DCP_H17G_A103_GET_DFB_LAYOUT, ASI_DCP_H17G_A445_GET_DFB_STATE,
        ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS, ASI_DCP_H17G_A105_COMMIT_DFB_INFO,
        ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS, ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER,
        ASI_DCP_H17G_A037_DFB_QUERY, ASI_DCP_H17G_A000_LATE_INIT_SIGNAL,
        ASI_DCP_H17G_A380_DFB_READY_QUERY,
        ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES,
    };
    uint8_t in[0x2c], out[0x2c];

    c->boot_seen = 1;
    c->boot_ok = 0;
    c->boot_status = ASI_DCP_H17G_CLIENT_OK;
    for (unsigned int i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        memset(in, 0, sizeof(in));
        memset(out, 0xff, sizeof(out)); /* unwritten must not look like 0 */
        switch (order[i]) {
        case ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS:
            put32(in, c->dfb_width);
            put32(in + 4, c->dfb_height);
            break;
        case ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER:
            put32(in, 1);
            break;
        case ASI_DCP_H17G_A000_LATE_INIT_SIGNAL:
            put32(in, 1); /* H17G sends 1, H17P 0 (tmpl.c:1591) */
            break;
        default:
            break;
        }
        c->boot_step = (uint8_t)(i + 1u);
        note(c, ASI_DCP_H17G_NOTE_BOOT, c->boot_step);
        if (call(c, order[i], in, out) != ASI_DCP_H17G_CLIENT_OK) {
            c->boot_status = ASI_DCP_H17G_CLIENT_ERR_CALL;
            c->nested_failures++;
            reply_u8(r, 0);
            return;
        }
        if (order[i] == ASI_DCP_H17G_A445_GET_DFB_STATE) {
            c->dfb_width = get32(out);
            c->dfb_height = get32(out + 4);
            if (c->dfb_width == 0 || c->dfb_height == 0 ||
                c->dfb_width > 16384 || c->dfb_height > 16384) {
                c->boot_status = ASI_DCP_H17G_CLIENT_ERR_REPLY;
                reply_u8(r, 0);
                return;
            }
        }
    }
    c->boot_ok = 1;
    reply_u8(r, 1);
}

/* One nested call, then byte 0 = success (D000, D100, D206, D207). */
static void nested_then_true(struct asi_dcp_h17g_client *c, struct reply *r,
                             enum asi_dcp_h17g_call which, bool reply_bool)
{
    uint8_t out[4];
    memset(out, 0xff, sizeof(out));
    if (call(c, which, NULL, out) != ASI_DCP_H17G_CLIENT_OK) {
        c->nested_failures++;
        if (reply_bool)
            reply_u8(r, 0);
        return;
    }
    if (reply_bool)
        reply_u8(r, 1);
}

/* D582: register the default framebuffer surface (tmpl.c:728-784). */
static void create_dfb_surface(struct asi_dcp_h17g_client *c, struct reply *r)
{
    uint8_t req[0x230], out[4];

    memset(req, 0, sizeof(req));
    req[0x002] = 0x01;
    memcpy(req + 0x00b, "8a3b", 4); /* fourcc 'b3a8', byte-reversed */
    req[0x019] = 0x01;
    req[0x01b] = 0x01;
    req[0x01c] = 0x01;
    req[0x02b] = 0x4d;
    req[0x02c] = 0x01;
    req[0x035] = 0x02; /* default surface id */
    req[0x051] = 0x01;
    req[0x149] = 0x01;
    /* +0x22c surface_null = 0 */
    memset(out, 0xff, sizeof(out));
    if (call(c, ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE, req, out) !=
        ASI_DCP_H17G_CLIENT_OK) {
        c->nested_failures++;
        reply_u8(r, 0);
        return;
    }
    reply_u8(r, 1);
}

static uint32_t memdesc_alloc(struct asi_dcp_h17g_client *c)
{
    for (uint32_t id = 1; id < ASI_DCP_H17G_MAX_MEMDESC; ++id)
        if (!c->memdesc[id].used)
            return id;
    return 0;
}

static struct asi_dcp_h17g_memdesc *memdesc_get(struct asi_dcp_h17g_client *c,
                                                uint64_t id)
{
    if (id == 0 || id >= ASI_DCP_H17G_MAX_MEMDESC || !c->memdesc[id].used)
        return NULL;
    return &c->memdesc[id];
}

static void d451_allocate_buffer(struct asi_dcp_h17g_client *c,
                                 struct reply *r, const uint8_t *in,
                                 uint32_t in_len)
{
    uint64_t size, alloc, paddr = 0, dva = 0;
    void *cookie = NULL;
    uint32_t id;

    if (!need(c, r->number, in_len, 0x14))
        return;
    size = get64(in + 4);
    id = memdesc_alloc(c);
    if (size == 0 || size > (UINT64_C(1) << 40) || id == 0 ||
        c->ops.alloc_buffer == NULL)
        return; /* all-zero reply */
    alloc = ALIGN_UP(ALIGN_UP(size, 0x1000u), 0x4000u);
    if (c->ops.alloc_buffer(c->opaque, alloc, &paddr, &dva, &cookie) != 0)
        return;
    c->memdesc[id] = (struct asi_dcp_h17g_memdesc){1, 0, 0, dva, alloc, cookie};
    c->memdesc_active++;
    memset(r->buf, 0, 0x1c);
    put64(r->buf, paddr);
    put64(r->buf + 8, dva);
    put64(r->buf + 16, ALIGN_UP(size, 0x1000u));
    put32(r->buf + 24, id);
    reply_commit(r, r->buf, 0x1c);
}

static void d452_map_physical(struct asi_dcp_h17g_client *c, struct reply *r,
                              const uint8_t *in, uint32_t in_len)
{
    uint64_t paddr, size, end, dva = 0;
    void *cookie = NULL;
    uint32_t id;

    if (!need(c, r->number, in_len, 0x18))
        return;
    paddr = get64(in);
    size = ALIGN_UP(get64(in + 8), 0x1000u);
    if (size == 0 || paddr > UINT64_MAX - size || c->ops.map_physical == NULL)
        return;
    end = paddr + size;
    for (unsigned int i = 0; i < ASI_DCP_H17G_REGISTER_WINDOWS; ++i) {
        const struct asi_dcp_h17g_window *w = &c->regs[i];
        if (w->length == 0 || paddr < w->base || end > w->base + w->length)
            continue;
        id = memdesc_alloc(c);
        if (id == 0 ||
            c->ops.map_physical(c->opaque, paddr, size, &dva, &cookie) != 0)
            return;
        c->memdesc[id] = (struct asi_dcp_h17g_memdesc){1, 1, 0, dva, size, cookie};
        c->memdesc_active++;
        memset(r->buf, 0, 0x14);
        put64(r->buf, dva);
        put64(r->buf + 8, size);
        put32(r->buf + 16, id);
        reply_commit(r, r->buf, 0x14);
        return;
    }
}

static void d454_release(struct asi_dcp_h17g_client *c, struct reply *r,
                         const uint8_t *in, uint32_t in_len)
{
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, 4))
        return;
    m = memdesc_get(c, get32(in));
    if (m == NULL) {
        reply_u8(r, 0);
        return;
    }
    if (m->piodma_mapped && c->ops.unmap_piodma)
        c->ops.unmap_piodma(c->opaque, m->cookie);
    if (c->ops.release)
        c->ops.release(c->opaque, m->cookie);
    memset(m, 0, sizeof(*m));
    c->memdesc_active--;
    reply_u8(r, 1);
}

static void d201_map_piodma(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    uint64_t buffer;
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, 0xc))
        return;
    buffer = get64(in);
    m = memdesc_get(c, buffer);
    memset(r->buf, 0, 0x10);
    put32(r->buf, (uint32_t)buffer);
    if (m == NULL || m->physical || c->ops.map_piodma == NULL ||
        (!m->piodma_mapped &&
         c->ops.map_piodma(c->opaque, m->cookie, m->dva) != 0)) {
        c->piodma_rejects++;
        reply_commit(r, r->buf, 0x10); /* {buffer, dva 0, 0} */
        return;
    }
    m->piodma_mapped = 1;
    put64(r->buf + 4, m->dva);
    reply_commit(r, r->buf, 0x10);
}

static void d202_unmap_piodma(struct asi_dcp_h17g_client *c, struct reply *r,
                              const uint8_t *in, uint32_t in_len)
{
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, 0x1a))
        return;
    m = memdesc_get(c, get64(in));
    if (m && m->piodma_mapped && m->dva == get64(in + 16) &&
        c->ops.unmap_piodma) {
        c->ops.unmap_piodma(c->opaque, m->cookie);
        m->piodma_mapped = 0;
    }
}

static void prop_close(struct asi_dcp_h17g_client *c)
{
    if (c->prop && c->ops.prop_free)
        c->ops.prop_free(c->opaque, c->prop);
    c->prop = NULL;
    c->prop_length = 0;
    c->prop_open = 0;
}

static void d127_prop_start(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    void *buffer = NULL;
    uint32_t length;

    if (!need(c, r->number, in_len, 4))
        return;
    length = get32(in);
    if (c->prop_open || length == 0 || length > ASI_DCP_H17G_PROP_MAX_BYTES ||
        c->ops.prop_alloc == NULL ||
        c->ops.prop_alloc(c->opaque, length, &buffer) != 0 || buffer == NULL) {
        c->prop_rejects++;
        reply_u8(r, 0);
        return;
    }
    memset(buffer, 0, length);
    c->prop = buffer;
    c->prop_length = length;
    c->prop_open = 1;
    reply_u8(r, 1);
}

static void d128_prop_chunk(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    uint32_t offset, length;

    if (!need(c, r->number, in_len, 0x1008))
        return;
    offset = get32(in + 0x1000);
    length = get32(in + 0x1004);
    if (!c->prop_open || length > 0x1000 || offset > c->prop_length ||
        length > c->prop_length - offset) {
        c->prop_rejects++;
        reply_u8(r, 0);
        return;
    }
    memcpy(c->prop + offset, in, length);
    reply_u8(r, 1);
}

static bool key_is(const uint8_t *key, const char *name)
{
    size_t n = strlen(name);
    return memcmp(key, name, n) == 0 && key[n] == 0;
}

static void d129_prop_end(struct asi_dcp_h17g_client *c, struct reply *r,
                          const uint8_t *in, uint32_t in_len)
{
    bool ok;

    if (!need(c, r->number, in_len, 0x40)) {
        prop_close(c);
        return;
    }
    ok = c->prop_open && c->prop_length >= 4 && get32(c->prop) == 0xd3u;
    if (ok && key_is(in, "TimingElements"))
        c->timing_elements_length = c->prop_length;
    else if (ok && key_is(in, "DisplayAttributes"))
        c->display_attributes_length = c->prop_length;
    if (!ok)
        c->prop_rejects++;
    prop_close(c);
    reply_u8(r, ok ? 1 : 0);
}

int asi_dcp_h17g_client_init(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window regs[ASI_DCP_H17G_REGISTER_WINDOWS],
    uint64_t clock_hz)
{
    if (client == NULL || ops == NULL || ops->call == NULL || regs == NULL)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    memset(client, 0, sizeof(*client));
    client->ops = *ops;
    client->opaque = opaque;
    memcpy(client->regs, regs, sizeof(client->regs));
    client->clock_hz = clock_hz;
    client->brightness_scale = ASI_DCP_H17G_BRIGHTNESS_SCALE_DEFAULT;
    client->initialized = 1;
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_callback(struct asi_dcp_h17g_client *c,
                                 const char tag[4], const uint8_t *in,
                                 uint32_t in_len, uint8_t *out,
                                 uint32_t out_len)
{
    struct reply r;
    unsigned int number;

    if (c == NULL || !c->initialized || tag == NULL ||
        (in == NULL && in_len) || (out == NULL && out_len))
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (tag[0] != 'D' || tag[1] < '0' || tag[1] > '9' || tag[2] < '0' ||
        tag[2] > '9' || tag[3] < '0' || tag[3] > '9')
        return ASI_DCP_H17G_CLIENT_UNHANDLED;
    number = (unsigned int)(tag[1] - '0') * 100u +
             (unsigned int)(tag[2] - '0') * 10u + (unsigned int)(tag[3] - '0');
    if (!asi_dcp_h17g_callback_handled(number)) {
        c->callbacks_unknown++;
        c->last_unknown = number;
        return ASI_DCP_H17G_CLIENT_UNHANDLED;
    }
    memset(&r, 0, sizeof(r));
    r.client = c;
    r.number = number;
    r.out = out;
    r.len = out_len;
    c->callbacks_handled++;

    switch (number) {
    /* trampoline_true */
    case 1: case 108: case 109: case 110: case 111: case 113: case 413:
    case 415: case 552: case 561: case 563: case 565: case 567:
    /* create_backlight_service: true for the J813 eDP panel */
    case 112:
        reply_u8(&r, 1);
        break;
    /* trampoline_false: is_dark_boot, waking_from_hibernate, isDFBAllocated */
    case 122: case 123: case 597: case 598:
        reply_u8(&r, 0);
        break;
    /* trampoline_zero */
    case 101: case 118: case 119: case 120: case 124: case 572:
        memset(r.buf, 0, 4);
        reply_commit(&r, r.buf, 4);
        break;
    /* trampoline_nop and H17G no-reply handlers */
    case 2: case 102: case 104: case 107: case 117: case 208: case 404:
    case 406: case 576: case 583: case 584: case 592: case 595: case 599:
    case 400: /* provider property: zero length on H17G (h17p.c:441) */
    case 401: /* get_uint_prop: no mini-LED panel on J813 */
    case 574: /* luma span: zero on H17G (h17p.c:495) */
        break;
    case 0:   /* nested A033 dfb_query (H17G A037) */
        nested_then_true(c, &r, ASI_DCP_H17G_A037_DFB_QUERY, true);
        break;
    case 100: /* nested A386; acked with no reply byte */
        nested_then_true(c, &r, ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT,
                         false);
        break;
    case 206:
        nested_then_true(c, &r, ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED, true);
        break;
    case 207:
        nested_then_true(c, &r, ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED,
                         true);
        break;
    case 121:
        boot_chain(c, &r);
        break;
    case 582:
        create_dfb_surface(c, &r);
        break;
    case 3: /* rt_bandwidth: physical scratch and doorbell (h17p.c:278) */
        if (!need(c, number, in_len, 4) || (get32(in) & 1u))
            break;
        memset(r.buf, 0, 0x14);
        put64(r.buf, c->regs[5].base);
        put64(r.buf + 8, c->regs[6].base);
        reply_commit(&r, r.buf, 0x14);
        break;
    case 6: /* set_frame_sync_props: identity scale (tmpl.c:1773) */
        memset(r.buf, 0, 0x50);
        put32(r.buf + 0x24, 0x10000);
        put32(r.buf + 0x28, 0x10000);
        put32(r.buf + 0x2c, 0x10000);
        reply_commit(&r, r.buf, 0x50);
        break;
    case 114: /* CoreAnalyticsSendEvent: empty dictionary 'd' + 0x1003 zeros */
        if (out_len)
            out[0] = 0x64;
        if (out_len < 0x1004) {
            c->short_replies++;
            c->last_short = number;
        }
        break;
    case 125: /* read_edt_data: echo the default, ret 0 */
        if (!need(c, number, in_len, 0x64))
            break;
        memset(r.buf, 0, 0x21);
        memcpy(r.buf, in + 0x44, 4);
        reply_commit(&r, r.buf, 0x21);
        break;
    case 127:
        d127_prop_start(c, &r, in, in_len);
        break;
    case 128:
        d128_prop_chunk(c, &r, in, in_len);
        break;
    case 129:
        d129_prop_end(c, &r, in, in_len);
        break;
    case 130: /* allocate_bandwidth */
        if (!need(c, number, in_len, 0x22))
            break;
        memset(r.buf, 0, 0x14);
        memcpy(r.buf, in, 16);
        put32(r.buf + 16, 1);
        reply_commit(&r, r.buf, 0x14);
        break;
    case 201:
        d201_map_piodma(c, &r, in, in_len);
        break;
    case 202:
        d202_unmap_piodma(c, &r, in, in_len);
        break;
    case 209:
        put64(r.buf, c->ops.wall_clock_ms ? c->ops.wall_clock_ms(c->opaque) : 0);
        reply_commit(&r, r.buf, 8);
        break;
    case 300: /* pr_publish: NITS ids 15 and 19 on H17G */
        if (!need(c, number, in_len, 8))
            break;
        if ((get32(in) == 15 || get32(in) == 19) && c->brightness_scale) {
            c->reported_nits = get32(in + 4) / c->brightness_scale;
            c->nits_valid = 1;
            c->nits_reports++;
        }
        break;
    case 408: /* getClockFrequency */
        if (!need(c, number, in_len, 8))
            break;
        put64(r.buf, get32(in + 4) == ASI_DCP_H17G_CLOCK_REF ? c->clock_hz : 0);
        reply_commit(&r, r.buf, 8);
        break;
    case 411: /* mapDeviceMemoryWithIndex: DVA == physical address */
        if (!need(c, number, in_len, 0x10))
            break;
        memset(r.buf, 0, 0x1c);
        if (get32(in + 4) < ASI_DCP_H17G_REGISTER_WINDOWS) {
            const struct asi_dcp_h17g_window *w = &c->regs[get32(in + 4)];
            put64(r.buf, w->base);
            put64(r.buf + 8, w->base);
            put64(r.buf + 16, w->length);
        } else {
            put32(r.buf + 24, 1);
        }
        reply_commit(&r, r.buf, 0x1c);
        break;
    case 414: /* setProperty int: FMOI / Brightness_Scale */
        if (!need(c, number, in_len, 0x50))
            break;
        if (memcmp(in, "FMOI", 4) == 0 && key_is(in + 4, "Brightness_Scale") &&
            get64(in + 0x44) != 0 && get64(in + 0x44) <= UINT32_MAX)
            c->brightness_scale = (uint32_t)get64(in + 0x44);
        reply_u8(&r, 1);
        break;
    case 451:
        d451_allocate_buffer(c, &r, in, in_len);
        break;
    case 452:
        d452_map_physical(c, &r, in, in_len);
        break;
    case 454:
        d454_release(c, &r, in, in_len);
        break;
    case 575: /* hotplug_gated */
        if (!need(c, number, in_len, 0x58))
            break;
        c->hotplug_events++;
        c->hotplug_connected = get64(in);
        if (in[0x54] == 0)
            reply_commit(&r, in + 8, 0x4c);
        break;
    case 585: /* swap_info_notify_dispatch */
        if (!need(c, number, in_len, 0xe4))
            break;
        if (in[0xe0] == 0)
            reply_commit(&r, in, 0xe0);
        break;
    case 590: /* swap_complete_ap_gated */
        if (!need(c, number, in_len, 4))
            break;
        c->swap_completions++;
        c->last_swap_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_swap_id, 1);
        break;
    case 593: /* abort_swap_ap_gated: trace only on H17G */
        if (!need(c, number, in_len, 4))
            break;
        c->swap_aborts++;
        c->last_abort_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_abort_id, 0);
        break;
    case 594: /* enable_backlight_message_ap_gated */
        c->backlight_enable_requests++;
        break;
    default:
        break;
    }
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_start(struct asi_dcp_h17g_client *c)
{
    /* dcp_client_open_seq (tmpl.c:4021-4029), H17G wire tags. */
    static const enum asi_dcp_h17g_call open_seq[21] = {
        ASI_DCP_H17G_A445_GET_DFB_STATE, ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE,
        ASI_DCP_H17G_A445_GET_DFB_STATE, ASI_DCP_H17G_A415_PIPE_CFG_415,
        ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A414_PIPE_CFG_414, ASI_DCP_H17G_A478_PIPE_QUERY_478,
        ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN, ASI_DCP_H17G_A474_PIPE_QUERY_474,
        ASI_DCP_H17G_A478_PIPE_QUERY_478, ASI_DCP_H17G_A476_PIPE_SET_476,
        ASI_DCP_H17G_A478_PIPE_QUERY_478,
    };
    static const uint32_t notify_clients[8] = {6, 7, 8, 10, 11, 12, 25, 26};
    uint8_t in[0x6c], out[0x10];
    uint32_t a035 = 0;

    if (c == NULL || !c->initialized)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (c->start_step != 0)
        return ASI_DCP_H17G_CLIENT_ERR_STATE; /* A411 must never repeat */
    c->start_status = ASI_DCP_H17G_CLIENT_OK;

#define STEP(which, fill)                                                   \
    do {                                                                    \
        memset(in, 0, sizeof(in));                                          \
        memset(out, 0xff, sizeof(out));                                     \
        fill;                                                               \
        c->start_step++;                                                    \
        note(c, ASI_DCP_H17G_NOTE_START, c->start_step);                    \
        if (call(c, (which), in, out) != ASI_DCP_H17G_CLIENT_OK) {          \
            c->start_status = ASI_DCP_H17G_CLIENT_ERR_CALL;                 \
            return c->start_status;                                         \
        }                                                                   \
    } while (0)

    STEP(ASI_DCP_H17G_A401_START_SIGNAL, (void)0);
    STEP(ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE, put32(in, 6));
    for (unsigned int i = 0; i < 21; ++i) {
        if (open_seq[i] == ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS) {
            STEP(open_seq[i], {
                for (uint32_t k = 0; k < a035; ++k)
                    put32(in + 4u * k, notify_clients[k]);
            });
            a035++;
        } else if (open_seq[i] == ASI_DCP_H17G_A476_PIPE_SET_476) {
            STEP(open_seq[i], put32(in, 1));
        } else {
            STEP(open_seq[i], (void)0);
        }
    }
    STEP(ASI_DCP_H17G_A412_IS_MAIN_DISPLAY, (void)0);
#undef STEP
    c->is_main_display = out[0] == 1;
    c->start_complete = 1;
    return ASI_DCP_H17G_CLIENT_OK;
}
