/* SPDX-License-Identifier: MIT
 *
 * First-draw experiment on the J813 combined adapter (ACPI\AURA8171\0).
 *
 *   tritonFirstDrawGate()  CreateDevice's gate. Returns nonzero when a device
 *                          may be made: the process environment already has
 *                          HONEYKRISP_RT_DEVICE=1 (tools, unchanged), or the
 *                          driver key has AgxwFirstDrawUmd = 'J13F' and the
 *                          process is dwm.exe, in which case the gate sets
 *                          HONEYKRISP_RT_DEVICE=1 for this process before the
 *                          backend is loaded. Zero = refuse, as before.
 *                          Returns 2 on that switch-on path (also for later
 *                          devices of the same process), 1 for tools.
 *   tritonFdLog(fmt, ...)  Appends one line to the file named by the driver
 *                          key's AgxwFirstDrawLog (REG_SZ). Silent when the
 *                          value is absent or the file cannot be opened.
 *   tritonFdLogStack(who)  Logs the calling thread's stack limits and use.
 *   tritonFdRunBackend()   Switch-on path only: runs fn(ctx) on a helper
 *                          thread with an 8 MB stack reserve, the device
 *                          bridge handoff published on it, and a crash
 *                          logger (vectored handler) installed meanwhile.
 */
#ifndef TRITON_FIRST_DRAW_H
#define TRITON_FIRST_DRAW_H

#include <windows.h>

#define TRITON_FD_MAGIC 0x4631334Au /* 'J13F' */

struct TRITON_DEVICE;

int tritonFirstDrawGate(void);
void tritonFdLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void tritonFdLogStack(const char *who);
/* Nonzero only when the driver key has AgxwFirstDrawPresent (REG_DWORD) =
 * TRITON_FD_MAGIC: the real present path. Otherwise LOOK ONLY. */
int tritonFdPresentReal(void);
/* Call map: log once per call site (the first call only). */
#define FD_FIRST_CALL(...) do {                               \
        static LONG _fd_first_call;                           \
        if (InterlockedExchange(&_fd_first_call, 1) == 0)     \
            tritonFdLog(__VA_ARGS__);                         \
    } while (0)
HRESULT tritonFdRunBackend(HRESULT (*fn)(void *), void *ctx,
                           struct TRITON_DEVICE *handoff);

#endif
