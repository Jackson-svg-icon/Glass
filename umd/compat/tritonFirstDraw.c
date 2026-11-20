/* SPDX-License-Identifier: MIT
 *
 * First-draw gate and log (see tritonFirstDraw.h). Every failure here refuses
 * or stays silent; nothing in this file may block or crash the compositor.
 */
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "tritonFirstDraw.h"

#define FD_DEVICE_KEY L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\AURA8171\\0"
#define FD_CLASS_ROOT L"SYSTEM\\CurrentControlSet\\Control\\Class\\"
#define FD_ENV "HONEYKRISP_RT_DEVICE"
#define FD_LINE_CAP 2000

static INIT_ONCE g_fd_once = INIT_ONCE_STATIC_INIT;
static LONG g_fd_status = ERROR_SUCCESS; /* first failing registry call */
static const char *g_fd_step = "none";   /* which call it was */
static DWORD g_fd_magic;                 /* AgxwFirstDrawUmd, 0 if absent */
static WCHAR g_fd_log[MAX_PATH];         /* AgxwFirstDrawLog, empty = silent */
static LONG g_fd_lines;
static LONG g_fd_env_set;

/* Read-only, local registry: the device's Driver value names its driver
 * (software) key under Control\Class. Run once per process, from
 * CreateDevice or a log call, never from DllMain. */
static BOOL CALLBACK
tritonFdReadKey(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WCHAR driver[64], path[128];
    DWORD size;
    HKEY key;
    LONG status;

    (void)once; (void)param; (void)ctx;
    g_fd_step = "open Enum\\ACPI\\AURA8171\\0";
    status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, FD_DEVICE_KEY, 0,
                           KEY_QUERY_VALUE, &key);
    if (status == ERROR_SUCCESS) {
        g_fd_step = "read Driver";
        size = sizeof(driver);
        status = RegGetValueW(key, NULL, L"Driver", RRF_RT_REG_SZ, NULL,
                              driver, &size);
        RegCloseKey(key);
    }
    if (status == ERROR_SUCCESS &&
        (driver[0] != L'{' || wcschr(driver, L'\\') == NULL ||
         wcslen(FD_CLASS_ROOT) + wcslen(driver) >= ARRAYSIZE(path))) {
        g_fd_step = "Driver value shape";
        status = ERROR_BAD_FORMAT;
    }
    if (status == ERROR_SUCCESS) {
        wcscpy(path, FD_CLASS_ROOT);
        wcscat(path, driver);
        g_fd_step = "open driver key";
        status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_QUERY_VALUE,
                               &key);
    }
    if (status == ERROR_SUCCESS) {
        size = sizeof(g_fd_log);
        if (RegGetValueW(key, NULL, L"AgxwFirstDrawLog", RRF_RT_REG_SZ, NULL,
                         g_fd_log, &size) != ERROR_SUCCESS)
            g_fd_log[0] = L'\0';
        g_fd_step = "read AgxwFirstDrawUmd";
        size = sizeof(g_fd_magic);
        status = RegGetValueW(key, NULL, L"AgxwFirstDrawUmd", RRF_RT_REG_DWORD,
                              NULL, &g_fd_magic, &size);
        if (status != ERROR_SUCCESS)
            g_fd_magic = 0u;
        RegCloseKey(key);
    }
    g_fd_status = status;
    return TRUE;
}

void
tritonFdLog(const char *fmt, ...)
{
    char line[512];
    SYSTEMTIME now;
    va_list ap;
    HANDLE file;
    DWORD written;
    LONG count;
    int head, body;

    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    if (g_fd_log[0] == L'\0')
        return;
    count = InterlockedIncrement(&g_fd_lines);
    if (count > FD_LINE_CAP + 1)
        return;
    GetSystemTime(&now);
    head = _snprintf_s(line, sizeof(line), _TRUNCATE,
                       "%02u:%02u:%02u.%03uZ [%lu:%lu] ", now.wHour,
                       now.wMinute, now.wSecond, now.wMilliseconds,
                       GetCurrentProcessId(), GetCurrentThreadId());
    if (head < 0)
        return;
    if (count > FD_LINE_CAP) {
        body = _snprintf_s(line + head, sizeof(line) - head - 2, _TRUNCATE,
                           "log cap of %u lines reached", FD_LINE_CAP);
    } else {
        va_start(ap, fmt);
        body = _vsnprintf_s(line + head, sizeof(line) - head - 2, _TRUNCATE,
                            fmt, ap);
        va_end(ap);
    }
    if (body < 0)
        body = (int)strlen(line + head);
    memcpy(line + head + body, "\r\n", 2);
    file = CreateFileW(g_fd_log, FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return;
    (void)WriteFile(file, line, (DWORD)(head + body + 2), &written, NULL);
    CloseHandle(file);
}

int
tritonFirstDrawGate(void)
{
    char mode[2] = {0}, image_utf8[MAX_PATH * 3];
    WCHAR image[MAX_PATH];
    const WCHAR *base = L"";
    const char *crt;
    DWORD n;
    BOOL dwm = FALSE;

    InitOnceExecuteOnce(&g_fd_once, tritonFdReadKey, NULL, NULL);
    n = GetModuleFileNameW(NULL, image, ARRAYSIZE(image));
    if (n != 0u && n < ARRAYSIZE(image)) {
        base = wcsrchr(image, L'\\');
        base = base != NULL ? base + 1 : image;
        dwm = _wcsicmp(base, L"dwm.exe") == 0;
    } else {
        image[0] = L'\0';
    }
    if (WideCharToMultiByte(CP_UTF8, 0, image, -1, image_utf8,
                            (int)sizeof(image_utf8), NULL, NULL) == 0)
        strcpy(image_utf8, "?");
    tritonFdLog("process %s pid %lu", image_utf8, GetCurrentProcessId());

    /* Unchanged behaviour for tools: the process opted in itself. */
    if (GetEnvironmentVariableA(FD_ENV, mode, (DWORD)sizeof(mode)) == 1u &&
        mode[0] == '1') {
        tritonFdLog("gate: allow, process environment %s=1%s", FD_ENV,
                    g_fd_env_set ? " (set earlier by this DLL)" : "");
        return 1;
    }
    if (g_fd_status != ERROR_SUCCESS) {
        tritonFdLog("gate: refuse, driver key: %s failed status %ld",
                    g_fd_step, g_fd_status);
        return 0;
    }
    if (g_fd_magic != TRITON_FD_MAGIC) {
        tritonFdLog("gate: refuse, AgxwFirstDrawUmd 0x%08lx is not 0x%08x",
                    g_fd_magic, TRITON_FD_MAGIC);
        return 0;
    }
    /* FIRST-BUILD LIMIT: the compositor is recognised by its image name only
     * (base name dwm.exe, any case); a file of that name elsewhere passes too.
     * Every other process is refused as before. */
    if (!dwm) {
        tritonFdLog("gate: refuse, AgxwFirstDrawUmd set but process is not "
                    "dwm.exe");
        return 0;
    }
    /* Both views, before the backend loads: the Win32 block (read by this
     * DLL's GetEnvironmentVariableA) and the shared UCRT table (read by a
     * getenv() in the Vulkan driver; SetEnvironmentVariable does not refresh
     * it once it has been filled). Both must read back as "1". */
    (void)SetEnvironmentVariableA(FD_ENV, "1");
    (void)_putenv_s(FD_ENV, "1");
    mode[0] = '\0';
    crt = getenv(FD_ENV);
    if (GetEnvironmentVariableA(FD_ENV, mode, (DWORD)sizeof(mode)) != 1u ||
        mode[0] != '1' || crt == NULL || strcmp(crt, "1") != 0) {
        tritonFdLog("gate: refuse, environment set failed win32=%c crt=%s "
                    "error %lu", mode[0] ? mode[0] : '-', crt ? crt : "-",
                    GetLastError());
        (void)_putenv_s(FD_ENV, "");
        (void)SetEnvironmentVariableA(FD_ENV, NULL);
        return 0;
    }
    InterlockedExchange(&g_fd_env_set, 1);
    tritonFdLog("gate: allow, driver key AgxwFirstDrawUmd=0x%08x and dwm.exe; "
                "%s set win32=1 crt=1", TRITON_FD_MAGIC, FD_ENV);
    return 2;
}
