/* SPDX-License-Identifier: MIT */
/*
 * See agx_start_guard.h. Nothing here reads hardware, the registry, or the
 * clock; every decision is a pure function of the persisted record and the
 * two registry DWORDs the Windows binding hands in.
 */

#include "agx_start_guard.h"

#include <string.h>

void ntasi_agx_start_guard_seed(struct ntasi_agx_start_guard_record *record)
{
    if (record == NULL)
        return;
    memset(record, 0, sizeof(*record));
    record->signature = NTASI_AGX_START_GUARD_SIGNATURE;
    record->version = NTASI_AGX_START_GUARD_VERSION;
    record->size = (uint32_t)sizeof(*record);
}

bool ntasi_agx_start_guard_adopt(struct ntasi_agx_start_guard_record *record,
                                 const void *blob, size_t blob_size)
{
    struct ntasi_agx_start_guard_record candidate;

    if (record == NULL)
        return false;
    ntasi_agx_start_guard_seed(record);
    if (blob == NULL || blob_size != sizeof(candidate))
        return false;

    memcpy(&candidate, blob, sizeof(candidate));
    if (candidate.signature != NTASI_AGX_START_GUARD_SIGNATURE ||
        candidate.version != NTASI_AGX_START_GUARD_VERSION ||
        candidate.size != (uint32_t)sizeof(candidate))
        return false;

    *record = candidate;
    return true;
}

enum ntasi_agx_start_guard_verdict ntasi_agx_start_guard_evaluate(
    const struct ntasi_agx_start_guard_record *record, bool force_start)
{
    if (record == NULL)
        return NTASI_AGX_START_GUARD_ALLOW;
    if (force_start)
        return NTASI_AGX_START_GUARD_ALLOW;
    /*
     * CRASH ONCE, THEN REFUSE. One unclean attempt is enough: the sequence
     * this guard protects has already been observed to take the whole machine
     * down, and a second identical attempt buys no information that the
     * telemetry record from the first one does not already carry.
     */
    if ((record->flags & NTASI_AGX_START_GUARD_FLAG_ARMED) != 0)
        return NTASI_AGX_START_GUARD_REFUSE;
    return NTASI_AGX_START_GUARD_ALLOW;
}

void ntasi_agx_start_guard_arm(struct ntasi_agx_start_guard_record *record,
                               uint32_t stage, int32_t status)
{
    if (record == NULL)
        return;
    record->flags |= NTASI_AGX_START_GUARD_FLAG_ARMED;
    record->flags &= ~(NTASI_AGX_START_GUARD_FLAG_CLEAN |
                       NTASI_AGX_START_GUARD_FLAG_FORCED);
    record->armed_stage = stage;
    record->armed_status = status;
    if (record->attempt_count != UINT32_MAX)
        record->attempt_count++;
    if (record->unclean_count != UINT32_MAX)
        record->unclean_count++;
}

void ntasi_agx_start_guard_disarm(struct ntasi_agx_start_guard_record *record)
{
    if (record == NULL)
        return;
    record->flags &= ~(NTASI_AGX_START_GUARD_FLAG_ARMED |
                       NTASI_AGX_START_GUARD_FLAG_REFUSED);
    record->flags |= NTASI_AGX_START_GUARD_FLAG_CLEAN;
    record->unclean_count = 0;
}

void ntasi_agx_start_guard_note_refusal(
    struct ntasi_agx_start_guard_record *record)
{
    if (record == NULL)
        return;
    /*
     * ARMED stays set. A refusal is not a recovery: only an operator override
     * or a start that actually survived may clear it, otherwise the very next
     * boot would run the killing sequence again.
     */
    record->flags |= NTASI_AGX_START_GUARD_FLAG_REFUSED;
    if (record->refuse_count != UINT32_MAX)
        record->refuse_count++;
}

void ntasi_agx_start_guard_force_clear(
    struct ntasi_agx_start_guard_record *record)
{
    uint32_t attempts;
    uint32_t refusals;

    if (record == NULL)
        return;
    attempts = record->attempt_count;
    refusals = record->refuse_count;
    ntasi_agx_start_guard_seed(record);
    /* History is evidence and survives the override; only the decision bits
     * are cleared. */
    record->attempt_count = attempts;
    record->refuse_count = refusals;
    record->flags = NTASI_AGX_START_GUARD_FLAG_FORCED;
}

void ntasi_agx_start_stage_gate_init(struct ntasi_agx_start_stage_gate *gate,
                                     bool present, uint32_t raw_value)
{
    if (gate == NULL)
        return;
    gate->present = present;
    gate->max_stage = present ? raw_value : 0u;
}

bool ntasi_agx_start_stage_gate_allows(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage)
{
    if (gate == NULL || !gate->present)
        return true;
    return stage <= gate->max_stage;
}

bool ntasi_agx_start_stage_gate_stops_at(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage)
{
    return !ntasi_agx_start_stage_gate_allows(gate, stage);
}
