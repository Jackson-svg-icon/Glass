/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_IOCTL_H
#define NTASI_APPLE_AOP_IOCTL_H

/*
 * AppleAopAudio private IOCTL surface.
 *
 * The point of this surface is evidence.  Every open question this driver
 * cannot settle offline -- above all "was the AOP already running when Windows
 * started?" and "is aop_dart translating or bypassing?" -- is answered by a
 * register read that PrepareHardware performs and publishes here, so one boot
 * produces the answer whether or not the audio endpoint ever works.
 *
 * There is deliberately no IOCTL that writes a register, starts DMA, or
 * changes the boot policy.  The boot policy lives in the service's registry
 * key (BootPolicy) and is read once, in AddDevice.
 */

#ifndef CTL_CODE
#include <devioctl.h>
#endif

#define NTASI_AOP_DEVICE_TYPE 0x8A12u

/* Read the whole per-boot telemetry block (NTASI_AOP_TELEMETRY_REPORT). */
#define IOCTL_NTASI_AOP_GET_TELEMETRY                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Re-read the volatile hardware state (ADMAC residue/ring/interrupt status and
 * the DART's per-stream TCR) and return a fresh telemetry block.  Pure reads.
 */
#define IOCTL_NTASI_AOP_REFRESH_STATE                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Return the PDM parameter set the driver is actually using, including where
 * it came from (ACPI APDM buffer or the compiled-in J414s fallback) and the
 * tap count it validated against filterLengths.
 */
#define IOCTL_NTASI_AOP_GET_PDM_PARAMS                                                   \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define NTASI_AOP_TELEMETRY_VERSION 1u

/* Mirrors enum ntasi_aop_boot_mode / _reason so a verifier needs no header. */
#define NTASI_AOP_TELEMETRY_BOOT_ATTACH 0u
#define NTASI_AOP_TELEMETRY_BOOT_COLD   1u
#define NTASI_AOP_TELEMETRY_BOOT_REFUSE 2u

/* Why the capture data path is or is not available.  Fail-closed reasons. */
typedef enum _NTASI_AOP_DATAPATH_STATE {
    NtasiAopDataPathUnknown = 0,
    NtasiAopDataPathBypass = 1,        /* aop_dart streams bypass: DVA == PA  */
    NtasiAopDataPathBlockedTranslate = 2, /* DART is translating; refused     */
    NtasiAopDataPathBlockedStreamOff = 3, /* neither translate nor bypass     */
    NtasiAopDataPathBlockedParams = 4,    /* PARAMS did not match T8110/16 KiB */
    NtasiAopDataPathBlockedNoDart = 5,    /* DART window absent                */
} NTASI_AOP_DATAPATH_STATE;

typedef struct _NTASI_AOP_TELEMETRY_REPORT {
    ULONG Version;              /* NTASI_AOP_TELEMETRY_VERSION */
    ULONG Size;                 /* sizeof(NTASI_AOP_TELEMETRY_REPORT) */

    /*
     * THE ONE-SHOT MEASUREMENT (AppleAopBootCore.h).  All five are pure reads
     * taken before anything is written, in this order.
     */
    ULONG CpuControl;           /* ASC  + 0x44                          */
    ULONG I2aControl;           /* MBOX + 0x114                         */
    ULONG A2iControl;           /* MBOX + 0x110                         */
    ULONG BootargsOffset;       /* SRAM + 0x22c                         */
    ULONG BootargsSize;         /* SRAM + 0x230                         */
    ULONG SramLength;           /* length of the mapped SRAM window     */

    ULONG BootMode;             /* NTASI_AOP_TELEMETRY_BOOT_*           */
    ULONG BootReason;           /* enum ntasi_aop_boot_reason           */
    ULONG BootPolicy;           /* enum ntasi_aop_boot_policy as read   */
    UCHAR CpuRunningBefore;     /* CPU_RUN was already set              */
    UCHAR MailboxDirty;         /* IOP had unread messages queued       */
    UCHAR BootargsPlausible;
    UCHAR BootargsPatched;      /* the four T6020 keys were written     */
    ULONG BootargsPatchApplied; /* how many of the four keys landed     */

    /* RTKit */
    ULONG RtkitHelloMinVersion;
    ULONG RtkitHelloMaxVersion;
    ULONG RtkitNegotiatedVersion;
    ULONG RtkitSystemEndpoints; /* bitmap, endpoints < 0x20             */
    ULONG RtkitAppEndpoints;    /* bitmap of (endpoint - 0x20), 0x20..0x3f */
    LONG  RtkitLastError;       /* enum ntasi_asc_result / our own      */
    UCHAR RtkitBooted;
    UCHAR RtkitCrashed;

    /* AFK / EPIC */
    ULONG AudioEndpoint;        /* endpoint that announced "aop-audio"  */
    ULONG AudioChannel;         /* the announce's channel field         */
    ULONG AfkEndpointsStarted;  /* bitmap of (endpoint - 0x20)          */
    UCHAR AudioServiceFound;
    UCHAR AudioAttached;        /* pdm0 + hpai + lpai all attached      */
    UCHAR AudioConfigured;      /* lpai cfg + PDM + decimator accepted  */
    UCHAR AudioLastRetcodeValid;
    ULONG AudioLastRetcode;

    /* aop_dart, all pure reads */
    ULONG DartParams1;
    ULONG DartParams2;
    ULONG DartParams3;
    ULONG DartParams4;
    ULONG DartTcrStreamAop;     /* TCR[0]  */
    ULONG DartTcrStreamAdmac;   /* TCR[10] */
    ULONG DartTtbrStreamAop;
    ULONG DartTtbrStreamAdmac;
    ULONG DataPathState;        /* NTASI_AOP_DATAPATH_STATE */

    /* aop_admac */
    ULONG AdmacImprint;
    ULONG AdmacTxSramSize;
    ULONG AdmacRxSramSize;
    ULONG AdmacChannelResidue;
    ULONG AdmacChannelDescRing;
    ULONG AdmacChannelReportRing;
    ULONG AdmacChannelIntStatus;
    ULONG AdmacIrqIndex;        /* must read back as 2 on this instance */
    ULONG AdmacChannel;         /* must read back as 1                  */

    /* capture plan currently programmed, zero when no stream is running */
    ULONG PlanRate;
    ULONG PlanChannels;
    ULONG PlanPeriodBytes;
    ULONG PlanPeriods;
    ULONG PlanRingBytes;
    ULONG PlanMappedBytes;
    ULONGLONG PlanRingDeviceAddress;

    ULONG StreamState;          /* ACX_STREAM_STATE as last set         */
    ULONGLONG PacketsCompleted;
    ULONG PollTicks;
    ULONG PollOverruns;         /* poll found more than one period done */

    UCHAR CircuitCreated;
    UCHAR HardwareReady;
    UCHAR CaptureAvailable;     /* the data path may actually be armed  */
    UCHAR Reserved0;

    LONG LastError;             /* NTSTATUS as a signed 32-bit value    */
} NTASI_AOP_TELEMETRY_REPORT, *PNTASI_AOP_TELEMETRY_REPORT;

#define NTASI_AOP_IOCTL_COEFF_BYTES 480u

typedef struct _NTASI_AOP_PDM_PARAM_REPORT {
    ULONG Version;
    ULONG Size;

    UCHAR FromAcpi;             /* 1 = APDM buffer, 0 = compiled fallback */
    UCHAR Validated;            /* ntasi_aop_pdm_params_validate passed   */
    UCHAR ChannelCount;
    UCHAR Reserved0;

    ULONG BytesPerSample;
    ULONG ClockSource;
    ULONG PdmFrequency;
    ULONG PdmcFrequency;
    ULONG SlowClockSpeed;
    ULONG FastClockSpeed;
    ULONG ChannelPolaritySelect;
    ULONG ChannelPhaseSelect;
    ULONG FilterLengths;
    ULONG Ratio1;
    ULONG Ratio2;
    ULONG Ratio3;
    ULONG Latency;
    ULONG MicTurnOnTimeMs;
    ULONG MicSettleTimeMs;

    /* The count the platform supplied and the count filterLengths implies. */
    ULONG CoefficientCount;
    ULONG CoefficientCountFromFilterLengths;

    UCHAR Coefficients[NTASI_AOP_IOCTL_COEFF_BYTES];
} NTASI_AOP_PDM_PARAM_REPORT, *PNTASI_AOP_PDM_PARAM_REPORT;

#endif /* NTASI_APPLE_AOP_IOCTL_H */
