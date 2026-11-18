/* SPDX-License-Identifier: MIT */
/* Shared between kstubs.c (the kernel below the driver) and replay.c. */
#ifndef AGXW_PAGING_REPLAY_H
#define AGXW_PAGING_REPLAY_H
#include <ntddk.h>
#include <stdint.h>

void kx_say(const char *s);
void kx_hex(uint64_t v, int digits);
void kx_dec(uint64_t v);
int kx_write_file(const char *name, const void *data, size_t size);
__declspec(noreturn) void kx_exit(int code);
/* A call the replay does not implement: prints it and ends the run as FAIL (never returns). */
__declspec(noreturn) void kx_unexpected(const char *name);
void kx_pump(void);
void *kx_alloc_pages(SIZE_T size);
void kx_preset_dword(const WCHAR *name, ULONG value);

#define KX_VALUES 256
#define KX_VALUE_BYTES 8192 /* AgxwG17RefusalRecord is 0x110 + 4096 bytes */
#define KX_NAME_CHARS 64
struct kx_value {
    WCHAR name[KX_NAME_CHARS];
    ULONG type;
    ULONG size;
    ULONG writes;
    int preset;
    UCHAR data[KX_VALUE_BYTES];
};
struct kx_value *kx_find_value(const WCHAR *name);
extern struct kx_value kx_values[KX_VALUES];
extern ULONG kx_value_count;
extern ULONG kx_registry_writes;
extern ULONG kx_registry_writes_locked;
extern ULONG kx_registry_flushes;
extern ULONG kx_work_queued;
extern ULONG kx_pool_allocations;
extern int kx_fail_contiguous;
extern KIRQL kx_irql;
extern LONG kx_critical;
extern LONG kx_pushlocks_held;
#endif
