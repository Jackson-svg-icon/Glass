/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for KMD Wave 5:
 *   - Fix 2: Separate TA (+0x00/+0x08) vs Fragment (+0x10/+0x18) HW timestamps
 *   - Fix 3: Same-VM Depth-8 Back-to-Back On-Chip Hardware Pipelining (Option 2A)
 *
 * Exercises production core/agxw_g17_job.c directly over an in-memory UAT +
 * minimal firmware stub (zero WDK headers, strict C11, ASan/UBSan clean).
 */
#include "agxw_g17_job.h"
#include "agxw_g17_sksm.h"
#include "agxw_g17_translate.h"
#include "agxw_g17_uapi.h"
#include "agxw_kernel_uat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_PAGE UINT64_C(0x4000)
#define TEST_JOB_HIGH UINT64_C(0xfffffc20c1000000)
#define TEST_JOB_LOW UINT64_C(0x7000300000)
#define TEST_DESC_RING_HIGH (TEST_JOB_HIGH + UINT64_C(0x90000))
#define TEST_DESC_RING_LOW (TEST_JOB_LOW + UINT64_C(0x40000))
#define TEST_DESC_RING_BYTES (7u * UINT64_C(0x8000))
#define TEST_QUEUE_HIGH UINT64_C(0xfffffc20c0000000)
#define TEST_JOB_LIST (TEST_QUEUE_HIGH + UINT64_C(0x20000))
#define TEST_ENTRY_HIGH UINT64_C(0xfffffc2000390000)
#define TEST_ENTRY_LOW UINT64_C(0x70005f0000)
#define TEST_CONTROL 0x18000u
#define TEST_OUTER_STATE 0x240u
#define TEST_OUTER_SPACING 0x10u
#define TEST_GFX_DATA_BYTES UINT64_C(0x134000)
#define TEST_REGISTRATION (0x127430u - 0x4c000u)
#define TEST_SCHEDULER_POINTERS (0x1257e0u - 0x4c000u)
#define TEST_CTX 5u

static int g_checks = 0;
static int g_failures = 0;

static void check(int ok, const char *msg)
{
    g_checks++;
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

static uint32_t rd32(const uint8_t *p, size_t off)
{
    uint32_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static uint64_t rd64(const uint8_t *p, size_t off)
{
    uint64_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static void wr32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void wr64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

/* ---- Minimal in-memory page/memory pool for clean ASan teardown ---- */

#define MAX_ALLOCS 512u
struct alloc_rec
{
    void *raw;
    void *ptr;
    uint64_t pa;
    uint64_t bytes;
};

struct test_env
{
    struct alloc_rec allocs[MAX_ALLOCS];
    uint32_t alloc_count;
    uint64_t next_pa;
    uint64_t ticks;
    uint32_t doorbells;
    uint32_t tlbi_count;
    int auto_install_done;

    struct agxw_g17_boot boot;
    struct agxw_kernel_uat_mapper user_vm;
    struct agxw_g17_job job;

    uint8_t *gfx_data;
    uint8_t *ttbs;
    uint8_t *priv_cluster;
    uint8_t *shared_cluster;
    uint8_t *pb_table;
    uint8_t *uma_table;
    uint32_t pending_poll_reports;
    uint32_t pending_poll_frag_signals;
};

static uint8_t *env_alloc(struct test_env *e, uint64_t bytes, uint64_t *pa_out)
{
    void *raw;
    uintptr_t aligned;
    if (e->alloc_count >= MAX_ALLOCS || bytes == 0u || (bytes & (TEST_PAGE - 1u)) != 0u)
        return NULL;
    raw = malloc((size_t)bytes + (size_t)TEST_PAGE);
    if (raw == NULL)
        return NULL;
    aligned = ((uintptr_t)raw + (uintptr_t)(TEST_PAGE - 1u)) & ~(uintptr_t)(TEST_PAGE - 1u);
    memset((void *)aligned, 0, (size_t)bytes);
    e->allocs[e->alloc_count].raw = raw;
    e->allocs[e->alloc_count].ptr = (void *)aligned;
    e->allocs[e->alloc_count].pa = e->next_pa;
    e->allocs[e->alloc_count].bytes = bytes;
    e->alloc_count++;
    if (pa_out != NULL)
        *pa_out = e->next_pa;
    e->next_pa += bytes;
    return (uint8_t *)aligned;
}

static void env_free_all(struct test_env *e)
{
    for (uint32_t i = 0; i < e->alloc_count; i++)
        free(e->allocs[i].raw);
    e->alloc_count = 0;
}

static int32_t uat_alloc_page(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct test_env *e = (struct test_env *)ctx;
    uint64_t pa = 0;
    uint8_t *cpu;
    (void)level;
    cpu = env_alloc(e, TEST_PAGE, &pa);
    if (cpu == NULL)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static void uat_free_page(void *ctx, const struct agxw_kernel_uat_page *page)
{
    (void)ctx;
    (void)page;
}

static int32_t uat_read64(void *ctx, const struct agxw_kernel_uat_page *page,
                          uint32_t offset, uint64_t *out_value)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)page->cpu_cookie;
    (void)ctx;
    if (p == NULL || offset + 8u > TEST_PAGE)
        return -1;
    *out_value = rd64(p, offset);
    return 0;
}

static int32_t uat_write64(void *ctx, const struct agxw_kernel_uat_page *page,
                           uint32_t offset, uint64_t value)
{
    uint8_t *p = (uint8_t *)(uintptr_t)page->cpu_cookie;
    (void)ctx;
    if (p == NULL || offset + 8u > TEST_PAGE)
        return -1;
    wr64(p, offset, value);
    return 0;
}

static void uat_barrier(void *ctx)
{
    (void)ctx;
}

static uint64_t boot_counter(void *ctx)
{
    struct test_env *e = (struct test_env *)ctx;
    e->ticks += 24u;
    return e->ticks;
}

static void boot_sleep_us(void *ctx, uint32_t us)
{
    struct test_env *e = (struct test_env *)ctx;
    e->ticks += (uint64_t)us * 24u;
}

static void boot_barrier(void *ctx)
{
    (void)ctx;
}

static int job_allocate(void *ctx, uint32_t purpose, uint64_t bytes,
                        struct agxw_g17_job_memory *out)
{
    struct test_env *e = (struct test_env *)ctx;
    uint64_t pa = 0;
    uint8_t *cpu;
    (void)purpose;
    cpu = env_alloc(e, bytes, &pa);
    if (cpu == NULL)
        return -1;
    out->cpu = cpu;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

/* ---- Minimal stubs for the 7 agxw_g17_boot_* symbols called by agxw_g17_job.c ---- */

static struct test_env *g_active_env = NULL;

int agxw_g17_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    struct test_env *e = g_active_env;
    (void)b;
    (void)role;
    (void)payload;
    if (e != NULL)
    {
        e->doorbells++;
        /* First doorbell during agxw_g17_job_open is install(): acknowledge queues 10/11. */
        if (!e->auto_install_done && e->job.queues.cpu != NULL)
        {
            static const uint8_t qids[2] = {10u, 11u};
            static const uint32_t ptr_at[2] = {0x4000u, 0xc000u};
            e->auto_install_done = 1;
            for (uint32_t s = 0; s < 2u; s++)
            {
                const size_t slot_off = TEST_REGISTRATION + (size_t)qids[s] * 0x28u;
                wr64(e->gfx_data, slot_off + 0x00u, 1u);
                wr64(e->gfx_data, slot_off + 0x08u, TEST_ENTRY_HIGH + (uint64_t)s * 0x20000u);
                wr64(e->gfx_data, slot_off + 0x10u, TEST_ENTRY_LOW + (uint64_t)s * 0x20000u);
                wr64(e->gfx_data, slot_off + 0x18u, UINT64_C(4) << 32);
                wr64(e->gfx_data, slot_off + 0x20u, s);
                wr64(e->gfx_data, TEST_SCHEDULER_POINTERS + (size_t)qids[s] * 8u,
                     TEST_QUEUE_HIGH + TEST_CONTROL);
                wr32(e->job.queues.cpu, ptr_at[s] + 0x00u, 1u);
                wr32(e->job.queues.cpu, ptr_at[s] + 0x30u, 1u);
            }
            wr32(e->job.queues.cpu, TEST_CONTROL, 0x00040100u);
            wr64(e->job.queues.cpu, TEST_CONTROL + 0x12u,
                 (UINT64_C(1) << 10) | (UINT64_C(1) << 11));
            wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
            wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
        }
    }
    return 0;
}

int agxw_g17_boot_poll(struct agxw_g17_boot *b)
{
    if (b != NULL && g_active_env != NULL)
    {
        if (g_active_env->pending_poll_reports != 0u)
        {
            b->trace.reports_drained += g_active_env->pending_poll_reports;
            g_active_env->pending_poll_reports = 0u;
        }
        if (g_active_env->pending_poll_frag_signals != 0u)
        {
            b->signalled[0] |= (UINT64_C(1) << 10) | (UINT64_C(1) << 11);
            g_active_env->pending_poll_frag_signals = 0u;
        }
    }
    return 0;
}

void agxw_g17_boot_sleep(struct agxw_g17_boot *b, uint32_t us)
{
    if (b != NULL && b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

void agxw_g17_boot_invalidate(struct agxw_g17_boot *b)
{
    (void)b;
    if (g_active_env != NULL)
        g_active_env->tlbi_count++;
}

void agxw_g17_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    (void)status;
    (void)detail;
    if (b != NULL)
        b->faulted = 1;
}

int agxw_g17_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    (void)b;
    (void)ctx;
    (void)ttb0;
    (void)ttb1;
    return 0;
}

void agxw_g17_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    (void)b;
    if (out != NULL)
        memset(out, 0, sizeof(*out));
}

int agxw_g17_boot_read_context(const struct agxw_g17_boot *b, uint32_t ctx, uint64_t out[2])
{
    (void)b;
    (void)ctx;
    if (out != NULL)
    {
        out[0] = 0u;
        out[1] = 0u;
    }
    return 0;
}

void agxw_g17_boot_invalidate_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    (void)b;
    (void)asid;
}

/* ---- Build a valid drm_asahi_cmd_render payload ---- */

static void build_render_cmd(uint8_t out[AGXW_G17_UAPI_RENDER_SIZE], uint16_t width,
                             uint16_t height, uint16_t layers, uint8_t samples, uint64_t vdm_va)
{
    memset(out, 0, AGXW_G17_UAPI_RENDER_SIZE);
    /* vdm_base @ 0x08, scissor_base @ 0x30, depth_bias_base @ 0x38 */
    wr64(out, 0x08u, vdm_va);
    wr64(out, 0x30u, UINT64_C(0x1000180000));
    wr64(out, 0x38u, UINT64_C(0x10002d8000));
    /* width @ 0x94, height @ 0x96, layers @ 0x98, utile_w @ 0x9c, utile_h @ 0x9d, samples @ 0x9e, sample_size @ 0x9f */
    out[0x94u] = (uint8_t)(width & 0xffu);
    out[0x95u] = (uint8_t)(width >> 8);
    out[0x96u] = (uint8_t)(height & 0xffu);
    out[0x97u] = (uint8_t)(height >> 8);
    out[0x98u] = (uint8_t)(layers & 0xffu);
    out[0x99u] = (uint8_t)(layers >> 8);
    out[0x9cu] = 32u;
    out[0x9du] = 32u;
    out[0x9eu] = samples;
    out[0x9fu] = 8u;
    /* Programs in USC exec window (0x10000000000 + offset): bg/eot/pbg/peot @ 0xa8..0xc0 */
    wr32(out, 0xa8u, 0x170000u);
    wr32(out, 0xb0u, 0x170400u);
    wr32(out, 0xb8u, 0x170000u);
    wr32(out, 0xc0u, 0x170400u);
}

static int map_user_page(struct test_env *e, uint64_t va)
{
    static const struct ntasi_agx_uat_prot rw = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t pa = 0;
    if (env_alloc(e, TEST_PAGE, &pa) == NULL)
        return -1;
    return agxw_kernel_uat_map_pages(&e->user_vm, va, &pa, 1u, &rw, journal, 1u);
}

static int setup_env(struct test_env *e)
{
    static const struct ntasi_agx_uat_params geom = {42, 42};
    struct agxw_kernel_uat_ops uops = {e, uat_alloc_page, uat_free_page,
                                       uat_read64, uat_write64, uat_barrier, NULL};
    struct agxw_kernel_uat_page kroot0, kroot1, uroot, uempty;
    uint64_t pa;

    memset(e, 0, sizeof(*e));
    e->next_pa = UINT64_C(0x800000000);
    g_active_env = e;

    /* Allocate firmware/boot views. */
    e->gfx_data = env_alloc(e, TEST_GFX_DATA_BYTES, &pa);
    e->ttbs = env_alloc(e, TEST_PAGE, &pa);
    e->priv_cluster = env_alloc(e, UINT64_C(0x20000), &pa);
    e->shared_cluster = env_alloc(e, UINT64_C(0x20000), &pa);
    e->pb_table = env_alloc(e, TEST_PAGE, &pa);
    e->uma_table = env_alloc(e, TEST_PAGE, &pa);
    if (!e->gfx_data || !e->ttbs || !e->priv_cluster || !e->shared_cluster ||
        !e->pb_table || !e->uma_table)
        return -1;

    /* Configure kernel UAT mapper (42/42 over lower + upper firmware VA space). */
    if (uat_alloc_page(e, 0u, &kroot0) != 0 || uat_alloc_page(e, 0u, &kroot1) != 0)
        return -1;
    agxw_kernel_uat_init(&e->boot.mapper, &uops);
    if (agxw_kernel_uat_configure_geometry(&e->boot.mapper, &kroot0, &kroot1,
                                           0u, UINT64_MAX - (TEST_PAGE - 1u),
                                           &geom) != 0)
        return -1;

    /* Configure user VM mapper (42/42). */
    if (uat_alloc_page(e, 0u, &uroot) != 0 || uat_alloc_page(e, 0u, &uempty) != 0)
        return -1;
    agxw_kernel_uat_init(&e->user_vm, &uops);
    if (agxw_kernel_uat_configure_geometry(&e->user_vm, &uroot, &uempty,
                                           UINT64_C(0x4000), (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                           &geom) != 0)
        return -1;

    /* Map client buffers named by build_render_cmd() into user_vm. */
    if (map_user_page(e, UINT64_C(0x1000100000)) != 0 ||
        map_user_page(e, UINT64_C(0x1000104000)) != 0 ||
        map_user_page(e, UINT64_C(0x1000180000)) != 0 ||
        map_user_page(e, UINT64_C(0x10002d8000)) != 0 ||
        map_user_page(e, UINT64_C(0x10000170000)) != 0)
        return -1;

    /* Populate running boot state for agxw_g17_job_open(). */
    e->boot.running = 1;
    e->boot.ticks_per_us = 24u;
    e->boot.trace.stage = AGXW_G17_STAGE_RUNNING;
    e->boot.ops.context = e;
    e->boot.ops.counter = boot_counter;
    e->boot.ops.sleep_us = boot_sleep_us;
    e->boot.ops.barrier = boot_barrier;
    e->boot.config.uat_ops = uops;
    e->boot.config.regions[AGXW_G17_REGION_DATA_GFX].cpu = e->gfx_data;
    e->boot.config.regions[AGXW_G17_REGION_DATA_GFX].size = TEST_GFX_DATA_BYTES;
    e->boot.config.regions[AGXW_G17_REGION_TTBS].cpu = e->ttbs;
    e->boot.config.regions[AGXW_G17_REGION_TTBS].size = TEST_PAGE;
    e->boot.graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = e->priv_cluster;
    e->boot.graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu = e->shared_cluster;
    e->boot.graph.buffers[AGXW_G17_PB_DESCRIPTOR].cpu = e->pb_table;
    e->boot.graph.buffers[AGXW_G17_UMA_DESCRIPTOR].cpu = e->uma_table;

    /* Publish TTBAT[TEST_CTX] for our external VM. */
    wr64(e->ttbs, (size_t)TEST_CTX * 16u, uroot.physical_address | 1u | ((uint64_t)TEST_CTX << 48));
    wr64(e->ttbs, (size_t)TEST_CTX * 16u + 8u,
         uempty.physical_address | 1u | ((uint64_t)TEST_CTX << 48));
    return 0;
}

/* Simulate firmware completing generation `gen`.
 * If `drain_to_idle` is 0, keep JOB_LIST non-empty and outer/inner behind
 * to verify pipelined retirement while later generations remain active. */
static void fw_complete_gen(struct test_env *e, uint32_t gen, int drain_to_idle,
                            uint64_t ta_start, uint64_t ta_end,
                            uint64_t frag_start, uint64_t frag_end)
{
    const uint32_t slot = (gen - 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    const size_t sched = 0x8000u + (size_t)slot * 0x400u;
    const size_t ts = 0x38000u + (size_t)slot * 0x20u;
    const uint32_t stamp = gen * 0x100u;
    static const uint32_t ptr_at[2] = {0x4000u, 0xc000u};

    wr64(e->job.graph.cpu, ts + 0u, ta_start);
    wr64(e->job.graph.cpu, ts + 8u, ta_end);
    wr64(e->job.graph.cpu, ts + 16u, frag_start);
    wr64(e->job.graph.cpu, ts + 24u, frag_end);

    wr32(e->job.graph.cpu, sched + 0x0cu, 2u); /* completed = 2 */
    wr32(e->job.graph.cpu, sched + 0x94u, 0u); /* linked = 0 */
    /* Wave 5C: per-slot STAMPS_A (STAMPS_A + slot * 0x100 + queue_id * 4). */
    wr32(e->job.signals.cpu, 0x4000u + (size_t)slot * 0x100u + 10u * 4u, stamp);
    wr32(e->job.signals.cpu, 0x4000u + (size_t)slot * 0x100u + 11u * 4u, stamp);
    /* STAMPS_B stays 0, matching real 25G76 firmware! */

    if (drain_to_idle)
    {
        const uint32_t head = agxw_g17_graphics_pointer_head(gen);
        wr64(e->job.job_list.cpu, 0u, 0u);
        wr64(e->job.job_list.cpu, 8u, TEST_JOB_LIST);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
        for (uint32_t s = 0; s < 2u; s++)
        {
            wr32(e->job.queues.cpu, ptr_at[s] + 0x00u, head);
            wr32(e->job.queues.cpu, ptr_at[s] + 0x30u, head);
        }
    }
    else
    {
        /* Simulate newer pipelined work still linked in JOB_LIST. */
        wr64(e->job.job_list.cpu, 0u, TEST_JOB_HIGH + 0x8100u);
        wr64(e->job.job_list.cpu, 8u, TEST_JOB_HIGH + 0x8100u);
    }

    e->boot.signalled[0] |= (UINT64_C(1) << 10) | (UINT64_C(1) << 11);
    e->boot.trace.reports_drained++;
}

static void test_memory_plan(void)
{
    struct agxw_g17_job_request plan[AGXW_G17_JOB_PLAN_MAX];
    uint32_t n_def, n_max;
    int found_ring = 0;

    n_def = agxw_g17_job_memory_plan_ex(256u, 256u, 1u, 32u, 32u,
                                        AGXW_G17_JOB_PB_BLOCKS_DEFAULT, plan,
                                        AGXW_G17_JOB_PLAN_MAX);
    check(n_def > 0u && n_def <= AGXW_G17_JOB_PLAN_MAX, "default memory plan fits");
    for (uint32_t i = 0; i < n_def; i++)
    {
        if (plan[i].purpose == AGXW_G17_JOB_MEM_KERNEL && plan[i].bytes == TEST_DESC_RING_BYTES)
            found_ring = 1;
    }
    check(found_ring, "memory plan includes 224 KiB descriptor ring");

    n_max = agxw_g17_job_memory_plan_ex(256u, 256u, 1u, 32u, 32u,
                                        AGXW_G17_JOB_PB_BLOCKS_MAX, plan,
                                        AGXW_G17_JOB_PLAN_MAX);
    check(n_max > n_def && n_max <= AGXW_G17_JOB_PLAN_MAX,
          "max-PB memory plan still fits within AGXW_G17_JOB_PLAN_MAX");
}

static void test_pipeline_depth2_depth4_depth8(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_ops jops;
    struct agxw_g17_job_vm vm;
    uint8_t cmd_same[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_same2[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_diff_geom[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_diff_msaa[AGXW_G17_UAPI_RENDER_SIZE];
    uint64_t tag = 0;
    uint64_t ta_s = 0, ta_e = 0, fr_s = 0, fr_e = 0;
    int r;

    check(e != NULL, "allocated test_env");
    if (e == NULL)
        return;
    check(setup_env(e) == 0, "setup_env succeeded");

    build_render_cmd(cmd_same, 256u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_render_cmd(cmd_same2, 256u, 256u, 1u, 1u, UINT64_C(0x1000104000));
    build_render_cmd(cmd_diff_geom, 512u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_render_cmd(cmd_diff_msaa, 256u, 256u, 1u, 2u, UINT64_C(0x1000100000));

    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;

    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);

    /* Open job (installs queues 10/11, allocates desc_ring). */
    r = agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, cmd_same, sizeof(cmd_same));
    check(r == 0, "agxw_g17_job_open succeeded");
    if (r != 0)
    {
        fprintf(stderr, "agxw_g17_job_open failed: r=%d stage=%u status=%d detail=0x%llx tr=%d\n",
                r, e->job.trace.failed_stage, e->job.trace.status,
                (unsigned long long)e->job.trace.detail, e->job.refusal.translate_status);
        env_free_all(e);
        free(e);
        return;
    }
    check(e->job.desc_ring.cpu != NULL && e->job.desc_ring.bytes == TEST_DESC_RING_BYTES,
          "desc_ring allocated (224 KiB)");
    {
        uint64_t pa_hi = 0, pte_hi = 0, pa_lo = 0, pte_lo = 0;
        check(agxw_kernel_uat_translate(&e->boot.mapper, TEST_DESC_RING_HIGH, &pa_hi, &pte_hi) == 0 &&
                  agxw_kernel_uat_translate(&e->boot.mapper, TEST_DESC_RING_LOW, &pa_lo, &pte_lo) == 0 &&
                  pa_hi == pa_lo && pa_hi == e->job.desc_ring.physical,
              "desc_ring high and low aliases map identical backing");
    }

    /* Fix 2: Gen 1 descriptors separate TA (+0x00/+0x08) and Frag (+0x10/+0x18) timestamps. */
    check(rd64(e->job.graph.cpu, 0x08feu) == TEST_JOB_HIGH + 0x38000u &&
              rd64(e->job.graph.cpu, 0x0906u) == TEST_JOB_HIGH + 0x38008u &&
              rd64(e->job.graph.cpu, 0x4000u + 0x2198u) == TEST_JOB_HIGH + 0x38010u &&
              rd64(e->job.graph.cpu, 0x4000u + 0x21a0u) == TEST_JOB_HIGH + 0x38018u,
          "gen 1 separates TA (+0x00/+0x08) and Frag (+0x10/+0x18) timestamps");

    /* Gen 1 runs solo (must retire before pipelining is permitted). */
    r = agxw_g17_job_submit(&e->job, NULL, 0u, 0x1001u, NULL);
    check(r == 0 && e->job.inflight_count == 1u && e->job.inflight_generation == 1u,
          "gen 1 submitted solo");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same, sizeof(cmd_same)) == 0,
          "cannot pipeline behind gen 1 before gen 1 retires");

    fw_complete_gen(e, 1u, 1, 1000u, 1450u, 1500u, 2900u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1001u && e->job.inflight_count == 0u &&
              e->job.generation == 1u && e->job.succeeded == 1u,
          "gen 1 retired cleanly");
    check(agxw_g17_job_read_timestamps(&e->job, 1u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_s == 1000u && ta_e == 1450u && fr_s == 1500u && fr_e == 2900u,
          "gen 1 read_timestamps returns distinct TA and Frag intervals");
    check(agxw_g17_job_retirement_proven(&e->job) == 1, "gen 1 idle retirement proven");

    /* ---- Depth-4 same-VM pipelining: Gen 2 (idle) + Gen 3, 4, 5 (pipelined) ---- */
    r = agxw_g17_job_prepare_graphics(&e->job, cmd_same, sizeof(cmd_same));
    check(r == 0, "prepare_graphics gen 2 succeeded");
    r = agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x1002u, NULL);
    check(r == 0 && e->job.inflight_count == 1u && e->job.inflight_generation == 2u &&
              e->job.submitted_generation == 2u,
          "gen 2 submitted to slot 1");

    /* Geometry-mismatch and split-mode refusal checks while in flight. */
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same2, sizeof(cmd_same2)) == 1,
          "can_pipeline accepts matching geometry while gen 2 is in flight");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_diff_geom, sizeof(cmd_diff_geom)) == 0,
          "can_pipeline refuses width mismatch");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_diff_msaa, sizeof(cmd_diff_msaa)) == 0,
          "can_pipeline refuses MSAA utile_config mismatch");
    e->job.ops.split_delay_us = 10u;
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same2, sizeof(cmd_same2)) == 0,
          "can_pipeline refuses split mode");
    e->job.ops.split_delay_us = 0u;

    /* Submit Gen 3, 4, 5 back-to-back WITHOUT retiring Gen 2 or draining outer ring! */
    for (uint32_t gen = 3u; gen <= 5u; gen++)
    {
        const uint8_t *cmd = (gen & 1u) ? cmd_same2 : cmd_same;
        r = agxw_g17_job_prepare_graphics(&e->job, cmd, AGXW_G17_UAPI_RENDER_SIZE);
        check(r == 0, "pipelined prepare_graphics succeeded");
        r = agxw_g17_job_submit(&e->job, cmd, AGXW_G17_UAPI_RENDER_SIZE, 0x1000u + gen, NULL);
        check(r == 0, "pipelined submit succeeded");
    }
    check(e->job.inflight_count == 4u && e->job.inflight_generation == 2u &&
              e->job.submitted_generation == 5u,
          "depth-4 pipeline holds generations 2..5 in FIFO order");

    /* Verify SKSM explicit Frag(N-1) barrier on pipelined TA(3..5), NOT on idle TA(2). */
    for (uint32_t gen = 2u; gen <= 5u; gen++)
    {
        const uint32_t slot = (gen - 1u) & 7u;
        const size_t entry_off = (gen & 255u) * AGXW_G17_SKSM_ENTRY_BYTES;
        const uint8_t *ta_ent = e->job.entries[0].cpu + entry_off;
        const uint32_t valid = rd32(ta_ent, 0x20u);
        const uint64_t dep0 = rd64(ta_ent, 0x28u);
        const uint64_t dep1 = rd64(ta_ent, 0x30u);
        const uint64_t kinds = rd64(ta_ent, 0x180u);
        const uint64_t want_ta_hi =
            slot == 0u ? TEST_JOB_HIGH : TEST_DESC_RING_HIGH + (uint64_t)(slot - 1u) * 0x8000u;
        const uint64_t want_ta_lo =
            slot == 0u ? TEST_JOB_LOW : TEST_DESC_RING_LOW + (uint64_t)(slot - 1u) * 0x8000u;
        const uint64_t rce0_addr = (rd64(ta_ent, 0x150u) & ((UINT64_C(1) << 38) - 1u)) << 5;
        const uint8_t *desc = e->job.desc_ring.cpu + (size_t)(slot - 1u) * 0x8000u;

        check(rd64(ta_ent, 0x10u) == want_ta_hi && rce0_addr == want_ta_lo + 0x60u,
              "SKSM TA entry points to distinct per-slot descriptor high/low VAs");
        if (gen == 2u)
        {
            check(valid == 0x1u && dep0 == ((UINT64_C(10) << 40) | 1u) && kinds == 0x1u,
                  "idle TA(2) has only implicit TA(1) predecessor");
        }
        else
        {
            check(valid == 0x3u && dep0 == ((UINT64_C(11) << 40) | (gen - 1u)) &&
                      dep1 == ((UINT64_C(10) << 40) | (gen - 1u)) && kinds == 0x5u,
                  "pipelined TA(N) encodes explicit {queue 11, N-1, kind=1} barrier");
        }
        /* Per-slot separated timestamps and per-slot STAMPS_A/B in desc_ring. */
        check(rd64(desc, 0x08feu) == TEST_JOB_HIGH + 0x38000u + (uint64_t)slot * 0x20u &&
                  rd64(desc, 0x4000u + 0x2198u) ==
                      TEST_JOB_HIGH + 0x38000u + (uint64_t)slot * 0x20u + 16u,
              "per-slot descriptor encodes slot-indexed separate TA and Frag timestamps");
        check(rd64(desc, 0x08a6u) ==
                      TEST_JOB_HIGH + 0x80000u + 0x4000u + (uint64_t)slot * 0x100u + 10u * 4u &&
                  rd64(desc, 0x4000u + 0x2140u) ==
                      TEST_JOB_HIGH + 0x80000u + 0x4000u + (uint64_t)slot * 0x100u + 11u * 4u,
              "per-slot descriptor encodes isolated per-slot STAMPS_A pointers");
    }

    /* Before Gen 2 completes: service must return PENDING. */
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_PENDING, "service returns PENDING while Gen 2 runs");

    /* Complete Gen 2 ONLY while Gen 3..5 remain active in JOB_LIST. */
    fw_complete_gen(e, 2u, 0, 2000u, 2300u, 2400u, 4400u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1002u && e->job.inflight_count == 3u &&
              e->job.inflight_generation == 3u && e->job.generation == 2u &&
              e->job.succeeded == 0u,
          "Gen 2 retires pipelined while Gen 3..5 stay active");
    check(agxw_g17_job_generation_retired_proven(&e->job, 2u) == 1 &&
              agxw_g17_job_retirement_proven(&e->job) == 0,
          "Gen 2 per-gen proof holds while full idle proof stays false");
    check(agxw_g17_job_needs_settle(&e->job) == 0,
          "needs_settle is 0 for still-running Gen 3 despite preserved signalled[0]");
    /* Wave 5D regression: unrelated GFX1 perf reports (reports_drained++) must
     * NOT spuriously trigger needs_settle() while Gen 3 runs. */
    e->pending_poll_reports = 1u;
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 0,
          "GFX1 perf report does not spuriously trigger needs_settle");
    /* TA-only stamp for Gen 3 must also NOT trigger needs_settle before Fragment completes. */
    wr32(e->job.signals.cpu, 0x4000u + 2u * 0x100u + 10u * 4u, 3u * 0x100u);
    check(agxw_g17_job_needs_settle(&e->job) == 0,
          "TA-only stamp on Gen 3 does not spuriously trigger needs_settle");
    /* Late GFX0 queue-11 mailbox reports (even multiple) arriving while Gen 3's
     * own hardware fragment stamps/completed have not landed MUST NOT trigger
     * needs_settle() — preventing 50 us DeviceLock spins and 250 us timer storms! */
    e->pending_poll_frag_signals = 2u;
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 0,
          "late GFX0 frag signals do not spuriously trigger needs_settle before Gen 3 stamps land");
    /* Once Gen 3's own hardware fragment stamp STAMPS_A[slot 2][11] lands (even
     * before STAMPS_B / completed == 2 settle), needs_settle() MUST return 1! */
    wr32(e->job.signals.cpu, 0x4000u + 2u * 0x100u + 11u * 4u, 3u * 0x100u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 1,
          "Gen 3 hardware fragment STAMPS_A activates needs_settle while STAMPS_B/completed settle");
    check(agxw_g17_job_read_timestamps(&e->job, 2u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_s == 2000u && ta_e == 2300u && fr_s == 2400u && fr_e == 4400u,
          "Gen 2 timestamps read accurately from slot 1");
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING,
          "Gen 3 stays PENDING until hardware completes it");

    /* Batch-complete Gen 3 AND Gen 4 together while Gen 5 stays active. */
    fw_complete_gen(e, 3u, 0, 3000u, 3250u, 3300u, 5300u);
    fw_complete_gen(e, 4u, 0, 4000u, 4200u, 4250u, 6250u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1003u && e->job.inflight_count == 2u,
          "Gen 3 retires from coalesced batch");
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1004u && e->job.inflight_count == 1u,
          "Gen 4 retires immediately in same coalesced batch");
    check(agxw_g17_job_read_timestamps(&e->job, 3u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_e - ta_s == 250u && fr_e - fr_s == 2000u,
          "Gen 3 separate TA/Frag deltas intact");
    check(agxw_g17_job_read_timestamps(&e->job, 4u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_e - ta_s == 200u && fr_e - fr_s == 2000u,
          "Gen 4 separate TA/Frag deltas intact");

    /* Gen 5 (last in-flight slot): non-empty JOB_LIST MUST keep it PENDING (full idle proof). */
    fw_complete_gen(e, 5u, 0, 5000u, 5100u, 5150u, 7150u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING,
          "last in-flight generation requires full idle JOB_LIST/outer/inner");
    check(agxw_g17_job_needs_settle(&e->job) == 1,
          "needs_settle activates when last slot completed==2/stamps landed");

    /* Now drain JOB_LIST/outer/inner to idle -> Gen 5 retires and job returns to idle. */
    fw_complete_gen(e, 5u, 1, 5000u, 5100u, 5150u, 7150u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1005u && e->job.inflight_count == 0u &&
              e->job.generation == 5u && e->job.succeeded == 1u,
          "Gen 5 drains pipeline cleanly to idle");
    check(agxw_g17_job_retirement_proven(&e->job) == 1 &&
              agxw_g17_job_handoff_ready(&e->job) == 1,
          "idle retirement_proven and handoff_ready both hold after drain");

    /* ---- Depth-8 full wraparound (Gen 6..13 -> slots 5,6,7,0,1,2,3,4) ---- */
    for (uint32_t gen = 6u; gen <= 13u; gen++)
    {
        r = agxw_g17_job_prepare_graphics(&e->job, cmd_same, sizeof(cmd_same));
        check(r == 0, "depth-8 prepare_graphics succeeded");
        r = agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x1000u + gen, NULL);
        check(r == 0, "depth-8 submit succeeded");
    }
    check(e->job.inflight_count == 8u && e->job.inflight_generation == 6u &&
              e->job.submitted_generation == 13u,
          "depth-8 pipeline filled all 8 slots across slot-0 wraparound");
    /* Slot 0 (Gen 9) lives in j->graph.cpu and has explicit Frag(8) barrier! */
    {
        const uint8_t *ta9 = e->job.entries[0].cpu + 9u * AGXW_G17_SKSM_ENTRY_BYTES;
        check(rd64(ta9, 0x10u) == TEST_JOB_HIGH &&
                  rd64(ta9, 0x28u) == ((UINT64_C(11) << 40) | 8u),
              "wrapped Gen 9 reuses slot 0 in graph with explicit Frag(8) barrier");
    }
    /* 9th in-flight submit must be refused cleanly without faulting. */
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same, sizeof(cmd_same)) == 0,
          "can_pipeline refuses when depth-8 ring is full");
    check(agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x100eu, NULL) ==
                  AGXW_G17_JOB_ERR_STATE &&
              !e->job.faulted,
          "9th submit refused without faulting live pipeline");

    /* Drain Gen 6..13 in FIFO order. */
    for (uint32_t gen = 6u; gen <= 13u; gen++)
    {
        fw_complete_gen(e, gen, gen == 13u ? 1 : 0,
                        (uint64_t)gen * 1000u, (uint64_t)gen * 1000u + 111u,
                        (uint64_t)gen * 1000u + 200u, (uint64_t)gen * 1000u + 999u);
        r = agxw_g17_job_service(&e->job, &tag);
        check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1000u + gen,
              "depth-8 FIFO retirement matches exact generation tag");
    }
    check(e->job.inflight_count == 0u && e->job.generation == 13u &&
              agxw_g17_job_retirement_proven(&e->job) == 1,
          "depth-8 pipeline drained cleanly to idle");

    env_free_all(e);
    free(e);
    g_active_env = NULL;
}

static void test_target_geometry_cache(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_ops jops;
    struct agxw_g17_job_vm vm;
    const struct agxw_g17_job_object *objs[AGXW_G17_JOB_MAX_USER_OBJECTS];
    uint8_t cmds[18][AGXW_G17_UAPI_RENDER_SIZE];
    static const uint16_t dims[18][2] = {
        {256u, 256u},   {512u, 256u},   {640u, 360u},   {800u, 600u},
        {1024u, 768u},  {1280u, 720u},  {1920u, 1080u}, {2880u, 1800u},
        {320u, 240u},   {400u, 300u},   {480u, 360u},   {600u, 400u},
        {720u, 480u},   {960u, 540u},   {1152u, 648u},  {1440u, 900u},
        {288u, 224u},   {4096u, 2160u},
    };
    uint64_t tag = 0;
    uint32_t gen = 1u;
    uint32_t obj_count_base, obj_count_full, allocs_before;
    uint64_t slot0_va, slot1_va;
    int r;

    check(e != NULL, "target cache: allocated test_env");
    if (e == NULL)
        return;
    check(setup_env(e) == 0, "target cache: setup_env succeeded");
    for (unsigned i = 0; i < 18u; i++)
        build_render_cmd(cmds[i], dims[i][0], dims[i][1], 1u, 1u, UINT64_C(0x1000100000));

    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;
    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);

    r = agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, cmds[0], sizeof(cmds[0]));
    check(r == 0 && e->job.target_cache_count == 1u && e->job.active_target_slot == 0u,
          "target cache: open initializes slot 0 only");
    obj_count_base = agxw_g17_job_collect_objects(&e->job, objs, AGXW_G17_JOB_MAX_USER_OBJECTS);
    check(obj_count_base > 0u, "target cache: base collect_objects succeeded");
    slot0_va = e->job.target.va;

    /* Retire gen 1 solo. */
    check(agxw_g17_job_submit(&e->job, NULL, 0u, 0x2001u, NULL) == 0, "target cache: gen 1 submit");
    fw_complete_gen(e, 1u, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: gen 1 retired");

    /* Fill slots 1..15 lazily via 15 distinct geometries. */
    for (unsigned i = 1u; i < AGXW_G17_JOB_TARGET_CACHE_SLOTS; i++)
    {
        gen++;
        r = agxw_g17_job_prepare_graphics(&e->job, cmds[i], sizeof(cmds[i]));
        check(r == 0 && e->job.target_cache_count == i + 1u && e->job.active_target_slot == i &&
                  e->job.target_cache_misses == i,
              "target cache: lazy miss populates next cache slot");
        r = agxw_g17_job_submit(&e->job, cmds[i], sizeof(cmds[i]), 0x2000u + gen, NULL);
        check(r == 0, "target cache: submit after miss succeeded");
        fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
        check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
              "target cache: miss gen retired");
    }
    slot1_va = e->job.target_cache_extra[0].target.va;
    obj_count_full = agxw_g17_job_collect_objects(&e->job, objs, AGXW_G17_JOB_MAX_USER_OBJECTS);
    check(obj_count_full == obj_count_base + (AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u) * 3u,
          "target cache: 15 extra slots add exactly 45 unique user objects");

    /* Switching back to slot 0 and slot 1 must be pure O(1) hits with zero allocations. */
    allocs_before = e->alloc_count;
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[0], sizeof(cmds[0])) == 0 &&
              e->job.active_target_slot == 0u && e->job.target_cache_hits == 1u &&
              e->job.target_cache_misses == (AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u) &&
              e->alloc_count == allocs_before && e->job.parameters.tilemap == slot0_va,
          "target cache: switch back to slot 0 is zero-alloc cache hit");
    check(agxw_g17_job_submit(&e->job, cmds[0], sizeof(cmds[0]), 0x2000u + gen, NULL) == 0,
          "target cache: slot 0 hit submit succeeded");

    /* Cross-geometry pipelining: submit cached slot 1 while slot 0 is in flight! */
    check(agxw_g17_job_can_pipeline(&e->job, cmds[1], sizeof(cmds[1])) == 1,
          "target cache: can_pipeline admits cached geometry slot 1 while slot 0 runs");
    check(agxw_g17_job_can_pipeline(&e->job, cmds[16], sizeof(cmds[16])) == 0,
          "target cache: can_pipeline refuses uncached geometry while in flight");
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[1], sizeof(cmds[1])) == 0 &&
              agxw_g17_job_submit(&e->job, cmds[1], sizeof(cmds[1]), 0x2000u + gen, NULL) == 0 &&
              e->job.inflight_count == 2u && e->job.active_target_slot == 1u &&
              e->job.parameters.tilemap == slot1_va && e->job.target_cache_hits == 2u,
          "target cache: pipelined cross-geometry submit switches cleanly to slot 1");
    fw_complete_gen(e, gen - 1u, 0, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              tag == 0x2000u + gen - 1u,
          "target cache: first cross-geometry pipelined gen retired");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              tag == 0x2000u + gen && e->job.inflight_count == 0u,
          "target cache: second cross-geometry pipelined gen drained to idle");

    /* Bug #3 regression: prepare_graphics while pipelined MUST NOT be reused by
     * a subsequent solo submit after inflight_pop() drains the pipeline. */
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[0], sizeof(cmds[0])) == 0 &&
              agxw_g17_job_submit(&e->job, cmds[0], sizeof(cmds[0]), 0x2000u + gen, NULL) == 0 &&
              e->job.inflight_count == 1u && e->job.active_target_slot == 0u,
          "reused_prepared: slot 0 running solo");
    /* Prepare slot 1 while slot 0 is in flight (pipelined prepare skips prepare_target). */
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[1], sizeof(cmds[1])) == 0 &&
              e->job.prepared_valid == 1u && e->job.prepared_pipelined == 1u &&
              e->job.active_target_slot == 0u,
          "reused_prepared: pipelined prepare caches prepared_pipelined=1 without mutating slot");
    /* Retire slot 0 -> inflight_pop() must clear prepared_valid. */
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              e->job.inflight_count == 0u && e->job.prepared_valid == 0u,
          "reused_prepared: inflight_pop clears prepared_valid");
    /* Now submit cmds[1] solo: must run prepare_target() and switch active_target_slot to 1! */
    gen++;
    check(agxw_g17_job_submit(&e->job, cmds[1], sizeof(cmds[1]), 0x2000u + gen, NULL) == 0 &&
              e->job.active_target_slot == 1u && e->job.parameters.tilemap == slot1_va,
          "reused_prepared: solo submit after drained pipeline switches to slot 1");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "reused_prepared: solo slot 1 retired cleanly");

    /* 17th small geometry (288x224) evicts LRU slot with ZERO growth (zero new allocations!). */
    allocs_before = e->alloc_count;
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[16], sizeof(cmds[16])) == 0 &&
              e->job.target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
              e->job.target_cache_misses == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
              e->job.retired_target_count == 0u && e->alloc_count == allocs_before,
          "target cache: 17th small geometry evicts LRU slot with zero growth");
    check(agxw_g17_job_submit(&e->job, cmds[16], sizeof(cmds[16]), 0x2000u + gen, NULL) == 0,
          "target cache: evicted slot submit succeeded");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: evicted slot retired");

    /* 18th huge geometry (4096x2160) grows evicted LRU slot cleanly into retired_targets. */
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[17], sizeof(cmds[17])) == 0 &&
              e->job.retired_target_count > 0u,
          "target cache: oversized miss grows LRU slot and retains prior backing");
    check(agxw_g17_job_submit(&e->job, cmds[17], sizeof(cmds[17]), 0x2000u + gen, NULL) == 0,
          "target cache: oversized submit succeeded");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: oversized gen retired");

    /* Unpublish TTBAT[TEST_CTX] and verify agxw_g17_job_scrub re-encodes all 16 cached deflakes. */
    wr64(e->ttbs, (size_t)TEST_CTX * 16u, 0u);
    wr64(e->ttbs, (size_t)TEST_CTX * 16u + 8u, 0u);
    check(agxw_g17_job_scrub(&e->job) == 0 && e->job.scrubbed == 1u,
          "target cache: scrub succeeds across all 16 cached target slots");

    env_free_all(e);
    free(e);
    g_active_env = NULL;
}

/* Bug #2 regression: 120 cycles of VidMm non-leaf PDE replacement + reconcile
 * must recycle orphaned UAT tables via free_page without exhausting a bounded pool. */
#define RECYCLE_POOL_CAP 8u
struct recycle_uat_pool
{
    uint8_t pages[RECYCLE_POOL_CAP][TEST_PAGE];
    uint64_t pas[RECYCLE_POOL_CAP];
    uint8_t in_use[RECYCLE_POOL_CAP];
    uint32_t allocated;
    uint32_t live;
    uint32_t high_water;
    uint32_t frees;
    uint32_t tlbis;
    uint8_t root0[TEST_PAGE];
    uint8_t root1[TEST_PAGE];
    uint64_t root0_pa;
    uint64_t root1_pa;
};

static int32_t recycle_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    (void)level;
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (!p->in_use[i])
        {
            memset(p->pages[i], 0, TEST_PAGE);
            p->in_use[i] = 1u;
            p->allocated++;
            p->live++;
            if (p->live > p->high_water)
                p->high_water = p->live;
            out->physical_address = p->pas[i];
            out->cpu_cookie = (uint64_t)(uintptr_t)p->pages[i];
            out->platform_cookie = p->pas[i];
            return 0;
        }
    }
    return -1;
}

static void recycle_free(void *ctx, const struct agxw_kernel_uat_page *page)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (p->pas[i] == page->physical_address && p->in_use[i])
        {
            p->in_use[i] = 0u;
            p->live--;
            p->frees++;
            return;
        }
    }
}

static int32_t recycle_read(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t off,
                            uint64_t *val)
{
    (void)ctx;
    memcpy(val, (const uint8_t *)(uintptr_t)page->cpu_cookie + off, sizeof(*val));
    return 0;
}

static int32_t recycle_write(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t off,
                             uint64_t val)
{
    (void)ctx;
    memcpy((uint8_t *)(uintptr_t)page->cpu_cookie + off, &val, sizeof(val));
    return 0;
}

static void recycle_tlbi(void *ctx)
{
    ((struct recycle_uat_pool *)ctx)->tlbis++;
}

static int32_t recycle_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    if (pa == p->root0_pa)
    {
        out->physical_address = pa;
        out->cpu_cookie = (uint64_t)(uintptr_t)p->root0;
        out->platform_cookie = pa;
        return 0;
    }
    if (pa == p->root1_pa)
    {
        out->physical_address = pa;
        out->cpu_cookie = (uint64_t)(uintptr_t)p->root1;
        out->platform_cookie = pa;
        return 0;
    }
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (p->in_use[i] && p->pas[i] == pa)
        {
            out->physical_address = pa;
            out->cpu_cookie = (uint64_t)(uintptr_t)p->pages[i];
            out->platform_cookie = pa;
            return 0;
        }
    }
    return -1;
}

static void test_uat_table_recycle_churn(void)
{
    static const struct ntasi_agx_uat_params geom = {42u, 42u};
    static const struct ntasi_agx_uat_prot prot = {1, 2, 1, 0, 2, 0, 1};
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)calloc(1u, sizeof(*p));
    struct agxw_kernel_uat_mapper *m =
        (struct agxw_kernel_uat_mapper *)calloc(1u, sizeof(*m));
    struct ntasi_agx_uat_path_snapshot journal[4];
    struct agxw_kernel_uat_ops ops = {p, recycle_alloc, recycle_free, recycle_read,
                                      recycle_write, recycle_tlbi, recycle_resolve};
    struct agxw_kernel_uat_page r0, r1;
    uint64_t va = UINT64_C(0x1000400000);
    uint64_t target_pa = UINT64_C(0x20000000);
    uint64_t out_pa = 0u, out_pte = 0u;
    int rc;

    if (p == NULL || m == NULL)
    {
        free(p);
        free(m);
        return;
    }
    p->root0_pa = UINT64_C(0x10000000);
    p->root1_pa = UINT64_C(0x10004000);
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
        p->pas[i] = UINT64_C(0x10010000) + (uint64_t)i * TEST_PAGE;

    r0.physical_address = p->root0_pa;
    r0.cpu_cookie = (uint64_t)(uintptr_t)p->root0;
    r0.platform_cookie = p->root0_pa;
    r1.physical_address = p->root1_pa;
    r1.cpu_cookie = (uint64_t)(uintptr_t)p->root1;
    r1.platform_cookie = p->root1_pa;

    agxw_kernel_uat_init(m, &ops);
    rc = agxw_kernel_uat_configure_geometry(m, &r0, &r1, TEST_PAGE,
                                            (UINT64_C(1) << 42) - UINT64_C(0x8000), &geom);
    check(rc == AGXW_KERNEL_UAT_OK, "uat recycle: configure_geometry succeeded");

    rc = agxw_kernel_uat_map_pages(m, va, &target_pa, 1u, &prot, journal, 4u);
    check(rc == AGXW_KERNEL_UAT_OK && p->live == 2u, "uat recycle: initial map uses 2 tables");

    /* Simulate 120 VidMm root PDE clears + driver reconciles with an 8-table pool. */
    for (uint32_t round = 0; round < 120u; round++)
    {
        memset(p->root0, 0, TEST_PAGE);
        rc = agxw_kernel_uat_reconcile_pages(m, va, &target_pa, 1u, &prot, journal, 4u);
        if (rc != AGXW_KERNEL_UAT_OK)
        {
            check(0, "uat recycle: reconcile succeeded across 120 churn cycles");
            break;
        }
    }
    check(rc == AGXW_KERNEL_UAT_OK && p->live == 2u && p->high_water <= 4u && p->frees >= 240u,
          "uat recycle: 120 churn cycles recycled all orphaned tables with bounded pool");
    check(agxw_kernel_uat_translate(m, va, &out_pa, &out_pte) == AGXW_KERNEL_UAT_OK &&
              out_pa == target_pa,
          "uat recycle: final translation matches target PA");

    free(m);
    free(p);
}

int main(void)
{
    test_memory_plan();
    test_pipeline_depth2_depth4_depth8();
    test_target_geometry_cache();
    test_uat_table_recycle_churn();
    if (g_failures != 0)
    {
        fprintf(stderr, "agxw-g17-pipeline: FAILED (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("agxw-g17-pipeline: OK (%d checks)\n", g_checks);
    return 0;
}
