/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static void
TestReserveAndWrap(void)
{
    struct apple_bcm_wifi_ring_state state;
    uint16_t slot;
    int i;

    AppleBcmWifiRingStateInit(&state, 4, 40);
    /* A depth-4 ring can hold depth-1 == 3 outstanding entries before the
     * reserve/available accounting (matching brcmfmac's commonring.c)
     * reports full. */
    for (i = 0; i < 3; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "reserve succeeds within capacity");
    CHECK(state.write_index == 3, "write index advanced by 3");
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 0,
          "reserve fails once the ring reports full");
    CHECK(state.was_full == 1, "was_full latched on the failed reserve");

    /* The device consumes all 3 outstanding entries (read_index == 3,
     * matching the writer's current position); read_index now equals
     * write_index, so the ring is fully empty again and can accept a fresh
     * depth-1 == 3 writes, the first of which wraps write_index back to 0. */
    AppleBcmWifiRingObserveReadIndex(&state, 3);
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1 && slot == 3,
          "first reserve after catch-up reuses slot 3 and wraps write_index");
    CHECK(state.write_index == 0, "write index wrapped to 0");
    for (i = 0; i < 2; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "two more reserves succeed (3 total since the catch-up)");
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 0,
          "full again after 3 fresh outstanding writes since the catch-up");
}

static void
TestReadSideAndCompleteRead(void)
{
    struct apple_bcm_wifi_ring_state state;
    uint16_t slot;
    uint16_t first;
    uint16_t available;
    int i;

    AppleBcmWifiRingStateInit(&state, 8, 24);
    for (i = 0; i < 5; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "reserve within an 8-deep ring");

    /* The read side observes the device's published write index (which
     * for a D2H ring is the device-owned counter, not this driver's own
     * write_index -- but since this state machine is shared here for the
     * test, use the same value to simulate "device wrote 5 entries"). */
    AppleBcmWifiRingObserveWriteIndex(&state, 5);
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 5 && first == 0,
          "read side sees exactly the 5 written entries starting at 0");

    AppleBcmWifiRingCompleteRead(&state, 3);
    CHECK(state.read_index == 3, "read index advances by the consumed count");
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 2 && first == 3,
          "remaining 2 entries reported starting at index 3");

    AppleBcmWifiRingCompleteRead(&state, 2);
    CHECK(state.read_index == 5, "read index catches up to write index");
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 0, "nothing left to read once caught up");
}

static void
TestCompleteReadWraps(void)
{
    struct apple_bcm_wifi_ring_state state;

    AppleBcmWifiRingStateInit(&state, 4, 16);
    state.read_index = 2;
    AppleBcmWifiRingCompleteRead(&state, 3);
    CHECK(state.read_index == 1,
          "read index wraps modulo depth (2 + 3 - 4 == 1)");
}

static void
TestDegenerateInputsDoNotCrash(void)
{
    uint16_t slot;
    uint16_t first;

    CHECK(AppleBcmWifiRingReserveForWrite(NULL, &slot) == 0,
          "NULL state rejected by reserve");
    CHECK(AppleBcmWifiRingReadAvailable(NULL, &first) == 0,
          "NULL state rejected by read-available");
    AppleBcmWifiRingObserveReadIndex(NULL, 1); /* must not crash */
    AppleBcmWifiRingObserveWriteIndex(NULL, 1);
    AppleBcmWifiRingCompleteRead(NULL, 1);
}

int
main(void)
{
    TestReserveAndWrap();
    TestReadSideAndCompleteRead();
    TestCompleteReadWraps();
    TestDegenerateInputsDoNotCrash();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiRingMathTests: all tests passed\n");
    return 0;
}
