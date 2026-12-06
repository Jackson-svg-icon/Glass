/* SPDX-License-Identifier: MIT */
/*
 * tso-run.exe - Run an x86/x64 Windows app with barrier-free Prism
 * (ARM64SINGLECORESPECIFIC) + refcounted Apple Silicon hardware TSO.
 *
 * Usage:
 *   tso-run.exe [--quiet] <program.exe> [args...]
 *   tso-run.exe --register   [--system] <program.exe>
 *   tso-run.exe --unregister [--system] <program.exe>
 *
 * Opens \\.\AppleTso (GENERIC_READ; no elevation needed once the driver is
 * running), acquires a handle-bound TSO session, launches the target with
 * __COMPAT_LAYER=ARM64SINGLECORESPECIFIC, waits for exit, and closes the
 * handle. Even if tso-run.exe is killed or crashes, the Windows kernel runs
 * IRP_MJ_CLEANUP and automatically turns hardware TSO off when the last session ends.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <string>

#include "AppleTsoIoctl.h"

static const wchar_t *kLayersSubkey =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";

static std::wstring quote_arg(const wchar_t *arg) {
    if (!arg || !*arg) return L"\"\"";
    bool need = false;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'"') { need = true; break; }
    }
    if (!need) return std::wstring(arg);
    std::wstring out = L"\"";
    size_t bs = 0;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L'\\') {
            bs++;
        } else if (*p == L'"') {
            out.append(bs * 2 + 1, L'\\');
            out.push_back(L'"');
            bs = 0;
        } else {
            out.append(bs, L'\\');
            out.push_back(*p);
            bs = 0;
        }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}

static bool has_token_ci(const std::wstring &s, const wchar_t *tok) {
    size_t tok_len = wcslen(tok);
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'~')) i++;
        size_t start = i;
        while (i < s.size() && s[i] != L' ' && s[i] != L'\t') i++;
        if (i - start == tok_len && _wcsnicmp(s.c_str() + start, tok, tok_len) == 0) {
            return true;
        }
    }
    return false;
}

static int do_register(const wchar_t *raw_path, bool enable, bool system_scope) {
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(raw_path, (DWORD)(sizeof(full) / sizeof(full[0])), full, NULL);
    if (n == 0 || n >= sizeof(full) / sizeof(full[0])) {
        fwprintf(stderr, L"tso-run: failed to resolve path '%ls' (err=%lu)\n", raw_path, GetLastError());
        return 2;
    }

    HKEY root = system_scope ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    HKEY hKey = NULL;
    LONG rc = RegCreateKeyExW(root, kLayersSubkey, 0, NULL, 0,
                              KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) {
        fwprintf(stderr, L"tso-run: failed to open %ls AppCompatFlags\\Layers (err=%ld)\n",
                 system_scope ? L"HKLM" : L"HKCU", rc);
        return 2;
    }

    wchar_t cur[2048];
    DWORD curBytes = sizeof(cur) - sizeof(wchar_t);
    DWORD type = 0;
    std::wstring existing;
    if (RegQueryValueExW(hKey, full, NULL, &type, (LPBYTE)cur, &curBytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        cur[curBytes / sizeof(wchar_t)] = L'\0';
        existing = cur;
    }

    if (enable) {
        if (!has_token_ci(existing, APPLE_TSO_PRISM_LAYER_W)) {
            if (existing.empty()) {
                existing = std::wstring(L"~ ") + APPLE_TSO_PRISM_LAYER_W;
            } else {
                existing += L" ";
                existing += APPLE_TSO_PRISM_LAYER_W;
            }
        }
        rc = RegSetValueExW(hKey, full, 0, REG_SZ,
                            (const BYTE *)existing.c_str(),
                            (DWORD)((existing.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"tso-run: RegSetValueExW failed (err=%ld)\n", rc);
            return 2;
        }
        wprintf(L"Registered [%ls] %ls = \"%ls\"\n",
                system_scope ? L"HKLM" : L"HKCU", full, existing.c_str());
        return 0;
    } else {
        /* Remove ARM64SINGLECORESPECIFIC; delete value if no other tokens remain. */
        std::wstring rebuilt;
        size_t i = 0;
        bool saw_tilde = false;
        while (i < existing.size()) {
            while (i < existing.size() && (existing[i] == L' ' || existing[i] == L'\t')) i++;
            size_t start = i;
            while (i < existing.size() && existing[i] != L' ' && existing[i] != L'\t') i++;
            if (i == start) break;
            std::wstring tok = existing.substr(start, i - start);
            if (tok == L"~") { saw_tilde = true; continue; }
            if (_wcsicmp(tok.c_str(), APPLE_TSO_PRISM_LAYER_W) == 0) continue;
            if (!rebuilt.empty()) rebuilt += L" ";
            rebuilt += tok;
        }
        if (rebuilt.empty()) {
            rc = RegDeleteValueW(hKey, full);
            RegCloseKey(hKey);
            if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
                fwprintf(stderr, L"tso-run: RegDeleteValueW failed (err=%ld)\n", rc);
                return 2;
            }
            wprintf(L"Unregistered [%ls] %ls\n", system_scope ? L"HKLM" : L"HKCU", full);
            return 0;
        }
        if (saw_tilde) rebuilt = std::wstring(L"~ ") + rebuilt;
        rc = RegSetValueExW(hKey, full, 0, REG_SZ,
                            (const BYTE *)rebuilt.c_str(),
                            (DWORD)((rebuilt.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"tso-run: RegSetValueExW failed (err=%ld)\n", rc);
            return 2;
        }
        wprintf(L"Updated [%ls] %ls = \"%ls\"\n",
                system_scope ? L"HKLM" : L"HKCU", full, rebuilt.c_str());
        return 0;
    }
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  tso-run.exe [--quiet] <program.exe> [args...]\n"
            "  tso-run.exe --register   [--system] <program.exe>\n"
            "  tso-run.exe --unregister [--system] <program.exe>\n");
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) {
        usage();
        return 1;
    }

    int idx = 1;
    bool quiet = false;
    if (wcscmp(argv[idx], L"--register") == 0 || wcscmp(argv[idx], L"--unregister") == 0) {
        bool reg = (wcscmp(argv[idx], L"--register") == 0);
        idx++;
        bool sys = false;
        if (idx < argc && wcscmp(argv[idx], L"--system") == 0) {
            sys = true;
            idx++;
        }
        if (idx >= argc) {
            usage();
            return 1;
        }
        return do_register(argv[idx], reg, sys);
    }
    if (wcscmp(argv[idx], L"--quiet") == 0) {
        quiet = true;
        idx++;
    }
    if (idx >= argc) {
        usage();
        return 1;
    }

    HANDLE hDrv = CreateFileW(APPLE_TSO_USER_PATH_W, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hDrv == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"tso-run: failed to open %ls (err=%lu). Is AppleTso running?\n",
                 APPLE_TSO_USER_PATH_W, GetLastError());
        return 2;
    }

    APPLE_TSO_STATE_OUT st = {};
    DWORD bytes = 0;
    if (!DeviceIoControl(hDrv, IOCTL_APPLE_TSO_SESSION_ACQUIRE,
                         NULL, 0, &st, sizeof(st), &bytes, NULL)) {
        fwprintf(stderr, L"tso-run: IOCTL_APPLE_TSO_SESSION_ACQUIRE failed (err=%lu)\n", GetLastError());
        CloseHandle(hDrv);
        return 2;
    }
    if (!quiet) {
        fprintf(stderr, "[tso-run] acquired Apple Silicon HW TSO session (effective=%u handle=%u auto=%u manual=%u)\n",
                st.EffectiveTso, st.HandleSessions, st.AutoSessions, st.ManualPin);
    }

    /* Inject ARM64SINGLECORESPECIFIC into child __COMPAT_LAYER */
    wchar_t curLayer[1024];
    DWORD nLayer = GetEnvironmentVariableW(L"__COMPAT_LAYER", curLayer,
                                           (DWORD)(sizeof(curLayer) / sizeof(curLayer[0])));
    std::wstring newLayer = APPLE_TSO_PRISM_LAYER_W;
    if (nLayer > 0 && nLayer < sizeof(curLayer) / sizeof(curLayer[0])) {
        std::wstring prev(curLayer, nLayer);
        if (has_token_ci(prev, APPLE_TSO_PRISM_LAYER_W)) {
            newLayer = prev;
        } else {
            newLayer = prev + L" " + APPLE_TSO_PRISM_LAYER_W;
        }
    }
    SetEnvironmentVariableW(L"__COMPAT_LAYER", newLayer.c_str());

    std::wstring cmdline;
    for (int i = idx; i < argc; i++) {
        if (i > idx) cmdline += L" ";
        cmdline += quote_arg(argv[i]);
    }
    std::wstring mutable_cmd = cmdline;

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(NULL, &mutable_cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    if (!ok) {
        DWORD err = GetLastError();
        fwprintf(stderr, L"tso-run: CreateProcessW failed (err=%lu) for: %ls\n", err, cmdline.c_str());
        CloseHandle(hDrv);
        return 3;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* Explicit release (IRP_MJ_CLEANUP also runs on CloseHandle or crash) */
    APPLE_TSO_STATE_OUT stAfter = {};
    if (DeviceIoControl(hDrv, IOCTL_APPLE_TSO_SESSION_RELEASE,
                        NULL, 0, &stAfter, sizeof(stAfter), &bytes, NULL) && !quiet) {
        fprintf(stderr, "[tso-run] released Apple Silicon HW TSO session (effective=%u handle=%u auto=%u manual=%u)\n",
                stAfter.EffectiveTso, stAfter.HandleSessions, stAfter.AutoSessions, stAfter.ManualPin);
    }
    CloseHandle(hDrv);
    return (int)exitCode;
}
