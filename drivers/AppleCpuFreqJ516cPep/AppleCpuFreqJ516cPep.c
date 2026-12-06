/* SPDX-License-Identifier: MIT */
/*
 * Boot-start Windows PEP (PoFxRegisterPlugin) for J516c (Apple M3 Max / T6031
 * MacBook Pro 16") CPU cluster DVFS + live Task Manager frequency feedback +
 * native C1 shallow WFI idle state + SMC die thermal throttling.
 *
 * Non-paged resident PEP:
 *   - Maps T6031 ECPU0 (0x210E20000), PCPU0 (0x211E20000), and PCPU1
 *     (0x212E20000) DVFS pages fail-closed after verifying valid handoff
 *     CLUSTER_PSTATE values (Aura cpufreq: j516c-boot-v1).
 *   - Claims all 16 J516c processors (\_SB.DIE0.CL00.C000..C003 E-cluster
 *     1020..2568 MHz, CL01.C004..C009 & CL02.C010..C015 P-clusters
 *     1092..4056 MHz) via PoFxRegisterPlugin.
 *   - Reads hardware-granted P-state from T6031 STATUS (+0x50) for accurate
 *     Task Manager frequency/performance feedback.
 *   - Exposes C1 shallow clock-gated WFI (CYC_OVRD WFI_MODE=2, full context
 *     retained, non-trapping native EL1 WFI) with PlatformStateCount=0
 *     (deep sleep / S0ix disabled).
 *   - Runs a PASSIVE_LEVEL background thread polling AppleSmcGpio every 1 s
 *     for T6031 die temperatures (Tf06..Tf46 / Tg04..Tg33).
 */

#include <ntddk.h>
#include <pepfx.h>
#include <wdmsec.h>
#include <stdint.h>

#include "AppleCpuFreqJ516cCore.h"
#include "AppleCpuFreqJ516cPepIoctl.h"
#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"

#define IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW 0x480008u

/* Aura HV capability query & deep-retention idle HVC contract. */
#define HV_FB_SHADOW_CTL_MAGIC      0x4155524146424354ULL /* "AURAFBCT" */
#define HV_FB_SHADOW_CTL_QUERY_CAPS 3ULL
#define HV_AURA_CAP_VALID           (1ULL << 63)
#define HV_AURA_CAP_DEEP_WFI        (1ULL << 0)
#define HV_DEEP_WFI_MAGIC           0x4155524144574649ULL /* "AURADWFI" */
#define HV_DEEP_WFI_ENTER           1ULL

static BOOLEAN gDeepWfiSupported = FALSE;
static volatile LONG64 gDeepIdleExecutes = 0;

static ULONGLONG
QueryAuraHvCaps(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = HV_FB_SHADOW_CTL_MAGIC;
    register ULONGLONG x1 __asm__("x1") = HV_FB_SHADOW_CTL_QUERY_CAPS;
    __asm__ __volatile__("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
    return x0;
#else
    return 0ULL;
#endif
}

static VOID
ExecuteAuraDeepWfi(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = HV_DEEP_WFI_MAGIC;
    register ULONGLONG x1 __asm__("x1") = HV_DEEP_WFI_ENTER;
    __asm__ __volatile__("dsb sy\n\thvc #0" : "+r"(x0) : "r"(x1) : "memory");
    (VOID)x0;
#else
    __asm__ volatile("dsb sy\n\twfi" ::: "memory");
#endif
}

static const GUID kAppleSmcInterfaceGuid = {
    0x7f3ea6f2u, 0x96a4u, 0x4c0fu,
    { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u }
};

typedef struct _J516C_PEP_CPU {
    BOOLEAN Registered;
    ULONG Domain;
    POHANDLE KernelHandle;
} J516C_PEP_CPU;

typedef struct _J516C_PEP_DOMAIN {
    KSPIN_LOCK Lock;
    volatile PUCHAR Base;
    ULONG MinState;
    ULONG MaxState;
    volatile LONG ThermalMaxState;
    ULONG LastDesiredState;
    ULONG Members;
    volatile LONG CurrentState;
    NTSTATUS LastStatus;
    volatile LONG64 Requests;
    volatile LONG64 Failures;
} J516C_PEP_DOMAIN;

static J516C_PEP_CPU gCpus[J516C_CPUFREQ_MAX_CPUS];
static J516C_PEP_DOMAIN gDomains[J516C_CPUFREQ_DOMAIN_COUNT];
static volatile LONG gRegisteredProcessors = 0;
static volatile LONG64 gIdleExecutes = 0;
static volatile LONG64 gNotifications[64];
static NTSTATUS gRegistrationStatus = STATUS_UNSUCCESSFUL;
static PEP_KERNEL_INFORMATION gKernelInfo;
static UNICODE_STRING gLinkName;

/* Thermal state written only by the single passive thermal monitor thread. */
static J516C_THERMAL_STATE gThermal;
static volatile LONG gThermalLevel = 0;
static volatile LONG gDieDeciC = 0;
static volatile LONG gSmcPolls = 0;
static volatile LONG gSmcConnected = 0;
static volatile LONG gThermalThrottleEvents = 0;

static HANDLE gEntryTrace = NULL;

static VOID
EntryTraceWrite(ULONG Phase, NTSTATUS Status)
{
    UNICODE_STRING name;

    if (gEntryTrace == NULL)
        return;
    RtlInitUnicodeString(&name, L"EntryPhase");
    (VOID)ZwSetValueKey(gEntryTrace, &name, 0, REG_DWORD, &Phase, sizeof(Phase));
    RtlInitUnicodeString(&name, L"EntryStatus");
    (VOID)ZwSetValueKey(gEntryTrace, &name, 0, REG_DWORD, &Status, sizeof(Status));
}

static NTSTATUS
EntryTraceDone(ULONG Phase, NTSTATUS Status)
{
    EntryTraceWrite(Phase, Status);
    if (gEntryTrace != NULL) {
        ZwClose(gEntryTrace);
        gEntryTrace = NULL;
    }
    return Status;
}

static ULONGLONG
ReadClusterPState(const J516C_PEP_DOMAIN *Domain)
{
    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(Domain->Base + J516C_CPUFREQ_PSTATE_OFFSET));
}

static ULONGLONG
ReadClusterStatus(const J516C_PEP_DOMAIN *Domain)
{
    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(Domain->Base + J516C_CPUFREQ_STATUS_OFFSET));
}

static VOID
WriteClusterPState(const J516C_PEP_DOMAIN *Domain, ULONGLONG Value)
{
    WRITE_REGISTER_ULONG64(
        (volatile ULONG64 *)(Domain->Base + J516C_CPUFREQ_PSTATE_OFFSET), Value);
}

/* Bounded register transition; caller holds Domain->Lock. */
static NTSTATUS
ApplyDomainPStateLocked(ULONG DomainIndex, ULONG DesiredState)
{
    J516C_PEP_DOMAIN *d = &gDomains[DomainIndex];
    ULONGLONG reg;
    uint64_t nextReg = 0;
    uint32_t curState = 0;
    ULONG spin;

    if (d->Base == NULL)
        return STATUS_DEVICE_NOT_READY;

    reg = ReadClusterPState(d);
    for (spin = 0; (reg & J516C_PSTATE_BUSY_BIT) != 0 && spin < J516C_PSTATE_TIMEOUT_US; spin++) {
        KeStallExecutionProcessor(1);
        reg = ReadClusterPState(d);
    }
    if ((reg & J516C_PSTATE_BUSY_BIT) != 0)
        return STATUS_IO_TIMEOUT;

    if (J516cCpuFreqDecodePState(reg, &curState) && curState == DesiredState) {
        InterlockedExchange(&d->CurrentState, (LONG)DesiredState);
        return STATUS_SUCCESS;
    }

    if (!J516cCpuFreqEncodePState(DomainIndex, reg, DesiredState, &nextReg))
        return STATUS_INVALID_PARAMETER;

    WriteClusterPState(d, nextReg);

    for (spin = 0; spin < J516C_PSTATE_TIMEOUT_US; spin++) {
        reg = ReadClusterPState(d);
        if ((reg & J516C_PSTATE_BUSY_BIT) == 0)
            break;
        KeStallExecutionProcessor(1);
    }
    if ((reg & J516C_PSTATE_BUSY_BIT) != 0)
        return STATUS_IO_TIMEOUT;

    if (!J516cCpuFreqDecodePState(reg, &curState) || curState != DesiredState)
        return STATUS_IO_DEVICE_ERROR;

    InterlockedExchange(&d->CurrentState, (LONG)DesiredState);
    return STATUS_SUCCESS;
}

static ULONG
ReadDomainGrantedState(ULONG DomainIndex)
{
    J516C_PEP_DOMAIN *d = &gDomains[DomainIndex];
    uint32_t state = 0;

    if (d->Base != NULL) {
        if (J516cCpuFreqDecodeStatusCurPs(ReadClusterStatus(d), &state) &&
            state >= d->MinState && state <= d->MaxState) {
            InterlockedExchange(&d->CurrentState, (LONG)state);
            return state;
        }
        if (J516cCpuFreqDecodePState(ReadClusterPState(d), &state) &&
            state >= d->MinState && state <= d->MaxState) {
            InterlockedExchange(&d->CurrentState, (LONG)state);
            return state;
        }
    }
    return (ULONG)InterlockedCompareExchange(&d->CurrentState, 0, 0);
}

static BOOLEAN
PepDeviceNotify(ULONG Notification, PVOID Data)
{
    uint32_t uid = 0;
    uint32_t domain = 0;

    if (Data == NULL)
        return FALSE;

    if (Notification == PEP_DPM_PREPARE_DEVICE) {
        PPEP_PREPARE_DEVICE p = (PPEP_PREPARE_DEVICE)Data;
        p->DeviceAccepted = J516cCpuFreqIdentifyAcpiProcessor(
            (const uint16_t *)p->DeviceId->Buffer,
            p->DeviceId->Length / sizeof(WCHAR), &uid, &domain) ? TRUE : FALSE;
        return TRUE;
    }
    if (Notification == PEP_DPM_ABANDON_DEVICE) {
        PPEP_ABANDON_DEVICE p = (PPEP_ABANDON_DEVICE)Data;
        p->DeviceAccepted = J516cCpuFreqIdentifyAcpiProcessor(
            (const uint16_t *)p->DeviceId->Buffer,
            p->DeviceId->Length / sizeof(WCHAR), &uid, &domain) ? TRUE : FALSE;
        return TRUE;
    }
    if (Notification == PEP_DPM_REGISTER_DEVICE) {
        PPEP_REGISTER_DEVICE_V2 p = (PPEP_REGISTER_DEVICE_V2)Data;
        p->DeviceAccepted = PepDeviceNotAccepted;
        p->DeviceHandle = NULL;
        if (!J516cCpuFreqIdentifyAcpiProcessor(
                (const uint16_t *)p->DeviceId->Buffer,
                p->DeviceId->Length / sizeof(WCHAR), &uid, &domain) ||
            uid >= J516C_CPUFREQ_MAX_CPUS) {
            return TRUE;
        }
        gCpus[uid].Domain = domain;
        gCpus[uid].KernelHandle = p->KernelHandle;
        if (!gCpus[uid].Registered) {
            gCpus[uid].Registered = TRUE;
            InterlockedIncrement(&gRegisteredProcessors);
        }
        p->DeviceHandle = (PEPHANDLE)&gCpus[uid];
        p->DeviceAccepted = PepDeviceAccepted;
        return TRUE;
    }
    if (Notification == PEP_DPM_WORK) {
        ((PPEP_WORK)Data)->NeedWork = FALSE;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN
PepProcessorNotify(PEPHANDLE Handle, ULONG Notification, PVOID Data)
{
    ULONG_PTR first = (ULONG_PTR)gCpus;
    ULONG_PTR at = (ULONG_PTR)Handle;
    J516C_PEP_CPU *cpu;
    J516C_PEP_DOMAIN *d;

    if (Notification < 64u)
        InterlockedIncrement64(&gNotifications[Notification]);
    if (Data == NULL)
        return FALSE;

    if (Notification == PEP_NOTIFY_PPM_QUERY_PLATFORM_STATES) {
        ((PPEP_PPM_QUERY_PLATFORM_STATES)Data)->PlatformStateCount = 0;
        return TRUE;
    }
    if (Notification == PEP_NOTIFY_PPM_QUERY_VETO_REASONS) {
        ((PPEP_PPM_QUERY_VETO_REASONS)Data)->VetoReasonCount = 0;
        return TRUE;
    }
    if (Notification == PEP_NOTIFY_PPM_QUERY_COORDINATED_STATES) {
        ((PPEP_PPM_QUERY_COORDINATED_STATES)Data)->Count = 0;
        return TRUE;
    }
    if (Notification == PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO) {
        PPEP_PPM_QUERY_DOMAIN_INFO p = (PPEP_PPM_QUERY_DOMAIN_INFO)Data;
        if (p->DomainId >= J516C_CPUFREQ_DOMAIN_COUNT)
            return FALSE;
        p->CoordinationType = PROCESSOR_DOMAIN_COORDINATION_SW_ANY;
        p->IdleProcessorsDiscounted = TRUE;
        p->SchedulerDirectedTransitionsSupported = TRUE;
        p->AffinitizePerfSet = FALSE;
        p->WorstCaseTransitionLatency = 54;
        p->WorstCaseTransitionOverhead = 25;
        return TRUE;
    }

    if (at < first || at - first >= sizeof(gCpus) ||
        ((at - first) % sizeof(J516C_PEP_CPU)) != 0) {
        return FALSE;
    }
    cpu = (J516C_PEP_CPU *)Handle;
    if (!cpu->Registered || cpu->Domain >= J516C_CPUFREQ_DOMAIN_COUNT)
        return FALSE;
    d = &gDomains[cpu->Domain];

    switch (Notification) {
    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {
        PPEP_PPM_QUERY_CAPABILITIES p = (PPEP_PPM_QUERY_CAPABILITIES)Data;
        RtlZeroMemory(p, sizeof(*p));
        p->FeedbackCounterCount = 2;
        p->IdleStateCount = gDeepWfiSupported ? 2u : 1u;
        p->PerformanceStatesSupported = TRUE;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2: {
        PPEP_PPM_QUERY_IDLE_STATES_V2 p = (PPEP_PPM_QUERY_IDLE_STATES_V2)Data;
        PPEP_PROCESSOR_IDLE_STATE_V2 states = &p->IdleStates[0];
        ULONG needed = gDeepWfiSupported ? 2u : 1u;
        if (p->Count < needed)
            return FALSE;
        RtlZeroMemory(states, needed * sizeof(*states));
        /* C1: Shallow clock-gated WFI (zero EL2 traps for short idle intervals). */
        states[0].Interruptible = 1u;
        states[0].CacheCoherent = 1u;
        states[0].ThreadContextRetained = 1u;
        states[0].CStateType = 0u;
        states[0].WakesSpuriously = 0u;
        states[0].PlatformOnly = 0u;
        states[0].Autonomous = 0u;
        states[0].Latency = 0u;             /* Shallowest WFI fallback state */
        states[0].BreakEvenDuration = 0u;
        if (gDeepWfiSupported) {
            /* C2: Deep retention WFI (CYC_OVRD WFI_MODE=3 via Aura EL2 HVC).
             * Unlocks T6031 P21 (4056 MHz) / E6 (2568 MHz) cluster turbo when
             * sibling cores in the cluster sleep. Latency/BreakEven in 100ns units. */
            states[1].Interruptible = 1u;
            states[1].CacheCoherent = 1u;
            states[1].ThreadContextRetained = 1u;
            states[1].CStateType = 0u;
            states[1].WakesSpuriously = 0u;
            states[1].PlatformOnly = 0u;
            states[1].Autonomous = 0u;
            states[1].Latency = 150u;           /* 15 us */
            states[1].BreakEvenDuration = 300u; /* 30 us */
        }
        return TRUE;
    }
    case PEP_NOTIFY_PPM_QUERY_PROCESSOR_STATE_NAME: {
        static const WCHAR kC1Name[] = L"C1 WFI";
        static const WCHAR kC2Name[] = L"C2 Deep WFI";
        PPEP_PPM_QUERY_STATE_NAME p = (PPEP_PPM_QUERY_STATE_NAME)Data;
        const WCHAR *src;
        USHORT needed;
        if (p->StateIndex == 0u) {
            src = kC1Name;
            needed = (USHORT)(sizeof(kC1Name) / sizeof(WCHAR));
        } else if (gDeepWfiSupported && p->StateIndex == 1u) {
            src = kC2Name;
            needed = (USHORT)(sizeof(kC2Name) / sizeof(WCHAR));
        } else {
            return FALSE;
        }
        if (p->Name == NULL || p->NameSize < needed) {
            p->NameSize = needed;
            return TRUE;
        }
        RtlCopyMemory(p->Name, src, needed * sizeof(WCHAR));
        p->NameSize = needed;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_TEST_IDLE_STATE: {
        PPEP_PPM_TEST_IDLE_STATE p = (PPEP_PPM_TEST_IDLE_STATE)Data;
        ULONG maxIdle = gDeepWfiSupported ? 1u : 0u;
        if (p->ProcessorState <= maxIdle &&
            p->PlatformState == PEP_PLATFORM_IDLE_STATE_NONE) {
            p->VetoReason = PEP_IDLE_VETO_NONE;
            return TRUE;
        }
        return FALSE;
    }
    case PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE: {
        PPEP_PPM_IDLE_EXECUTE p = (PPEP_PPM_IDLE_EXECUTE)Data;
        ULONG maxIdle = gDeepWfiSupported ? 1u : 0u;
        if (p->ProcessorState <= maxIdle &&
            p->PlatformState == PEP_PLATFORM_IDLE_STATE_NONE) {
            p->Status = STATUS_SUCCESS;
            return TRUE;
        }
        p->Status = STATUS_NOT_SUPPORTED;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_IDLE_EXECUTE: {
        PPEP_PPM_IDLE_EXECUTE p = (PPEP_PPM_IDLE_EXECUTE)Data;
        if (p->ProcessorState == 0u &&
            p->PlatformState == PEP_PLATFORM_IDLE_STATE_NONE) {
            __asm__ volatile("dsb sy\n\twfi" ::: "memory");
            InterlockedIncrement64(&gIdleExecutes);
            p->Status = STATUS_SUCCESS;
            return TRUE;
        }
        if (gDeepWfiSupported && p->ProcessorState == 1u &&
            p->PlatformState == PEP_PLATFORM_IDLE_STATE_NONE) {
            ExecuteAuraDeepWfi();
            InterlockedIncrement64(&gDeepIdleExecutes);
            InterlockedIncrement64(&gIdleExecutes);
            p->Status = STATUS_SUCCESS;
            return TRUE;
        }
        p->Status = STATUS_NOT_SUPPORTED;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_IDLE_COMPLETE:
        return TRUE;
    case PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED:
        ((PPEP_PPM_IS_PROCESSOR_HALTED)Data)->Halted = FALSE;
        return TRUE;
    case PEP_NOTIFY_PPM_INITIATE_WAKE:
        ((PPEP_PPM_INITIATE_WAKE)Data)->NeedInterruptForCompletion = FALSE;
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS: {
        PPEP_PPM_QUERY_FEEDBACK_COUNTERS p =
            (PPEP_PPM_QUERY_FEEDBACK_COUNTERS)Data;
        PPEP_PROCESSOR_FEEDBACK_COUNTER counters;
        ULONG nominalMhz;

        if (p->Count != 2)
            return FALSE;
        counters = p->Counters;
        RtlZeroMemory(counters, 2 * sizeof(*counters));
        nominalMhz = J516cCpuFreqStateMhz(cpu->Domain, d->MaxState);
        counters[0].Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        counters[0].Counter = PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        counters[0].NominalRate = nominalMhz;
        counters[1].Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        counters[1].Counter = PROCESSOR_FEEDBACK_COUNTER_PERFORMANCE;
        counters[1].NominalRate = nominalMhz;
        return nominalMhz != 0;
    }
    case PEP_NOTIFY_PPM_FEEDBACK_READ: {
        PPEP_PPM_FEEDBACK_READ p = (PPEP_PPM_FEEDBACK_READ)Data;
        ULONG curState;
        ULONG curMhz;

        if (p->CounterIndex > 1)
            return FALSE;
        curState = ReadDomainGrantedState(cpu->Domain);
        if (curState < d->MinState || curState > d->MaxState)
            return FALSE;
        curMhz = J516cCpuFreqStateMhz(cpu->Domain, curState);
        p->InstantaneousValue = curMhz;
        return p->InstantaneousValue != 0;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {
        PPEP_PPM_PERF_CONSTRAINTS p = (PPEP_PPM_PERF_CONSTRAINTS)Data;
        ULONG cap = (ULONG)InterlockedCompareExchange(&d->ThermalMaxState, 0, 0);
        if (cap < d->MinState || cap > d->MaxState)
            cap = d->MaxState;
        p->GuaranteedPerformanceLimit = J516cCpuFreqStateMhz(cpu->Domain, cap);
        p->LimitReasons =
            (cap < d->MaxState) ? PERFORMANCE_LIMIT_THERMAL : 0u;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_PERF_CHECK_COMPLETE:
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
        PPEP_PPM_QUERY_PERF_CAPABILITIES p =
            (PPEP_PPM_QUERY_PERF_CAPABILITIES)Data;
        ULONG maxMhz = J516cCpuFreqStateMhz(cpu->Domain, d->MaxState);
        ULONG lowestNonlinearState =
            J516cCpuFreqDomainLowestNonlinearState(cpu->Domain);
        p->HighestPerformance = maxMhz;
        p->NominalPerformance = maxMhz;
        p->LowestNonlinearPerformance =
            J516cCpuFreqStateMhz(cpu->Domain, lowestNonlinearState);
        p->LowestPerformance = J516cCpuFreqStateMhz(cpu->Domain, d->MinState);
        p->DomainId = cpu->Domain;
        p->DomainMembers = d->Members;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_PERF_SET: {
        PPEP_PPM_PERF_SET p = (PPEP_PPM_PERF_SET)Data;
        ULONG minMhz = J516cCpuFreqStateMhz(cpu->Domain, d->MinState);
        ULONG maxMhz = J516cCpuFreqStateMhz(cpu->Domain, d->MaxState);
        ULONG loMhz = p->MinimumPerformance;
        ULONG hiMhz = p->MaximumPerformance;
        ULONG wantMhz = p->DesiredPerformance;
        ULONG desiredState;
        NTSTATUS st;

        if (loMhz < minMhz)
            loMhz = minMhz;
        if (hiMhz > maxMhz)
            hiMhz = maxMhz;
        if (hiMhz < minMhz)
            hiMhz = minMhz;
        if (loMhz > hiMhz)
            loMhz = hiMhz;
        if (wantMhz < loMhz)
            wantMhz = loMhz;
        if (wantMhz > hiMhz)
            wantMhz = hiMhz;

        desiredState = J516cCpuFreqMhzToNearestState(cpu->Domain, wantMhz);
        if (desiredState < d->MinState)
            desiredState = d->MinState;
        if (desiredState > d->MaxState)
            desiredState = d->MaxState;

        {
            KIRQL oldIrql;
            ULONG thermalCap;
            ULONG targetState;

            KeAcquireSpinLock(&d->Lock, &oldIrql);
            d->LastDesiredState = desiredState;
            thermalCap =
                (ULONG)InterlockedCompareExchange(&d->ThermalMaxState, 0, 0);
            if (thermalCap < d->MinState || thermalCap > d->MaxState)
                thermalCap = d->MaxState;
            targetState =
                desiredState > thermalCap ? thermalCap : desiredState;
            InterlockedIncrement64(&d->Requests);
            st = ApplyDomainPStateLocked(cpu->Domain, targetState);
            d->LastStatus = st;
            if (!NT_SUCCESS(st))
                InterlockedIncrement64(&d->Failures);
            KeReleaseSpinLock(&d->Lock, oldIrql);
        }
        return NT_SUCCESS(st);
    }
    case PEP_NOTIFY_PPM_QUERY_PERF_EPP_SUPPORT:
        ((PPEP_PPM_QUERY_PERF_EPP_SUPPORT)Data)->EnergyPerformancePreferenceSupported = FALSE;
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_AUTONOMOUS_SUPPORT:
        ((PPEP_PPM_QUERY_PERF_AUTONOMOUS_SUPPORT)Data)->AutonomousCapability =
            PROCESSOR_AUTONOMOUS_CAPABILITY_UNSUPPORTED;
        return TRUE;
    default:
        return FALSE;
    }
}

/* -- Passive SMC thermal monitor thread ------------------------------------ */

static BOOLEAN
SmcReadTempDeciC(PFILE_OBJECT FileObj, PDEVICE_OBJECT DevObj,
                 const char Key[4], int32_t *OutDeciC)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    IO_STATUS_BLOCK iosb;
    KEVENT evt;
    PIRP irp;
    NTSTATUS status;
    uint32_t bits;

    RtlZeroMemory(&inBuf, sizeof(inBuf));
    RtlZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    inBuf.Key[0] = (UCHAR)Key[0];
    inBuf.Key[1] = (UCHAR)Key[1];
    inBuf.Key[2] = (UCHAR)Key[2];
    inBuf.Key[3] = (UCHAR)Key[3];
    inBuf.Size = 4u;

    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(
        IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
        DevObj, &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf),
        FALSE, &evt, &iosb);
    if (irp == NULL)
        return FALSE;

    IoGetNextIrpStackLocation(irp)->FileObject = FileObj;
    status = IoCallDriver(DevObj, irp);
    if (status == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (!NT_SUCCESS(status) || outBuf.Size < 4u)
        return FALSE;

    bits = (uint32_t)outBuf.Data[0] |
           ((uint32_t)outBuf.Data[1] << 8) |
           ((uint32_t)outBuf.Data[2] << 16) |
           ((uint32_t)outBuf.Data[3] << 24);
    return J516cSmcFloatBitsToDeciC(bits, OutDeciC) ? TRUE : FALSE;
}

static VOID
ThermalMonitorThread(PVOID Context)
{
    /* Verified T6031 SMC die-temperature keys (AppleSmcGpio.c). */
    static const char kDieKeys[10][4] = {
        { 'T', 'f', '0', '6' }, { 'T', 'f', '1', '6' },
        { 'T', 'f', '2', '6' }, { 'T', 'f', '3', '6' },
        { 'T', 'f', '4', '6' }, { 'T', 'g', '0', '4' },
        { 'T', 'g', '0', 'C' }, { 'T', 'g', '1', '6' },
        { 'T', 'g', '2', '1' }, { 'T', 'g', '3', '3' },
    };
    HANDLE smcHandle = NULL;
    PFILE_OBJECT smcFile = NULL;
    PDEVICE_OBJECT smcDev = NULL;
    LARGE_INTEGER delay;

    UNREFERENCED_PARAMETER(Context);
    J516cThermalInit(&gThermal);

    /* Wait 10 s after boot before probing SMC (AppleSmcGpio loads in PnP). */
    delay.QuadPart = -10LL * 1000LL * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);

    for (;;) {
        if (smcHandle == NULL) {
            PZZWSTR links = NULL;
            if (NT_SUCCESS(IoGetDeviceInterfaces(
                    &kAppleSmcInterfaceGuid, NULL, 0u, &links)) &&
                links != NULL && links[0] != L'\0') {
                UNICODE_STRING path;
                OBJECT_ATTRIBUTES oa;
                IO_STATUS_BLOCK iosb;
                RtlInitUnicodeString(&path, links);
                InitializeObjectAttributes(
                    &oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                    NULL, NULL);
                if (NT_SUCCESS(ZwCreateFile(
                        &smcHandle, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE,
                        &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                        FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0u))) {
                    if (NT_SUCCESS(ObReferenceObjectByHandle(
                            smcHandle, 0, *IoFileObjectType, KernelMode,
                            (PVOID *)&smcFile, NULL))) {
                        smcDev = IoGetRelatedDeviceObject(smcFile);
                        InterlockedExchange(&gSmcConnected, 1);
                    } else {
                        ZwClose(smcHandle);
                        smcHandle = NULL;
                    }
                }
            }
            if (links != NULL)
                ExFreePool(links);
        }

        if (smcHandle != NULL && smcFile != NULL && smcDev != NULL) {
            int32_t maxDie = 0;
            int32_t val = 0;
            ULONG okCount = 0;
            ULONG i;

            for (i = 0; i < 10u; i++) {
                if (SmcReadTempDeciC(smcFile, smcDev, kDieKeys[i], &val)) {
                    if (val > maxDie)
                        maxDie = val;
                    okCount++;
                }
            }

            if (okCount == 0u) {
                ObDereferenceObject(smcFile);
                ZwClose(smcHandle);
                smcFile = NULL;
                smcDev = NULL;
                smcHandle = NULL;
                InterlockedExchange(&gSmcConnected, 0);
            } else {
                BOOLEAN changed = J516cThermalUpdate(&gThermal, maxDie);
                InterlockedIncrement(&gSmcPolls);
                InterlockedExchange(&gDieDeciC, maxDie);
                InterlockedExchange(&gThermalLevel, (LONG)gThermal.Level);
                if (changed && gThermal.Level > J516cThermalNormal)
                    InterlockedIncrement(&gThermalThrottleEvents);

                for (i = 0; i < J516C_CPUFREQ_DOMAIN_COUNT; i++) {
                    ULONG cap = gThermal.MaxState[i];
                    ULONG prevCap = (ULONG)InterlockedExchange(
                        &gDomains[i].ThermalMaxState, (LONG)cap);
                    ULONG cur = ReadDomainGrantedState(i);
                    KIRQL oldIrql;

                    if (cur > cap || cap > prevCap) {
                        KeAcquireSpinLock(&gDomains[i].Lock, &oldIrql);
                        cur = ReadDomainGrantedState(i);
                        if (cur > cap) {
                            (VOID)ApplyDomainPStateLocked(i, cap);
                        } else if (cap > prevCap) {
                            ULONG desired = gDomains[i].LastDesiredState;
                            ULONG target;

                            if (desired < gDomains[i].MinState ||
                                desired > gDomains[i].MaxState) {
                                desired = gDomains[i].MaxState;
                            }
                            target = desired < cap ? desired : cap;
                            if (target > cur)
                                (VOID)ApplyDomainPStateLocked(i, target);
                        }
                        KeReleaseSpinLock(&gDomains[i].Lock, oldIrql);
                    }
                }
            }
        }

        delay.QuadPart = -1LL * 1000LL * 10000LL; /* 1 s cadence */
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
}

/* -- Control device for status queries (\\.\AuroraCpuFreq) ----------------- */

static NTSTATUS
PepControlDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (s->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        if (s->Parameters.DeviceIoControl.IoControlCode !=
            IOCTL_APPLE_CPUFREQ_J516C_PEP_STATUS) {
            status = STATUS_INVALID_DEVICE_REQUEST;
        } else if (s->Parameters.DeviceIoControl.OutputBufferLength <
                   sizeof(APPLE_CPUFREQ_J516C_PEP_STATUS)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            APPLE_CPUFREQ_J516C_PEP_STATUS *out =
                (APPLE_CPUFREQ_J516C_PEP_STATUS *)Irp->AssociatedIrp.SystemBuffer;
            ULONG i;

            RtlZeroMemory(out, sizeof(*out));
            out->Version = 2u;
            out->Domains = J516C_CPUFREQ_DOMAIN_COUNT;
            out->RegisteredProcessors =
                (ULONG)InterlockedCompareExchange(&gRegisteredProcessors, 0, 0);
            out->RegistrationStatus = (ULONG)gRegistrationStatus;
            out->ThermalLevel =
                (ULONG)InterlockedCompareExchange(&gThermalLevel, 0, 0);
            out->DieDeciC = InterlockedCompareExchange(&gDieDeciC, 0, 0);
            out->SmcPolls = (ULONG)InterlockedCompareExchange(&gSmcPolls, 0, 0);
            out->SmcConnected =
                (ULONG)InterlockedCompareExchange(&gSmcConnected, 0, 0);
            out->ThermalThrottleEvents =
                (ULONG)InterlockedCompareExchange(&gThermalThrottleEvents, 0, 0);
            out->IdleStatesAdvertised = gDeepWfiSupported ? 2u : 1u;
            out->IdleExecutes =
                (ULONGLONG)InterlockedCompareExchange64(&gIdleExecutes, 0, 0);
            for (i = 0; i < 64u; i++) {
                out->Notifications[i] =
                    (ULONGLONG)InterlockedCompareExchange64(&gNotifications[i], 0, 0);
            }
            for (i = 0; i < J516C_CPUFREQ_DOMAIN_COUNT; i++) {
                J516C_PEP_DOMAIN *d = &gDomains[i];
                ULONG cur = ReadDomainGrantedState(i);
                uint32_t cmdState = 0;
                KIRQL oldIrql;

                if (d->Base != NULL)
                    (VOID)J516cCpuFreqDecodePState(ReadClusterPState(d), &cmdState);

                KeAcquireSpinLock(&d->Lock, &oldIrql);
                out->Domain[i].MinimumState = d->MinState;
                out->Domain[i].MaximumState = d->MaxState;
                out->Domain[i].ThermalMaxState =
                    (ULONG)InterlockedCompareExchange(&d->ThermalMaxState, 0, 0);
                out->Domain[i].Members = d->Members;
                out->Domain[i].CurrentState = cur;
                out->Domain[i].DesiredState = cmdState;
                out->Domain[i].CurrentMhz = J516cCpuFreqStateMhz(i, cur);
                out->Domain[i].MaxMhz = J516cCpuFreqStateMhz(i, d->MaxState);
                out->Domain[i].LastStatus = (ULONG)d->LastStatus;
                out->Domain[i].Requests = (ULONGLONG)d->Requests;
                out->Domain[i].Failures = (ULONGLONG)d->Failures;
                KeReleaseSpinLock(&d->Lock, oldIrql);
            }
            info = sizeof(*out);
        }
    } else if (s->MajorFunction != IRP_MJ_CREATE &&
               s->MajorFunction != IRP_MJ_CLOSE) {
        status = STATUS_INVALID_DEVICE_REQUEST;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static VOID
UnmapDomains(VOID)
{
    ULONG i;

    for (i = 0; i < J516C_CPUFREQ_DOMAIN_COUNT; i++) {
        if (gDomains[i].Base != NULL) {
            MmUnmapIoSpace((PVOID)gDomains[i].Base, J516C_CPUFREQ_PAGE_SIZE);
            gDomains[i].Base = NULL;
        }
    }
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    static const ULONGLONG kDomainPa[J516C_CPUFREQ_DOMAIN_COUNT] = {
        J516C_CPUFREQ_ECPU0_BASE_PA,
        J516C_CPUFREQ_PCPU0_BASE_PA,
        J516C_CPUFREQ_PCPU1_BASE_PA,
    };
    static const GUID kDevCls = {
        0x5a4c1b7eu, 0x912du, 0x4e81u,
        { 0xa3u, 0x19u, 0x62u, 0xd4u, 0x7fu, 0x05u, 0x16u, 0xc0u }
    };
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING devName;
    UNICODE_STRING sddl;
    PDEVICE_OBJECT devObj = NULL;
    PEP_INFORMATION pepInfo;
    HANDLE threadHandle = NULL;
    NTSTATUS status;
    ULONG i;

    InitializeObjectAttributes(
        &oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&gEntryTrace, KEY_SET_VALUE, &oa)))
        gEntryTrace = NULL;
    EntryTraceWrite(1u, STATUS_PENDING);

    /* Map and validate all 3 T6031 cluster DVFS pages before registering PEP. */
    for (i = 0; i < J516C_CPUFREQ_DOMAIN_COUNT; i++) {
        PHYSICAL_ADDRESS pa;
        ULONGLONG reg;
        uint32_t state = 0;

        KeInitializeSpinLock(&gDomains[i].Lock);
        gDomains[i].MinState = J516cCpuFreqDomainMinState(i);
        gDomains[i].MaxState = J516cCpuFreqDomainMaxState(i);
        gDomains[i].ThermalMaxState = (LONG)gDomains[i].MaxState;
        gDomains[i].Members = J516cCpuFreqDomainMembers(i);
        gDomains[i].LastStatus = STATUS_SUCCESS;

        pa.QuadPart = (LONGLONG)kDomainPa[i];
        gDomains[i].Base = (volatile PUCHAR)MmMapIoSpaceEx(
            pa, J516C_CPUFREQ_PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (gDomains[i].Base == NULL) {
            UnmapDomains();
            return EntryTraceDone(2u, STATUS_INSUFFICIENT_RESOURCES);
        }
        reg = ReadClusterPState(&gDomains[i]);
        {
            ULONG spin;
            for (spin = 0; (reg & J516C_PSTATE_BUSY_BIT) != 0 && spin < J516C_PSTATE_TIMEOUT_US; spin++) {
                KeStallExecutionProcessor(1);
                reg = ReadClusterPState(&gDomains[i]);
            }
        }
        if ((reg & J516C_PSTATE_BUSY_BIT) != 0 ||
            !J516cCpuFreqDecodePState(reg, &state) ||
            state < 1u || state > gDomains[i].MaxState) {
            UnmapDomains();
            return EntryTraceDone(3u, STATUS_DEVICE_DATA_ERROR);
        }
        if (state < gDomains[i].MinState)
            state = gDomains[i].MinState;
        gDomains[i].CurrentState = (LONG)state;
        gDomains[i].LastDesiredState = state;
    }

    RtlInitUnicodeString(&devName, L"\\Device\\AuroraCpuFreq");
    RtlInitUnicodeString(&gLinkName, L"\\DosDevices\\AuroraCpuFreq");
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;AU)");
    status = IoCreateDeviceSecure(
        DriverObject, 0, &devName, 0x8a31u, FILE_DEVICE_SECURE_OPEN,
        FALSE, &sddl, &kDevCls, &devObj);
    if (!NT_SUCCESS(status)) {
        UnmapDomains();
        return EntryTraceDone(4u, status);
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = PepControlDispatch;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = PepControlDispatch;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = PepControlDispatch;

    status = IoCreateSymbolicLink(&gLinkName, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(devObj);
        UnmapDomains();
        return EntryTraceDone(5u, status);
    }

    RtlZeroMemory(&pepInfo, sizeof(pepInfo));
    pepInfo.Version = PEP_INFORMATION_VERSION;
    pepInfo.Size = sizeof(pepInfo);
    pepInfo.AcceptDeviceNotification = PepDeviceNotify;
    pepInfo.AcceptProcessorNotification = PepProcessorNotify;
    RtlZeroMemory(&gKernelInfo, sizeof(gKernelInfo));
    gKernelInfo.Version = PEP_KERNEL_INFORMATION_VERSION;
    gKernelInfo.Size = sizeof(gKernelInfo);

    {
        ULONGLONG caps = QueryAuraHvCaps();
        gDeepWfiSupported =
            ((caps & HV_AURA_CAP_VALID) != 0ULL &&
             (caps & HV_AURA_CAP_DEEP_WFI) != 0ULL) ? TRUE : FALSE;
    }

    EntryTraceWrite(6u, STATUS_PENDING);
    gRegistrationStatus = PoFxRegisterPlugin(&pepInfo, &gKernelInfo);
    if (!NT_SUCCESS(gRegistrationStatus)) {
        IoDeleteSymbolicLink(&gLinkName);
        IoDeleteDevice(devObj);
        UnmapDomains();
        return EntryTraceDone(6u, gRegistrationStatus);
    }

    /* Best-effort passive SMC thermal monitor thread. */
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(
            &threadHandle, THREAD_ALL_ACCESS, &oa, NULL, NULL,
            ThermalMonitorThread, NULL))) {
        ZwClose(threadHandle);
    }

    DriverObject->DriverUnload = NULL;
    devObj->Flags |= DO_BUFFERED_IO;
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    return EntryTraceDone(7u, STATUS_SUCCESS);
}
