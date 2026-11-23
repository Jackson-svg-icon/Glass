/* SPDX-License-Identifier: MIT */
#pragma once

#define IOCTL_APPLE_CPUFREQ_J813_PEP_STATUS \
    CTL_CODE(0x8a31u, 0x820u, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _APPLE_CPUFREQ_J813_DOMAIN_STATUS {
    ULONG MinimumState;
    ULONG MaximumState;
    ULONG ThermalMaxState;
    ULONG Members;
    ULONG CurrentState;
    ULONG CurrentMhz;
    ULONG MaxMhz;
    ULONG LastStatus;
    ULONGLONG Requests;
    ULONGLONG Failures;
} APPLE_CPUFREQ_J813_DOMAIN_STATUS;

typedef struct _APPLE_CPUFREQ_J813_PEP_STATUS {
    ULONG Version;               /* 1 */
    ULONG Domains;               /* 2 */
    ULONG RegisteredProcessors;  /* 10 */
    ULONG RegistrationStatus;
    ULONG ThermalLevel;          /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    LONG DieDeciC;               /* e.g. 562 = 56.2 C */
    LONG SkinDeciC;              /* e.g. 297 = 29.7 C */
    ULONG SmcPolls;
    ULONG SmcConnected;
    ULONG ThermalThrottleEvents;
    ULONGLONG Notifications[64];
    APPLE_CPUFREQ_J813_DOMAIN_STATUS Domain[2];
} APPLE_CPUFREQ_J813_PEP_STATUS;
