/* SPDX-License-Identifier: MIT */
/*
 * Aurora Control -- Native ARM64 Win32 control panel for Apple Silicon on Windows:
 *   - Keyboard Backlight control (slider + presets, synced live with F5/F6)
 *   - Live SMC thermal sensors (SoC, P-core, E-core, GPU, Skin, Battery, SSD)
 *   - Live System Power (PSTR/PDTR watts) & Battery status
 *   - Live CPU Cluster Frequencies & Thermal Throttling status
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <setupapi.h>
#include <shellapi.h>
#include <winioctl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Device interface GUIDs & IOCTLs (matching kernel headers) ----------- */

static const GUID kKblGuid = {
    0x60950781u, 0x5aa4u, 0x40c0u,
    { 0xa3u, 0xfeu, 0xe0u, 0x2du, 0xeeu, 0xe1u, 0x0du, 0x6eu }
};

static const GUID kSmcGuid = {
    0x7f3ea6f2u, 0x96a4u, 0x4c0fu,
    { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u }
};

#define IOCTL_APPLE_KBL_GET_BRIGHTNESS \
    CTL_CODE(0x8a31u, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_KBL_SET_BRIGHTNESS \
    CTL_CODE(0x8a31u, 0x801u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _APPLE_KBL_BRIGHTNESS {
    UINT32 Brightness;
    UINT32 MaxBrightness;
} APPLE_KBL_BRIGHTNESS;

#define IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW 0x480008u
#define APPLE_SMCGPIO_DIAG_VERSION  3u
#define APPLE_SMCGPIO_DIAG_READ_KEY 2u
#define APPLE_SMCGPIO_DIAG_MAX_READ 32u

typedef struct _APPLE_SMCGPIO_DIAG_IN {
    UINT32 Version;
    UINT32 Function;
    UCHAR  Key[4];
    UINT32 Size;
    UINT32 FanIndex;
    UINT32 TargetRpmBits;
} APPLE_SMCGPIO_DIAG_IN;

typedef struct _APPLE_SMCGPIO_DIAG_OUT {
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT64 ShmemAddress;
    UINT32 NotificationCount;
    UINT32 LastResultCode;
    UINT64 ConnectedMask;
    UINT32 Size;
    UCHAR  Data[APPLE_SMCGPIO_DIAG_MAX_READ];
    UINT32 KeySize;
    UCHAR  KeyTypeCode[4];
    UINT32 KeyFlags;
} APPLE_SMCGPIO_DIAG_OUT;

#include "AppleCpuFreqPepIoctl.h"

/* ---- Control IDs & UI styling -------------------------------------------- */

#define ID_SLIDER_KBL    1001
#define ID_BTN_KBL_0     1010
#define ID_BTN_KBL_25    1011
#define ID_BTN_KBL_50    1012
#define ID_BTN_KBL_75    1013
#define ID_BTN_KBL_100   1014
#define ID_TIMER_POLL    2001
#define WM_TRAYICON      (WM_APP + 1)
#define ID_TRAY_SHOW     3001
#define ID_TRAY_EXIT     3002

#define CLR_BG           RGB(24, 26, 32)
#define CLR_CARD         RGB(34, 38, 48)
#define CLR_BORDER       RGB(56, 62, 78)
#define CLR_TEXT         RGB(238, 242, 248)
#define CLR_MUTED        RGB(154, 164, 184)
#define CLR_ACCENT       RGB(88, 166, 255)
#define CLR_OK           RGB(74, 222, 128)
#define CLR_WARN         RGB(251, 191, 36)
#define CLR_HOT          RGB(249, 115, 22)
#define CLR_CRIT         RGB(248, 113, 113)

/* ---- Global state -------------------------------------------------------- */

static HWND gHwnd = NULL;
static HWND gSlider = NULL;
static HBRUSH gBrushBg = NULL;
static HBRUSH gBrushCard = NULL;
static HFONT gFontTitle = NULL;
static HFONT gFontSection = NULL;
static HFONT gFontBody = NULL;
static HFONT gFontBig = NULL;
static HFONT gFontMono = NULL;
static NOTIFYICONDATAW gNid;
static BOOL gTrayAdded = FALSE;
static BOOL gUpdatingSlider = FALSE;

static HANDLE gKblHandle = INVALID_HANDLE_VALUE;
static HANDLE gSmcHandle = INVALID_HANDLE_VALUE;
static HANDLE gCpuHandle = INVALID_HANDLE_VALUE;

typedef struct _TELEMETRY_SNAPSHOT {
    BOOL  KblOk;
    UINT32 KblVal;
    UINT32 KblMax;

    BOOL  SmcOk;
    float TDie;      /* TVD0 */
    float TPcore;    /* Tp00 */
    float TEcore;    /* Te04 */
    float TGpu;      /* Tg04 */
    float TAgx;      /* Ta00 */
    float TSkinL;    /* Ts0P */
    float TSkinR;    /* Ts1P */
    float TBatt;     /* TB0T */
    float TSsd;      /* TH0T */
    float PowerSysW; /* PSTR */
    float PowerDcW;  /* PDTR */

    BOOL  CpuOk;
    APPLE_CPUFREQ_PEP_STATUS Cpu;

    int   BattPct;
    BOOL  OnAc;
} TELEMETRY_SNAPSHOT;

static TELEMETRY_SNAPSHOT gSnap;

/* ---- Hardware I/O helpers ------------------------------------------------ */

static HANDLE
OpenFirstDeviceInterface(const GUID *Guid, DWORD Access)
{
    HDEVINFO info = SetupDiGetClassDevsW(
        Guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifData;
    DWORD reqSize = 0;
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;

    if (info == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    ZeroMemory(&ifData, sizeof(ifData));
    ifData.cbSize = sizeof(ifData);
    if (SetupDiEnumDeviceInterfaces(info, NULL, Guid, 0, &ifData)) {
        SetupDiGetDeviceInterfaceDetailW(info, &ifData, NULL, 0, &reqSize, NULL);
        if (reqSize > sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(
                GetProcessHeap(), HEAP_ZERO_MEMORY, reqSize);
            if (detail != NULL) {
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (SetupDiGetDeviceInterfaceDetailW(
                        info, &ifData, detail, reqSize, NULL, NULL)) {
                    h = CreateFileW(
                        detail->DevicePath, Access,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                }
                HeapFree(GetProcessHeap(), 0, detail);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(info);
    return h;
}

static BOOL
KblEnsureOpen(void)
{
    if (gKblHandle != INVALID_HANDLE_VALUE)
        return TRUE;
    gKblHandle = OpenFirstDeviceInterface(&kKblGuid, GENERIC_READ | GENERIC_WRITE);
    if (gKblHandle == INVALID_HANDLE_VALUE)
        gKblHandle = OpenFirstDeviceInterface(&kKblGuid, GENERIC_READ);
    return gKblHandle != INVALID_HANDLE_VALUE;
}

static BOOL
KblGet(UINT32 *OutVal, UINT32 *OutMax)
{
    APPLE_KBL_BRIGHTNESS b = { 0, 0 };
    DWORD ret = 0;

    if (!KblEnsureOpen())
        return FALSE;
    if (!DeviceIoControl(
            gKblHandle, IOCTL_APPLE_KBL_GET_BRIGHTNESS,
            NULL, 0, &b, sizeof(b), &ret, NULL) || ret < sizeof(b)) {
        CloseHandle(gKblHandle);
        gKblHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    *OutVal = b.Brightness;
    *OutMax = b.MaxBrightness ? b.MaxBrightness : 255u;
    return TRUE;
}

static BOOL
KblSet(UINT32 Val)
{
    APPLE_KBL_BRIGHTNESS b = { Val, 255u };
    DWORD ret = 0;

    if (!KblEnsureOpen())
        return FALSE;
    if (!DeviceIoControl(
            gKblHandle, IOCTL_APPLE_KBL_SET_BRIGHTNESS,
            &b, sizeof(b), &b, sizeof(b), &ret, NULL)) {
        CloseHandle(gKblHandle);
        gKblHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    gSnap.KblOk = TRUE;
    gSnap.KblVal = b.Brightness;
    gSnap.KblMax = b.MaxBrightness ? b.MaxBrightness : 255u;
    return TRUE;
}

static BOOL
SmcReadFloat(const char Key[4], float *OutVal)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    DWORD ret = 0;
    float v = 0.0f;

    if (gSmcHandle == INVALID_HANDLE_VALUE)
        gSmcHandle = OpenFirstDeviceInterface(&kSmcGuid, GENERIC_READ | GENERIC_WRITE);
    if (gSmcHandle == INVALID_HANDLE_VALUE)
        return FALSE;

    ZeroMemory(&inBuf, sizeof(inBuf));
    ZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    memcpy(inBuf.Key, Key, 4);
    inBuf.Size = 4u;

    if (!DeviceIoControl(
            gSmcHandle, IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
            &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf), &ret, NULL)) {
        CloseHandle(gSmcHandle);
        gSmcHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    if (outBuf.Size < 4u)
        return FALSE;
    memcpy(&v, outBuf.Data, 4);
    if (!isfinite(v))
        return FALSE;
    *OutVal = v;
    return TRUE;
}

static void
PollTelemetry(void)
{
    SYSTEM_POWER_STATUS sps;
    DWORD ret = 0;
    UINT32 kVal = 0, kMax = 255u;

    gSnap.KblOk = KblGet(&kVal, &kMax);
    if (gSnap.KblOk) {
        gSnap.KblVal = kVal;
        gSnap.KblMax = kMax;
        if (gSlider != NULL && GetCapture() != gSlider) {
            int pct = (int)((kVal * 100u + (kMax / 2u)) / kMax);
            gUpdatingSlider = TRUE;
            SendMessageW(gSlider, TBM_SETPOS, TRUE, pct);
            gUpdatingSlider = FALSE;
        }
    }

    gSnap.SmcOk = SmcReadFloat("TVD0", &gSnap.TDie);
    if (gSnap.SmcOk) {
        (void)SmcReadFloat("Tp00", &gSnap.TPcore);
        (void)SmcReadFloat("Te04", &gSnap.TEcore);
        (void)SmcReadFloat("Tg04", &gSnap.TGpu);
        (void)SmcReadFloat("Ta00", &gSnap.TAgx);
        (void)SmcReadFloat("Ts0P", &gSnap.TSkinL);
        (void)SmcReadFloat("Ts1P", &gSnap.TSkinR);
        (void)SmcReadFloat("TB0T", &gSnap.TBatt);
        (void)SmcReadFloat("TH0T", &gSnap.TSsd);
        (void)SmcReadFloat("PSTR", &gSnap.PowerSysW);
        (void)SmcReadFloat("PDTR", &gSnap.PowerDcW);
    }

    if (gCpuHandle == INVALID_HANDLE_VALUE) {
        gCpuHandle = CreateFileW(
            L"\\\\.\\AuroraCpuFreq", GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (gCpuHandle != INVALID_HANDLE_VALUE) {
        APPLE_CPUFREQ_PEP_STATUS st;
        ZeroMemory(&st, sizeof(st));
        if (DeviceIoControl(
                gCpuHandle, IOCTL_APPLE_CPUFREQ_PEP_STATUS,
                NULL, 0, &st, sizeof(st), &ret, NULL) &&
            ret >= sizeof(st)) {
            gSnap.CpuOk = TRUE;
            gSnap.Cpu = st;
        } else {
            gSnap.CpuOk = FALSE;
            CloseHandle(gCpuHandle);
            gCpuHandle = INVALID_HANDLE_VALUE;
        }
    } else {
        gSnap.CpuOk = FALSE;
    }

    if (GetSystemPowerStatus(&sps)) {
        gSnap.BattPct = (sps.BatteryLifePercent <= 100) ? (int)sps.BatteryLifePercent : -1;
        gSnap.OnAc = (sps.ACLineStatus == 1);
    } else {
        gSnap.BattPct = -1;
        gSnap.OnAc = FALSE;
    }

    if (gTrayAdded) {
        if (gSnap.SmcOk) {
            swprintf(gNid.szTip, 128, L"Aurora Control | Die %.1f\x00B0C | %.1fW | KBL %u%%",
                     gSnap.TDie, gSnap.PowerSysW,
                     gSnap.KblOk ? ((gSnap.KblVal * 100u + 127u) / gSnap.KblMax) : 0u);
        } else {
            wcscpy(gNid.szTip, L"Aurora Control (Apple M5)");
        }
        Shell_NotifyIconW(NIM_MODIFY, &gNid);
    }
}

/* ---- Drawing helpers ----------------------------------------------------- */

static COLORREF
TempColor(float c, float warn, float hot, float crit)
{
    if (c >= crit) return CLR_CRIT;
    if (c >= hot)  return CLR_HOT;
    if (c >= warn) return CLR_WARN;
    return CLR_OK;
}

static void
DrawCard(HDC hdc, int x, int y, int w, int h, const wchar_t *Title)
{
    HPEN pen = CreatePen(PS_SOLID, 1, CLR_BORDER);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, gBrushCard);
    RECT r = { x + 16, y + 10, x + w - 16, y + 32 };

    RoundRect(hdc, x, y, x + w, y + h, 12, 12);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, CLR_ACCENT);
    SelectObject(hdc, gFontSection);
    DrawTextW(hdc, Title, -1, &r, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
}

static void
DrawMetricRow(HDC hdc, int x, int y, int w, const wchar_t *Label,
              const wchar_t *Value, COLORREF ValColor)
{
    RECT rl = { x, y, x + w - 110, y + 22 };
    RECT rv = { x + w - 115, y, x + w, y + 22 };

    SetBkMode(hdc, TRANSPARENT);
    SelectObject(hdc, gFontBody);
    SetTextColor(hdc, CLR_MUTED);
    DrawTextW(hdc, Label, -1, &rl, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    SelectObject(hdc, gFontMono);
    SetTextColor(hdc, ValColor);
    DrawTextW(hdc, Value, -1, &rv, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
}

static void
PaintWindow(HWND hwnd, HDC hdc)
{
    RECT rc;
    wchar_t buf[160];
    int pad = 18;
    int cw;

    GetClientRect(hwnd, &rc);
    cw = rc.right - 2 * pad;
    FillRect(hdc, &rc, gBrushBg);
    SetBkMode(hdc, TRANSPARENT);

    /* Header */
    {
        RECT rt = { pad, 14, rc.right - pad, 42 };
        RECT rs = { pad, 40, rc.right - pad, 60 };
        SelectObject(hdc, gFontTitle);
        SetTextColor(hdc, CLR_TEXT);
        DrawTextW(hdc, L"Aurora Control \x2014 Apple Silicon", -1, &rt, DT_LEFT | DT_SINGLELINE);

        SelectObject(hdc, gFontBody);
        SetTextColor(hdc, CLR_MUTED);
        if (gSnap.BattPct >= 0) {
            swprintf(buf, 160, L"Apple Silicon  |  Battery %d%% (%ls)  |  System %.1f W",
                     gSnap.BattPct, gSnap.OnAc ? L"AC" : L"Battery",
                     gSnap.SmcOk ? gSnap.PowerSysW : 0.0f);
        } else {
            wcscpy(buf, L"Apple Silicon  |  Native Hardware Control & Telemetry");
        }
        DrawTextW(hdc, buf, -1, &rs, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 1: Keyboard Backlight (y = 70, h = 136) */
    DrawCard(hdc, pad, 70, cw, 136, L"KEYBOARD BACKLIGHT (FPWM0)");
    {
        RECT rv = { pad + 16, 102, pad + cw - 16, 126 };
        SelectObject(hdc, gFontBody);
        if (gSnap.KblOk) {
            UINT32 pct = (gSnap.KblVal * 100u + (gSnap.KblMax / 2u)) / gSnap.KblMax;
            swprintf(buf, 160, L"Brightness: %u%%  (%u / %u)  \x2014  also synced with Fn+F5 / Fn+F6",
                     pct, gSnap.KblVal, gSnap.KblMax);
            SetTextColor(hdc, CLR_TEXT);
        } else {
            wcscpy(buf, L"AppleKbdBacklight driver not detected");
            SetTextColor(hdc, CLR_WARN);
        }
        DrawTextW(hdc, buf, -1, &rv, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 2: Thermals & Power (y = 218, h = 186) */
    DrawCard(hdc, pad, 218, cw, 186, L"M5 SMC THERMALS & POWER (FANLESS)");
    if (gSnap.SmcOk) {
        int colW = (cw - 48) / 2;
        int x1 = pad + 16;
        int x2 = x1 + colW + 16;
        int y = 254;
        float maxSkin = (gSnap.TSkinL > gSnap.TSkinR) ? gSnap.TSkinL : gSnap.TSkinR;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TDie);
        DrawMetricRow(hdc, x1, y, colW, L"SoC Die (TVD0)", buf, TempColor(gSnap.TDie, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TGpu);
        DrawMetricRow(hdc, x2, y, colW, L"GPU Core (Tg04)", buf, TempColor(gSnap.TGpu, 78.0f, 86.0f, 93.0f));
        y += 28;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TPcore);
        DrawMetricRow(hdc, x1, y, colW, L"CPU P-Core (Tp00)", buf, TempColor(gSnap.TPcore, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TEcore);
        DrawMetricRow(hdc, x2, y, colW, L"CPU E-Core (Te04)", buf, TempColor(gSnap.TEcore, 78.0f, 86.0f, 93.0f));
        y += 28;

        swprintf(buf, 160, L"%.1f \x00B0C", maxSkin);
        DrawMetricRow(hdc, x1, y, colW, L"Chassis Skin (Ts0P/1P)", buf, TempColor(maxSkin, 42.0f, 46.0f, 50.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TBatt);
        DrawMetricRow(hdc, x2, y, colW, L"Battery (TB0T)", buf, TempColor(gSnap.TBatt, 38.0f, 43.0f, 48.0f));
        y += 28;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TSsd);
        DrawMetricRow(hdc, x1, y, colW, L"NVMe SSD (TH0T)", buf, TempColor(gSnap.TSsd, 55.0f, 65.0f, 75.0f));
        swprintf(buf, 160, L"%.1f W", gSnap.PowerSysW);
        DrawMetricRow(hdc, x2, y, colW, L"System Power (PSTR)", buf, TempColor(gSnap.PowerSysW, 11.0f, 15.0f, 20.0f));
        y += 28;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TAgx);
        DrawMetricRow(hdc, x1, y, colW, L"AGX Fabric (Ta00)", buf, TempColor(gSnap.TAgx, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f W", gSnap.PowerDcW);
        DrawMetricRow(hdc, x2, y, colW, L"DC Rail (PDTR)", buf, CLR_TEXT);
    } else {
        RECT rm = { pad + 16, 260, pad + cw - 16, 290 };
        SelectObject(hdc, gFontBody);
        SetTextColor(hdc, CLR_WARN);
        DrawTextW(hdc, L"AppleSmcGpio sensor interface unavailable", -1, &rm, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 3: CPU Clocks & Thermal Throttling (y = 416, h = 128) */
    DrawCard(hdc, pad, 416, cw, 128, L"CPU DVFS & THERMAL PROTECTION (PEP)");
    if (gSnap.CpuOk) {
        static const wchar_t *kLevels[4] = {
            L"NORMAL (Full Boost)",
            L"WARM (Stage 1 Cap)",
            L"HOT (Stage 2 Cap)",
            L"CRITICAL (Stage 3 Cap)"
        };
        static const COLORREF kLevelClr[4] = { CLR_OK, CLR_WARN, CLR_HOT, CLR_CRIT };
        ULONG lvl = (gSnap.Cpu.ThermalLevel < 4u) ? gSnap.Cpu.ThermalLevel : 3u;
        int x = pad + 16;
        int w = cw - 32;

        wchar_t lbl[96];
        swprintf(lbl, 96, L"E-Cluster (%lu cores, max %lu MHz)",
                 gSnap.Cpu.Domain[0].Members, gSnap.Cpu.Domain[0].MaxMhz);
        swprintf(buf, 160, L"%lu MHz  (E%lu / cap E%lu)",
                 gSnap.Cpu.Domain[0].CurrentMhz,
                 gSnap.Cpu.Domain[0].CurrentState,
                 gSnap.Cpu.Domain[0].ThermalMaxState);
        DrawMetricRow(hdc, x, 452, w, lbl, buf, CLR_TEXT);

        if (gSnap.Cpu.Domains >= 3u) {
            ULONG pMhz = gSnap.Cpu.Domain[1].CurrentMhz;
            if (gSnap.Cpu.Domain[2].CurrentMhz > pMhz)
                pMhz = gSnap.Cpu.Domain[2].CurrentMhz;
            swprintf(lbl, 96, L"P-Clusters (%lu+%lu cores, max %lu MHz)",
                     gSnap.Cpu.Domain[1].Members, gSnap.Cpu.Domain[2].Members,
                     gSnap.Cpu.Domain[1].MaxMhz);
            swprintf(buf, 160, L"%lu MHz  (P%lu/%lu / cap P%lu)",
                     pMhz,
                     gSnap.Cpu.Domain[1].CurrentState,
                     gSnap.Cpu.Domain[2].CurrentState,
                     gSnap.Cpu.Domain[1].ThermalMaxState);
        } else {
            swprintf(lbl, 96, L"P-Cluster (%lu cores, max %lu MHz)",
                     gSnap.Cpu.Domain[1].Members, gSnap.Cpu.Domain[1].MaxMhz);
            swprintf(buf, 160, L"%lu MHz  (P%lu / cap P%lu)",
                     gSnap.Cpu.Domain[1].CurrentMhz,
                     gSnap.Cpu.Domain[1].CurrentState,
                     gSnap.Cpu.Domain[1].ThermalMaxState);
        }
        DrawMetricRow(hdc, x, 480, w, lbl, buf, CLR_TEXT);

        swprintf(buf, 160, L"%ls  (SMC polls: %lu)",
                 kLevels[lvl], gSnap.Cpu.SmcPolls);
        DrawMetricRow(hdc, x, 508, w, L"Thermal Governor", buf, kLevelClr[lvl]);
    } else {
        RECT rm = { pad + 16, 460, pad + cw - 16, 510 };
        SelectObject(hdc, gFontBody);
        SetTextColor(hdc, CLR_MUTED);
        DrawTextW(hdc,
                  L"Boot-start AppleCpuFreqPep driver not active on this boot.\n"
                  L"It will automatically populate live E/P clocks & thermal guard after reboot.",
                  -1, &rm, DT_LEFT | DT_WORDBREAK);
    }
}

/* ---- Window procedure ---------------------------------------------------- */

static void
SetKblPercent(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    UINT32 maxv = gSnap.KblMax ? gSnap.KblMax : 255u;
    UINT32 raw = (UINT32)((pct * (int)maxv + 50) / 100);
    (void)KblSet(raw);
    if (gSlider != NULL) {
        gUpdatingSlider = TRUE;
        SendMessageW(gSlider, TBM_SETPOS, TRUE, pct);
        gUpdatingSlider = FALSE;
    }
    InvalidateRect(gHwnd, NULL, FALSE);
}

static LRESULT CALLBACK
WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        int pad = 18;
        int cw = 524;
        int btnW = 76;
        int gap = 12;
        int bx = pad + 16;
        static const wchar_t *kLabels[5] = { L"Off", L"25%", L"50%", L"75%", L"100%" };
        int i;

        gSlider = CreateWindowExW(
            0, TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
            pad + 14, 128, cw - 28, 32,
            hwnd, (HMENU)(INT_PTR)ID_SLIDER_KBL, NULL, NULL);
        SendMessageW(gSlider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(gSlider, TBM_SETTICFREQ, 10, 0);

        for (i = 0; i < 5; i++) {
            HWND btn = CreateWindowExW(
                0, L"BUTTON", kLabels[i],
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                bx + i * (btnW + gap), 166, btnW, 28,
                hwnd, (HMENU)(INT_PTR)(ID_BTN_KBL_0 + i), NULL, NULL);
            SendMessageW(btn, WM_SETFONT, (WPARAM)gFontBody, TRUE);
        }

        ZeroMemory(&gNid, sizeof(gNid));
        gNid.cbSize = sizeof(gNid);
        gNid.hWnd = hwnd;
        gNid.uID = 1;
        gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        gNid.uCallbackMessage = WM_TRAYICON;
        gNid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
        wcscpy(gNid.szTip, L"Aurora Control (Apple M5)");
        gTrayAdded = Shell_NotifyIconW(NIM_ADD, &gNid);

        PollTelemetry();
        SetTimer(hwnd, ID_TIMER_POLL, 1000, NULL);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        SetBkColor(hdc, CLR_CARD);
        SetTextColor(hdc, CLR_TEXT);
        return (LRESULT)gBrushCard;
    }

    case WM_HSCROLL:
        if ((HWND)lParam == gSlider && !gUpdatingSlider) {
            int pct = (int)SendMessageW(gSlider, TBM_GETPOS, 0, 0);
            SetKblPercent(pct);
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case ID_BTN_KBL_0:   SetKblPercent(0);   return 0;
        case ID_BTN_KBL_25:  SetKblPercent(25);  return 0;
        case ID_BTN_KBL_50:  SetKblPercent(50);  return 0;
        case ID_BTN_KBL_75:  SetKblPercent(75);  return 0;
        case ID_BTN_KBL_100: SetKblPercent(100); return 0;
        case ID_TRAY_SHOW:
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            return 0;
        case ID_TRAY_EXIT:
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
        } else if (lParam == WM_RBUTTONUP) {
            POINT pt;
            HMENU menu = CreatePopupMenu();
            GetCursorPos(&pt);
            AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"Open Aurora Control");
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");
            SetForegroundWindow(hwnd);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
            DestroyMenu(menu);
        }
        return 0;

    case WM_TIMER:
        if (wParam == ID_TIMER_POLL) {
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HDC memDc = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(memDc, bmp);
        PaintWindow(hwnd, memDc);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(memDc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_POLL);
        if (gTrayAdded)
            Shell_NotifyIconW(NIM_DELETE, &gNid);
        if (gKblHandle != INVALID_HANDLE_VALUE) CloseHandle(gKblHandle);
        if (gSmcHandle != INVALID_HANDLE_VALUE) CloseHandle(gSmcHandle);
        if (gCpuHandle != INVALID_HANDLE_VALUE) CloseHandle(gCpuHandle);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI
wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmdLine, int nCmdShow)
{
    WNDCLASSEXW wc;
    RECT wr = { 0, 0, 560, 562 };
    BOOL darkMode = TRUE;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES };
    MSG msg;

    (void)hPrev;
    (void)cmdLine;

    /* Single-instance check */
    {
        HANDLE mtx = CreateMutexW(NULL, TRUE, L"Local\\AuroraControlMutex");
        if (mtx != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND existing = FindWindowW(L"AuroraControlClass", NULL);
            if (existing != NULL) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            CloseHandle(mtx);
            return 0;
        }
    }

    InitCommonControlsEx(&icc);

    gBrushBg = CreateSolidBrush(CLR_BG);
    gBrushCard = CreateSolidBrush(CLR_CARD);
    gFontTitle = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontSection = CreateFontW(13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontBody = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontBig = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontMono = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Cascadia Mono");

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = gBrushBg;
    wc.lpszClassName = L"AuroraControlClass";
    RegisterClassExW(&wc);

    AdjustWindowRectEx(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                       FALSE, 0);
    gHwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Aurora Control",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, hInst, NULL);
    if (gHwnd == NULL)
        return 1;

    /* Windows 11 dark title bar (DWMWA_USE_IMMERSIVE_DARK_MODE = 20) */
    (void)DwmSetWindowAttribute(gHwnd, 20, &darkMode, sizeof(darkMode));

    ShowWindow(gHwnd, nCmdShow);
    UpdateWindow(gHwnd);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DeleteObject(gBrushBg);
    DeleteObject(gBrushCard);
    DeleteObject(gFontTitle);
    DeleteObject(gFontSection);
    DeleteObject(gFontBody);
    DeleteObject(gFontBig);
    DeleteObject(gFontMono);
    return (int)msg.wParam;
}
