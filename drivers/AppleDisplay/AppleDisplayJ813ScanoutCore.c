/* SPDX-License-Identifier: MIT */
#ifdef _KERNEL_MODE
#include <ntddk.h>
#endif
#include "AppleDisplayJ813ScanoutCore.h"
#include <string.h>
#define PAGE ASI_J813_SESSION_PAGE_SIZE
#define WINDOW ((uint64_t)NTASI_DART_HANDOFF_TABLE_ENTRIES * PAGE)

static struct asi_j813_external_surface *find(struct asi_j813_external *b,
                                              uint64_t token)
{
    uint32_t i;
    if (token != 0)
        for (i = 0; i < ASI_J813_EXTERNAL_SURFACES; i++)
            if (b->surfaces[i].token == token)
                return &b->surfaces[i];
    return NULL;
}
static int healthy(const struct asi_j813_external *b)
{
    const struct asi_j813_session *s = b->session;
    return s != NULL && s->started && !s->crashed && !s->dart_stopped &&
           !s->dcpep.channel_dirty && !s->dart[ASI_J813_STREAM_SCANOUT].faulted;
}
static void release_if_empty(struct asi_j813_external *b)
{
    uint32_t i;
    if (b->current != 0 || b->pending || b->event_ready || b->closed ||
        (b->closing && !b->restore_issued))
        return;
    for (i = 0; i < ASI_J813_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token != 0)
            return;
    b->session->scanout_prepare = NULL;
    b->session->scanout_event = NULL;
    b->session->scanout_opaque = NULL;
    b->active = 0;
}
static void event(struct asi_j813_external *b, uint32_t status)
{
    if (b->event_ready) {
        b->closed = 1;
        return;
    }
    memset(&b->event, 0, sizeof(b->event));
    b->event.swap_id = b->pending_id;
    b->event.status = status;
    b->event.reason = status == APPLE_DISPLAY_PRESENT_ABANDONED
                          ? APPLE_DISPLAY_ABANDON_REJECTED : 0u;
    b->event.completion_generation = b->generation;
    /* Zero: D590 arrival is not a measured physical flip instant. */
    b->event_ready = 1;
    b->last_id = b->pending_id;
    b->pending = 0;
}
static int prepare(void *opaque, uint32_t id)
{
    struct asi_j813_external *b = opaque;
    if (!b->pending || b->pending_id != 0 || id == 0 || id <= b->last_id ||
        b->published_id == NULL) {
        b->closed = 1;
        return -1;
    }
    b->pending_id = id;
    *b->published_id = id;
    return 0;
}
static void completion(void *opaque, uint32_t id, int completed)
{
    struct asi_j813_external *b = opaque;
    struct asi_j813_external_surface *old;
    if (id == b->last_id) /* duplicate terminal notification */
        return;
    if (!b->pending || b->pending_id == 0 || id != b->pending_id ||
        !completed) {
        /* H17G D593 has no proven terminal ownership contract. */
        b->closed = 1;
        return;
    }
    old = find(b, b->previous);
    if (old != NULL && b->previous != b->target) {
        old->retired = 1;
        /* Only external allocations get this exact-retirement exemption.
         * The inherited DOD slots remain permanently protected. */
        b->session->live_slots &= ~(UINT32_C(1) <<
            ((old->fb.iova - ASI_J813_ARENA_BASE) / WINDOW));
    }
    b->current = b->target;
    b->generation++;
    event(b, APPLE_DISPLAY_PRESENT_COMPLETED);
}
void asi_j813_external_init(struct asi_j813_external *b)
{
    memset(b, 0, sizeof(*b));
    b->next_token = 1;
}
int asi_j813_external_acquire(struct asi_j813_external *b,
    struct asi_j813_session *s, struct asi_j813_owner *o)
{
    int status;
    if (b == NULL || s == NULL || o == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    if (b->closing)
        return ASI_J813_SESSION_ERR_STATE;
    if (b->active)
        return healthy(b) && !b->closed ? 0 : ASI_J813_SESSION_ERR_STATE;
    if (b->closed || !s->started || s->crashed || s->dart_stopped ||
        s->dcpep.channel_dirty || s->scanout_opaque != NULL ||
        !o->panel_on || !o->surface_attached || !o->attach.completed ||
        o->flip.drawing || o->flip.degraded || o->first_failure_kind != 0)
        return ASI_J813_SESSION_ERR_STATE;
    status = asi_j813_owner_flip_settle(o, s);
    if (status != 0 || o->flip.in_flight)
        return ASI_J813_SESSION_ERR_BUSY;
    b->session = s;
    b->inherited = o->surface;
    b->last_id = s->client.last_swap_id;
    b->active = 1;
    s->scanout_opaque = b;
    s->scanout_prepare = prepare;
    s->scanout_event = completion;
    return 0;
}
int asi_j813_external_map(struct asi_j813_external *b, const uint64_t *pages,
    uint32_t count, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t format, uint64_t *token, uint64_t *dva)
{
    struct asi_j813_external_surface *f = NULL;
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_j813_stream_context *sc;
    uint64_t bytes, base = 0, pte;
    uint32_t i, done = 0;
    int status = NTASI_DART_HANDOFF_ERR_CAPACITY;
    if (b == NULL || token == NULL || dva == NULL || pages == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    *token = *dva = 0;
    bytes = (uint64_t)stride * height;
    if (!b->active || b->closed || b->closing || !healthy(b))
        return ASI_J813_SESSION_ERR_STATE;
    if (format != APPLE_DISPLAY_FMT_BGRA8888 ||
        width != b->inherited.width || height != b->inherited.height ||
        stride != b->inherited.stride || width == 0 || height == 0 ||
        bytes == 0 || count == 0 || count > NTASI_DART_HANDOFF_TABLE_ENTRIES ||
        (bytes + PAGE - 1u) / PAGE != count || b->next_token == UINT64_MAX)
        { release_if_empty(b); return ASI_J813_SESSION_ERR_ARGUMENT; }
    for (i = 0; i < count; i++)
        if (pages[i] == 0 || ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                pages[i], 0, &pte) != NTASI_DART_OK)
            { release_if_empty(b); return ASI_J813_SESSION_ERR_ARGUMENT; }
    for (i = 0; i < ASI_J813_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token == 0) { f = &b->surfaces[i]; break; }
    if (f == NULL)
        return ASI_J813_SESSION_ERR_BUSY;
    dart = &b->session->dart[ASI_J813_STREAM_SCANOUT];
    sc = &b->session->streams[ASI_J813_STREAM_SCANOUT];
    for (i = 0; i < dart->window_count; i++) {
        base = dart->iova_base + (uint64_t)i * WINDOW;
        if ((b->session->live_slots & (UINT32_C(1) << i)) == 0 &&
            ntasi_dart_handoff_range_available(dart, base,
                NTASI_DART_HANDOFF_TABLE_ENTRIES) == 0) {
            status = 0;
            break;
        }
    }
    if (status != 0) {
        release_if_empty(b);
        return ASI_J813_SESSION_ERR_BUSY;
    }
    memset(f, 0, sizeof(*f));
    f->token = b->next_token++;
    f->fb = b->inherited;
    f->fb.iova = base;
    f->fb.length = (uint64_t)count * PAGE;
    f->fb.format = ASI_J813_SCANOUT_BGRA8;
    f->retired = 1; /* never submitted */
    while (done < count) {
        uint32_t n = count - done > 64u ? 64u : count - done;
        sc->range_first = base + (uint64_t)done * PAGE;
        sc->range_last = sc->range_first + (uint64_t)n * PAGE - 1u;
        sc->range_pending = 1;
        status = ntasi_dart_handoff_map_pages_at(dart, sc->range_first,
                                                pages + done, n);
        sc->range_pending = 0;
        if (status == 0 || status == NTASI_DART_HANDOFF_ERR_INVALIDATE ||
            dart->faulted) {
            done += n;
            f->mapped = (uint64_t)done * PAGE;
        }
        if (status != 0)
            break;
    }
    if (status != 0 && f->mapped == 0) {
        memset(f, 0, sizeof(*f));
        release_if_empty(b);
        return ASI_J813_SESSION_ERR_SCANOUT;
    }
    /* Failure with ownership is deliberately not rolled back invisibly. */
    f->ready = status == 0;
    *token = f->token;
    *dva = base;
    return status == 0 ? 0 : ASI_J813_SESSION_ERR_BUSY;
}
int asi_j813_external_present(struct asi_j813_external *b, uint64_t token,
    uint32_t nits, uint32_t *swap_id)
{
    struct asi_j813_external_surface *f;
    struct asi_j813_swap_result r;
    int status;
    if (b == NULL || swap_id == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    *swap_id = 0;
    if (!b->active || b->closed || !healthy(b))
        return ASI_J813_SESSION_ERR_STATE;
    if (b->closing && token != 0)
        return ASI_J813_SESSION_ERR_BUSY;
    if (b->pending || b->event_ready)
        return ASI_J813_SESSION_ERR_BUSY;
    f = find(b, token);
    if (token != 0 && (f == NULL || !f->ready))
        return ASI_J813_SESSION_ERR_ARGUMENT;
    b->pending = 1;
    b->pending_id = 0;
    b->previous = b->current;
    b->target = token;
    b->published_id = swap_id;
    if (f != NULL) f->retired = 0;
    status = asi_j813_session_present_scanout(b->session,
        f != NULL ? &f->fb : &b->inherited, nits, &r);
    b->published_id = NULL;
    if (!b->pending) /* exact reentrant D590 wins */
        return 0;
    if (b->pending_id == 0) {
        b->pending = 0; /* no A408 was issued */
        if (f != NULL && token != b->current) {
            f->retired = 1;
            b->session->live_slots &= ~(UINT32_C(1) <<
                ((f->fb.iova - ASI_J813_ARENA_BASE) / WINDOW));
        }
        if (!healthy(b)) b->closed = 1;
        return status;
    }
    if (status != 0) {
        if (r.submit_ret != 0) { /* syntactically valid rejection */
            if (f != NULL && token != b->current) {
                f->retired = 1;
                b->session->live_slots &= ~(UINT32_C(1) <<
                    ((f->fb.iova - ASI_J813_ARENA_BASE) / WINDOW));
            }
            event(b, APPLE_DISPLAY_PRESENT_ABANDONED);
        } else {
            b->closed = 1; /* exact late D590 can still retire old */
        }
    }
    return status;
}
int asi_j813_external_retired(struct asi_j813_external *b, uint64_t token,
    uint32_t *retired)
{
    struct asi_j813_external_surface *f;
    if (b == NULL || retired == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    *retired = 0;
    f = find(b, token);
    if (f == NULL) return ASI_J813_SESSION_ERR_ARGUMENT;
    *retired = f->retired && token != b->current &&
        (!b->pending || (token != b->previous && token != b->target));
    return 0;
}
int asi_j813_external_unmap(struct asi_j813_external *b, uint64_t token)
{
    struct asi_j813_external_surface *f;
    struct asi_j813_stream_context *sc;
    uint32_t retired;
    int status;
    if (asi_j813_external_retired(b, token, &retired) != 0)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    if (!retired || !healthy(b)) return ASI_J813_SESSION_ERR_BUSY;
    f = find(b, token);
    sc = &b->session->streams[ASI_J813_STREAM_SCANOUT];
    sc->range_first = f->fb.iova;
    sc->range_last = f->fb.iova + f->mapped - 1u;
    sc->range_pending = 1;
    status = ntasi_dart_handoff_unmap(
        &b->session->dart[ASI_J813_STREAM_SCANOUT], f->fb.iova, f->mapped);
    sc->range_pending = 0;
    if (status != 0) return ASI_J813_SESSION_ERR_BUSY;
    memset(f, 0, sizeof(*f));
    release_if_empty(b);
    return 0;
}
int asi_j813_external_event(struct asi_j813_external *b,
    struct apple_display_present_completion *out)
{
    if (!b->event_ready) return 0;
    *out = b->event;
    b->event_ready = 0;
    release_if_empty(b);
    return 1;
}

int asi_j813_external_quiesce(struct asi_j813_external *b,
    struct asi_j813_session *s, struct asi_j813_owner *o)
{
    int status;
    if (b == NULL || s == NULL || o == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    if (!b->closing) {
        /* This also settles the final DOD flip before its state is frozen. */
        status = asi_j813_external_acquire(b, s, o);
        if (status != 0) return ASI_J813_SESSION_ERR_BUSY;
        b->closing = 1;
        /* o->surface may be the DOD back buffer. NULL restore for shutdown
         * must instead name the permanently mapped POST buffer0. */
        b->inherited = o->flip.enabled ? o->flip.buffer[0] : o->surface;
        b->restore_physical = o->flip.enabled ? o->flip.physical[0]
                                              : o->surface_physical;
    }
    if (b->closed || !healthy(b) || !o->panel_on)
        return ASI_J813_SESSION_ERR_BUSY;
    if (b->restore_complete) return 0;
    if (b->pending || b->event_ready)
        return ASI_J813_SESSION_ERR_BUSY;
    if (!b->restore_issued) {
        b->restore_generation = b->generation;
        b->restore_issued = 1;
        /* Publish once before A408. Failure never authorizes a blind retry;
         * only the same exact completion may resolve this transaction. */
        status = asi_j813_external_present(b, 0, o->saved_nits, &b->restore_id);
        if (status != 0) return ASI_J813_SESSION_ERR_BUSY;
    }
    if (b->pending || b->event_ready || b->restore_id == 0 ||
        b->last_id != b->restore_id || b->current != 0 ||
        b->generation != b->restore_generation + 1u)
        return ASI_J813_SESSION_ERR_BUSY;
    b->restore_complete = 1;
    return 0;
}

int asi_j813_external_stop_ready(struct asi_j813_external *b,
    struct asi_j813_owner *o)
{
    uint32_t i;
    if (b == NULL || o == NULL)
        return ASI_J813_SESSION_ERR_ARGUMENT;
    if (!b->closing || !b->restore_complete || b->closed || !healthy(b) ||
        b->current != 0 || b->pending || b->event_ready)
        return ASI_J813_SESSION_ERR_BUSY;
    for (i = 0; i < ASI_J813_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token != 0)
            return ASI_J813_SESSION_ERR_BUSY;
    if (b->active || b->session->scanout_opaque != NULL)
        return ASI_J813_SESSION_ERR_BUSY;
    /* Exact POST completion already occurred; no second legacy flip_disable
     * RPC (whose old best-effort wait is not a retirement proof) is needed. */
    o->flip.front = 0;
    o->flip.enabled = 0;
    o->surface = b->inherited;
    o->surface_physical = b->restore_physical;
    return 0;
}
