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
 *   tritonFdLog(fmt, ...)  Appends one line to the file named by the driver
 *                          key's AgxwFirstDrawLog (REG_SZ). Silent when the
 *                          value is absent or the file cannot be opened.
 */
#ifndef TRITON_FIRST_DRAW_H
#define TRITON_FIRST_DRAW_H

#define TRITON_FD_MAGIC 0x4631334Au /* 'J13F' */

int tritonFirstDrawGate(void);
void tritonFdLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
