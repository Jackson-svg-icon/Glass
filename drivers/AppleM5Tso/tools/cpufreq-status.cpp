/* SPDX-License-Identifier: MIT */
/* Query \\.\AuroraCpuFreq live clock & SMC die/skin temperature telemetry. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include "../../AppleCpuFreqJ813Pep/AppleCpuFreqJ813PepIoctl.h"

int main(void) {
    HANDLE h = CreateFileA("\\\\.\\AuroraCpuFreq", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("AuroraCpuFreq open failed: err=%lu\n", GetLastError());
        return 1;
    }
    APPLE_CPUFREQ_J813_PEP_STATUS st = {};
    DWORD br = 0;
    if (!DeviceIoControl(h, IOCTL_APPLE_CPUFREQ_J813_PEP_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        printf("AuroraCpuFreq ioctl failed: err=%lu\n", GetLastError());
        CloseHandle(h);
        return 2;
    }
    CloseHandle(h);
    printf("PEP v%lu regCpus=%lu regSt=0x%08lx smc=%lu (polls=%lu) thermalLvl=%lu throttles=%lu die=%.1fC skin=%.1fC\n",
           st.Version, st.RegisteredProcessors, st.RegistrationStatus,
           st.SmcConnected, st.SmcPolls, st.ThermalLevel, st.ThermalThrottleEvents,
           st.DieDeciC / 10.0, st.SkinDeciC / 10.0);
    const char *names[2] = { "E-cluster", "P-cluster" };
    for (ULONG i = 0; i < st.Domains && i < 2; i++) {
        const auto &d = st.Domain[i];
        printf("  %s: cur=S%lu (%lu MHz) max=S%lu (%lu MHz) thermCap=S%lu req=%llu fail=%llu\n",
               names[i], d.CurrentState, d.CurrentMhz, d.MaximumState, d.MaxMhz,
               d.ThermalMaxState, (unsigned long long)d.Requests, (unsigned long long)d.Failures);
    }
    return 0;
}
