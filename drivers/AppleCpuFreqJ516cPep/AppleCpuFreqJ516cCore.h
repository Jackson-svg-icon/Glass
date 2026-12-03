/* SPDX-License-Identifier: MIT */
/*
 * Portable J516c (Apple M3 Max / T6031 MacBook Pro 16") CPU DVFS & active-cooled
 * thermal throttling core.  Pure C11, host-testable under ASan/UBSan.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define J516C_CPUFREQ_DOMAIN_ECPU0       0u  /* CL00: C000..C003 (4x Sawtooth) */
#define J516C_CPUFREQ_DOMAIN_PCPU0       1u  /* CL01: C004..C009 (6x Everest)  */
#define J516C_CPUFREQ_DOMAIN_PCPU1       2u  /* CL02: C010..C015 (6x Everest)  */
#define J516C_CPUFREQ_DOMAIN_COUNT       3u
#define J516C_CPUFREQ_MAX_CPUS           16u

#define J516C_CPUFREQ_ECPU0_MEMBERS      4u  /* C000..C003 */
#define J516C_CPUFREQ_PCPU0_MEMBERS      6u  /* C004..C009 */
#define J516C_CPUFREQ_PCPU1_MEMBERS      6u  /* C010..C015 */

/* T6031 hardware cluster DVFS pages (Linux t6031-dieX.dtsi / Aura cpufreq.c). */
#define J516C_CPUFREQ_ECPU0_BASE_PA      UINT64_C(0x210E20000)
#define J516C_CPUFREQ_PCPU0_BASE_PA      UINT64_C(0x211E20000)
#define J516C_CPUFREQ_PCPU1_BASE_PA      UINT64_C(0x212E20000)
#define J516C_CPUFREQ_PAGE_SIZE          0x1000u
#define J516C_CPUFREQ_PSTATE_OFFSET      0x20u
#define J516C_CPUFREQ_STATUS_OFFSET      0x50u
#define J516C_CPUFREQ_PLL_FACTOR_OFFSET  0xC8u

/* T8112/T6031 CLUSTER_PSTATE & STATUS bitfields. */
#define J516C_PSTATE_STATE_MASK          UINT64_C(0x1F)
#define J516C_PSTATE_SET_BIT             (UINT64_C(1) << 25)
#define J516C_PSTATE_BUSY_BIT            (UINT64_C(1) << 31)
#define J516C_PSTATE_TIMEOUT_US          400u
#define J516C_STATUS_CUR_PS_SHIFT        5u
#define J516C_STATUS_CUR_PS_MASK         UINT64_C(0x1F)

/* T6031 OPP bounds (Linux t6031-base.dtsi / Aura cpufreq.c):
 *   E-cluster (Sawtooth): P1..P6   (1020..2568 MHz)
 *   P-clusters (Everest): P2..P21  (1092..4056 MHz; P1 is dummy clone of P2)
 */
#define J516C_ECPU_MIN_STATE             1u
#define J516C_ECPU_LOWEST_NONLINEAR      1u   /* 1020 MHz */
#define J516C_ECPU_MAX_STATE             6u   /* 2568 MHz */
#define J516C_PCPU_MIN_STATE             2u   /* 1092 MHz */
#define J516C_PCPU_LOWEST_NONLINEAR      2u   /* 1092 MHz */
#define J516C_PCPU_NOMINAL_STATE         14u  /* 3516 MHz */
#define J516C_PCPU_MAX_STATE             21u  /* 4056 MHz */

typedef enum _J516C_THERMAL_LEVEL {
    J516cThermalNormal   = 0,  /* Full turbo: E6 (2568) / P21 (4056) */
    J516cThermalWarm     = 1,  /* Stage 1:    E5 (2484) / P16 (3624) */
    J516cThermalHot      = 2,  /* Stage 2:    E4 (2088) / P11 (3144) */
    J516cThermalCritical = 3,  /* Stage 3:    E2 (1320) / P6  (2172) */
} J516C_THERMAL_LEVEL;

typedef struct _J516C_THERMAL_STATE {
    J516C_THERMAL_LEVEL Level;
    int32_t LastDieDeciC;
    uint32_t MaxState[J516C_CPUFREQ_DOMAIN_COUNT];
} J516C_THERMAL_STATE;

uint32_t J516cCpuFreqDomainMinState(uint32_t Domain);
uint32_t J516cCpuFreqDomainLowestNonlinearState(uint32_t Domain);
uint32_t J516cCpuFreqDomainMaxState(uint32_t Domain);
uint32_t J516cCpuFreqDomainMembers(uint32_t Domain);
uint32_t J516cCpuFreqStateMhz(uint32_t Domain, uint32_t State);
uint32_t J516cCpuFreqMhzToNearestState(uint32_t Domain, uint32_t Mhz);

bool J516cCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState);
bool J516cCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState);
bool J516cCpuFreqEncodePState(uint32_t Domain, uint64_t CurrentReg,
                              uint32_t DesiredState, uint64_t *OutReg);

/* Identifies J516c Cpus.asl processor paths:
 *   \_SB.DIE0.CL00.C000..C003 -> domain 0 (ECPU0)
 *   \_SB.DIE0.CL01.C004..C009 -> domain 1 (PCPU0)
 *   \_SB.DIE0.CL02.C010..C015 -> domain 2 (PCPU1)
 * Tolerates ACPI 4-char `_` padding (e.g. \_SB_.). */
bool J516cCpuFreqIdentifyAcpiProcessor(const uint16_t *Name, size_t CharCount,
                                       uint32_t *OutUid, uint32_t *OutDomain);

void J516cThermalInit(J516C_THERMAL_STATE *State);
bool J516cThermalUpdate(J516C_THERMAL_STATE *State, int32_t DieDeciC);

/* Pure-integer IEEE-754 binary32 -> deci-Celsius conversion (no kernel FPU). */
bool J516cSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC);
