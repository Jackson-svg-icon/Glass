/* SPDX-License-Identifier: MIT */
/*
 * Offline replay of the production J813 G17 startup core
 * (drivers/AppleAgxWddm/core/agxw_g17_boot.c) against a model of the J813
 * SGX/PMGR registers, both ASCWrap v6 mailboxes and both 25G76 firmware
 * roles. The model enforces the public Linux ordering and protocol
 * (FAILURE-MODEL.md) and injects one failure per case. It walks the real
 * page tables the driver wrote with its own, independent walker.
 *
 * usage: replay <output-directory>
 *
 * The model is reusable: a replay that defines AGXW_G17_BOOT_MODEL_ONLY and
 * includes this file gets the model and run_case() without the startup cases
 * and main(), plus the `ext` hooks below (all NULL here).
 */
#include "agxw_g17_boot.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE UINT64_C(0x4000)
#define PA_MASK UINT64_C(0x3ffffffc000)
#define VA_UPPER UINT64_C(0xfffffc0000000000)

static int checks, failures;
static void check(int ok, const char *fmt, ...)
{
    va_list ap;
    checks++;
    if (!ok)
        failures++;
    printf("%s ", ok ? "PASS" : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

/* ---- Physical memory ------------------------------------------------------------- */

struct phys
{
    uint64_t pa, size;
    uint8_t *cpu;
    int object; /* graph object id, or -1 */
};
static struct phys mem[2048];
static int nmem;
static uint64_t next_pa;
static void *page_arrays[64];
static int npage_arrays;

static uint8_t *pa_cpu(uint64_t pa)
{
    for (int i = 0; i < nmem; i++)
        if (mem[i].cpu && pa >= mem[i].pa && pa < mem[i].pa + mem[i].size)
            return mem[i].cpu + (pa - mem[i].pa);
    return NULL;
}
static int pa_object(uint64_t pa)
{
    for (int i = 0; i < nmem; i++)
        if (pa >= mem[i].pa && pa < mem[i].pa + mem[i].size)
            return mem[i].object;
    return -2;
}
static uint8_t *add_region(uint64_t pa, uint64_t size, int with_cpu)
{
    uint8_t *cpu = NULL;
    if (nmem >= (int)(sizeof(mem) / sizeof(mem[0])))
        abort();
    if (with_cpu)
    {
        if (posix_memalign((void **)&cpu, PAGE, size))
            abort();
        memset(cpu, 0, size);
    }
    mem[nmem++] = (struct phys){pa, size, cpu, -1};
    return cpu;
}
static uint64_t phys_alloc(uint64_t size, int object, uint8_t **cpu)
{
    uint64_t pa = next_pa;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    next_pa += size + PAGE;
    *cpu = add_region(pa, size, 1);
    mem[nmem - 1].object = object;
    return pa;
}
static void reset_memory(void)
{
    for (int i = 0; i < nmem; i++)
        free(mem[i].cpu);
    for (int i = 0; i < npage_arrays; i++)
        free(page_arrays[i]);
    npage_arrays = 0;
    nmem = 0;
    next_pa = UINT64_C(0x10100000000);
}
static uint64_t ld64(const uint8_t *p, size_t o)
{
    uint64_t v;
    memcpy(&v, p + o, 8);
    return v;
}
static void st64(uint8_t *p, size_t o, uint64_t v)
{
    memcpy(p + o, &v, 8);
}
static uint32_t ld32(const uint8_t *p, size_t o)
{
    uint32_t v;
    memcpy(&v, p + o, 4);
    return v;
}
static void st32(uint8_t *p, size_t o, uint32_t v)
{
    memcpy(p + o, &v, 4);
}

/* Independent 42/42 three-level walker (public pgtable.rs layout). */
static int walk(uint64_t root, uint64_t va, uint64_t *pa, uint64_t *pte)
{
    uint64_t idx[3] = {(va >> 36) & 0x3f, (va >> 25) & 0x7ff, (va >> 14) & 0x7ff};
    uint64_t table = root;
    for (int level = 0; level < 3; level++)
    {
        uint8_t *t = pa_cpu(table);
        uint64_t e;
        if (!t)
            return -1;
        e = ld64(t, idx[level] * 8);
        if ((e & 1) == 0)
            return -2;
        if (level < 2)
        {
            if ((e & 3) != 3)
                return -3;
            table = e & PA_MASK;
        }
        else
        {
            *pte = e;
            *pa = (e & PA_MASK) | (va & (PAGE - 1));
        }
    }
    return 0;
}

/* ---- Fixed J813 regions (plausible ADT placement) --------------------------------- */
#define PA_PAGETABLES UINT64_C(0x103fff30000)
#define PA_SHARED_L2 UINT64_C(0x103fff74000)
#define PA_HANDOFF UINT64_C(0x103fff78000)
#define PA_TTBS UINT64_C(0x103fff7c000)
#define PA_DATA_GFX UINT64_C(0x1000248c000)
#define PA_DATA_GFX1 UINT64_C(0x100025c0000)

/* ---- Hardware and firmware model --------------------------------------------------- */

/* Extension points for replays built on this model. Not reset by run_case. */
static struct
{
    /* An EP 0x21 message the startup model does not know; return 1 if handled. */
    int (*control)(int role, uint64_t message);
    void (*tick)(void);
    void (*sleep)(uint32_t us);
    /* Busy-wait steps (stall_us), counted apart from sleeps; NULL = treat as a sleep. */
    void (*stall)(uint32_t us);
    void (*tlbi)(void);
    /* Nonzero: role's outbound FIFO reports full. */
    int (*a2i_full)(int role);
} ext;

struct knobs
{
    int cpu_busy_after_stop, other_queue_selected, gpc_nonzero;
    int gfx_off, power_stuck, bad_family, bad_cores, bad_boot_control, hello_bad,
        hello_silent, ap_bad, ack_bad, crash_initdata, recovery, corrupt_cursor,
        root_change, root2_absent, a2i_stuck, openings_stuck, idle_stuck, dma_fail,
        lock_fw_stuck, data_size_bad, lower_dirty, trace_flags_bad, noise, perf_no_boost,
        perf_policy_bad;
};

#define QCAP 32
struct queue
{
    uint64_t m[256];
    uint8_t ep[256];
    int head, count;
};
struct fw
{
    int started, hello_replied, epmap_done, ap_on, crash_req_sent, crash_echoed, doorbell,
        acked, ack_countdown, opened, idle, syslog_buf, stopped_run, stopped_bit5;
    uint64_t crash_req;
    uint32_t started_eps;
};
static struct
{
    struct knobs k;
    uint32_t pwr[2];
    /* Items P1-P2: the controller words as each role's initdata doorbell saw them. */
    uint32_t perf_seen[2][4];
    int pwr_countdown[2];
    uint32_t boot_control, gating, cpu[2];
    struct queue i2a[2];
    struct fw fw[2];
    uint64_t send0[2];
    uint64_t vtime;
    int violations;
    char order[128][24];
    int norder;
    int tlbi, adopt_done;
    int stop_order[4], nstop;
    int graph_frees, table_frees;
    uint8_t *pagetables, *ttbs, *handoff, *shared_l2;
    FILE *transcript;
} m;

static void violation(const char *fmt, ...)
{
    va_list ap;
    m.violations++;
    printf("VIOLATION ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}
static void note(const char *e)
{
    if (m.norder < 128)
        snprintf(m.order[m.norder++], 24, "%s", e);
}
static int powered(void)
{
    return ((m.pwr[0] >> 4) & 0xf) == 0xf && ((m.pwr[1] >> 4) & 0xf) == 0xf;
}
static void push(int role, uint8_t ep, uint64_t msg)
{
    struct queue *q = &m.i2a[role];
    if (q->count >= 256)
        abort();
    q->m[(q->head + q->count) % 256] = msg;
    q->ep[(q->head + q->count) % 256] = ep;
    q->count++;
    if (m.transcript)
        fprintf(m.transcript, "fw%d -> ep %02x %016llx\n", role, ep, (unsigned long long)msg);
}

static uint64_t ttb(int slot, int upper)
{
    return ld64(m.ttbs, (size_t)slot * 16 + (upper ? 8 : 0)) & PA_MASK;
}
static uint8_t *fw_va(uint64_t va)
{
    uint64_t pa, pte;
    if (walk(ttb(0, va >= VA_UPPER), va, &pa, &pte))
        return NULL;
    return pa_cpu(pa);
}
#define PRIVATE_VA UINT64_C(0xfffffc2000020000)
#define SHARED_VA UINT64_C(0xfffffc20c0788000)

static void set_counters(int role, uint32_t a, uint32_t b, uint32_t c)
{
    static const uint32_t off[2][3] = {{0x300, 0x310, 0x320}, {0x1773c0, 0x1773d0, 0x1773e0}};
    uint8_t *p = fw_va(PRIVATE_VA);
    uint32_t v[3] = {a, b, c};
    if (!p)
    {
        violation("private object not mapped for firmware");
        return;
    }
    for (int i = 0; i < 3; i++)
        st32(p, off[role][i], v[i]);
}
static void report(int role, int channel, uint32_t type)
{
    static const uint32_t status[2] = {0xee40, 0xc3100};
    static const uint32_t cursor[2] = {0x40, 0x240}, records[2] = {0x2c0, 0xa6ac0},
                          capacity[2] = {256, 512};
    uint8_t *p = fw_va(PRIVATE_VA);
    uint32_t prod;
    if (!p)
        return;
    prod = ld32(p, status[role] + cursor[channel] + 0x20);
    st32(p, status[role] + records[channel] + prod * 0x48, type);
    st32(p, status[role] + cursor[channel] + 0x20, (prod + 1) % capacity[channel]);
}

static void tick(void)
{
    m.vtime++;
    for (int i = 0; i < 2; i++)
        if (m.pwr_countdown[i] > 0 && --m.pwr_countdown[i] == 0)
            m.pwr[i] = (m.pwr[i] & ~0xf0u) | ((m.pwr[i] & 0xf) << 4);
    for (int r = 0; r < 2; r++)
        if (m.fw[r].ack_countdown > 0 && --m.fw[r].ack_countdown == 0)
        {
            if (m.k.crash_initdata && r == 1)
                push(r, 1, m.fw[r].crash_req); /* second request = crash */
            else
            {
                push(r, 0x20, m.k.ack_bad ? UINT64_C(0x0009000000000001)
                                          : UINT64_C(0x0009000000000000));
                m.fw[r].acked = !m.k.ack_bad;
            }
            if (r == 1)
            {
                report(1, 1, 7); /* trace channel traffic */
                report(1, 1, 8);
            }
        }
    if (ext.tick)
        ext.tick();
}

static void fw_boot_writes(int role)
{
    /* Measured on J813 (boot 55): all three root entries are zero before
     * start; each role publishes entries 0 and 1 and the kernel-window entry
     * 2 (-> gfx-shared-l2-region, with attribute bits) while it boots. */
    uint8_t *root = m.pagetables + (role ? 0x40000 : 0);
    st64(root, 0, (PA_PAGETABLES + (role ? 0x44000 : 0x4000)) | 0x403);
    st64(root, 8, (PA_PAGETABLES + (role ? 0x50000 : 0x10000)) | UINT64_C(0x04200000000004cb));
    if (!m.k.root2_absent)
        st64(root, 16, PA_SHARED_L2 | UINT64_C(0x00200000000004cb));
}

static void fw_receive(int r, uint8_t ep, uint64_t msg)
{
    struct fw *f = &m.fw[r];
    uint32_t type = (uint32_t)((msg >> 52) & 0xff);
    char e[24];
    if (m.transcript)
        fprintf(m.transcript, "ap  -> fw%d ep %02x %016llx\n", r, ep, (unsigned long long)msg);
    if (!f->started || f->stopped_run)
        violation("message to a stopped role %d", r);
    if (ep == 0)
    {
        if (type == 2)
        {
            if (msg != UINT64_C(0x00200000000c000c))
                violation("HELLO_REPLY %llx", (unsigned long long)msg);
            f->hello_replied = 1;
            push(r, 0, UINT64_C(0x0080000100000003)); /* base 1: EPs 0x20, 0x21 */
            push(r, 0, UINT64_C(0x0088000000000000) | (1u << 0) | (1u << 1) | (1u << 2) |
                           (1u << 3) | (1u << 4) | (1u << 7) | (1u << 8) | (1u << 0xa));
        }
        else if (type == 8)
        {
            uint64_t base = (msg >> 32) & 7;
            int last = (msg >> 51) & 1;
            if ((msg & ~(UINT64_C(0x00800007ffffffff) | (UINT64_C(1) << 51))) != 0 ||
                (!last && (msg & 1) == 0))
                violation("EPMAP_REPLY %llx", (unsigned long long)msg);
            if (last)
            {
                if (base != 0)
                    violation("LAST on wrong base");
                f->epmap_done = 1;
                push(r, 0, UINT64_C(0x0070000000000020)); /* IOP power ACK: ON */
            }
        }
        else if (type == 5)
        {
            uint32_t sep = (uint32_t)((msg >> 32) & 0xff);
            if ((msg & 2) == 0 || (msg & ~(UINT64_C(0x00500000000000ff) << 0) &
                                   ~(UINT64_C(0xff) << 32)) != 0)
                violation("STARTEP form %llx", (unsigned long long)msg);
            if (sep < 32)
                f->started_eps |= 1u << sep;
            if (sep == 7)
                violation("coreanalytics started");
            if (sep >= 0x20 && !f->ap_on)
                violation("app endpoint before AP power on");
            if (sep == 1)
            {
                uint64_t view = ((r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000) &
                                ((UINT64_C(1) << 40) - 1);
                uint64_t pa = 0, pte = 0;
                if (walk(ttb(0, 0), view, &pa, &pte) ||
                    pa != (r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000 ||
                    (pte & ~PA_MASK) != UINT64_C(0x00C0000000000C4B))
                    violation("crash view not mapped as PROT_FW_SHARED_RW");
                if (walk(ttb(1, 0), view + 0x4000, &pa, &pte) ||
                    ld64(m.ttbs, 16) != (ld64(m.ttbs, 0) | (UINT64_C(1) << 48)))
                    violation("alias context missing");
                /* As measured: the full DATA + 0xa0000 address, not the view. */
                f->crash_req = (UINT64_C(1) << 52) | (UINT64_C(8) << 44) |
                               ((r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000);
                f->crash_req_sent = 1;
                push(r, 1, f->crash_req);
            }
            if (sep == 2)
            {
                push(r, 2, UINT64_C(0x0080000000000000) | 0x40000001u); /* INIT */
                push(r, 2, (UINT64_C(1) << 52) | (UINT64_C(4) << 44));    /* buffer, no iova */
                push(r, 2, UINT64_C(0x0050000000000123));                 /* LOG */
            }
            if (sep == 4)
                push(r, 4, UINT64_C(0x0080000000000042)); /* must be echoed */
            if (sep == 8)
                push(r, 8, UINT64_C(0x0200000000000077)); /* LOG: not acked on T8142 */
            if (sep == 3 && m.k.noise)
            {
                push(r, 3, 0x1234);
                push(r, 0, UINT64_C(0x0030000000000000)); /* unknown mgmt type */
            }
        }
        else if (type == 0xb)
        {
            if ((msg & 0xffff) != 0x20)
                violation("AP power state %llx", (unsigned long long)msg);
            f->ap_on = 1;
            fw_boot_writes(r);
            push(r, 0, UINT64_C(0x00b0000000000000) | (m.k.ap_bad ? 0x10 : 0x20));
        }
        else
            violation("unexpected management type %u", type);
        return;
    }
    if (ep == 1)
    {
        if (msg != f->crash_req)
            violation("crash log not echoed unchanged");
        f->crash_echoed = 1;
        return;
    }
    if (ep == 2)
    {
        if (((msg >> 52) & 0xff) == 1)
        {
            uint64_t pa = msg & ((UINT64_C(1) << 44) - 1);
            if (((msg >> 44) & 0xff) != 4 || pa == 0 || !pa_cpu(pa))
                violation("syslog buffer reply %llx", (unsigned long long)msg);
            f->syslog_buf = 1;
        }
        else if (msg != UINT64_C(0x0050000000000123))
            violation("syslog LOG not echoed");
        return;
    }
    if (ep == 4)
    {
        if (msg != UINT64_C(0x0080000000000042))
            violation("ioreport not echoed");
        return;
    }
    if (ep == 8)
    {
        violation("oslog LOG acknowledged on T8142");
        return;
    }
    if (ep == 0x20)
    {
        uint64_t expected = r ? UINT64_C(0xfffffc20001b0000) : UINT64_C(0xfffffc20001a8000);
        uint64_t va = (msg & UINT64_C(0xfffffffffff)) | UINT64_C(0xfffff00000000000);
        uint64_t pa = 0, pte = 0;
        uint8_t *root = m.pagetables + (r ? 0x40000 : 0);
        snprintf(e, sizeof(e), "doorbell%d", r);
        note(e);
        if ((msg >> 48) != 0x81 || va != expected)
            violation("doorbell %llx", (unsigned long long)msg);
        if (r == 0 && !m.fw[1].acked)
            violation("GFX doorbell before GFX1 ACK");
        if ((m.gating & 6) || m.boot_control != 0x30001)
            violation("gating/boot control not ready at doorbell");
        for (int i = 3; i < 2048; i++)
            if (ld64(m.pagetables, i * 8))
            {
                violation("primary root entry %d not adopted", i);
                break;
            }
        if (ld64(root, 16) != ld64(m.pagetables, 16) || ld64(root, 16) == 0)
            violation("secondary root not mirrored");
        if (walk(PA_PAGETABLES + (r ? 0x40000 : 0), va, &pa, &pte) ||
            pa_object(pa) != (r ? AGXW_G17_SECONDARY_INITDATA : AGXW_G17_PRIMARY_INITDATA) ||
            (pte & (1u << 11)))
            violation("initdata root not reachable as a global leaf by role %d", r);
        {
            uint8_t *sh = fw_va(SHARED_VA);
            if (sh)
            {
                m.perf_seen[r][0] = ld32(sh, 0x5d68);
                m.perf_seen[r][1] = ld32(sh, 0x5d70);
                m.perf_seen[r][2] = ld32(sh, 0x5dcc);
                m.perf_seen[r][3] = ld32(sh, 0x5d74);
            }
        }
        f->doorbell = 1;
        f->ack_countdown = 3;
        return;
    }
    if (ep == 0x21)
    {
        if (msg == UINT64_C(0x0089000000000000))
        {
            snprintf(e, sizeof(e), "open%d", r);
            note(e);
            if (!m.fw[0].acked || !m.fw[1].acked)
                violation("power-transition-end before both ACKs");
            if (r == 1 && !m.fw[0].opened)
                violation("GFX1 opened before GFX");
            f->opened = 1;
            if (m.k.recovery && r == 0)
                report(0, 0, 4);
            if (m.k.corrupt_cursor && r == 0)
            {
                uint8_t *p = fw_va(PRIVATE_VA);
                if (p)
                    st32(p, 0xee40 + 0x40 + 0x20, 999);
            }
            if (!m.k.openings_stuck)
                set_counters(r, 1, 1, 1);
            return;
        }
        if (msg == UINT64_C(0x0084000000000011))
        {
            uint8_t *p = fw_va(PRIVATE_VA), *s = fw_va(SHARED_VA);
            note("idle");
            if (r != 0 || !p || !s || ld32(s, 0x1eac0) != 0x0a || ld32(p, 0x320) != 2)
                violation("idle policy record/producer");
            f->idle = 1;
            if (!m.k.idle_stuck)
                set_counters(0, 2, 2, 2);
            return;
        }
        if (ext.control && ext.control(r, msg))
            return;
        violation("unexpected control %llx", (unsigned long long)msg);
        return;
    }
    violation("unexpected endpoint %02x", ep);
}

/* ---- Platform callbacks --------------------------------------------------------------- */

/* Stopped-register list (items 48-50): legal only once both CPUs stopped. */
static unsigned long mmio_writes, stopped_reads, live_reads;
static int both_stopped(void)
{
    return !(m.cpu[0] & 0x30) && !(m.cpu[1] & 0x30) && !m.k.cpu_busy_after_stop;
}
static int stopped_offset(uint32_t off, int width)
{
    static const uint32_t list64[] = {0x21168, 0x21170, 0x21178, 0x21180, 0xc0b0, 0xc0c8, 0xc0d8,
                                      0xc128, 0xc160, 0xc168, 0xc170, 0xc0f0, 0xc0f8, 0xc020,
                                      0xc028, 0xc078, 0x103a8, 0x21008, 0x21020, 0x21028,
                                      0xd800, 0xd8c0};
    if (width == 32)
        return off == 0x10398;
    for (unsigned i = 0; i < sizeof(list64) / sizeof(list64[0]); i++)
        if (list64[i] == off)
            return 1;
    return 0;
}
static uint64_t stopped_value(uint32_t off, int width)
{
    /* Items 48, 62: after the stop these are stopped reads; before it, live
     * reads, which the job replay allows only in the failure path. */
    if (!both_stopped())
    {
        live_reads++;
        if (off == 0x103a8)
            return m.k.other_queue_selected ? 3u : 11u;
        if (off == 0x10398)
            return 1u;
        return ((uint64_t)off << 8) | (uint64_t)width;
    }
    if ((off == 0x21008 || off == 0x21020 || off == 0x21028) && m.k.other_queue_selected)
        violation("queue register %x read with another queue selected", off);
    stopped_reads++;
    if (off == 0x103a8)
        return m.k.other_queue_selected ? 3u : 11u;
    if (off == 0x10398)
        return 1u;
    return ((uint64_t)off << 8) | (uint64_t)width;
}

static unsigned long gpc_reads;
static uint32_t mmio_read32(void *c, uint32_t w, uint32_t off)
{
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX && stopped_offset(off, 32))
        return (uint32_t)stopped_value(off, 32);
    /* Items 59-61: the GPC perf-state words, only while powered and running. */
    if (w == AGXW_G17_WINDOW_SGX && (off == 0xe0141c || off == 0xe01480))
    {
        if (!powered() || ((m.cpu[0] & 0x30) == 0 && (m.cpu[1] & 0x30) == 0))
            violation("GPC perf-state read %x while off or stopped", off);
        gpc_reads++;
        if (!m.k.gpc_nonzero)
            return 0;
        return off == 0xe0141c ? 0x80000003u : 0x000000a5u;
    }
    if (w == AGXW_G17_WINDOW_SGX)
    {
        if (off != 0xe80000 && off != 0xe80110 && !powered())
            violation("SGX read %x before power", off);
        switch (off)
        {
        case 0xe80000:
            return m.pwr[0];
        case 0xe80110:
            return m.pwr[1];
        case 0xd04000:
            return m.k.bad_family ? 0x0a011000u : 0x0b011000u;
        case 0xd04010:
            return 0x00010205u; /* one die, two clusters of five cores */
        case 0xe01500:
            return m.k.bad_cores ? 0x1ffu : 0x3ffu;
        case 0xe01504:
        case 0xe01508:
            return 0;
        case 0xe90000:
            return m.boot_control;
        case 0xd06030:
            return m.gating;
        }
        violation("unexpected SGX read %x", off);
        return 0;
    }
    if (!powered())
        violation("ASC read before power");
    {
        int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
        if (off == 0x44)
            return m.cpu[r];
        if (off == 0x48) /* status: bits 1 and 5 once quiescent */
            return !(m.cpu[r] & 0x30) && !m.k.cpu_busy_after_stop ? 0x22u : 0x01u;
        if (off == 0x8110)
            return m.k.a2i_stuck || (ext.a2i_full && ext.a2i_full(r)) ? (1u << 16) : (1u << 17);
        if (off == 0x8114)
        {
            int n = m.i2a[r].count < QCAP ? m.i2a[r].count : QCAP;
            return (n == 0 ? (1u << 17) : 0) | (n == QCAP ? (1u << 16) : 0);
        }
    }
    violation("unexpected ASC read %x", off);
    return 0;
}

static void mmio_write32(void *c, uint32_t w, uint32_t off, uint32_t v)
{
    (void)c;
    mmio_writes++;
    if (w == AGXW_G17_WINDOW_SGX)
    {
        if (off == 0xe80000 || off == 0xe80110)
        {
            int i = off == 0xe80110;
            uint32_t actual = (m.pwr[i] >> 4) & 0xf;
            if ((v & 0xf) == 0xf && actual != 0xf && !m.k.power_stuck)
                m.pwr_countdown[i] = 3;
            m.pwr[i] = (v & ~0xf0u) | (actual << 4);
            return;
        }
        if (!powered())
            violation("SGX write %x before power", off);
        if (off == 0xe90000)
        {
            if (v != (m.boot_control | 1))
                violation("boot control write %x", v);
            m.boot_control = v;
            note("bootctl");
            return;
        }
        if (off == 0xd06030)
        {
            m.gating = v;
            note("gating");
            return;
        }
        violation("unexpected SGX write %x", off);
        return;
    }
    {
        int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
        char e[24];
        if (off != 0x44)
        {
            violation("unexpected ASC write %x", off);
            return;
        }
        if (!(m.cpu[r] & 0x10) && (v & 0x10))
        {
            snprintf(e, sizeof(e), "start%d", r);
            note(e);
            if (!powered() || m.boot_control != 0x30001)
                violation("CPU %d started before power/boot control", r);
            if (r == 0 && !m.fw[1].ap_on)
                violation("GFX started before GFX1 booted");
            if (ld64(m.ttbs, 0) == 0 || ld64(m.handoff, 0) != UINT64_C(0x4b1d000000000002))
                violation("CPU %d started before TTBAT/handoff", r);
            m.fw[r].started = 1;
            if (!(r == 1 && m.k.hello_silent))
                push(r, 0, UINT64_C(0x0010000000000000) |
                               (m.k.hello_bad ? 0x000c000du : 0x000c000bu));
        }
        if ((m.cpu[r] & 0x10) && !(v & 0x10))
        {
            m.fw[r].stopped_run = 1;
            m.stop_order[m.nstop++] = r;
        }
        if ((m.cpu[r] & 0x20) && !(v & 0x20))
            m.fw[r].stopped_bit5 = 1;
        m.cpu[r] = v;
    }
}

static uint64_t mmio_read64(void *c, uint32_t w, uint32_t off)
{
    int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
    struct queue *q = &m.i2a[r];
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX && stopped_offset(off, 64))
        return stopped_value(off, 64);
    if (w == AGXW_G17_WINDOW_SGX || q->count == 0 || (off != 0x8830 && off != 0x8838))
    {
        violation("bad 64-bit read %x", off);
        return 0;
    }
    if (off == 0x8830)
        return q->m[q->head];
    {
        uint64_t ep = q->ep[q->head];
        q->head = (q->head + 1) % 256;
        q->count--;
        return ep;
    }
}

static void mmio_write64(void *c, uint32_t w, uint32_t off, uint64_t v)
{
    int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
    (void)c;
    mmio_writes++;
    if (w == AGXW_G17_WINDOW_SGX || (off != 0x8800 && off != 0x8808))
    {
        violation("bad 64-bit write %x", off);
        return;
    }
    if (m.k.a2i_stuck || (ext.a2i_full && ext.a2i_full(r)))
        violation("write to a full FIFO");
    if (off == 0x8800)
    {
        m.send0[r] = v;
        return;
    }
    if (v > 0xff)
        violation("SEND1 high bits");
    fw_receive(r, (uint8_t)v, m.send0[r]);
}

static void sleep_us(void *c, uint32_t us)
{
    (void)c;
    if (ext.sleep)
        ext.sleep(us);
    tick();
}
static void stall_us(void *c, uint32_t us)
{
    (void)c;
    if (ext.stall)
        ext.stall(us);
    else if (ext.sleep)
        ext.sleep(us);
    tick();
}
static uint64_t counter(void *c)
{
    (void)c;
    return m.vtime * 24;
}
static void barrier(void *c)
{
    (void)c;
}
static void tlbi_all(void *c)
{
    (void)c;
    m.tlbi++;
    /* The first TLBI after both roles are on is the adoption; a firmware that
     * rewrites a private entry afterwards must be caught by the confirmation. */
    if (m.fw[0].ap_on && m.fw[1].ap_on && !m.adopt_done)
    {
        m.adopt_done = 1;
        if (m.k.root_change)
            st64(m.pagetables, 8, (PA_DATA_GFX + 0xc000) | 3);
    }
    if (ext.tlbi)
        ext.tlbi();
}
static int alloc_dma(void *c, uint32_t role, uint8_t ep, uint64_t size, uint64_t *pa)
{
    uint8_t *cpu;
    (void)c;
    (void)role;
    (void)ep;
    if (m.k.dma_fail)
        return -1;
    *pa = phys_alloc(size, -1, &cpu);
    return 0;
}

/* Kernel UAT callbacks. */
static int32_t uat_allocate(void *c, uint32_t level, struct agxw_kernel_uat_page *out)
{
    uint8_t *cpu;
    (void)c;
    (void)level;
    out->physical_address = phys_alloc(PAGE, -1, &cpu);
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = out->physical_address;
    return 0;
}
static void uat_free(void *c, const struct agxw_kernel_uat_page *p)
{
    (void)c;
    (void)p;
    m.table_frees++;
}
static int32_t uat_read(void *c, const struct agxw_kernel_uat_page *p, uint32_t o, uint64_t *v)
{
    (void)c;
    *v = ld64((uint8_t *)(uintptr_t)p->cpu_cookie, o);
    return 0;
}
static int32_t uat_write(void *c, const struct agxw_kernel_uat_page *p, uint32_t o, uint64_t v)
{
    (void)c;
    st64((uint8_t *)(uintptr_t)p->cpu_cookie, o, v);
    return 0;
}
static void uat_sync(void *c)
{
    tlbi_all(c);
}
static int32_t uat_resolve(void *c, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    uint8_t *cpu = pa_cpu(pa);
    (void)c;
    if (!cpu)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

/* Graph allocation callbacks. */
static int graph_allocate(void *c, uint32_t object, uint32_t pages, struct agxw_g17_buffer *b)
{
    uint8_t *cpu;
    uint64_t pa;
    (void)c;
    pa = phys_alloc((uint64_t)pages * PAGE, (int)object, &cpu);
    b->cpu = cpu;
    b->pages = calloc(pages, sizeof(uint64_t));
    page_arrays[npage_arrays++] = b->pages;
    for (uint32_t i = 0; i < pages; i++)
        b->pages[i] = pa + (uint64_t)i * PAGE;
    b->cookie = pa;
    b->page_count = pages;
    return 0;
}
static int graph_release(void *c, struct agxw_g17_buffer *b)
{
    (void)c;
    (void)b;
    m.graph_frees++;
    return 0;
}
static int graph_sync(void *c, const struct agxw_g17_buffer *b)
{
    (void)c;
    (void)b;
    return 0;
}

/* ---- Cases --------------------------------------------------------------------------- */

static struct agxw_g17_boot *boot;

static int run_case(const struct knobs *k, int *status_out, FILE *transcript)
{
    struct agxw_g17_boot_ops ops = {NULL,     mmio_read32, mmio_write32, mmio_read64,
                                    mmio_write64, sleep_us, stall_us,     counter,
                                    barrier,  tlbi_all,    alloc_dma};
    struct agxw_g17_boot_config cfg;
    struct agxw_kernel_uat_page lower;
    uint8_t *cpu;

    reset_memory();
    memset(&m, 0, sizeof(m));
    m.transcript = transcript;
    m.k = *k;
    m.pwr[0] = 0x000000ff;
    m.pwr[1] = k->gfx_off ? 0x00000000 : 0x000000ff;
    m.boot_control = k->bad_boot_control ? 0x20000 : 0x30000;
    m.gating = 0x6;
    m.pagetables = add_region(PA_PAGETABLES, 0x44000, 1);
    m.shared_l2 = add_region(PA_SHARED_L2, PAGE, 1);
    m.handoff = add_region(PA_HANDOFF, PAGE, 1);
    m.ttbs = add_region(PA_TTBS, PAGE, 1);
    add_region(PA_DATA_GFX, 0x134000, 0);
    add_region(PA_DATA_GFX1, 0x130000, 0);
    /* Entries above the kernel window may hold junk; adoption clears them. */
    for (int i = 3; i < 12; i++)
        st64(m.pagetables, (size_t)i * 8, UINT64_C(0x10000123456) & ~UINT64_C(0x3fff));
    if (k->lock_fw_stuck)
        m.handoff[0x11] = 1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.regions[AGXW_G17_REGION_HANDOFF] = (struct agxw_g17_memory_region){PA_HANDOFF, PAGE, m.handoff};
    cfg.regions[AGXW_G17_REGION_TTBS] = (struct agxw_g17_memory_region){PA_TTBS, PAGE, m.ttbs};
    cfg.regions[AGXW_G17_REGION_PAGETABLES] =
        (struct agxw_g17_memory_region){PA_PAGETABLES, 0x44000, m.pagetables};
    cfg.regions[AGXW_G17_REGION_SHARED_L2] =
        (struct agxw_g17_memory_region){PA_SHARED_L2, PAGE, m.shared_l2};
    cfg.regions[AGXW_G17_REGION_DATA_GFX] =
        (struct agxw_g17_memory_region){PA_DATA_GFX, k->data_size_bad ? 0x130000 : 0x134000, NULL};
    cfg.regions[AGXW_G17_REGION_DATA_GFX1] =
        (struct agxw_g17_memory_region){PA_DATA_GFX1, 0x130000, NULL};
    lower.physical_address = phys_alloc(PAGE, -1, &cpu);
    lower.cpu_cookie = (uint64_t)(uintptr_t)cpu;
    lower.platform_cookie = lower.physical_address;
    if (k->lower_dirty)
        st64(cpu, 64, 1);
    cfg.lower_root = lower;
    cfg.uat_ops = (struct agxw_kernel_uat_ops){&m,        uat_allocate, uat_free,   uat_read,
                                               uat_write, uat_sync,     uat_resolve};
    cfg.graph_ops = (struct agxw_g17_ops){&m, graph_allocate, graph_release, graph_sync};
    /* T1: 0x4 is neither power, submission nor recovery. */
    cfg.trace_flags = k->trace_flags_bad ? 0x4u : AGXW_G17_TRACE_ALLOWED;
    cfg.perf_policy = k->perf_policy_bad ? 2u : k->perf_no_boost ? AGXW_G17_PERF_NO_BOOST
                                                                 : AGXW_G17_PERF_NATIVE;
    ops.context = &m;
    memset(boot, 0, sizeof(*boot));
    *status_out = agxw_g17_boot_run(boot, &ops, &cfg);
    return *status_out;
}

#ifndef AGXW_G17_BOOT_MODEL_ONLY
static int order_index(const char *e)
{
    for (int i = 0; i < m.norder; i++)
        if (!strcmp(m.order[i], e))
            return i;
    return -1;
}

static void expect_failure(const char *name, const struct knobs *k, uint32_t stage, int status,
                           int started_mask)
{
    int s;
    run_case(k, &s, NULL);
    check(s == status && boot->trace.failed_stage == stage && boot->trace.status == status,
          "%s: fails closed at stage %u with %d (got stage %u, %d)", name, stage, status,
          boot->trace.failed_stage, s);
    check((int)boot->trace.cpu_started_mask == started_mask &&
              boot->trace.cpu_stop_requested_mask == boot->trace.cpu_started_mask,
          "%s: exactly the started CPUs (mask %d) were asked to stop", name, started_mask);
    if (started_mask == 3)
        check(m.nstop == 2 && m.stop_order[0] == 0 && m.stop_order[1] == 1 &&
                  !(m.cpu[0] & 0x30) && !(m.cpu[1] & 0x30),
              "%s: stop order GFX then GFX1, RUN and bit 5 clear", name);
    if (started_mask == 2)
        check(m.nstop == 1 && m.stop_order[0] == 1 && !(m.cpu[1] & 0x30) && m.cpu[0] == 0,
              "%s: only GFX1 stopped, GFX never started", name);
    check(!started_mask || boot->trace.retained == 1, "%s: retained after a CPU started", name);
    check(m.graph_frees == 0 && m.table_frees == 0, "%s: nothing freed", name);
    check(stage < AGXW_G17_STAGE_GRAPH_BUILD ||
              boot->graph.state == AGXW_G17_PUBLISHED || boot->graph.state == AGXW_G17_RETAINED,
          "%s: graph can no longer be released (state %u)", name, boot->graph.state);
    check(m.violations == 0, "%s: no protocol/order violation", name);
}

int main(int argc, char **argv)
{
    struct knobs ok = {0};
    char path[512];
    FILE *f;
    int s;

    if (argc != 2)
        return 2;
    boot = calloc(1, sizeof(*boot));

    /* Happy path with transcript and trace artifact. */
    snprintf(path, sizeof(path), "%s/transcript.txt", argv[1]);
    ok.noise = 1;
    {
        FILE *t = fopen(path, "w");
        if (!t)
            return 2;
        run_case(&ok, &s, t);
        fclose(t);
        m.transcript = NULL;
    }
    check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && boot->running,
          "happy path reaches RUNNING (status %d, stage %u, failed %u, detail %llx)", s,
          boot->trace.stage, boot->trace.failed_stage, (unsigned long long)boot->trace.detail);
    check(m.violations == 0, "happy path: no protocol/order violation");
    check(order_index("bootctl") < order_index("start1") &&
              order_index("start1") < order_index("start0") &&
              order_index("start0") < order_index("gating") &&
              order_index("gating") < order_index("doorbell1") &&
              order_index("doorbell1") < order_index("doorbell0") &&
              order_index("doorbell0") < order_index("open0") &&
              order_index("open0") < order_index("open1") &&
              order_index("open1") < order_index("idle"),
          "Linux order: boot control, GFX1, GFX, gating, doorbells GFX1/GFX, openings GFX/GFX1, idle");
    {
        uint32_t c[6];
        static const uint32_t want[6] = {2, 2, 2, 1, 1, 1};
        agxw_g17_counters(boot, c);
        check(!memcmp(c, want, sizeof(c)), "control counters [[2,2,2],[1,1,1]]");
        check(!memcmp(boot->trace.counters_after_openings, (uint32_t[6]){1, 1, 1, 1, 1, 1},
                      sizeof(c)),
              "openings retired to [[1;3];2]");
    }
    check(m.fw[0].crash_echoed && m.fw[1].crash_echoed &&
              boot->trace.role[0].crashlog_matches_view && boot->trace.role[1].crashlog_matches_view,
          "both crash-log requests echoed unchanged at the mapped views");
    check(m.fw[0].syslog_buf && m.fw[1].syslog_buf && boot->trace.role[0].dma_requests == 1,
          "syslog buffer answered with a physical address");
    check(boot->trace.role[0].oslog_logs == 1 && boot->trace.role[1].syslog_logs == 1,
          "oslog LOG not acked; syslog LOG echoed");
    check(boot->trace.role[0].unexpected >= 1 && boot->trace.role[0].version == 12,
          "unknown management message tolerated; RTKit v12");
    check(boot->trace.root_before_start[2] == 0 &&
              boot->trace.root_adopted[2] == (PA_SHARED_L2 | UINT64_C(0x00200000000004cb)) &&
              ld64(m.pagetables + 0x40000, 16) == boot->trace.root_adopted[2] &&
              boot->trace.secondary_mirrored == 0,
          "firmware-published kernel window adopted; secondary already identical (as on J813)");
    check(boot->trace.power_after[0] == (0xffu | (1u << 28)) &&
              boot->trace.power_after[1] == (0xffu | (1u << 28)),
          "active domains get AUTO_ENABLE (Linux pmgr probe)");
    check(boot->trace.total_cores == 10 && boot->trace.boot_control_after == 0x30001 &&
              boot->trace.gating_after == 0,
          "identity 10 cores, boot control 0x30001, gating enabled");
    check(boot->trace.trace_records == 2 && boot->trace.reports_drained == 0,
          "trace channel drained");
    check(m.graph_frees == 0 && m.table_frees == 0 && boot->graph.state == AGXW_G17_PUBLISHED,
          "running graph published (release prohibited), nothing freed");
    check(agxw_g17_boot_run(boot, &(struct agxw_g17_boot_ops){&m, mmio_read32, mmio_write32,
                                                                mmio_read64, mmio_write64,
                                                                sleep_us, sleep_us, counter,
                                                                barrier, tlbi_all, alloc_dma},
                            &(struct agxw_g17_boot_config){0}) == AGXW_G17_BOOT_ERR_STATE,
          "second start in the same boot is refused");
    snprintf(path, sizeof(path), "%s/trace.bin", argv[1]);
    f = fopen(path, "wb");
    fwrite(&boot->trace, sizeof(boot->trace), 1, f);
    fclose(f);

    {
        struct knobs k = {0};
        k.gfx_off = 1;
        run_case(&k, &s, NULL);
        check(s == 0 && (boot->trace.power_before[1] & 0xf0) == 0 &&
                  boot->trace.power_after[1] == (0xffu | (1u << 28)) && m.violations == 0,
              "gfx domain off: powered with the Linux sequence, then started");
    }
#define FAILCASE(field, name, stage, status, mask)                                         \
    do                                                                                      \
    {                                                                                       \
        struct knobs k = {0};                                                               \
        k.field = 1;                                                                        \
        expect_failure(name, &k, stage, status, mask);                                     \
    } while (0)
    FAILCASE(data_size_bad, "DATA size", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_REGION, 0);
    FAILCASE(lower_dirty, "dirty lower root", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_REGION, 0);
    FAILCASE(trace_flags_bad, "trace flags", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_ARGUMENT, 0);
    FAILCASE(perf_policy_bad, "performance policy 2", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_ARGUMENT, 0);
    {
        /* Items P1-P3: no-boost changes exactly the three controller words, before
         * either initdata doorbell; native leaves 74/90/74. */
        struct knobs k = {0};
        run_case(&k, &s, NULL);
        check(s == 0 && boot->perf_policy_applied == AGXW_G17_PERF_NATIVE &&
                  m.perf_seen[0][0] == 74 && m.perf_seen[0][1] == 90 && m.perf_seen[0][2] == 74 &&
                  m.perf_seen[1][0] == 74 && m.perf_seen[1][3] == 50,
              "native policy: both roles start with the generated 74/90/74");
        k.perf_no_boost = 1;
        run_case(&k, &s, NULL);
        check(s == 0 && boot->perf_policy_applied == AGXW_G17_PERF_NO_BOOST && m.violations == 0 &&
                  m.perf_seen[0][0] == 100 && m.perf_seen[0][1] == 100 && m.perf_seen[0][2] == 100 &&
                  m.perf_seen[1][0] == 100 && m.perf_seen[1][1] == 100 && m.perf_seen[1][2] == 100 &&
                  m.perf_seen[0][3] == 50 && m.perf_seen[1][3] == 50,
              "no-boost policy: 100/100/100 before both initdata doorbells, neighbours unchanged, RUNNING");
    }
    {
        struct knobs k = {0};
        k.gfx_off = k.power_stuck = 1;
        expect_failure("power never active", &k, AGXW_G17_STAGE_POWER, AGXW_G17_BOOT_ERR_POWER, 0);
    }
    FAILCASE(bad_family, "family", AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, 0);
    FAILCASE(bad_cores, "9 cores", AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, 0);
    FAILCASE(lock_fw_stuck, "handoff lock", AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT, 0);
    FAILCASE(bad_boot_control, "boot control", AGXW_G17_STAGE_PMGR_BOOT_CONTROL,
             AGXW_G17_BOOT_ERR_BOOT_CONTROL, 0);
    FAILCASE(hello_bad, "HELLO version", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_PROTOCOL, 2);
    FAILCASE(hello_silent, "silent GFX1", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, 2);
    FAILCASE(ap_bad, "AP power state", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_PROTOCOL, 2);
    FAILCASE(dma_fail, "DMA allocation", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_DMA, 2);
    FAILCASE(root_change, "root entry changed", AGXW_G17_STAGE_CONFIRM_ROOTS,
             AGXW_G17_BOOT_ERR_ROOTS, 3);
    FAILCASE(root2_absent, "no kernel window table", AGXW_G17_STAGE_CONFIRM_ROOTS,
             AGXW_G17_BOOT_ERR_ROOTS, 3);
    FAILCASE(ack_bad, "wrong initdata ACK", AGXW_G17_STAGE_INITDATA_GFX1,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(crash_initdata, "crash during initdata", AGXW_G17_STAGE_INITDATA_GFX1,
             AGXW_G17_BOOT_ERR_CRASHED, 3);
    FAILCASE(recovery, "recovery report", AGXW_G17_STAGE_OPENINGS, AGXW_G17_BOOT_ERR_REPORT, 3);
    FAILCASE(corrupt_cursor, "corrupt report cursor", AGXW_G17_STAGE_OPENINGS,
             AGXW_G17_BOOT_ERR_REPORT, 3);
    FAILCASE(openings_stuck, "openings never retire", AGXW_G17_STAGE_OPENINGS,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(idle_stuck, "idle policy never retires", AGXW_G17_STAGE_IDLE_POLICY,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(a2i_stuck, "outbound FIFO full", AGXW_G17_STAGE_RTKIT_GFX1,
             AGXW_G17_BOOT_ERR_TRANSPORT, 2);

    printf("RESULT %s %d\n", failures ? "FAIL" : "PASS", checks);
    return failures ? 1 : 0;
}
#endif /* AGXW_G17_BOOT_MODEL_ONLY */
