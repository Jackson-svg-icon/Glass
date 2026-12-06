/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_J813_SCANOUT_CORE_H
#define APPLE_DISPLAY_J813_SCANOUT_CORE_H
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayGpuInterface.h"
#define ASI_J813_EXTERNAL_SURFACES 8u
struct asi_j813_external_surface {
    uint64_t token, mapped;
    struct asi_j813_scanout fb;
    uint8_t ready, retired;
};
/* Serialized by the sole session owner's mutex. Tokens never dereference
 * caller pointers. No local memory lifetime or GPU fence is inferred here. */
struct asi_j813_external {
    struct asi_j813_session *session;
    struct asi_j813_scanout inherited;
    struct asi_j813_external_surface surfaces[ASI_J813_EXTERNAL_SURFACES];
    uint64_t next_token, current, target, previous, generation;
    uint32_t pending_id, last_id;
    uint32_t *published_id; /* only during synchronous Present */
    uint8_t active, closed, pending, event_ready;
    struct apple_display_present_completion event;
    uint64_t restore_generation, restore_physical;
    uint32_t restore_id;
    uint8_t closing, restore_issued, restore_complete;
    /* Owner-initiated brightness/power swaps serialized against external A408s
     * without disturbing external completion events or surface retirement. */
    uint32_t internal_id;
    uint8_t internal_op, internal_done;
    /* Async cursor-only swap serialized with primary flips. */
    uint32_t cursor_id;
    uint8_t cursor_pending;
};
void asi_j813_external_init(struct asi_j813_external *b);
int asi_j813_external_acquire(struct asi_j813_external *b,
    struct asi_j813_session *s, struct asi_j813_owner *o);
int asi_j813_external_map(struct asi_j813_external *b, const uint64_t *pages,
    uint32_t count, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t format, uint64_t *token, uint64_t *dva);
int asi_j813_external_present(struct asi_j813_external *b, uint64_t token,
    uint32_t nits, uint32_t *swap_id);
int asi_j813_external_set_surface_color(struct asi_j813_external *b,
    uint64_t token, uint8_t colorspace, uint8_t xfer_func,
    uint32_t edr_headroom_x1000);
int asi_j813_external_retired(struct asi_j813_external *b, uint64_t token,
    uint32_t *retired);
int asi_j813_external_unmap(struct asi_j813_external *b, uint64_t token);
int asi_j813_external_event(struct asi_j813_external *b,
    struct apple_display_present_completion *event);
/* Apply brightness or child monitor power (D3 blank / D0 restore) while the
 * external scanout lease is active. Settles any in-flight external swap first
 * (leaving its completion in b->event) and runs a synchronous internal swap on
 * the currently scanned surface without altering external retirement state. */
int asi_j813_external_set_brightness(struct asi_j813_external *b,
    struct asi_j813_owner *o, uint32_t nits);
int asi_j813_external_panel_power(struct asi_j813_external *b,
    struct asi_j813_owner *o, struct asi_j813_gate *g, int on);
/* Submit an async cursor-only swap re-presenting the currently active primary
 * surface with the session's updated cursor plane. Does not disturb external
 * completion events or primary retirement. */
int asi_j813_external_cursor_present(struct asi_j813_external *b,
    const struct asi_j813_owner *o, uint32_t *submit_ret_out);
/* Wait for any in-flight async cursor-only swap to complete (no-op if none). */
int asi_j813_external_settle_cursor(struct asi_j813_external *b);
/* Owner lock held; success proves exact POST replacement, allowing the GPU
 * caller to unmap retired tokens. stop_ready separately requires zero tokens.
 * Neither function releases retained inherited firmware/DART backing. */
int asi_j813_external_quiesce(struct asi_j813_external *b,
    struct asi_j813_session *s, struct asi_j813_owner *o);
int asi_j813_external_stop_ready(struct asi_j813_external *b,
    struct asi_j813_owner *o);
#endif
