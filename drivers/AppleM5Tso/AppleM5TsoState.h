/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Pure, portable refcount state machine and AppCompatFlags\Layers token matcher
 * for AppleM5Tso.sys. Free of WDK dependencies so host ASan/UBSan tests compile
 * and exercise the exact production logic.
 */

#include <stddef.h>
#include <stdint.h>

#ifndef APPLE_M5TSO_MAX_AUTO_PIDS
#define APPLE_M5TSO_MAX_AUTO_PIDS 64
#endif

typedef enum _M5TSO_TRANSITION {
    M5TSO_TRANSITION_NONE    = 0,
    M5TSO_TRANSITION_ENABLE  = 1,
    M5TSO_TRANSITION_DISABLE = 2
} M5TSO_TRANSITION;

typedef struct _M5TSO_STATE {
    uint32_t ManualPin;
    uint32_t HandleSessions;
    uint32_t AutoSessions;
    uint32_t EffectiveTso;
    uint32_t AutoWatchEnabled;
    uint32_t AutoWatcherRegistered;
    uint32_t TotalAcquires;
    uint32_t TotalReleases;
    uint32_t TotalTransitionsOn;
    uint32_t TotalTransitionsOff;
    uint32_t AutoTableOverflow;
    uint64_t AutoPids[APPLE_M5TSO_MAX_AUTO_PIDS];
} M5TSO_STATE;

static inline void
m5tso_state_init(M5TSO_STATE *s, uint32_t auto_watch_enabled)
{
    size_t i;
    s->ManualPin = 0;
    s->HandleSessions = 0;
    s->AutoSessions = 0;
    s->EffectiveTso = 0;
    s->AutoWatchEnabled = auto_watch_enabled ? 1u : 0u;
    s->AutoWatcherRegistered = 0;
    s->TotalAcquires = 0;
    s->TotalReleases = 0;
    s->TotalTransitionsOn = 0;
    s->TotalTransitionsOff = 0;
    s->AutoTableOverflow = 0;
    for (i = 0; i < APPLE_M5TSO_MAX_AUTO_PIDS; i++) {
        s->AutoPids[i] = 0;
    }
}

static inline M5TSO_TRANSITION
m5tso_state_recompute(M5TSO_STATE *s)
{
    uint32_t want = (s->ManualPin || s->HandleSessions > 0 || s->AutoSessions > 0) ? 1u : 0u;
    if (want == s->EffectiveTso) {
        return M5TSO_TRANSITION_NONE;
    }
    s->EffectiveTso = want;
    if (want) {
        s->TotalTransitionsOn++;
        return M5TSO_TRANSITION_ENABLE;
    }
    s->TotalTransitionsOff++;
    return M5TSO_TRANSITION_DISABLE;
}

/* Explicit handle-bound acquire. *handle_held tracks per-FILE_OBJECT ownership. */
static inline M5TSO_TRANSITION
m5tso_state_handle_acquire(M5TSO_STATE *s, uint32_t *handle_held)
{
    if (*handle_held) {
        return M5TSO_TRANSITION_NONE;
    }
    if (s->HandleSessions == UINT32_MAX) {
        return M5TSO_TRANSITION_NONE;
    }
    *handle_held = 1u;
    s->HandleSessions++;
    s->TotalAcquires++;
    return m5tso_state_recompute(s);
}

/* Explicit handle-bound release (also called from IRP_MJ_CLEANUP on crash/kill). */
static inline M5TSO_TRANSITION
m5tso_state_handle_release(M5TSO_STATE *s, uint32_t *handle_held)
{
    if (!*handle_held) {
        return M5TSO_TRANSITION_NONE;
    }
    *handle_held = 0u;
    if (s->HandleSessions > 0) {
        s->HandleSessions--;
    }
    s->TotalReleases++;
    return m5tso_state_recompute(s);
}

/* Manual pin override (tso-ctl on / off for all CPUs). */
static inline M5TSO_TRANSITION
m5tso_state_set_manual(M5TSO_STATE *s, uint32_t enable)
{
    s->ManualPin = enable ? 1u : 0u;
    return m5tso_state_recompute(s);
}

/* Track an automatically detected AppCompatFlags process (PID != 0). */
static inline M5TSO_TRANSITION
m5tso_state_auto_add(M5TSO_STATE *s, uint64_t pid)
{
    size_t i;
    size_t free_slot = APPLE_M5TSO_MAX_AUTO_PIDS;

    if (pid == 0) {
        return M5TSO_TRANSITION_NONE;
    }
    for (i = 0; i < APPLE_M5TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] == pid) {
            return M5TSO_TRANSITION_NONE; /* already tracked */
        }
        if (s->AutoPids[i] == 0 && free_slot == APPLE_M5TSO_MAX_AUTO_PIDS) {
            free_slot = i;
        }
    }
    if (free_slot == APPLE_M5TSO_MAX_AUTO_PIDS) {
        s->AutoTableOverflow++;
        return M5TSO_TRANSITION_NONE;
    }
    s->AutoPids[free_slot] = pid;
    s->AutoSessions++;
    s->TotalAcquires++;
    return m5tso_state_recompute(s);
}

/* Untrack an automatically detected process on exit. */
static inline M5TSO_TRANSITION
m5tso_state_auto_remove(M5TSO_STATE *s, uint64_t pid)
{
    size_t i;
    if (pid == 0 || s->AutoSessions == 0) {
        return M5TSO_TRANSITION_NONE;
    }
    for (i = 0; i < APPLE_M5TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] == pid) {
            s->AutoPids[i] = 0;
            s->AutoSessions--;
            s->TotalReleases++;
            return m5tso_state_recompute(s);
        }
    }
    return M5TSO_TRANSITION_NONE;
}

/* Clear all tracked auto PIDs (e.g. when auto-watch is disabled or on unload). */
static inline M5TSO_TRANSITION
m5tso_state_auto_clear_all(M5TSO_STATE *s)
{
    size_t i;
    for (i = 0; i < APPLE_M5TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] != 0) {
            s->AutoPids[i] = 0;
            if (s->AutoSessions > 0) {
                s->AutoSessions--;
            }
            s->TotalReleases++;
        }
    }
    s->AutoSessions = 0;
    return m5tso_state_recompute(s);
}

static inline uint16_t
m5tso_ascii_upper16(uint16_t ch)
{
    if (ch >= (uint16_t)'a' && ch <= (uint16_t)'z') {
        return (uint16_t)(ch - (uint16_t)('a' - 'A'));
    }
    return ch;
}

static inline int
m5tso_is_layer_delim(uint16_t ch)
{
    return ch == 0 || ch == (uint16_t)' ' || ch == (uint16_t)'\t' ||
           ch == (uint16_t)'\r' || ch == (uint16_t)'\n' ||
           ch == (uint16_t)'~' || ch == (uint16_t)'^' ||
           ch == (uint16_t)'!' || ch == (uint16_t)'$' ||
           ch == (uint16_t)'#';
}

/*
 * Check whether a Windows AppCompatFlags\Layers UTF-16LE REG_SZ string
 * (e.g. "~ ARM64SINGLECORESPECIFIC HIGHDPIAWARE") contains the exact standalone
 * ASCII token (case-insensitive). Bounded by char_count (no NUL required).
 */
static inline int
m5tso_layers_has_token_u16(const uint16_t *layers, size_t char_count,
                           const char *token_ascii)
{
    size_t tok_len = 0;
    size_t i = 0;

    if (!layers || !token_ascii) {
        return 0;
    }
    while (token_ascii[tok_len] != '\0') {
        tok_len++;
    }
    if (tok_len == 0 || char_count < tok_len) {
        return 0;
    }

    while (i < char_count && layers[i] != 0) {
        while (i < char_count && layers[i] != 0 && m5tso_is_layer_delim(layers[i])) {
            i++;
        }
        if (i >= char_count || layers[i] == 0) {
            break;
        }
        size_t start = i;
        while (i < char_count && layers[i] != 0 && !m5tso_is_layer_delim(layers[i])) {
            i++;
        }
        size_t len = i - start;
        if (len == tok_len) {
            size_t k;
            int match = 1;
            for (k = 0; k < tok_len; k++) {
                uint16_t a = m5tso_ascii_upper16(layers[start + k]);
                uint16_t b = m5tso_ascii_upper16((uint16_t)(unsigned char)token_ascii[k]);
                if (a != b) {
                    match = 0;
                    break;
                }
            }
            if (match) {
                return 1;
            }
        }
    }
    return 0;
}
