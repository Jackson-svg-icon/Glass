#ifndef J813_UNIFIED_SHIM_H
#define J813_UNIFIED_SHIM_H
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "agxw_j813_resources.h"
#include "agxw_profile.h"
#include "agxw_g17_boot.h"
#define __forceinline inline
#define AGXW_START_MODE_G17_RENDER 9
#define STATIC static
#define IN
#define OUT
#define CONST const
#define VOID void
#define TRUE true
#define FALSE false
#define DEBUG(x) ((void)0)
#define EFI_ERROR(x) ((x)!=0)
#define SIGNATURE_32(a,b,c,d) ((uint32_t)(a)|((uint32_t)(b)<<8)|((uint32_t)(c)<<16)|((uint32_t)(d)<<24))
typedef bool BOOLEAN; typedef BOOLEAN *PBOOLEAN;
typedef uint8_t UINT8; typedef uint32_t UINT32,ULONG; typedef uint64_t UINT64;
typedef size_t UINTN,SIZE_T; typedef char CHAR8; typedef int EFI_STATUS,NTSTATUS,LONG;
typedef uint16_t WCHAR,USHORT; typedef void *PDEVICE_OBJECT,*HANDLE;
typedef struct __attribute__((packed)) {uint32_t Signature,Length;uint8_t Revision,Checksum;char OemId[6];uint64_t OemTableId;uint32_t OemRevision,CreatorId,CreatorRevision;} EFI_ACPI_DESCRIPTION_HEADER;
typedef struct {uint64_t BaseAddress,Length;int GcdMemoryType;} EFI_GCD_MEMORY_SPACE_DESCRIPTOR;
enum {EfiGcdMemoryTypeSystemMemory=1,EfiGcdMemoryTypeMoreReliable,EfiGcdMemoryTypePersistent};
typedef struct {EFI_STATUS(*GetMemorySpaceMap)(UINTN*,EFI_GCD_MEMORY_SPACE_DESCRIPTOR**);} EFI_DXE_SERVICES;
extern EFI_DXE_SERVICES *gDS;
extern bool PcdAppleG17GpuProbe,PcdAppleJ813DisplayDevice,PcdAppleJ813UnifiedDisplay;
#define FixedPcdGetBool(x) (x)
#define CopyMem memcpy
#define CompareMem memcmp
#define FreePool free
const void *dt_get_prop(const char*,const char*,size_t*);
int AsciiSPrint(char*,size_t,const char*,...);
BOOLEAN AppleG17GpuTableAdmitted(EFI_ACPI_DESCRIPTION_HEADER*,UINTN);
BOOLEAN AppleJ813DisplayTableAdmitted(const EFI_ACPI_DESCRIPTION_HEADER*,UINTN);
#define PASSIVE_LEVEL 0
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER -1
#define STATUS_DEVICE_CONFIGURATION_ERROR -2
#define STATUS_INVALID_DEVICE_STATE -3
#define STATUS_DEVICE_BUSY -4
#define STATUS_NOT_SUPPORTED -5
#define STATUS_DEVICE_NOT_READY -6
#define STATUS_REVISION_MISMATCH -7
#define NT_SUCCESS(s) ((s)>=0)
#define AGXW_START_MODE_FULL 2
#define APPLE_DISPLAY_J813_SESSION 1
#define DevicePropertyHardwareID 7
#define RTL_SIZEOF_THROUGH_FIELD(t,f) (offsetof(t,f)+sizeof(((t*)0)->f))
#define RtlZeroMemory(p,n) memset(p,0,n)
#define RtlCopyMemory memcpy
#define KeMemoryBarrier() atomic_thread_fence(memory_order_seq_cst)
#define InterlockedCompareExchange(p,v,c) __sync_val_compare_and_swap(p,c,v)
#define PLUGPLAY_REGKEY_DRIVER 1
#define KEY_WRITE 2
#define REG_BINARY 3
#define UNREFERENCED_PARAMETER(x) ((void)(x))
typedef union {int64_t QuadPart;} PHYSICAL_ADDRESS;
typedef struct {PHYSICAL_ADDRESS BaseAddress,NumberOfBytes;} PHYSICAL_MEMORY_RANGE,*PPHYSICAL_MEMORY_RANGE;
typedef struct {USHORT Length,MaximumLength;WCHAR *Buffer;} UNICODE_STRING;
enum {CmResourceTypeMemory=3,CmResourceTypeDevicePrivate=5};
typedef struct {int Type;uint32_t Flags;union {struct {PHYSICAL_ADDRESS Start;uint32_t Length;} Memory;}u;} CM_PARTIAL_RESOURCE_DESCRIPTOR,*PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {ULONG Count;CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[17];} CM_PARTIAL_RESOURCE_LIST,*PCM_PARTIAL_RESOURCE_LIST;
typedef struct {ULONG Count;struct {CM_PARTIAL_RESOURCE_LIST PartialResourceList;}List[1];} CM_RESOURCE_LIST,*PCM_RESOURCE_LIST;
typedef struct {CM_RESOURCE_LIST *TranslatedResourceList;} DXGK_DEVICE_INFO;
typedef struct {ULONG Size;void *DeviceHandle;NTSTATUS(*DxgkCbGetDeviceInformation)(void*,DXGK_DEVICE_INFO*);} DXGKRNL_INTERFACE;
typedef struct {BOOLEAN Started,EmbeddedResourceInventoryReady;void *PhysicalDeviceObject;} APPLE_DISPLAY_DEVICE,*PAPPLE_DISPLAY_DEVICE;
typedef struct {
 void *PhysicalDeviceObject; APPLE_DISPLAY_DEVICE Display;
 BOOLEAN Started, HardwarePrepared, FirmwareBooted, J813UnifiedResourcesReady;
 void *G17Session; int StartMode; const struct agxw_hardware_profile *HardwareProfile;
 struct agxw_j813_inventory J813UnifiedResources;
} AGXW_ADAPTER,*PAGXW_ADAPTER;
int KeGetCurrentIrql(void); int AppleDisplayJ813OwnerActive(void);
void RtlInitUnicodeString(UNICODE_STRING*,const WCHAR*);
int RtlEqualUnicodeString(const UNICODE_STRING*,const UNICODE_STRING*,BOOLEAN);
NTSTATUS IoGetDeviceProperty(void*,int,ULONG,void*,ULONG*);
NTSTATUS IoOpenDeviceRegistryKey(void*,int,int,HANDLE*);
NTSTATUS ZwSetValueKey(HANDLE,UNICODE_STRING*,int,int,void*,ULONG);
NTSTATUS ZwFlushKey(HANDLE);void ZwClose(HANDLE);
PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(void);void ExFreePool(void*);
int AgxwReadStartMode(void*);
NTSTATUS AppleDisplayLibrarySetJ813ResourceInventory(PAPPLE_DISPLAY_DEVICE,const struct asi_j813_range*,SIZE_T);
NTSTATUS AgxwJ813UnifiedPreflight(PAGXW_ADAPTER,const DXGKRNL_INTERFACE*,PBOOLEAN);
#endif
