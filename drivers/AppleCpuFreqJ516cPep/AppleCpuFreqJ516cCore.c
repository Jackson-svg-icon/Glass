/* SPDX-License-Identifier: MIT */
/* Portable J516c (Apple M3 Max / T6031) CPU DVFS & thermal throttling core. */

#include "AppleCpuFreqJ516cCore.h"

/* T6031 OPP tables (Linux arch/arm64/boot/dts/apple/t6031-base.dtsi & Aura). */
static const uint32_t kT6031EcpuMhz[J516C_ECPU_MAX_STATE + 1u] = {
    0u, 1020u, 1320u, 1704u, 2088u, 2484u, 2568u
};

static const uint32_t kT6031PcpuMhz[J516C_PCPU_MAX_STATE + 1u] = {
    0u,    1092u, 1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3516u, 3576u,
    3624u, 3708u, 3780u, 3864u, 3960u, 4056u
};

/* Active-cooled MacBook Pro 16" die-temperature hysteresis thresholds (deci-C).
 * Dual fans ramp aggressively to 6000 RPM and SMC overheat trips at 110 C, so
 * full 4.056 GHz burst remains uncapped up to 92.0 C die. */
#define T6031_DIE_WARM_UP_DC  920
#define T6031_DIE_WARM_DN_DC  880
#define T6031_DIE_HOT_UP_DC   980
#define T6031_DIE_HOT_DN_DC   940
#define T6031_DIE_CRIT_UP_DC  1040
#define T6031_DIE_CRIT_DN_DC  1000

static const uint32_t kT6031ThermalMaxE[4] = { 6u, 5u, 4u, 2u };
static const uint32_t kT6031ThermalMaxP[4] = { 21u, 16u, 11u, 6u };

uint32_t
J516cCpuFreqDomainMinState(uint32_t Domain)
{
    if (Domain == J516C_CPUFREQ_DOMAIN_ECPU0)
        return J516C_ECPU_MIN_STATE;
    if (Domain == J516C_CPUFREQ_DOMAIN_PCPU0 ||
        Domain == J516C_CPUFREQ_DOMAIN_PCPU1) {
        return J516C_PCPU_MIN_STATE;
    }
    return 0u;
}

uint32_t
J516cCpuFreqDomainLowestNonlinearState(uint32_t Domain)
{
    if (Domain == J516C_CPUFREQ_DOMAIN_ECPU0)
        return J516C_ECPU_LOWEST_NONLINEAR;
    if (Domain == J516C_CPUFREQ_DOMAIN_PCPU0 ||
        Domain == J516C_CPUFREQ_DOMAIN_PCPU1) {
        return J516C_PCPU_LOWEST_NONLINEAR;
    }
    return 0u;
}

uint32_t
J516cCpuFreqDomainMaxState(uint32_t Domain)
{
    if (Domain == J516C_CPUFREQ_DOMAIN_ECPU0)
        return J516C_ECPU_MAX_STATE;
    if (Domain == J516C_CPUFREQ_DOMAIN_PCPU0 ||
        Domain == J516C_CPUFREQ_DOMAIN_PCPU1) {
        return J516C_PCPU_MAX_STATE;
    }
    return 0u;
}

uint32_t
J516cCpuFreqDomainMembers(uint32_t Domain)
{
    if (Domain == J516C_CPUFREQ_DOMAIN_ECPU0)
        return J516C_CPUFREQ_ECPU0_MEMBERS;
    if (Domain == J516C_CPUFREQ_DOMAIN_PCPU0)
        return J516C_CPUFREQ_PCPU0_MEMBERS;
    if (Domain == J516C_CPUFREQ_DOMAIN_PCPU1)
        return J516C_CPUFREQ_PCPU1_MEMBERS;
    return 0u;
}

uint32_t
J516cCpuFreqStateMhz(uint32_t Domain, uint32_t State)
{
    if (Domain == J516C_CPUFREQ_DOMAIN_ECPU0 &&
        State >= J516C_ECPU_MIN_STATE && State <= J516C_ECPU_MAX_STATE) {
        return kT6031EcpuMhz[State];
    }
    if ((Domain == J516C_CPUFREQ_DOMAIN_PCPU0 ||
         Domain == J516C_CPUFREQ_DOMAIN_PCPU1) &&
        State >= 1u && State <= J516C_PCPU_MAX_STATE) {
        return kT6031PcpuMhz[State];
    }
    return 0u;
}

uint32_t
J516cCpuFreqMhzToNearestState(uint32_t Domain, uint32_t Mhz)
{
    uint32_t lo = J516cCpuFreqDomainMinState(Domain);
    uint32_t hi = J516cCpuFreqDomainMaxState(Domain);
    uint32_t bestState;
    uint32_t bestDist = UINT32_MAX;
    uint32_t bestMhz = 0u;
    uint32_t s;

    if (lo == 0u || hi < lo)
        return 0u;
    if (Mhz <= J516cCpuFreqStateMhz(Domain, lo))
        return lo;
    if (Mhz >= J516cCpuFreqStateMhz(Domain, hi))
        return hi;

    bestState = lo;
    for (s = lo; s <= hi; s++) {
        uint32_t curMhz = J516cCpuFreqStateMhz(Domain, s);
        uint32_t dist = (curMhz >= Mhz) ? (curMhz - Mhz) : (Mhz - curMhz);
        if (dist < bestDist || (dist == bestDist && curMhz > bestMhz)) {
            bestDist = dist;
            bestMhz = curMhz;
            bestState = s;
        }
    }
    return bestState;
}

bool
J516cCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)(RegValue & J516C_PSTATE_STATE_MASK);
    return true;
}

bool
J516cCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)((StatusReg >> J516C_STATUS_CUR_PS_SHIFT) &
                           J516C_STATUS_CUR_PS_MASK);
    return true;
}

bool
J516cCpuFreqEncodePState(
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg
    )
{
    uint32_t lo = J516cCpuFreqDomainMinState(Domain);
    uint32_t hi = J516cCpuFreqDomainMaxState(Domain);

    if (OutReg == NULL || lo == 0u || DesiredState < lo || DesiredState > hi)
        return false;
    if ((CurrentReg & J516C_PSTATE_BUSY_BIT) != 0u)
        return false;

    *OutReg = (CurrentReg & ~J516C_PSTATE_STATE_MASK) |
              J516C_PSTATE_SET_BIT | (uint64_t)DesiredState;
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
J516cCpuFreqIdentifyAcpiProcessor(
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain
    )
{
    size_t pos;
    uint32_t domain;
    uint32_t uid;

    if (Name == NULL || OutUid == NULL || OutDomain == NULL)
        return false;

    while (CharCount > 0u && Name[CharCount - 1u] == 0u)
        CharCount--;
    if (CharCount < 19u)
        return false;

    /* \_SB. or \_SB_. */
    if (Name[0] != (uint16_t)'\\' || Name[1] != (uint16_t)'_' ||
        AsciiUpper16(Name[2]) != (uint16_t)'S' ||
        AsciiUpper16(Name[3]) != (uint16_t)'B') {
        return false;
    }
    pos = 4u;
    if (pos < CharCount && Name[pos] == (uint16_t)'_')
        pos++;
    if (pos >= CharCount || Name[pos] != (uint16_t)'.')
        return false;
    pos++;

    /* DIE0. */
    if (pos + 5u > CharCount || !MatchAscii(Name + pos, 4u, "DIE0") ||
        Name[pos + 4u] != (uint16_t)'.') {
        return false;
    }
    pos += 5u;

    /* CL00. / CL01. / CL02. */
    if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CL0") ||
        Name[pos + 4u] != (uint16_t)'.') {
        return false;
    }
    if (Name[pos + 3u] == (uint16_t)'0')
        domain = J516C_CPUFREQ_DOMAIN_ECPU0;
    else if (Name[pos + 3u] == (uint16_t)'1')
        domain = J516C_CPUFREQ_DOMAIN_PCPU0;
    else if (Name[pos + 3u] == (uint16_t)'2')
        domain = J516C_CPUFREQ_DOMAIN_PCPU1;
    else
        return false;
    pos += 5u;

    /* C000..C015 (exact end of path). */
    if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C')
        return false;
    if (Name[pos + 1u] != (uint16_t)'0')
        return false;
    if (Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
        Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
        return false;
    }
    uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
          (uint32_t)(Name[pos + 3u] - (uint16_t)'0');

    if (domain == J516C_CPUFREQ_DOMAIN_ECPU0 && uid >= 4u)
        return false;
    if (domain == J516C_CPUFREQ_DOMAIN_PCPU0 && (uid < 4u || uid >= 10u))
        return false;
    if (domain == J516C_CPUFREQ_DOMAIN_PCPU1 && (uid < 10u || uid >= 16u))
        return false;

    *OutUid = uid;
    *OutDomain = domain;
    return true;
}

void
J516cThermalInit(J516C_THERMAL_STATE *State)
{
    if (State == NULL)
        return;
    State->Level = J516cThermalNormal;
    State->LastDieDeciC = 0;
    State->MaxState[J516C_CPUFREQ_DOMAIN_ECPU0] = kT6031ThermalMaxE[0];
    State->MaxState[J516C_CPUFREQ_DOMAIN_PCPU0] = kT6031ThermalMaxP[0];
    State->MaxState[J516C_CPUFREQ_DOMAIN_PCPU1] = kT6031ThermalMaxP[0];
}

bool
J516cThermalUpdate(J516C_THERMAL_STATE *State, int32_t DieDeciC)
{
    J516C_THERMAL_LEVEL prev;
    J516C_THERMAL_LEVEL next;

    if (State == NULL)
        return false;

    prev = State->Level;
    next = prev;
    State->LastDieDeciC = DieDeciC;

    if (DieDeciC >= T6031_DIE_CRIT_UP_DC) {
        next = J516cThermalCritical;
    } else if (DieDeciC >= T6031_DIE_HOT_UP_DC) {
        if (next < J516cThermalHot)
            next = J516cThermalHot;
    } else if (DieDeciC >= T6031_DIE_WARM_UP_DC) {
        if (next < J516cThermalWarm)
            next = J516cThermalWarm;
    }

    if (next == J516cThermalCritical && DieDeciC <= T6031_DIE_CRIT_DN_DC)
        next = J516cThermalHot;
    if (next == J516cThermalHot && DieDeciC <= T6031_DIE_HOT_DN_DC)
        next = J516cThermalWarm;
    if (next == J516cThermalWarm && DieDeciC <= T6031_DIE_WARM_DN_DC)
        next = J516cThermalNormal;

    State->Level = next;
    State->MaxState[J516C_CPUFREQ_DOMAIN_ECPU0] = kT6031ThermalMaxE[next];
    State->MaxState[J516C_CPUFREQ_DOMAIN_PCPU0] = kT6031ThermalMaxP[next];
    State->MaxState[J516C_CPUFREQ_DOMAIN_PCPU1] = kT6031ThermalMaxP[next];
    return next != prev;
}

bool
J516cSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC)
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
    if (exp < 2 || exp > 8)
        return false;

    sig = (UINT64_C(1) << 23) | (uint64_t)frac;
    deci = (((sig * UINT64_C(10)) << (unsigned int)exp) + (UINT64_C(1) << 22)) >> 23;
    if (deci < 50u || deci > 1350u)
        return false;

    *OutDeciC = (int32_t)deci;
    return true;
}
