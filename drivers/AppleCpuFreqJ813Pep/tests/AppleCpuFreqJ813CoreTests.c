/* SPDX-License-Identifier: MIT */
/* Host unit tests for AppleCpuFreqJ813Core (plain + ASan/UBSan). */

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleCpuFreqJ813Core.h"

static size_t
AsciiToUtf16(const char *Str, uint16_t *Out, size_t Cap)
{
    size_t i = 0;
    while (Str[i] != '\0' && i < Cap) {
        Out[i] = (uint16_t)(uint8_t)Str[i];
        i++;
    }
    return i;
}

static uint32_t
FloatToBits(float Val)
{
    uint32_t bits = 0;
    memcpy(&bits, &Val, sizeof(bits));
    return bits;
}

static void
TestOppTablesAndEncoding(void)
{
    uint32_t s;
    uint64_t next = 0;
    uint32_t decoded = 0;

    assert(J813CpuFreqDomainMinState(J813_CPUFREQ_DOMAIN_ECPU) == 1u);
    assert(J813CpuFreqDomainLowestNonlinearState(J813_CPUFREQ_DOMAIN_ECPU) == 2u);
    assert(J813CpuFreqDomainMaxState(J813_CPUFREQ_DOMAIN_ECPU) == 7u);
    assert(J813CpuFreqDomainMembers(J813_CPUFREQ_DOMAIN_ECPU) == 6u);
    assert(J813CpuFreqDomainMinState(J813_CPUFREQ_DOMAIN_PCPU) == 1u);
    assert(J813CpuFreqDomainLowestNonlinearState(J813_CPUFREQ_DOMAIN_PCPU) == 2u);
    assert(J813CpuFreqDomainMaxState(J813_CPUFREQ_DOMAIN_PCPU) == 20u);
    assert(J813CpuFreqDomainMembers(J813_CPUFREQ_DOMAIN_PCPU) == 4u);
    assert(J813CpuFreqDomainLowestNonlinearState(2u) == 0u);
    assert(J813CpuFreqDomainMaxState(2u) == 0u);

    assert(J813CpuFreqStateMhz(0u, 1u) == 300u);
    assert(J813CpuFreqStateMhz(0u, 2u) == 972u);
    assert(J813CpuFreqStateMhz(0u, 6u) == 2352u);
    assert(J813CpuFreqStateMhz(0u, 7u) == 2700u);
    assert(J813CpuFreqStateMhz(0u, 8u) == 0u);
    assert(J813CpuFreqStateMhz(0u, 0u) == 0u);

    assert(J813CpuFreqStateMhz(1u, 1u) == 300u);
    assert(J813CpuFreqStateMhz(1u, 2u) == 1308u);
    assert(J813CpuFreqStateMhz(1u, 6u) == 2508u);
    assert(J813CpuFreqStateMhz(1u, 10u) == 3516u);
    assert(J813CpuFreqStateMhz(1u, 18u) == 4428u);
    assert(J813CpuFreqStateMhz(1u, 19u) == 4416u);
    assert(J813CpuFreqStateMhz(1u, 20u) == 4464u);
    assert(J813CpuFreqStateMhz(1u, 21u) == 0u);

    /* Monotonicity and exact MHz -> OPP round-trip across both domains. */
    for (s = 1u; s <= 7u; s++) {
        uint32_t mhz = J813CpuFreqStateMhz(0u, s);
        if (s >= 2u)
            assert(mhz > J813CpuFreqStateMhz(0u, s - 1u));
        assert(J813CpuFreqMhzToNearestState(0u, mhz) == s);
    }
    for (s = 1u; s <= 20u; s++) {
        uint32_t mhz = J813CpuFreqStateMhz(1u, s);
        if (s == 19u) {
            /* Non-monotonic state 19 (4416 MHz @ 1125 mV) maps to state 18 (4428 MHz @ 1090 mV). */
            assert(J813CpuFreqMhzToNearestState(1u, mhz) == 18u);
            continue;
        }
        if (s >= 2u && s != 20u)
            assert(mhz > J813CpuFreqStateMhz(1u, s - 1u));
        assert(J813CpuFreqMhzToNearestState(1u, mhz) == s);
    }
    /* MHz nearest mapping: bounds, cliff midpoint tie-break upward, invalid domain. */
    assert(J813CpuFreqMhzToNearestState(0u, 0u) == 1u);
    assert(J813CpuFreqMhzToNearestState(0u, 635u) == 1u);
    assert(J813CpuFreqMhzToNearestState(0u, 636u) == 2u); /* exact midpoint (300+972)/2 */
    assert(J813CpuFreqMhzToNearestState(0u, 4000u) == 7u);
    assert(J813CpuFreqMhzToNearestState(1u, 0u) == 1u);
    assert(J813CpuFreqMhzToNearestState(1u, 803u) == 1u);
    assert(J813CpuFreqMhzToNearestState(1u, 804u) == 2u); /* exact midpoint (300+1308)/2 */
    assert(J813CpuFreqMhzToNearestState(1u, 2363u) == 5u);
    assert(J813CpuFreqMhzToNearestState(1u, 2364u) == 6u);
    assert(J813CpuFreqMhzToNearestState(1u, 4445u) == 18u);
    assert(J813CpuFreqMhzToNearestState(1u, 4446u) == 20u); /* exact midpoint (4428+4464)/2 */
    assert(J813CpuFreqMhzToNearestState(1u, 5000u) == 20u);
    assert(J813CpuFreqMhzToNearestState(2u, 1308u) == 0u);

    /* Decode/encode preserves unrelated upper bits (e.g. 0x400102 -> 0x2400107). */
    assert(J813CpuFreqDecodePState(UINT64_C(0x400102), &decoded));
    assert(decoded == 2u);
    assert(J813CpuFreqEncodePState(0u, UINT64_C(0x400102), 7u, &next));
    assert(next == (UINT64_C(0x400100) | J813_PSTATE_SET_BIT | 7u));

    /* Reject BUSY register, out-of-range states, and NULL pointers. */
    assert(!J813CpuFreqEncodePState(0u, UINT64_C(0x400102) | J813_PSTATE_BUSY_BIT, 5u, &next));
    assert(!J813CpuFreqEncodePState(0u, UINT64_C(0x400102), 0u, &next));
    assert(!J813CpuFreqEncodePState(0u, UINT64_C(0x400102), 8u, &next));
    assert(!J813CpuFreqEncodePState(1u, UINT64_C(0x40010A), 21u, &next));
    assert(!J813CpuFreqEncodePState(2u, UINT64_C(0x400102), 2u, &next));
    assert(!J813CpuFreqEncodePState(0u, UINT64_C(0x400102), 2u, NULL));
    assert(!J813CpuFreqDecodePState(UINT64_C(0x400102), NULL));
}

static void
TestAcpiProcessorIdentification(void)
{
    uint16_t buf[64];
    uint32_t uid = 99u;
    uint32_t dom = 99u;
    size_t len;
    uint32_t i;

    for (i = 0u; i < 6u; i++) {
        char path[32];
        snprintf(path, sizeof(path), "\\_SB.SOC.CLU0.CPU%u", i);
        len = AsciiToUtf16(path, buf, 64u);
        assert(J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
        assert(uid == i && dom == J813_CPUFREQ_DOMAIN_ECPU);
    }
    for (i = 6u; i < 10u; i++) {
        char path[32];
        snprintf(path, sizeof(path), "\\_SB.SOC.CLU1.CPU%u", i);
        len = AsciiToUtf16(path, buf, 64u);
        assert(J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
        assert(uid == i && dom == J813_CPUFREQ_DOMAIN_PCPU);
    }

    /* Underscore-padded ACPI names, lowercase, trailing NUL, and no-SOC form. */
    len = AsciiToUtf16("\\_SB_.SOC_.CLU0.CPU3", buf, 64u);
    assert(J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    assert(uid == 3u && dom == 0u);

    len = AsciiToUtf16("\\_sb.soc.clu1.cpu9", buf, 64u);
    buf[len] = 0u;
    assert(J813CpuFreqIdentifyAcpiProcessor(buf, len + 1u, &uid, &dom));
    assert(uid == 9u && dom == 1u);

    len = AsciiToUtf16("\\_SB.CLU1.CPU6", buf, 64u);
    assert(J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    assert(uid == 6u && dom == 1u);

    /* Rejections: cluster/UID mismatch, wrong prefix, trailing garbage. */
    len = AsciiToUtf16("\\_SB.SOC.CLU0.CPU6", buf, 64u);
    assert(!J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    len = AsciiToUtf16("\\_SB.SOC.CLU1.CPU5", buf, 64u);
    assert(!J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    len = AsciiToUtf16("\\_SB.SOC.CLU2.CPU0", buf, 64u);
    assert(!J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    len = AsciiToUtf16("\\_SB.SOC.CLU0.CPU0X", buf, 64u);
    assert(!J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    len = AsciiToUtf16("\\_SB.SMCG", buf, 64u);
    assert(!J813CpuFreqIdentifyAcpiProcessor(buf, len, &uid, &dom));
    assert(!J813CpuFreqIdentifyAcpiProcessor(NULL, 17u, &uid, &dom));
}

static void
TestSmcFloatDecode(void)
{
    int32_t dc = 0;

    assert(J813SmcFloatBitsToDeciC(FloatToBits(55.8f), &dc) && dc == 558);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(56.2f), &dc) && dc == 562);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(29.7f), &dc) && dc == 297);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(46.3f), &dc) && dc == 463);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(78.0f), &dc) && dc == 780);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(93.0f), &dc) && dc == 930);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(100.5f), &dc) && dc == 1005);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(5.0f), &dc) && dc == 50);
    assert(J813SmcFloatBitsToDeciC(FloatToBits(135.0f), &dc) && dc == 1350);

    /* Reject negative, zero, subnormal, NaN, Inf, and out-of-range temps. */
    assert(!J813SmcFloatBitsToDeciC(FloatToBits(-10.0f), &dc));
    assert(!J813SmcFloatBitsToDeciC(FloatToBits(0.0f), &dc));
    assert(!J813SmcFloatBitsToDeciC(FloatToBits(4.9f), &dc));
    assert(!J813SmcFloatBitsToDeciC(FloatToBits(135.1f), &dc));
    assert(!J813SmcFloatBitsToDeciC(0x7FC00000u, &dc)); /* NaN */
    assert(!J813SmcFloatBitsToDeciC(0x7F800000u, &dc)); /* +Inf */
    assert(!J813SmcFloatBitsToDeciC(0x00000001u, &dc)); /* subnormal */
    assert(!J813SmcFloatBitsToDeciC(FloatToBits(55.0f), NULL));
}

static void
TestThermalHysteresis(void)
{
    J813_THERMAL_STATE t;

    J813ThermalInit(&t);
    assert(t.Level == J813ThermalNormal);
    assert(t.MaxState[0] == 7u && t.MaxState[1] == 20u);

    /* Cool idle: remains Normal. */
    assert(!J813ThermalUpdate(&t, 560, 300));
    assert(t.Level == J813ThermalNormal);

    /* Cross die Warm (78.0 C) -> Warm (E5 / P10). */
    assert(J813ThermalUpdate(&t, 780, 340));
    assert(t.Level == J813ThermalWarm);
    assert(t.MaxState[0] == 5u && t.MaxState[1] == 10u);

    /* Hysteresis band (75.0 C): stays Warm. */
    assert(!J813ThermalUpdate(&t, 750, 340));
    assert(t.Level == J813ThermalWarm);

    /* Cross skin Hot (46.0 C) even if die is 76 C -> Hot (E3 / P6). */
    assert(J813ThermalUpdate(&t, 760, 460));
    assert(t.Level == J813ThermalHot);
    assert(t.MaxState[0] == 3u && t.MaxState[1] == 6u);

    /* Cross die Critical (93.0 C) -> Critical (E2 / P2). */
    assert(J813ThermalUpdate(&t, 930, 450));
    assert(t.Level == J813ThermalCritical);
    assert(t.MaxState[0] == 2u && t.MaxState[1] == 2u);

    /* Cooling die alone below 89 C while skin is still 48 C stays Critical. */
    assert(!J813ThermalUpdate(&t, 850, 480));
    assert(t.Level == J813ThermalCritical);

    /* Both cool past Critical->Hot hysteresis (<=89 C die, <=47 C skin). */
    assert(J813ThermalUpdate(&t, 850, 460));
    assert(t.Level == J813ThermalHot);

    /* Both cool completely -> steps down cleanly back to Normal. */
    assert(J813ThermalUpdate(&t, 700, 350));
    assert(t.Level == J813ThermalNormal);
    assert(t.MaxState[0] == 7u && t.MaxState[1] == 20u);

    /* Sudden spike Normal -> Critical jumps immediately. */
    assert(J813ThermalUpdate(&t, 950, 350));
    assert(t.Level == J813ThermalCritical);
}

int
main(void)
{
    TestOppTablesAndEncoding();
    TestAcpiProcessorIdentification();
    TestSmcFloatDecode();
    TestThermalHysteresis();
    printf("AppleCpuFreqJ813CoreTests: ALL PASS\n");
    return 0;
}
