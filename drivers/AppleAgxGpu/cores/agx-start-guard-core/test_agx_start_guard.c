/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the crash-once-then-refuse guard and the bring-up stage
 * gate.
 *
 * Both mechanisms exist to stop a bad experiment from costing a boot (or an
 * SSD move), so the properties tested here are the ones that make that true:
 *
 *   - a record that was armed and never disarmed REFUSES the next start;
 *   - a refusal does NOT clear the marker (otherwise the boot after the
 *     refusal would run the killing sequence again);
 *   - only a survived start or an explicit operator override clears it;
 *   - a corrupt/absent/foreign-version blob reads as "not armed", never as
 *     "armed", so an unrelated format change cannot brick the devnode;
 *   - the persisted byte layout is frozen, because it is decoded by hand
 *     from a `reg query` hex dump.
 */

#include "agx_start_guard.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static uint32_t load32(const unsigned char *bytes, size_t offset)
{
    return (uint32_t)bytes[offset] | ((uint32_t)bytes[offset + 1] << 8) |
           ((uint32_t)bytes[offset + 2] << 16) |
           ((uint32_t)bytes[offset + 3] << 24);
}

static void test_seed_is_allowed(void)
{
    struct ntasi_agx_start_guard_record record;

    ntasi_agx_start_guard_seed(&record);
    CHECK(record.signature == NTASI_AGX_START_GUARD_SIGNATURE);
    CHECK(record.version == NTASI_AGX_START_GUARD_VERSION);
    CHECK(record.size == sizeof(record));
    CHECK(record.flags == 0u);
    CHECK(record.attempt_count == 0u);
    CHECK(record.unclean_count == 0u);
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);
}

static void test_armed_then_survived_allows_again(void)
{
    struct ntasi_agx_start_guard_record record;

    ntasi_agx_start_guard_seed(&record);
    ntasi_agx_start_guard_arm(&record, 7u, -1073741823);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_ARMED) != 0u);
    CHECK(record.attempt_count == 1u);
    CHECK(record.unclean_count == 1u);
    CHECK(record.armed_stage == 7u);
    CHECK(record.armed_status == -1073741823);

    ntasi_agx_start_guard_disarm(&record);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_ARMED) == 0u);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_CLEAN) != 0u);
    CHECK(record.unclean_count == 0u);
    /* The attempt is history and must survive a clean start. */
    CHECK(record.attempt_count == 1u);
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);
}

static void test_armed_and_lost_refuses(void)
{
    struct ntasi_agx_start_guard_record persisted;
    struct ntasi_agx_start_guard_record reloaded;
    unsigned char blob[sizeof(persisted)];

    /* Attempt 1: arm, then the machine dies. Nothing disarms. */
    ntasi_agx_start_guard_seed(&persisted);
    ntasi_agx_start_guard_arm(&persisted, 9u, 0x00000103);
    memcpy(blob, &persisted, sizeof(blob));

    /* Next boot. */
    CHECK(ntasi_agx_start_guard_adopt(&reloaded, blob, sizeof(blob)));
    CHECK(ntasi_agx_start_guard_evaluate(&reloaded, false) ==
          NTASI_AGX_START_GUARD_REFUSE);
    CHECK(reloaded.armed_stage == 9u);

    /* A refusal must NOT rearm-clear the marker. */
    ntasi_agx_start_guard_note_refusal(&reloaded);
    CHECK((reloaded.flags & NTASI_AGX_START_GUARD_FLAG_ARMED) != 0u);
    CHECK((reloaded.flags & NTASI_AGX_START_GUARD_FLAG_REFUSED) != 0u);
    CHECK(reloaded.refuse_count == 1u);
    CHECK(ntasi_agx_start_guard_evaluate(&reloaded, false) ==
          NTASI_AGX_START_GUARD_REFUSE);

    /* ... and the boot after that refuses too. This is the property that
     * turns a boot loop into a single lost start. */
    memcpy(blob, &reloaded, sizeof(blob));
    CHECK(ntasi_agx_start_guard_adopt(&reloaded, blob, sizeof(blob)));
    CHECK(ntasi_agx_start_guard_evaluate(&reloaded, false) ==
          NTASI_AGX_START_GUARD_REFUSE);
    CHECK(reloaded.refuse_count == 1u);
}

static void test_force_start_overrides_exactly_once(void)
{
    struct ntasi_agx_start_guard_record record;

    ntasi_agx_start_guard_seed(&record);
    ntasi_agx_start_guard_arm(&record, 12u, 0);
    ntasi_agx_start_guard_note_refusal(&record);
    CHECK(record.attempt_count == 1u);
    CHECK(record.refuse_count == 1u);

    /* The in-place override the operator asks for with a single `reg add`. */
    CHECK(ntasi_agx_start_guard_evaluate(&record, true) ==
          NTASI_AGX_START_GUARD_ALLOW);
    ntasi_agx_start_guard_force_clear(&record);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_ARMED) == 0u);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_REFUSED) == 0u);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_FORCED) != 0u);
    CHECK(record.unclean_count == 0u);
    /* Counters are evidence and survive the override. */
    CHECK(record.attempt_count == 1u);
    CHECK(record.refuse_count == 1u);
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);

    /* One retry only: arming again and dying again refuses again. */
    ntasi_agx_start_guard_arm(&record, 12u, 0);
    CHECK((record.flags & NTASI_AGX_START_GUARD_FLAG_FORCED) == 0u);
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_REFUSE);
    CHECK(record.attempt_count == 2u);
}

static void test_unreadable_blob_never_reads_as_armed(void)
{
    struct ntasi_agx_start_guard_record armed;
    struct ntasi_agx_start_guard_record record;
    unsigned char blob[sizeof(armed)];
    unsigned char shortBlob[sizeof(armed) - 1u];
    unsigned char longBlob[sizeof(armed) + 1u];

    ntasi_agx_start_guard_seed(&armed);
    ntasi_agx_start_guard_arm(&armed, 3u, 0);
    memcpy(blob, &armed, sizeof(blob));

    /* Absent. */
    CHECK(!ntasi_agx_start_guard_adopt(&record, NULL, 0));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);

    /* Wrong length, both directions. */
    memcpy(shortBlob, blob, sizeof(shortBlob));
    CHECK(!ntasi_agx_start_guard_adopt(&record, shortBlob,
                                       sizeof(shortBlob)));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);
    memset(longBlob, 0, sizeof(longBlob));
    memcpy(longBlob, blob, sizeof(blob));
    CHECK(!ntasi_agx_start_guard_adopt(&record, longBlob, sizeof(longBlob)));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);

    /* Wrong signature. */
    memcpy(blob, &armed, sizeof(blob));
    blob[0] ^= 0xffu;
    CHECK(!ntasi_agx_start_guard_adopt(&record, blob, sizeof(blob)));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);

    /* A future version. */
    memcpy(blob, &armed, sizeof(blob));
    blob[4] = 0x7fu;
    CHECK(!ntasi_agx_start_guard_adopt(&record, blob, sizeof(blob)));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_ALLOW);

    /* An intact record still adopts, so the negative cases above are not
     * passing for the wrong reason. */
    memcpy(blob, &armed, sizeof(blob));
    CHECK(ntasi_agx_start_guard_adopt(&record, blob, sizeof(blob)));
    CHECK(ntasi_agx_start_guard_evaluate(&record, false) ==
          NTASI_AGX_START_GUARD_REFUSE);
}

static void test_persisted_layout_is_frozen(void)
{
    struct ntasi_agx_start_guard_record record;
    unsigned char blob[sizeof(record)];

    CHECK(sizeof(record) == 40u);
    ntasi_agx_start_guard_seed(&record);
    ntasi_agx_start_guard_arm(&record, 0x0000000cu, -1073741670);
    ntasi_agx_start_guard_note_refusal(&record);
    memcpy(blob, &record, sizeof(blob));

    /* Decoded the way a human decodes it: by byte offset. */
    CHECK(load32(blob, 0) == NTASI_AGX_START_GUARD_SIGNATURE);
    CHECK(load32(blob, 4) == NTASI_AGX_START_GUARD_VERSION);
    CHECK(load32(blob, 8) == 40u);
    CHECK(load32(blob, 12) == (NTASI_AGX_START_GUARD_FLAG_ARMED |
                               NTASI_AGX_START_GUARD_FLAG_REFUSED));
    CHECK(load32(blob, 16) == 1u);  /* attempt_count */
    CHECK(load32(blob, 20) == 1u);  /* unclean_count */
    CHECK(load32(blob, 24) == 1u);  /* refuse_count */
    CHECK(load32(blob, 28) == 0x0000000cu); /* armed_stage */
    CHECK(load32(blob, 32) == 0xc000009au); /* armed_status, two's complement */
    CHECK(load32(blob, 36) == 0u);  /* reserved0 */
}

static void test_stage_gate_absent_allows_everything(void)
{
    struct ntasi_agx_start_stage_gate gate;

    ntasi_agx_start_stage_gate_init(&gate, false, 0u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0u));
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 16u));
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0xffffffffu));
    CHECK(!ntasi_agx_start_stage_gate_stops_at(&gate, 16u));

    /* A NULL gate must behave exactly like an absent one -- the driver uses
     * that when the registry cannot be opened at all. */
    CHECK(ntasi_agx_start_stage_gate_allows(NULL, 16u));
    CHECK(!ntasi_agx_start_stage_gate_stops_at(NULL, 16u));
}

static void test_stage_gate_is_inclusive(void)
{
    struct ntasi_agx_start_stage_gate gate;

    /* "Stop after stage 10 (POWER_UP)". */
    ntasi_agx_start_stage_gate_init(&gate, true, 10u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 9u));
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 10u));
    CHECK(!ntasi_agx_start_stage_gate_allows(&gate, 11u));
    CHECK(ntasi_agx_start_stage_gate_stops_at(&gate, 11u));
    CHECK(!ntasi_agx_start_stage_gate_stops_at(&gate, 10u));
}

static void test_stage_gate_zero_stops_before_hardware(void)
{
    struct ntasi_agx_start_stage_gate gate;

    /* The recovery setting: touch nothing at all. */
    ntasi_agx_start_stage_gate_init(&gate, true, 0u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0u));
    CHECK(!ntasi_agx_start_stage_gate_allows(&gate, 1u));
    CHECK(ntasi_agx_start_stage_gate_stops_at(&gate, 2u));
    /* Which is NOT the same as the value being absent. */
    CHECK(gate.present);
}

int main(void)
{
    test_seed_is_allowed();
    test_armed_then_survived_allows_again();
    test_armed_and_lost_refuses();
    test_force_start_overrides_exactly_once();
    test_unreadable_blob_never_reads_as_armed();
    test_persisted_layout_is_frozen();
    test_stage_gate_absent_allows_everything();
    test_stage_gate_is_inclusive();
    test_stage_gate_zero_stops_before_hardware();

    if (failures != 0) {
        printf("agx-start-guard-core: %d check(s) failed\n", failures);
        return 1;
    }
    printf("agx-start-guard-core: all checks passed\n");
    return 0;
}
