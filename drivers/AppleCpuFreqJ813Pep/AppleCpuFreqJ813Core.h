/* SPDX-License-Identifier: MIT */
/*
 * Portable J813 (Apple M5 / T8142 MacBook Air) CPU DVFS & fanless thermal
 * throttling core.  Pure C11, host-testable under ASan/UBSan.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define J813_CPUFREQ_DOMAIN_ECPU       0u
#define J813_CPUFREQ_DOMAIN_PCPU       1u
#define J813_CPUFREQ_DOMAIN_COUNT      2u
#define J813_CPUFREQ_MAX_CPUS          10u

#define J813_CPUFREQ_ECPU_MEMBERS      6u  /* CPU0..CPU5 */
#define J813_CPUFREQ_PCPU_MEMBERS      4u  /* CPU6..CPU9 */

/* T8142 hardware cluster controller pages (CPUF.asl / t8142-cpufreq.md). */
#define J813_CPUFREQ_ECPU_BASE_PA      UINT64_C(0x210E20000)
#define J813_CPUFREQ_PCPU_BASE_PA      UINT64_C(0x211E20000)
#define J813_CPUFREQ_PAGE_SIZE         0x1000u
#define J813_CPUFREQ_PSTATE_OFFSET     0x20u

/* CLUSTER_PSTATE register bitfields (t8142-cpufreq.md / t8142-ecpu-stepup.md). */
#define J813_PSTATE_STATE_MASK         UINT64_C(0x1F)
#define J813_PSTATE_SET_BIT            (UINT64_C(1) << 25)
#define J813_PSTATE_BUSY_BIT           (UINT64_C(1) << 31)
#define J813_PSTATE_TIMEOUT_US         400u

/* Qualified J813 OPP bounds:
 *   E-cluster: states 1..7 (300..2700 MHz, hardware-qualified by qualify_t8142_estates.py)
 *   P-cluster: states 1..20 (300..4464 MHz, hardware-measured full M5 P-core ADT ladder)
 */
#define J813_ECPU_MIN_STATE            1u
#define J813_ECPU_LOWEST_NONLINEAR_STATE 2u  /* 972 MHz */
#define J813_ECPU_MAX_STATE            7u
#define J813_PCPU_MIN_STATE            1u
#define J813_PCPU_LOWEST_NONLINEAR_STATE 2u  /* 1308 MHz */
#define J813_PCPU_MAX_STATE            20u

typedef enum _J813_THERMAL_LEVEL {
    J813ThermalNormal   = 0,  /* Full M5 turbo speed: E7 (2700) / P20 (4464) */
    J813ThermalWarm     = 1,  /* Stage 1: E5 (1992) / P10 (3516) */
    J813ThermalHot      = 2,  /* Stage 2: E3 (1152) / P6  (2508) */
    J813ThermalCritical = 3,  /* Stage 3: E2 (972)  / P2  (1308) */
} J813_THERMAL_LEVEL;

typedef struct _J813_THERMAL_STATE {
    J813_THERMAL_LEVEL Level;
    int32_t LastDieDeciC;    /* tenths of a degree C, e.g. 562 = 56.2 C */
    int32_t LastSkinDeciC;   /* tenths of a degree C, e.g. 297 = 29.7 C */
    uint32_t MaxState[J813_CPUFREQ_DOMAIN_COUNT];
} J813_THERMAL_STATE;

uint32_t J813CpuFreqDomainMinState(uint32_t Domain);
uint32_t J813CpuFreqDomainLowestNonlinearState(uint32_t Domain);
uint32_t J813CpuFreqDomainMaxState(uint32_t Domain);
uint32_t J813CpuFreqDomainMembers(uint32_t Domain);
uint32_t J813CpuFreqStateMhz(uint32_t Domain, uint32_t State);
uint32_t J813CpuFreqMhzToNearestState(uint32_t Domain, uint32_t Mhz);

bool J813CpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState);
bool J813CpuFreqEncodePState(uint32_t Domain, uint64_t CurrentReg,
                             uint32_t DesiredState, uint64_t *OutReg);

/* Identifies J813 DSDT processor paths: \_SB.SOC.CLU0.CPU0..5 (domain 0)
 * and \_SB.SOC.CLU1.CPU6..9 (domain 1), tolerating ACPI 4-char padding. */
bool J813CpuFreqIdentifyAcpiProcessor(const uint16_t *Name, size_t CharCount,
                                      uint32_t *OutUid, uint32_t *OutDomain);

void J813ThermalInit(J813_THERMAL_STATE *State);

/* Updates fanless MacBook Air thermal throttling level with hysteresis.
 * Returns true if Level changed. */
bool J813ThermalUpdate(J813_THERMAL_STATE *State, int32_t DieDeciC,
                       int32_t SkinDeciC);

/* Pure-integer IEEE-754 binary32 -> deci-Celsius conversion (no kernel FPU).
 * Rejects NaN, Inf, negative, and out-of-range (< 5.0 C or > 135.0 C) values. */
bool J813SmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC);
