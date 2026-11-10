/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of the M5 application compute path of public Linux
 * drivers/gpu/drm/asahi/m5 at e50ba38b24140fc0751b811ea093c8f843bcec76, MIT
 * option (see agxw_g17_compute.h for the file and line map). Every check keeps
 * the Rust order; FAILURE-MODES-g17-compute.md names each rule. */
#include "agxw_g17_compute.h"
#include "agxw_g17_uapi.h"
#include <string.h>

#define SAMPLER_SIZE UINT64_C(8)
#define MAX_SAMPLERS 1024u
#define COMPUTE_SIZE AGXW_G17_UAPI_COMPUTE_SIZE
#define G18_COMPUTE_SIZE AGXW_G17_UAPI_G18_COMPUTE_SIZE
#define TS_COPIES AGXW_G17_UAPI_COMPUTE_TIMESTAMP_COPIES
#define SCS_LAYOUT AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT
#define PRIOR_VDM AGXW_G17_UAPI_COMPUTE_PRIOR_VDM
#define PRIOR_CDM AGXW_G17_UAPI_COMPUTE_PRIOR_CDM
#define UNSUPPORTED AGXW_G17_UAPI_COMPUTE_UNSUPPORTED
#define ADD3 AGXW_G17_COMPUTE_G17P_ADD3_PROOF
#define ADD3_BYTES AGXW_G17_COMPUTE_G17P_ADD3_BUFFER_BYTES

#define QUEUE_ID AGXW_G17_COMPUTE_QUEUE_ID
#define GRAPH AGXW_G17_COMPUTE_GRAPH
#define POINTERS AGXW_G17_COMPUTE_POINTERS
#define ITEMS AGXW_G17_COMPUTE_ITEMS
#define CONFIG AGXW_G17_COMPUTE_CONFIG
#define CONTROL AGXW_G17_COMPUTE_CONTROL
#define LIST AGXW_G17_COMPUTE_LIST
#define ENTRY AGXW_G17_COMPUTE_ENTRY
#define ENTRY_LOW AGXW_G17_COMPUTE_ENTRY_LOW
#define DESC AGXW_G17_COMPUTE_DESC
#define DESC_LOW AGXW_G17_COMPUTE_DESC_LOW
#define SCHEDULER AGXW_G17_COMPUTE_SCHEDULER
#define ZERO AGXW_G17_COMPUTE_ZERO
#define SIGNALS AGXW_G17_COMPUTE_SIGNALS
#define POINTER_COUNT AGXW_G17_GRAPHICS_POINTER_COUNT

/* The header struct Mesa sends (asahi_drm.h drm_asahi_cmd_compute up to ts). */
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_base) == 0x08, "base");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_end) == 0x10, "end");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, sampler_heap) == 0x18, "heap");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, helper) == 0x20, "helper");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, ts) == 0x30, "ts");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_compute) == TS_COPIES, "ts_end_copies");
/* application_compute.rs: `const _: () = assert!(CONFIG + 0x300 <= CONTROL);` */
_Static_assert(CONFIG + 0x300u <= CONTROL, "config");
_Static_assert(CONFIG == 0xa800u, "config offset");
_Static_assert(LIST == UINT64_C(0xfffffc20c0090000), "list");
_Static_assert(SIGNALS == UINT64_C(0xfffffc20c0410000), "signals");

static uint32_t get32(const uint8_t *p, size_t o)
{
    return (uint32_t)p[o] | ((uint32_t)p[o + 1u] << 8) | ((uint32_t)p[o + 2u] << 16) |
           ((uint32_t)p[o + 3u] << 24);
}

static uint64_t get64(const uint8_t *p, size_t o)
{
    return (uint64_t)get32(p, o) | ((uint64_t)get32(p, o + 4u) << 32);
}

static void put16(uint8_t *p, size_t o, uint16_t v)
{
    p[o] = (uint8_t)v;
    p[o + 1u] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, size_t o, uint32_t v)
{
    for (size_t i = 0; i < 4u; i++)
        p[o + i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, size_t o, uint64_t v)
{
    for (size_t i = 0; i < 8u; i++)
        p[o + i] = (uint8_t)(v >> (8u * i));
}

static int all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

/* ---- command.rs / g18/uapi/command.rs ------------------------------------------------------- */

/* UapiComputeCommand::parse of e50ba38 g18/uapi/command.rs:476-514. */
int agxw_g17_parse_compute_command(const uint8_t *payload, size_t bytes,
                                   struct agxw_g17_compute_command *out)
{
    uint8_t raw[G18_COMPUTE_SIZE];
    size_t count, unused_tail;
    int has_resources;

    if (payload == NULL && bytes != 0u)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    has_resources = bytes >= 4u && (get32(payload, 0) & AGXW_G17_COMPUTE_G18_RESOURCES) != 0u;
    if (has_resources && bytes < G18_COMPUTE_SIZE)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    /* padded_payload::<UAPI_G18_COMPUTE_SIZE> */
    if (bytes > G18_COMPUTE_SIZE && !all_zero(payload + G18_COMPUTE_SIZE, bytes - G18_COMPUTE_SIZE))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
    memset(raw, 0, sizeof(raw));
    count = bytes < G18_COMPUTE_SIZE ? bytes : G18_COMPUTE_SIZE;
    if (count != 0u)
        memcpy(raw, payload, count);
    unused_tail = has_resources ? G18_COMPUTE_SIZE : COMPUTE_SIZE;
    if (!all_zero(raw + TS_COPIES, SCS_LAYOUT - TS_COPIES) ||
        !all_zero(raw + UNSUPPORTED, COMPUTE_SIZE - UNSUPPORTED) ||
        !all_zero(raw + unused_tail, G18_COMPUTE_SIZE - unused_tail))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;

    memset(out, 0, sizeof(*out));
    if (has_resources)
        for (size_t i = 0; i < 16u; i++)
            out->g18_resources[i] = get32(raw, COMPUTE_SIZE + i * 4u);
    out->flags = get32(raw, 0x00);
    out->sampler_count = get32(raw, 0x04);
    out->control_stream_base = get64(raw, 0x08);
    out->control_stream_end = get64(raw, 0x10);
    out->sampler_heap = get64(raw, 0x18);
    out->helper.binary = get32(raw, 0x20);
    out->helper.config = get32(raw, 0x24);
    out->helper.data = get64(raw, 0x28);
    out->timestamps.start.handle = get32(raw, 0x30);
    out->timestamps.start.offset = get32(raw, 0x34);
    out->timestamps.end.handle = get32(raw, 0x38);
    out->timestamps.end.offset = get32(raw, 0x3c);
    out->scs_layout = get64(raw, SCS_LAYOUT);
    out->prior_vdm = get64(raw, PRIOR_VDM);
    out->prior_cdm = get64(raw, PRIOR_CDM);
    return 0;
}

/* command.rs require_range: covers() only for a nonempty, non-wrapping range. */
static int require_range(const struct agxw_g17_translate_space *space, uint64_t address,
                         uint64_t size, enum agxw_g17_gpu_access access)
{
    if (size > UINT64_MAX - address)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    if (size == 0u || space->covers == NULL ||
        !space->covers(space->context, address, size, access))
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    return 0;
}

/* command.rs validate_sampler */
static int validate_sampler(const struct agxw_g17_translate_space *space, uint64_t heap,
                            uint32_t count)
{
    if (count > MAX_SAMPLERS)
        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;
    if ((heap == 0u) != (count == 0u))
        return AGXW_G17_TRANSLATE_SAMPLER_PAIR;
    if (count != 0u)
    {
        if ((heap & (SAMPLER_SIZE - 1u)) != 0u)
            return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
        return require_range(space, heap, (uint64_t)count * SAMPLER_SIZE, AGXW_G17_GPU_READ);
    }
    return 0;
}

static int helper_is_zero(const struct agxw_g17_uapi_helper *h)
{
    return h->binary == 0u && h->config == 0u && h->data == 0u;
}

static int g18_resources_zero(const uint32_t words[16])
{
    for (size_t i = 0; i < 16u; i++)
        if (words[i] != 0u)
            return 0;
    return 1;
}

/* command.rs:1114-1199 translate_compute_command. A caller-built list above 16
 * entries cannot come from the parser (Rust would panic slicing it): refused. */
int agxw_g17_translate_compute_command(const struct agxw_g17_compute_command *command,
                                       const struct agxw_g17_attachment_list *attachments,
                                       const struct agxw_g17_translate_space *space,
                                       struct agxw_g17_translated_compute *out)
{
    static const struct agxw_g17_attachment_list empty;
    const struct agxw_g17_attachment_list *list = attachments != NULL ? attachments : &empty;
    uint64_t add3[3] = {0, 0, 0};
    int e, has_add3 = 0;

    if ((e = agxw_g17_queue_usc_window_validate(space)) != 0)
        return e;
    if ((command->flags & ~ADD3) != 0u)
        return AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;
    if (!g18_resources_zero(command->g18_resources))
        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;
    if ((command->control_stream_base & 3u) != 0u || (command->control_stream_end & 3u) != 0u ||
        command->control_stream_end <= command->control_stream_base)
        return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
    if ((e = require_range(space, command->control_stream_base,
                           command->control_stream_end - command->control_stream_base,
                           AGXW_G17_GPU_READ)) != 0)
        return e;
    if ((e = validate_sampler(space, command->sampler_heap, command->sampler_count)) != 0)
        return e;
    if (!helper_is_zero(&command->helper))
        return AGXW_G17_TRANSLATE_HELPER_PROGRAM;
    if (list->count > AGXW_G17_UAPI_MAX_ATTACHMENTS)
        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;
    if ((command->flags & ADD3) != 0u)
    {
        if (list->count != 3u)
            return AGXW_G17_TRANSLATE_ADD3_PROOF_ATTACHMENTS;
        for (uint32_t i = 0; i < 3u; i++)
            if (list->entries[i].size < ADD3_BYTES)
                return AGXW_G17_TRANSLATE_ADD3_PROOF_ATTACHMENTS;
        if ((e = require_range(space, list->entries[0].address, ADD3_BYTES, AGXW_G17_GPU_READ)) != 0 ||
            (e = require_range(space, list->entries[1].address, ADD3_BYTES, AGXW_G17_GPU_READ)) != 0 ||
            (e = require_range(space, list->entries[2].address, ADD3_BYTES, AGXW_G17_GPU_WRITE)) != 0)
            return e;
        for (uint32_t i = 0; i < 3u; i++)
            add3[i] = list->entries[i].address;
        has_add3 = 1;
    }
    else
    {
        /* validate_attachments */
        for (uint32_t i = 0; i < list->count; i++)
            if ((e = require_range(space, list->entries[i].address, list->entries[i].size,
                                   AGXW_G17_GPU_WRITE)) != 0)
                return e;
    }

    memset(out, 0, sizeof(*out));
    out->usc_exec_base = space->usc_base;
    out->control_stream_base = command->control_stream_base;
    out->control_stream_end = command->control_stream_end;
    out->control_stream_terminator = command->control_stream_end - 4u;
    out->sampler_heap = command->sampler_heap;
    out->sampler_count = command->sampler_count;
    out->attachments = *list;
    out->has_add3_buffers = (uint8_t)has_add3;
    memcpy(out->add3_buffers, add3, sizeof(add3));
    out->timestamps = command->timestamps;
    out->scs_layout = command->scs_layout;
    return 0;
}

/* drm.rs:273-298 */
int agxw_g17_admit_compute(const struct agxw_g17_compute_command *command)
{
    const struct agxw_g17_uapi_stamps *t = &command->timestamps;
    uint64_t stream_bytes;

    if (command->flags != 0u || command->sampler_heap != 0u || command->sampler_count != 0u ||
        t->start.handle != 0u || t->start.offset != 0u || t->end.handle != 0u ||
        t->end.offset != 0u)
        return AGXW_G17_COMPUTE_PROFILE_REFUSED;
    /* saturating_sub */
    stream_bytes = command->control_stream_end > command->control_stream_base
                       ? command->control_stream_end - command->control_stream_base
                       : 0u;
    if (stream_bytes > AGXW_G17_M5_COMPUTE_STREAM_BYTES)
        return AGXW_G17_COMPUTE_STREAM_REFUSED;
    return 0;
}

int agxw_g17_translate_compute(const uint8_t *payload, size_t bytes,
                               const struct agxw_g17_attachment_list *attachments,
                               const struct agxw_g17_translate_space *space,
                               struct agxw_g17_translated_compute *out)
{
    struct agxw_g17_compute_command command;
    int e;

    if ((e = agxw_g17_parse_compute_command(payload, bytes, &command)) != 0)
        return e;
    if (command.prior_vdm != 0u || command.prior_cdm != 0u)
        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;
    if ((e = agxw_g17_admit_compute(&command)) != 0)
        return e;
    return agxw_g17_translate_compute_command(&command, attachments, space, out);
}

/* ---- compute.rs ---------------------------------------------------------------------------- */

static int add(uint64_t base, uint64_t offset, uint64_t *out)
{
    if (offset > UINT64_MAX - base)
        return AGXW_G17_COMPUTE_ADDRESS_OVERFLOW;
    *out = base + offset;
    return 0;
}

int agxw_g17_build_compute_registers(const struct agxw_g17_compute_parameters *p,
                                     struct agxw_g17_compute_register out[AGXW_G17_COMPUTE_REGISTER_COUNT])
{
    /* 25G76 generateRegisterList; the final 0xa599 write restores 0x60. */
    const uint64_t context = ((uint64_t)p->context_id << 8) | (uint64_t)p->work_ordinal;
    const uint64_t control_538 = p->descriptor_control_538 == 0u ? 0x60u : p->descriptor_control_538;
    const uint64_t mode = (p->descriptor_flag_60a ? UINT64_C(0x14c08a60) : UINT64_C(0x10c08860)) |
                          (p->descriptor_flag_60b ? UINT64_C(0x80) : 0u);
    uint64_t v[10];
    int e;

    if ((e = add(p->preempt_base, 0x1480u, &v[0])) != 0 ||
        (e = add(p->preempt_base, 0x1488u, &v[1])) != 0 ||
        (e = add(p->preempt_base, 0x1490u, &v[2])) != 0 ||
        (e = add(p->preempt_base, 0x1498u, &v[3])) != 0 ||
        (e = add(p->operand_state_base, 0x1e800u, &v[4])) != 0 ||
        (e = add(p->operand_state_base, 0x1f000u, &v[5])) != 0 ||
        (e = add(p->operand_state_base, 0x0f405u, &v[6])) != 0 ||
        (e = add(p->operand_state_base, 0x1e400u, &v[7])) != 0 ||
        (e = add(p->operand_state_base, 0x00005u, &v[8])) != 0 ||
        (e = add(p->operand_state_base, 0x0f000u, &v[9])) != 0)
        return e;
    {
        const struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT] = {
            {0x1a510u, p->preempt_base},
            {0x1a420u, p->cdm_base},
            {0x1a4d0u, v[0]},
            {0x1a4d8u, v[1]},
            {0x1a4e0u, v[2]},
            {0x1a4e8u, v[3]},
            {0x1a440u, UINT64_C(0x0000000154024201)},
            {0x0d4a1u, p->descriptor_control_530},
            {0x0d411u, UINT64_C(0x0000000200000001)},
            {0x0a599u, (control_538 << 32) | UINT64_C(0x00400020)},
            {0x1a458u, mode},
            {0x101d9u, 0x1cu},
            {0x1a089u, 0u},
            {0x1a091u, 0u},
            {0x1a059u, 0u},
            {0x1a061u, 0u},
            {0x1a0b9u, 0u},
            {0x1a0c1u, 0u},
            {0x101d1u, 0u},
            {0x0d479u, 0u},
            {0x1a0e9u, 8u},
            {0x1a141u, 0u},
            {0x107a1u, 0xff0000u},
            {0x1a540u, p->dispatch_identity},
            {0x014a9u, p->dispatch_identity},
            {0x0a351u, p->dispatch_identity},
            {0x0a731u, 0u},
            {0x10201u, context},
            {0x10428u, context},
            {0x14028u, p->private_pool_hw_id},
            {0x14070u, p->robustness | 1u},
            {0x10229u, v[4]},
            {0x140a8u, v[5]},
            {0x10099u, v[6]},
            {0x10091u, v[7]},
            {0x0a5c1u, v[8]},
            {0x0a5c9u, v[9]},
            {0x0a731u, 0u},
            {0x1a440u, UINT64_C(0x0000000154024209)},
            {0x0a599u, UINT64_C(0x0000006000400020)},
        };
        memcpy(out, r, sizeof(r));
    }
    return 0;
}

static void put_register(uint8_t *p, size_t o, const struct agxw_g17_compute_register *r)
{
    put32(p, o, r->number);
    put64(p, o + 4u, r->value);
}

int agxw_g17_encode_compute_registers(const struct agxw_g17_compute_parameters *p, uint8_t *bytes,
                                      size_t len)
{
    struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT];
    int e;

    if (bytes == NULL || len < AGXW_G17_COMPUTE_REGISTER_BYTES)
        return AGXW_G17_COMPUTE_BUFFER_TOO_SMALL;
    if ((e = agxw_g17_build_compute_registers(p, r)) != 0)
        return e;
    for (size_t i = 0; i < AGXW_G17_COMPUTE_REGISTER_COUNT; i++)
        put_register(bytes, i * 12u, &r[i]);
    return 0;
}

int agxw_g17_encode_compute_descriptor(const struct agxw_g17_compute_descriptor *p, uint8_t *raw,
                                       size_t len)
{
    static const uint16_t counts[4] = {37u, 39u, 39u, 40u};
    static const uint32_t secondary_numbers[4] = {0x10099u, 0x10091u, 0x0a5c1u, 0x0a5c9u};
    static const uint64_t secondary_offsets[4] = {5u, 0xf000u, 0xf405u, 0x1e400u};
    struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT];
    uint64_t primary_alias, secondary_alias, secondary[4];
    int e;

    if (raw == NULL || len < AGXW_G17_COMPUTE_DESCRIPTOR_BYTES)
        return AGXW_G17_COMPUTE_BUFFER_TOO_SMALL;
    if (p->cdm_terminator < p->registers.cdm_base)
        return AGXW_G17_COMPUTE_CDM_TERMINATOR_BEFORE_STREAM;
    if ((e = agxw_g17_build_compute_registers(&p->registers, r)) != 0 ||
        (e = add(p->descriptor_low_alias, 0x40u, &primary_alias)) != 0 ||
        (e = add(p->descriptor_low_alias, 0x760u, &secondary_alias)) != 0)
        return e;
    for (size_t i = 0; i < 4u; i++)
        if ((e = add(p->registers.operand_state_base, secondary_offsets[i], &secondary[i])) != 0)
            return e;

    memset(raw, 0, AGXW_G17_COMPUTE_DESCRIPTOR_BYTES);
    put32(raw, 0x00, 3u);
    put32(raw, 0x0c, (uint32_t)p->registers.context_id);
    put32(raw, 0x748, 0x01e00028u);
    put32(raw, 0xe68, 0x00300004u);
    put32(raw, 0xf20, (uint32_t)(p->registers.dispatch_identity >> 32));
    put32(raw, 0xf28, UINT32_MAX);
    put32(raw, 0xf50, p->event_machine_stamp);
    put32(raw, 0xf54, p->queue_id);
    put32(raw, 0xf58, p->queue_ordinal);
    put32(raw, 0xf5c, p->has_event ? 1u : 0u);
    put32(raw, 0xf60, p->submission_index);
    put32(raw, 0xf70, p->descriptor_work_ordinal);
    put64(raw, 4, p->submit_sequence);
    put64(raw, 0x10, p->scheduler_record);
    put64(raw, 0x740, primary_alias);
    put64(raw, 0xe60, secondary_alias);
    put64(raw, 0xed8, p->registers.preempt_base);
    put64(raw, 0xee0, p->cdm_terminator);
    put64(raw, 0xf08, UINT64_C(0x0000000154024201));
    put64(raw, 0xf40, p->dispatch_stamps[0]);
    put64(raw, 0xf48, p->dispatch_stamps[1]);
    put64(raw, 0xf68, p->registers.dispatch_identity & UINT64_C(0xffffffff));
    put64(raw, 0xf7c, p->status[0]);
    put64(raw, 0xf84, p->status[1]);
    put64(raw, 0xfb2, p->shared_control);
    put64(raw, 0xfcb, p->zero_page);
    for (size_t i = 0; i < 4u; i++)
        put16(raw, 0x18u + i * 2u, counts[i]);
    for (size_t i = 0; i < AGXW_G17_COMPUTE_REGISTER_COUNT; i++)
        put_register(raw, 0x40u + i * 12u, &r[i]);
    for (size_t i = 0; i < 4u; i++)
    {
        const struct agxw_g17_compute_register s = {secondary_numbers[i], secondary[i]};
        put_register(raw, 0x760u + i * 12u, &s);
    }
    raw[0xfba] = p->shared_control_enabled ? 1u : 0u;
    memcpy(raw + 0xfbb, p->event_metadata, 16u);
    raw[0xfd3] = p->owner_id;
    return 0;
}

/* ---- application_compute.rs ---------------------------------------------------------------- */

int agxw_g17_compute_generation_admitted(uint32_t generation)
{
    return generation >= 1u && generation <= AGXW_G17_MAX_GRAPHICS_GENERATION;
}

uint32_t agxw_g17_compute_pointer_head(uint32_t generation)
{
    return agxw_g17_graphics_pointer_head(generation);
}

uint64_t agxw_g17_compute_queue_address(void)
{
    return GRAPH + (uint64_t)QUEUE_ID * 0xc0u;
}

int agxw_g17_compute_encode_descriptor_object(uint8_t *descriptor,
                                              const struct agxw_g17_compute_owner *owner,
                                              const struct agxw_g17_translated_compute *command,
                                              uint32_t generation)
{
    struct agxw_g17_compute_descriptor d;

    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    /* storage + 0x20000 / + 0x24000 are unchecked adds in Rust (a kernel
     * build with overflow checks panics): refuse before writing. */
    if (owner->storage > UINT64_MAX - UINT64_C(0x24000))
        return AGXW_G17_COMPUTE_EINVAL;
    memset(descriptor + 0x4000, 0, 0xc8u);
    put64(descriptor, 0x4000, SIGNALS);
    put32(descriptor, 0x4010, 0x50u);

    memset(&d, 0, sizeof(d));
    d.registers.preempt_base = owner->storage + UINT64_C(0x20000);
    d.registers.cdm_base = command->control_stream_base;
    d.registers.dispatch_identity = UINT64_C(0x0000000100000001);
    d.registers.context_id = owner->context_id;
    d.registers.work_ordinal = 0u;
    d.registers.robustness = owner->storage + UINT64_C(0x24000);
    d.registers.operand_state_base = owner->storage;
    d.registers.private_pool_hw_id = AGXW_G17_COMPUTE_USC_HARDWARE_ID;
    d.registers.descriptor_control_530 = 0x54bu;
    d.registers.descriptor_control_538 = 0xf5u;
    d.registers.descriptor_flag_60a = 0u;
    d.registers.descriptor_flag_60b = 0u;
    d.submit_sequence = 0u;
    d.scheduler_record = SCHEDULER;
    d.descriptor_low_alias = DESC_LOW;
    d.cdm_terminator = command->control_stream_terminator;
    d.dispatch_stamps[0] = SIGNALS + 0x40u;
    d.dispatch_stamps[1] = SIGNALS + 0x80u;
    d.event_machine_stamp = generation * 0x100u;
    d.queue_id = QUEUE_ID;
    d.queue_ordinal = 0u;
    d.has_event = 0u;
    d.submission_index = generation;
    d.status[0] = SIGNALS + 0xc0u;
    d.status[1] = SIGNALS + 0xc8u;
    d.shared_control = owner->usc_control;
    d.shared_control_enabled = 1u;
    d.zero_page = ZERO;
    d.owner_id = 1u;
    d.descriptor_work_ordinal = 0u;
    return agxw_g17_encode_compute_descriptor(&d, descriptor, AGXW_G17_COMPUTE_DESCRIPTOR_BYTES) != 0
               ? AGXW_G17_COMPUTE_EINVAL
               : 0;
}

int agxw_g17_compute_prepare_entry(uint32_t generation, struct agxw_g17_sksm_prepared *out)
{
    struct agxw_g17_sksm_queue queue;
    struct agxw_g17_sksm_operands o;

    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    memset(&queue, 0, sizeof(queue));
    queue.id = (uint8_t)QUEUE_ID;
    queue.priority = 2u;
    queue.current_stamp = generation;
    queue.submitted = 0u;
    queue.has_previous_stamp = generation != 1u;
    queue.previous_stamp = generation != 1u ? (uint64_t)generation - 1u : 0u;
    memset(&o, 0, sizeof(o));
    o.barriers = NULL;
    o.barrier_count = 0u;
    o.first_predecessor = 0u;
    o.implicit_dependency_type = 1u;
    o.has_mcache = 0u;
    o.payload[0] = DESC;
    o.payload[1] = agxw_g17_compute_queue_address();
    o.qos_byte_32 = 3u;
    o.qos_class_40 = 8u;
    o.qos_word_48 = 0xffffu;
    o.rce_kind = 0u;
    o.rce[0].address = DESC_LOW + 0x40u;
    o.rce[0].tag = 37u;
    o.rce[1].address = DESC_LOW + 0x760u;
    o.rce[1].tag = 4u;
    o.auxiliary = UINT64_C(0x3fffffffffffff);
    return agxw_g17_prepare_sksm_entry(&queue, &o, out) != 0 ? AGXW_G17_COMPUTE_EINVAL : 0;
}

int agxw_g17_compute_prepare_kick(uint32_t generation, uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES])
{
    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    return agxw_g17_encode_sksm_add_kicks((uint8_t)QUEUE_ID, 2u, generation, 1u, out) != 0
               ? AGXW_G17_COMPUTE_EINVAL
               : 0;
}

int agxw_g17_compute_install_check(const struct agxw_g17_translated_compute *command,
                                   const struct agxw_g17_compute_registration *registration)
{
    /* Helpers, timestamps, legacy sampler registers and the add3 proof are
     * excluded before anything is allocated or published. */
    if (command->sampler_heap != 0u || command->sampler_count != 0u || command->has_add3_buffers)
        return AGXW_G17_COMPUTE_ENOTSUPP;
    for (size_t i = 0; i < 5u; i++)
        if (registration->slot[i] != 0u)
            return AGXW_G17_COMPUTE_EBUSY;
    if (registration->scheduler != 0u)
        return AGXW_G17_COMPUTE_EBUSY;
    return 0;
}

/* The `configuration` closure of M5ApplicationCompute::new. */
static int channel_config(const struct agxw_g17_compute_owner *owner, int install,
                          uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES])
{
    struct agxw_g17_channel_config c;

    memset(&c, 0, sizeof(c));
    c.ring_low = ENTRY_LOW;
    c.ring_high = ENTRY;
    c.queue_id = (uint8_t)QUEUE_ID;
    c.priority = 2u;
    c.install_queue = (uint8_t)(install != 0);
    c.gpu_context = owner->context_id;
    c.has_event = (uint8_t)(install == 0);
    if (!install)
    {
        c.event.address = owner->usc_control;
        c.event.timestamp = 1u;
        c.event.index = AGXW_G17_COMPUTE_USC_HARDWARE_ID;
    }
    c.channel_control = GRAPH + CONTROL;
    c.update_scheduler = (uint8_t)(install != 0);
    c.scheduler_index = 0u;
    c.channel_stamp_index = 0u;
    c.update_context = (uint8_t)(install == 0);
    c.owner_context = install ? 0u : 1u;
    c.extended_command = 0u;
    return agxw_g17_encode_channel_config(&c, out) != 0 ? AGXW_G17_COMPUTE_EINVAL : 0;
}

int agxw_g17_compute_install_encode(const struct agxw_g17_compute_objects *objects,
                                    const struct agxw_g17_compute_owner *owner,
                                    const struct agxw_g17_translated_compute *command)
{
    struct agxw_g17_sksm_prepared prepared;
    struct agxw_g17_channel_state_reset_values reset_values;
    uint8_t install[AGXW_G17_CHANNEL_CONFIG_BYTES], config[AGXW_G17_CHANNEL_CONFIG_BYTES];
    uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES];
    uint8_t *graph = objects->graph;
    const size_t queue = (size_t)QUEUE_ID * 0xc0u;
    int e;

    /* The submitted count is the host's; firmware republishes the completed
     * count into the scheduler record each generation. */
    put32(objects->signals, 0, 1u);
    if ((e = agxw_g17_compute_encode_descriptor_object(objects->descriptor, owner, command, 1u)) != 0)
        return e;
    put64(objects->list, 8, LIST);
    if ((e = agxw_g17_compute_prepare_entry(1u, &prepared)) != 0)
        return e;
    memcpy(objects->entry + prepared.offset, prepared.bytes, sizeof(prepared.bytes));
    if ((e = channel_config(owner, 1, install)) != 0 || (e = channel_config(owner, 0, config)) != 0 ||
        (e = agxw_g17_compute_prepare_kick(1u, kick)) != 0)
        return e;

    memset(&reset_values, 0, sizeof(reset_values));
    reset_values.uncached_state = GRAPH + POINTERS;
    reset_values.command_pointer_ring = GRAPH + ITEMS;
    reset_values.gpu_va_10 = LIST;
    reset_values.word_48 = 0u;
    reset_values.gpu_va_9c = GRAPH + CONTROL;
    agxw_g17_encode_channel_state_reset(&reset_values, graph + queue);
    put32(graph, queue + 0x28u, 2u);
    put32(graph, queue + 0x2cu, 2u);
    put32(graph, queue + 0x40u, 2u);
    graph[queue + 0x36u] = 0xffu;
    graph[queue + 0x37u] = 0xffu;
    put32(graph, POINTERS + 0x50u, UINT32_MAX);
    put32(graph, POINTERS + 0x60u, 0x500u);
    graph[CONTROL] = 0xffu;
    graph[CONTROL + 1u] = 0xffu;
    graph[CONTROL + 5u] = 1u;
    graph[CONTROL + 0x26u] = 2u;
    graph[CONTROL + 0x33u] = 0xffu;
    memcpy(graph + CONFIG, install, sizeof(install));
    memcpy(graph + CONFIG + 0x100u, config, sizeof(config));
    memcpy(graph + CONFIG + 0x200u, kick, sizeof(kick));
    put64(graph, ITEMS + 0u, GRAPH + CONFIG);
    put64(graph, ITEMS + 8u, DESC);
    put64(graph, ITEMS + 16u, GRAPH + CONFIG + 0x100u);
    put64(graph, ITEMS + 24u, GRAPH + CONFIG + 0x200u);
    put32(graph, POINTERS + 0x40u, 1u);
    return 0;
}

void agxw_g17_compute_counters(const uint8_t *graph, uint32_t out[3])
{
    out[0] = get32(graph, POINTERS);
    out[1] = get32(graph, POINTERS + 0x30u);
    out[2] = get32(graph, POINTERS + 0x40u);
}

int agxw_g17_compute_installed(const uint8_t *graph,
                               const struct agxw_g17_compute_registration *registration)
{
    const uint64_t *slot = registration->slot;
    const uint32_t header = get32(graph, CONTROL);
    const uint64_t bitmap = get64(graph, CONTROL + 0x12u);

    return (slot[0] & 1u) != 0u && slot[1] == ENTRY && slot[2] == ENTRY_LOW &&
           slot[3] == (UINT64_C(4) << 32) && (uint32_t)slot[4] == 2u &&
           registration->scheduler == GRAPH + CONTROL && (header & 0xffu) != 0xffu &&
           ((header >> 8) & 0xffu) != 0xffu && ((header >> 16) & 0xffu) == 4u &&
           bitmap == (UINT64_C(1) << QUEUE_ID);
}

static int counters_at(const uint8_t *graph, uint32_t head)
{
    uint32_t c[3];
    agxw_g17_compute_counters(graph, c);
    return c[0] == head && c[1] == head && c[2] == head;
}

int agxw_g17_compute_stage_next(const struct agxw_g17_compute_objects *objects,
                                const struct agxw_g17_compute_owner *owner,
                                const struct agxw_g17_translated_compute *command,
                                uint32_t generation,
                                const struct agxw_g17_compute_registration *registration)
{
    static const uint64_t addresses[3] = {DESC, GRAPH + CONFIG + 0x100u, GRAPH + CONFIG + 0x200u};
    struct agxw_g17_sksm_prepared prepared;
    uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES];
    int e;

    if (generation < 2u || !agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    if (!counters_at(objects->graph, agxw_g17_compute_pointer_head(generation - 1u)) ||
        !agxw_g17_compute_installed(objects->graph, registration))
        return AGXW_G17_COMPUTE_EBUSY;
    if ((e = agxw_g17_compute_encode_descriptor_object(objects->descriptor, owner, command,
                                                       generation)) != 0)
        return e;
    if ((e = agxw_g17_compute_prepare_entry(generation, &prepared)) != 0)
        return e;
    /* Every preceding dispatch has retired, including the prior user of this
     * 256-entry SKSM slot. Preserve the first-use check. */
    if (generation < 256u && !all_zero(objects->entry + prepared.offset, sizeof(prepared.bytes)))
        return AGXW_G17_COMPUTE_EBUSY;
    memcpy(objects->entry + prepared.offset, prepared.bytes, sizeof(prepared.bytes));
    if ((e = agxw_g17_compute_prepare_kick(generation, kick)) != 0)
        return e;
    memcpy(objects->graph + CONFIG + 0x200u, kick, sizeof(kick));
    for (uint32_t i = 0; i < 3u; i++)
    {
        const uint64_t absolute = 1u + ((uint64_t)generation - 1u) * 3u + i;
        const size_t offset = ITEMS + (size_t)(absolute % POINTER_COUNT) * 8u;
        if (absolute < POINTER_COUNT && !all_zero(objects->graph + offset, 8u))
            return AGXW_G17_COMPUTE_EBUSY;
        put64(objects->graph, offset, addresses[i]);
    }
    return 0;
}

int agxw_g17_compute_publish_dispatch(uint8_t *graph, uint32_t generation,
                                      const struct agxw_g17_compute_registration *registration)
{
    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    if (!counters_at(graph, agxw_g17_compute_pointer_head(generation - 1u)) ||
        !agxw_g17_compute_installed(graph, registration))
        return AGXW_G17_COMPUTE_EBUSY;
    put32(graph, POINTERS + 0x40u, agxw_g17_compute_pointer_head(generation));
    return 0;
}

void agxw_g17_compute_read_completion(const struct agxw_g17_compute_objects *objects,
                                      const uint64_t signalled[2],
                                      struct agxw_g17_compute_completion *out)
{
    memset(out, 0, sizeof(*out));
    out->submitted = get32(objects->signals, 0);
    out->completed = get32(objects->descriptor, (size_t)(SCHEDULER - DESC) + 0xcu);
    out->linked = get32(objects->descriptor, (size_t)(SCHEDULER - DESC) + 0x94u);
    out->list[0] = get64(objects->list, 0);
    out->list[1] = get64(objects->list, 8);
    out->stamp = get32(objects->signals, 0x40);
    out->signalled[0] = signalled[0];
    out->signalled[1] = signalled[1];
}

int agxw_g17_compute_complete(const struct agxw_g17_compute_objects *objects,
                              const uint64_t signalled[2], uint32_t generation, int *done)
{
    struct agxw_g17_compute_completion c;

    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    agxw_g17_compute_read_completion(objects, signalled, &c);
    *done = counters_at(objects->graph, agxw_g17_compute_pointer_head(generation)) &&
            agxw_g17_compute_complete_at(&c, LIST, (uint8_t)QUEUE_ID, generation * 0x100u) != 0;
    return 0;
}

/* ---- resources.rs / live_boot.rs ----------------------------------------------------------- */

int agxw_g17_compute_session_admit(uint8_t application, uint8_t crashed,
                                   uint32_t graphics_generation, uint32_t compute_generation,
                                   uint8_t owner_exists, uint32_t outer_head,
                                   uint32_t *generation)
{
    if (!application || crashed || graphics_generation == 0u)
        return AGXW_G17_COMPUTE_ENOTSUPP;
    if (compute_generation >= AGXW_G17_MAX_GRAPHICS_GENERATION)
        return AGXW_G17_COMPUTE_EBUSY;
    if (compute_generation == 0u && (owner_exists || (uint64_t)outer_head + 2u > 256u))
        return AGXW_G17_COMPUTE_ENOTSUPP;
    *generation = compute_generation + 1u;
    return 0;
}

int agxw_g17_compute_install_record_ready(const uint8_t *graph)
{
    uint32_t c[3];
    agxw_g17_compute_counters(graph, c);
    return c[0] == 0u && c[1] == 0u && c[2] == 1u ? 0 : AGXW_G17_COMPUTE_EBUSY;
}

int agxw_g17_compute_outer_record(uint8_t dispatch, uint32_t generation,
                                  uint8_t out[AGXW_G17_COMPUTE_OUTER_RECORD_BYTES])
{
    const uint32_t head = agxw_g17_compute_pointer_head(dispatch ? generation : 0u);

    if (head > UINT16_MAX)
        return AGXW_G17_COMPUTE_EINVAL;
    memset(out, 0, AGXW_G17_COMPUTE_OUTER_RECORD_BYTES);
    put64(out, 8, agxw_g17_compute_queue_address());
    put32(out, 16, 2u);
    put16(out, 20, (uint16_t)head);
    out[22] = (uint8_t)QUEUE_ID;
    out[23] = 1u;
    return 0;
}
