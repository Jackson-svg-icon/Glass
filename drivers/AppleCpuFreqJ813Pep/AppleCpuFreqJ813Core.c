/* SPDX-License-Identifier: MIT */
/* Portable J813 (M5 / T8142) CPU DVFS & fanless thermal throttling core. */

#include "AppleCpuFreqJ813Core.h"

/* Hardware-measured J813 ADT ladders (t8142-cpufreq.md / step6-qualify-e7.json).
 * Index 0 is unused; state 1 = 300 MHz floor. */
static const uint32_t kJ813EcpuMhz[J813_ECPU_MAX_STATE + 1u] = {
    0u, 300u, 972u, 1152u, 1584u, 1992u, 2352u, 2700u
};

static const uint32_t kJ813PcpuMhz[J813_PCPU_MAX_STATE + 1u] = {
    0u, 300u, 1308u, 1608u, 1932u, 2220u, 2508u, 2820u, 3072u, 3300u, 3516u,
    3720u, 3876u, 4020u, 4176u, 4248u, 4272u, 4332u, 4428u, 4416u, 4464u
};

/* Fanless MacBook Air thermal thresholds (deci-Celsius) with 4.0 C hysteresis.
 * Hardware SOCHOT trips at 110/125 C; Apple fast-die-ctrl targets 100 C.
 * Keeping software throttling active from 78..93 C die and 42..50 C palm/skin
 * gives full 4.46 GHz burst performance while protecting the passively cooled chassis. */
#define DIE_WARM_UP_DC       780
#define DIE_WARM_DN_DC       740
#define DIE_HOT_UP_DC        860
#define DIE_HOT_DN_DC        820
#define DIE_CRIT_UP_DC       930
#define DIE_CRIT_DN_DC       890

#define SKIN_WARM_UP_DC      420
#define SKIN_WARM_DN_DC      390
#define SKIN_HOT_UP_DC       460
#define SKIN_HOT_DN_DC       430
#define SKIN_CRIT_UP_DC      500
#define SKIN_CRIT_DN_DC      470

static const uint32_t kThermalMaxE[4] = { 7u, 5u, 3u, 2u };
static const uint32_t kThermalMaxP[4] = { 20u, 10u, 6u, 2u };

uint32_t
J813CpuFreqDomainMinState(uint32_t Domain)
{
    if (Domain == J813_CPUFREQ_DOMAIN_ECPU)
        return J813_ECPU_MIN_STATE;
    if (Domain == J813_CPUFREQ_DOMAIN_PCPU)
        return J813_PCPU_MIN_STATE;
    return 0u;
}

uint32_t
J813CpuFreqDomainLowestNonlinearState(uint32_t Domain)
{
    if (Domain == J813_CPUFREQ_DOMAIN_ECPU)
        return J813_ECPU_LOWEST_NONLINEAR_STATE;
    if (Domain == J813_CPUFREQ_DOMAIN_PCPU)
        return J813_PCPU_LOWEST_NONLINEAR_STATE;
    return 0u;
}

uint32_t
J813CpuFreqDomainMaxState(uint32_t Domain)
{
    if (Domain == J813_CPUFREQ_DOMAIN_ECPU)
        return J813_ECPU_MAX_STATE;
    if (Domain == J813_CPUFREQ_DOMAIN_PCPU)
        return J813_PCPU_MAX_STATE;
    return 0u;
}

uint32_t
J813CpuFreqDomainMembers(uint32_t Domain)
{
    if (Domain == J813_CPUFREQ_DOMAIN_ECPU)
        return J813_CPUFREQ_ECPU_MEMBERS;
    if (Domain == J813_CPUFREQ_DOMAIN_PCPU)
        return J813_CPUFREQ_PCPU_MEMBERS;
    return 0u;
}

uint32_t
J813CpuFreqStateMhz(uint32_t Domain, uint32_t State)
{
    if (Domain == J813_CPUFREQ_DOMAIN_ECPU &&
        State >= J813_ECPU_MIN_STATE && State <= J813_ECPU_MAX_STATE) {
        return kJ813EcpuMhz[State];
    }
    if (Domain == J813_CPUFREQ_DOMAIN_PCPU &&
        State >= J813_PCPU_MIN_STATE && State <= J813_PCPU_MAX_STATE) {
        return kJ813PcpuMhz[State];
    }
    return 0u;
}

uint32_t
J813CpuFreqMhzToNearestState(uint32_t Domain, uint32_t Mhz)
{
    uint32_t lo = J813CpuFreqDomainMinState(Domain);
    uint32_t hi = J813CpuFreqDomainMaxState(Domain);
    uint32_t bestState;
    uint32_t bestDist = UINT32_MAX;
    uint32_t bestMhz = 0u;
    uint32_t s;

    if (lo == 0u || hi < lo)
        return 0u;
    if (Mhz <= J813CpuFreqStateMhz(Domain, lo))
        return lo;
    if (Mhz >= J813CpuFreqStateMhz(Domain, hi))
        return hi;

    bestState = lo;
    for (s = lo; s <= hi; s++) {
        uint32_t curMhz;
        uint32_t dist;

        /* P-cluster state 19 (4416 MHz @ 1125 mV) is dominated by state 18
         * (4428 MHz @ 1090 mV); skip it when picking a target OPP. */
        if (Domain == J813_CPUFREQ_DOMAIN_PCPU && s == 19u)
            continue;

        curMhz = J813CpuFreqStateMhz(Domain, s);
        dist = (curMhz >= Mhz) ? (curMhz - Mhz) : (Mhz - curMhz);
        /* Tie-break upward so midpoint requests never under-deliver. */
        if (dist < bestDist || (dist == bestDist && curMhz > bestMhz)) {
            bestDist = dist;
            bestMhz = curMhz;
            bestState = s;
        }
    }
    return bestState;
}

bool
J813CpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)(RegValue & J813_PSTATE_STATE_MASK);
    return true;
}

bool
J813CpuFreqEncodePState(
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg
    )
{
    uint32_t lo = J813CpuFreqDomainMinState(Domain);
    uint32_t hi = J813CpuFreqDomainMaxState(Domain);

    if (OutReg == NULL || lo == 0u || DesiredState < lo || DesiredState > hi)
        return false;
    if ((CurrentReg & J813_PSTATE_BUSY_BIT) != 0u)
        return false;

    *OutReg = (CurrentReg & ~J813_PSTATE_STATE_MASK) |
              J813_PSTATE_SET_BIT | (uint64_t)DesiredState;
    return true;
}

static uint16_t
AsciiUpper16(uint16_t Ch)
{
    if (Ch >= (uint16_t)'a' && Ch <= (uint16_t)'z')
        return (uint16_t)(Ch - (uint16_t)('a' - 'A'));
    return Ch;
}

static bool
MatchAscii(const uint16_t *Buf, size_t Len, const char *Lit)
{
    size_t i = 0u;

    while (Lit[i] != '\0') {
        if (i >= Len || AsciiUpper16(Buf[i]) != (uint16_t)(uint8_t)Lit[i])
            return false;
        i++;
    }
    return i == Len;
}

bool
J813CpuFreqIdentifyAcpiProcessor(
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain
    )
{
    size_t pos;
    uint32_t uid;
    uint32_t domain;

    if (Name == NULL || OutUid == NULL || OutDomain == NULL)
        return false;

    while (CharCount > 0u && Name[CharCount - 1u] == 0u)
        CharCount--;
    if (CharCount < 13u)
        return false;

    /* Must start with \_SB. or \_SB_. */
    if (Name[0] != (uint16_t)'\\' || Name[1] != (uint16_t)'_' ||
        AsciiUpper16(Name[2]) != (uint16_t)'S' ||
        AsciiUpper16(Name[3]) != (uint16_t)'B')
        return false;
    pos = 4u;
    if (pos < CharCount && Name[pos] == (uint16_t)'_')
        pos++;
    if (pos >= CharCount || Name[pos] != (uint16_t)'.')
        return false;
    pos++;

    /* Optional SOC. / SOC_. container (J813 DSDT puts CLU0/CLU1 under SOC). */
    if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
        pos += 3u;
        if (pos < CharCount && Name[pos] == (uint16_t)'_')
            pos++;
        if (pos >= CharCount || Name[pos] != (uint16_t)'.')
            return false;
        pos++;
    }

    /* CLU0. or CLU1. */
    if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CLU"))
        return false;
    if (Name[pos + 3u] == (uint16_t)'0')
        domain = J813_CPUFREQ_DOMAIN_ECPU;
    else if (Name[pos + 3u] == (uint16_t)'1')
        domain = J813_CPUFREQ_DOMAIN_PCPU;
    else
        return false;
    pos += 4u;
    if (pos >= CharCount || Name[pos] != (uint16_t)'.')
        return false;
    pos++;

    /* CPU0..CPU9 (exact end of path). */
    if (pos + 4u != CharCount || !MatchAscii(Name + pos, 3u, "CPU"))
        return false;
    if (Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9')
        return false;
    uid = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');

    if (domain == J813_CPUFREQ_DOMAIN_ECPU && uid >= J813_CPUFREQ_ECPU_MEMBERS)
        return false;
    if (domain == J813_CPUFREQ_DOMAIN_PCPU &&
        (uid < J813_CPUFREQ_ECPU_MEMBERS || uid >= J813_CPUFREQ_MAX_CPUS))
        return false;

    *OutUid = uid;
    *OutDomain = domain;
    return true;
}

void
J813ThermalInit(J813_THERMAL_STATE *State)
{
    if (State == NULL)
        return;
    State->Level = J813ThermalNormal;
    State->LastDieDeciC = 0;
    State->LastSkinDeciC = 0;
    State->MaxState[J813_CPUFREQ_DOMAIN_ECPU] = kThermalMaxE[J813ThermalNormal];
    State->MaxState[J813_CPUFREQ_DOMAIN_PCPU] = kThermalMaxP[J813ThermalNormal];
}

bool
J813ThermalUpdate(
    J813_THERMAL_STATE *State,
    int32_t DieDeciC,
    int32_t SkinDeciC
    )
{
    J813_THERMAL_LEVEL prev;
    J813_THERMAL_LEVEL next;

    if (State == NULL)
        return false;

    prev = State->Level;
    next = prev;
    State->LastDieDeciC = DieDeciC;
    State->LastSkinDeciC = SkinDeciC;

    /* Escalate immediately whenever either die or skin crosses an upper bound. */
    if (DieDeciC >= DIE_CRIT_UP_DC || SkinDeciC >= SKIN_CRIT_UP_DC) {
        next = J813ThermalCritical;
    } else if (DieDeciC >= DIE_HOT_UP_DC || SkinDeciC >= SKIN_HOT_UP_DC) {
        if (next < J813ThermalHot)
            next = J813ThermalHot;
    } else if (DieDeciC >= DIE_WARM_UP_DC || SkinDeciC >= SKIN_WARM_UP_DC) {
        if (next < J813ThermalWarm)
            next = J813ThermalWarm;
    }

    /* De-escalate step-by-step only after BOTH die and skin cool past hysteresis. */
    if (next == J813ThermalCritical &&
        DieDeciC <= DIE_CRIT_DN_DC && SkinDeciC <= SKIN_CRIT_DN_DC) {
        next = J813ThermalHot;
    }
    if (next == J813ThermalHot &&
        DieDeciC <= DIE_HOT_DN_DC && SkinDeciC <= SKIN_HOT_DN_DC) {
        next = J813ThermalWarm;
    }
    if (next == J813ThermalWarm &&
        DieDeciC <= DIE_WARM_DN_DC && SkinDeciC <= SKIN_WARM_DN_DC) {
        next = J813ThermalNormal;
    }

    State->Level = next;
    State->MaxState[J813_CPUFREQ_DOMAIN_ECPU] = kThermalMaxE[next];
    State->MaxState[J813_CPUFREQ_DOMAIN_PCPU] = kThermalMaxP[next];
    return next != prev;
}

bool
J813SmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC)
{
    uint32_t sign = (Bits >> 31) & 1u;
    int32_t expRaw = (int32_t)((Bits >> 23) & 0xFFu);
    uint32_t frac = Bits & 0x7FFFFFu;
    int32_t exp;
    uint64_t sig;
    uint64_t deci;

    if (OutDeciC == NULL || sign != 0u || expRaw == 0 || expRaw == 0xFF)
        return false;

    exp = expRaw - 127;
    if (exp < 2 || exp > 8) /* < 4.0 C or >= 512.0 C */
        return false;

    /* value = (1 + frac / 2^23) * 2^exp
     * deci  = round(value * 10) = ((sig * 10) << exp + 2^22) >> 23 */
    sig = (UINT64_C(1) << 23) | (uint64_t)frac;
    deci = (((sig * UINT64_C(10)) << (unsigned int)exp) + (UINT64_C(1) << 22)) >> 23;
    if (deci < 50u || deci > 1350u)
        return false;

    *OutDeciC = (int32_t)deci;
    return true;
}
