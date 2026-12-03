/* SPDX-License-Identifier: MIT */
#pragma once

#define IOCTL_APPLE_CPUFREQ_J516C_PEP_STATUS \
    CTL_CODE(0x8a31u, 0x821u, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _APPLE_CPUFREQ_J516C_DOMAIN_STATUS {
    ULONG MinimumState;
    ULONG MaximumState;
    ULONG ThermalMaxState;
    ULONG Members;
    ULONG CurrentState;      /* Hardware-granted CUR_PS from STATUS +0x50 */
    ULONG DesiredState;      /* Last requested P-state in CLUSTER_PSTATE +0x20 */
    ULONG CurrentMhz;
    ULONG MaxMhz;
    ULONG LastStatus;
    ULONGLONG Requests;
    ULONGLONG Failures;
} APPLE_CPUFREQ_J516C_DOMAIN_STATUS;

typedef struct _APPLE_CPUFREQ_J516C_PEP_STATUS {
    ULONG Version;               /* 2 */
    ULONG Domains;               /* 3 */
    ULONG RegisteredProcessors;  /* 16 */
    ULONG RegistrationStatus;
    ULONG ThermalLevel;          /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    LONG DieDeciC;               /* e.g. 562 = 56.2 C */
    ULONG SmcPolls;
    ULONG SmcConnected;
    ULONG ThermalThrottleEvents;
    ULONG IdleStatesAdvertised;  /* 1 (C1 shallow WFI) */
    ULONGLONG IdleExecutes;      /* Count of PEP_NOTIFY_PPM_IDLE_EXECUTE calls */
    ULONGLONG Notifications[64];
    APPLE_CPUFREQ_J516C_DOMAIN_STATUS Domain[3];
} APPLE_CPUFREQ_J516C_PEP_STATUS;
