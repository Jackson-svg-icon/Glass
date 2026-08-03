/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_START_GUARD_H
#define NTASI_AGX_START_GUARD_H

/*
 * Two bring-up safety seams for AppleAgxGpu, both pure and host-tested.
 *
 *   1. A CRASH-ONCE-THEN-REFUSE guard.  The driver arms a persisted marker
 *      before it touches anything dangerous and disarms it only after the
 *      start has demonstrably survived.  A machine that dies in between comes
 *      back with the marker still armed, and the next start REFUSES instead
 *      of repeating the sequence that killed it.  Without this, one bad
 *      experiment on this hardware is a boot loop, and recovering a boot loop
 *      means physically moving the SSD.
 *
 *   2. A STAGE GATE.  A registry DWORD names the last bring-up stage the
 *      driver may run; everything after it is skipped cleanly and the stop is
 *      published in the start telemetry.  Bisecting "which stage breaks the
 *      machine" then costs a devnode restart instead of a boot.
 *
 * NEITHER TOUCHES HARDWARE, WDK, OR THE REGISTRY.  The Windows binding lives
 * in src/driver/startguard.c; this file owns only the decisions and the
 * persisted record's frozen byte layout.
 *
 * The record is read OFFLINE, by a human with a `reg query` hex dump, on a
 * machine with no kernel debugger -- exactly like the start-telemetry record
 * next to it.  Offsets are therefore frozen and asserted.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* "AXGG": Apple aGX Gpu Guard. */
#define NTASI_AGX_START_GUARD_SIGNATURE UINT32_C(0x47475841)
#define NTASI_AGX_START_GUARD_VERSION 1u

/*
 * A start attempt armed this record and never disarmed it.  On entry that
 * means the previous attempt did not survive: the machine bugchecked, lost
 * power, or was reset before the settle point.
 */
#define NTASI_AGX_START_GUARD_FLAG_ARMED   UINT32_C(0x00000001)
/* The most recent evaluate() refused a start. Sticky until a clean start. */
#define NTASI_AGX_START_GUARD_FLAG_REFUSED UINT32_C(0x00000002)
/* An operator override (ForceStart) cleared an armed record. */
#define NTASI_AGX_START_GUARD_FLAG_FORCED  UINT32_C(0x00000004)
/* At least one start has completed cleanly since the last force/refusal. */
#define NTASI_AGX_START_GUARD_FLAG_CLEAN   UINT32_C(0x00000008)

/*
 * Persisted REG_BINARY record. Fields are widest-first and the tail is padded
 * explicitly, so no compiler-inserted padding exists anywhere and an offline
 * decoder never has to guess.
 */
struct ntasi_agx_start_guard_record {
    uint32_t signature;     /*  0 */
    uint32_t version;       /*  4 */
    uint32_t size;          /*  8 -- bytes actually present */
    uint32_t flags;         /* 12 -- NTASI_AGX_START_GUARD_FLAG_* */
    uint32_t attempt_count; /* 16 -- total arms, ever */
    uint32_t unclean_count; /* 20 -- arms with no matching disarm, in a row */
    uint32_t refuse_count;  /* 24 -- starts this guard has refused, ever */
    uint32_t armed_stage;   /* 28 -- stage recorded by the last arm */
    int32_t  armed_status;  /* 32 -- NTSTATUS recorded by the last arm */
    uint32_t reserved0;     /* 36 */
};

enum ntasi_agx_start_guard_verdict {
    /* The start may proceed. */
    NTASI_AGX_START_GUARD_ALLOW = 0,
    /*
     * The previous start armed the guard and never disarmed it. Refuse, so a
     * machine-killing sequence is executed at most once per operator
     * decision rather than every boot.
     */
    NTASI_AGX_START_GUARD_REFUSE = 1,
};

/* Fresh record: never armed, never refused, nothing survived yet. */
void ntasi_agx_start_guard_seed(struct ntasi_agx_start_guard_record *record);

/*
 * Adopt a persisted blob.
 *
 * Returns true when `blob` was a record this build understands and `record`
 * now holds it. Returns false -- with `record` SEEDED, never left
 * indeterminate -- when the blob is absent, too short, too long, wrongly
 * signed, or from a future version. A record that cannot be understood must
 * never be read as "armed"; that would brick the devnode permanently after an
 * unrelated format change.
 */
bool ntasi_agx_start_guard_adopt(struct ntasi_agx_start_guard_record *record,
                                 const void *blob, size_t blob_size);

/*
 * The start decision. `force_start` is the operator override; it is applied
 * by the caller through ntasi_agx_start_guard_force_clear() before the
 * evaluation, and is accepted here only so the "forced" case is expressible
 * in one call and one test.
 */
enum ntasi_agx_start_guard_verdict ntasi_agx_start_guard_evaluate(
    const struct ntasi_agx_start_guard_record *record, bool force_start);

/* Arm before the first irreversible step of a start attempt. */
void ntasi_agx_start_guard_arm(struct ntasi_agx_start_guard_record *record,
                               uint32_t stage, int32_t status);

/* Disarm once the start has demonstrably survived. */
void ntasi_agx_start_guard_disarm(struct ntasi_agx_start_guard_record *record);

/* Record that evaluate() refused a start. Keeps ARMED set on purpose. */
void ntasi_agx_start_guard_note_refusal(
    struct ntasi_agx_start_guard_record *record);

/* Operator override: forget the armed marker and allow exactly one retry. */
void ntasi_agx_start_guard_force_clear(
    struct ntasi_agx_start_guard_record *record);

/* ------------------------------------------------------------------ */

/*
 * Stage gate.
 *
 * `max_stage` is INCLUSIVE and is compared against enum apple_agx_gpu_stage
 * values (AppleAgxGpuTelemetry.h), which are frozen and append-only, so a
 * registry value written today keeps meaning the same thing forever.
 *
 * A gate of 0 is legal and means "run nothing that touches the device": the
 * driver refuses the start before mapping or powering anything. That is the
 * cheapest possible bisection point and the safest recovery setting.
 */
struct ntasi_agx_start_stage_gate {
    uint32_t max_stage;
    bool present;
};

void ntasi_agx_start_stage_gate_init(struct ntasi_agx_start_stage_gate *gate,
                                     bool present, uint32_t raw_value);

/* True when `stage` is inside the gate, i.e. the driver may run it. */
bool ntasi_agx_start_stage_gate_allows(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage);

/*
 * True when the gate, not a hardware fact, is what stops the start at
 * `stage`. Distinguishing the two in telemetry is the entire point of the
 * knob: a gated stop must never be mistaken for a failure.
 */
bool ntasi_agx_start_stage_gate_stops_at(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage);

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ntasi_agx_start_guard_record) == 40u,
               "AXGG ABI size changed without a version bump");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        signature) == 0u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        version) == 4u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        size) == 8u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        flags) == 12u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        attempt_count) == 16u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        unclean_count) == 20u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        refuse_count) == 24u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        armed_stage) == 28u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        armed_status) == 32u, "AXGG offset drift");
_Static_assert(offsetof(struct ntasi_agx_start_guard_record,
                        reserved0) == 36u, "AXGG offset drift");
#endif

#endif
