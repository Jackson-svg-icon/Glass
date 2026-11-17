/* Modeled Windows allocation/PFN/locking boundary for actual pool+provision body. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <setjmp.h>
#include "agxw_memory.h"
#include "agxw_dma_copy.h"
typedef void VOID,*PVOID;typedef unsigned char UCHAR,*PUCHAR;typedef bool BOOLEAN;
typedef uint32_t UINT,UINT32; typedef void *HANDLE; typedef uint64_t ULONG64; typedef int64_t LONG64;
typedef uint32_t ULONG;typedef int32_t LONG,NTSTATUS;typedef int64_t LONGLONG;typedef uintptr_t ULONG_PTR,PFN_NUMBER,*PPFN_NUMBER;typedef size_t SIZE_T;
typedef int MEMORY_CACHING_TYPE; typedef int D3DDDIFORMAT;
#define MmWriteCombined 2
#define MAXLONG INT32_MAX
#define _Use_decl_annotations_
#define RtlCopyMemory(d,s,n) memcpy(d,s,n)
#define D3DDDIFMT_A8R8G8B8 21
#define D3DDDIFMT_X8R8G8B8 22
#define STATUS_REVISION_MISMATCH (-12)
#define STATUS_RETRY (-13)
#define STATUS_INVALID_BUFFER_SIZE (-14)
#define AGXW_CDD_PRESENT_MAX_RECTS 64
#define TRUE true
#define FALSE false
#define MAXULONG UINT32_MAX
#define MAXSIZE_T SIZE_MAX
#define PASSIVE_LEVEL 0
#define MmNonCached 0
#define MmCached 1
#define MM_ANY_NODE_OK 0
#define POOL_FLAG_NON_PAGED 0
#define STATUS_SUCCESS 0
#define STATUS_INSUFFICIENT_RESOURCES (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_INVALID_DEVICE_STATE (-3)
#define STATUS_INVALID_ADDRESS (-4)
#define STATUS_DEVICE_NOT_READY (-5)
#define STATUS_INTEGER_OVERFLOW (-6)
#define STATUS_DEVICE_BUSY (-7)
#define STATUS_DEVICE_DATA_ERROR (-8)
#define STATUS_NOT_SUPPORTED (-10)
#define STATUS_INVALID_HANDLE (-11)
#define AGXW_VM_CONTEXT_COUNT 4
#define AGXW_G17_REGION_TTBS 1
#define AGXW_DISPLAY_SCANOUT_DIRECT_V3 3
#define NT_SUCCESS(x) ((x)>=0)
#define DRIVER_VERIFIER_DETECTED_VIOLATION 1
#define AGXW_ALLOCATION_SHADOW_META_TAG 1
#define AGXW_ALLOCATION_SHADOW_POOL_TAG 2
#define AGXW_BACKING_POOL_PAGE_ELASTIC UINT32_MAX
#define AGXW_SHADOW_BACKING_LIVE 1
#define AGXW_SHADOW_BACKING_INACTIVE 0
#define NTASI_AGX_BO_UAT_PAGE_SIZE 16384u
#define NTASI_AGX_BO_SHADOW_MAX_SUBPAGES 4u
#define PAGE_SIZE 4096u
#define PAGE_SHIFT 12
#define MDL_PAGES_LOCKED 1
#define ANYSIZE_ARRAY 1
#define FIELD_OFFSET(t,f) offsetof(t,f)
#define CONTAINING_RECORD(p,t,f) ((t*)((char*)(p)-offsetof(t,f)))
#define RtlZeroMemory(p,n) memset(p,0,n)
#define KeMemoryBarrier() ((void)0)
static int irql,profile=AGXW_PROFILE_J813,chunk_calls,fail_chunk,bad_physical,chunk_live,meta_calls,fail_meta,meta_live,locked,bug_expected;
static jmp_buf bug;
static int KeGetCurrentIrql(void){return irql;}
static LONG InterlockedExchange(LONG*p,LONG v){LONG o=*p;*p=v;return o;}
static LONG InterlockedCompareExchange(LONG*p,LONG v,LONG c){LONG o=*p;if(o==c)*p=v;return o;}
static void *ExAllocatePool2(int f,size_t n,int tag){(void)f;(void)tag;if(++meta_calls==fail_meta)return NULL;void*p=calloc(1,n);if(p)meta_live++;return p;}
static void ExFreePoolWithTag(void*p,int tag){(void)tag;assert(p);meta_live--;free(p);}
static _Noreturn void KeBugCheckEx(int c,uintptr_t a,uintptr_t b,uintptr_t d,uintptr_t e){(void)c;(void)a;(void)b;(void)d;(void)e;if(bug_expected)longjmp(bug,1);abort();}
typedef struct {int64_t QuadPart;} PHYSICAL_ADDRESS;
static void*chunk_ptr[64];static size_t chunk_size[64];
static void *MmAllocateContiguousMemorySpecifyCacheNode(size_t n,PHYSICAL_ADDRESS l,PHYSICAL_ADDRESS h,PHYSICAL_ADDRESS b,int cache,int node){(void)l;(void)h;(void)b;(void)node;assert(cache==MmNonCached&&!locked);if(++chunk_calls==fail_chunk)return NULL;void*p=malloc(n);assert(p);chunk_ptr[chunk_calls]=p;chunk_size[chunk_calls]=n;chunk_live++;return p;}
static PHYSICAL_ADDRESS MmGetPhysicalAddress(void*p){for(int i=1;i<=chunk_calls;i++)if(chunk_ptr[i]==p)return(PHYSICAL_ADDRESS){bad_physical==i?((int64_t)1<<42):0x10000000ll+(int64_t)i*0x800000+4096};abort();}
static void MmFreeContiguousMemorySpecifyCache(void*p,size_t n,int cache){assert(cache==MmNonCached);for(int i=1;i<=chunk_calls;i++)if(chunk_ptr[i]==p){assert(n==chunk_size[i]);chunk_ptr[i]=NULL;chunk_live--;free(p);return;}abort();}
typedef struct {ULONG SizeOfBitMap;ULONG*Buffer;} RTL_BITMAP;
static void RtlInitializeBitMap(RTL_BITMAP*b,ULONG*p,ULONG n){b->SizeOfBitMap=n;b->Buffer=p;}
static bool bit(RTL_BITMAP*b,ULONG i){return(b->Buffer[i/32]>>(i%32))&1;}
static ULONG RtlFindClearBitsAndSet(RTL_BITMAP*b,ULONG n,ULONG hint){(void)hint;assert(locked);for(ULONG i=0;i+n<=b->SizeOfBitMap;i++){ULONG k=0;while(k<n&&!bit(b,i+k))k++;if(k==n){for(k=0;k<n;k++)b->Buffer[(i+k)/32]|=1u<<((i+k)%32);return i;}i+=k;}return MAXULONG;}
static bool RtlAreBitsSet(RTL_BITMAP*b,ULONG i,ULONG n){assert(locked);for(ULONG k=0;k<n;k++)if(!bit(b,i+k))return false;return true;}
static void RtlClearBits(RTL_BITMAP*b,ULONG i,ULONG n){assert(locked);for(ULONG k=0;k<n;k++)b->Buffer[(i+k)/32]&=~(1u<<((i+k)%32));}
typedef struct {unsigned MdlFlags;unsigned char *cpu;PFN_NUMBER pfns[4];} MDL,*PMDL;
static void MmInitializeMdl(PMDL p,void*v,size_t n){(void)v;assert(n==16384);memset(p,0,sizeof(*p));}
#define MmGetMdlPfnArray(p) ((p)->pfns)
static size_t AgxwMemoryLeafMdlStride(void){return sizeof(MDL);}
typedef struct {PMDL Mdl;void*CpuAddress;uint64_t*PhysicalPages;size_t PageCount,Size;int CacheType;} AGXW_KERNEL_ALLOCATION,*PAGXW_KERNEL_ALLOCATION;
typedef struct {PMDL Mdl;int CacheType;} AGXW_ALLOCATION_SOURCE_ALIAS,*PAGXW_ALLOCATION_SOURCE_ALIAS;
struct ntasi_agx_bo_shadow_page {unsigned bound,source_count;uint64_t source_pa[4];};
struct _RECORD;struct _ADAPTER;
typedef struct _ALLOC {struct agxw_allocation_plan Plan;LONG SubmissionReferenceCount,DisplayReferenceCount,ReadMappingReferenceCount,DestroyPending,GpuWriteCompletedCount,PrimaryWriteReferenceCount;UINT Width,Height;D3DDDIFORMAT Format;unsigned char *source_bytes;uint64_t source_base;bool mapped,StandardGpuActive,DirectScanout,PrimaryCpuWriteActive,PrimaryCpuWriteFailed,PrimaryCpuWriteCompleted;void*ContentDonor;struct _ADAPTER*Adapter;SIZE_T ShadowPageCount;struct _RECORD*FallbackRecords;} ALLOC,AGXW_ALLOCATION,*PAGXW_ALLOCATION;
typedef struct _RECORD {struct ntasi_agx_bo_shadow_page Page;struct{PAGXW_ALLOCATION Allocation;SIZE_T PageIndex;struct _RECORD*Record;uint64_t Generation,PhysicalAddress;}Lookup;ULONG State;UCHAR BackingOwnership;PAGXW_ALLOCATION Allocation;SIZE_T PageIndex;AGXW_KERNEL_ALLOCATION Backing;AGXW_ALLOCATION_SOURCE_ALIAS Alias;LONG DisplayReferenceCount;BOOLEAN TransactionReserve;} AGXW_ALLOCATION_FALLBACK_RECORD,*PAGXW_ALLOCATION_FALLBACK_RECORD;
typedef struct {PAGXW_ALLOCATION Allocation;} AGXW_DISPLAY_ALLOCATION_VIEW,*PAGXW_DISPLAY_ALLOCATION_VIEW;
typedef struct {bool InUse;uint64_t Generation;SIZE_T OffsetInPages,NumberOfPages;LONG DisplayReferenceCount;} AMAP,*PAGXW_APERTURE_MAPPING;
typedef struct _ADAPTER {void *G17PrimaryWriteQuarantine;AMAP *ApertureMappings;ULONG ApertureMappingCapacity;LONG64 AllocationShadowCopyInBytes,AllocationShadowCopyOutBytes;LONG DisplayScanoutMode,DisplayFlipPoisoned,DisplayBltFlipNoSlotCount,DisplayBltFlipRefusedCount,DisplayBltFlipQueuedCount;LONG64 DisplayBltFlipPendingAddress,DisplayFlipGeneration;void*DisplayBltFlipPendingAllocation;LONG PagingFailureDetail;ULONG G17PrimaryWriteQuarantineCount;bool G17PrimaryWriteContract,Started,Stopping;void*G17PrimaryPool;LONG BackingPoolReady;ULONG BackingPoolPageCount;struct{ULONG kmd_noncached_first_page;}BackingPoolPartition;struct{uint64_t data_base;}BackingPoolHeader;} ADAPTER,*PAGXW_ADAPTER;
static ADAPTER adapter;
static void AgxwMemoryLock(PAGXW_ADAPTER a){(void)a;assert(!locked);locked=1;}
static void AgxwMemoryUnlock(PAGXW_ADAPTER a){(void)a;assert(locked);locked=0;}
static const struct agxw_hardware_profile*AgxwHardwareProfile(PAGXW_ADAPTER a){(void)a;return agxw_profile_lookup(profile);}
static bool AgxwUsesG17Backend(PAGXW_ADAPTER a){(void)a;return true;}
static void AgxwMemorySourceAliasRelease(AGXW_ALLOCATION_SOURCE_ALIAS*a){(void)a;}
static NTSTATUS AgxwBackingPoolLease(PAGXW_ADAPTER a,ULONG n,int c,bool spill,ULONG*f,void**cpu){(void)a;(void)n;(void)c;(void)spill;(void)f;(void)cpu;abort();}
static void AgxwBackingPoolRelease(PAGXW_ADAPTER a,ULONG f,ULONG n,int c){(void)a;(void)f;(void)n;(void)c;abort();}
static bool AgxwBackingPoolElasticReleaseLocked(PAGXW_ADAPTER a,void*p,size_t n){(void)a;(void)p;(void)n;abort();}

#define AGXW_G17R_SLOTS 4
struct agxw_g17_job {bool retired;};
typedef struct {bool Inflight,JobBroken,Published;uint32_t Context;unsigned PendingCount;void*PrimaryWrites;struct agxw_g17_job*Job;} AGXW_G17R_VM;
struct model_boot {bool running,faulted;struct{struct{void*cpu;uint64_t physical;}regions[6];}config;};
typedef struct {struct model_boot*Boot;LONG Lost,TimeoutPending,Outstanding;AGXW_G17R_VM Vm[4];ULONG IdleServiceMs,IdlePolls;uint64_t LastIdlePoll;} AGXW_G17R_STATE;
static AGXW_G17R_STATE cpu_state;static struct model_boot cpu_boot;
static AGXW_G17R_STATE*AgxwG17rState(PAGXW_ADAPTER a){(void)a;return &cpu_state;}
static bool agxw_g17_job_retirement_proven(struct agxw_g17_job*j){return j->retired;}

#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 1
#define STATUS_NOT_FOUND (-9)
typedef struct {PAGXW_ALLOCATION Allocation;PAGXW_ALLOCATION_FALLBACK_RECORD OldRecord;bool WasBound,OldDirty;SIZE_T PageIndex;} AGXW_LEAF_TRANSACTION_PAGE;
static PAGXW_ALLOCATION lookup_owner;
static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(PAGXW_ADAPTER a,uint64_t pa,PAGXW_ALLOCATION*out,SIZE_T*page){(void)a;if(lookup_owner)for(SIZE_T i=0;i<lookup_owner->ShadowPageCount;i++)if(lookup_owner->FallbackRecords[i].Backing.PhysicalPages[0]==pa){*out=lookup_owner;*page=i;return 0;}return STATUS_NOT_FOUND;}
static bool AgxwAllocationSourcePagesMapped(PAGXW_ADAPTER a,PAGXW_ALLOCATION b,const uint64_t*p){(void)a;(void)b;(void)p;return b->mapped && p[0]>=b->source_base && p[3]<b->source_base+b->Plan.allocation_size;}
static bool AgxwMemorySourceAliasMatches(const AGXW_ALLOCATION_SOURCE_ALIAS *a,const uint64_t*p){return a->Mdl && a->Mdl->cpu && a->Mdl->pfns[0]*PAGE_SIZE==p[0];}

static BOOLEAN AgxwReferenceDisplayAllocation(PAGXW_ADAPTER,HANDLE,PAGXW_DISPLAY_ALLOCATION_VIEW);
static LONG InterlockedIncrement(LONG*p){return ++*p;}
static LONG64 InterlockedIncrement64(LONG64*p){return ++*p;}
static LONG64 InterlockedExchange64(LONG64*p,LONG64 v){LONG64 o=*p;*p=v;return o;}
static void*InterlockedExchangePointer(void*volatile*p,void*v){void*o=*p;*p=v;return o;}

static LONG InterlockedDecrement(LONG *p){return --*p;}
static LONG64 InterlockedExchangeAdd64(LONG64*p,LONG64 n){LONG64 o=*p;*p+=n;return o;}
static PAGXW_ALLOCATION AgxwAllocationFromDriverHandle(HANDLE h,PAGXW_ADAPTER a){PAGXW_ALLOCATION p=h;return p&&p->Adapter==a?p:NULL;}
static bool AgxwAllocationValid(PAGXW_ALLOCATION p,PAGXW_ADAPTER a){return p&&p->Adapter==a;}
static BOOLEAN AgxwReferenceDisplayAllocation(PAGXW_ADAPTER a,HANDLE h,PAGXW_DISPLAY_ALLOCATION_VIEW v){assert(locked);PAGXW_ALLOCATION p=h;if(!AgxwAllocationValid(p,a)||p->DestroyPending)return false;p->DisplayReferenceCount++;v->Allocation=p;return true;}
static int fail_map, map_calls, fail_copy;
static void KeFlushIoBuffers(PMDL m,bool r,bool d){(void)r;(void)d;assert(m);}
static void*AgxwMemorySourceAliasMapLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION_SOURCE_ALIAS*x,unsigned n){(void)a;(void)n;assert(locked);if(++map_calls==fail_map)return NULL;return x->Mdl->cpu;}
static void AgxwMemorySourceAliasUnmapLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION_SOURCE_ALIAS*x,void*p,unsigned n){(void)a;(void)x;(void)p;(void)n;assert(locked);}
static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(PAGXW_ALLOCATION a,SIZE_T i){return i<a->ShadowPageCount?&a->FallbackRecords[i]:NULL;}
typedef struct {LONG left,top,right,bottom;} RECT;
typedef struct {MDL Mdl;} AGXW_CDD_ALIAS_MDL,*PAGXW_CDD_ALIAS_MDL;
typedef struct {unsigned char*Bytes;SIZE_T ByteCount;PMDL Mdl;} AGXW_CDD_MAPPED_SPAN,*PAGXW_CDD_MAPPED_SPAN;
static NTSTATUS AgxwCddAllocationReadyLocked(PAGXW_ADAPTER a,PAGXW_ALLOCATION p,bool primary,uint64_t*o,NTSTATUS*r,void*d){(void)d;(void)primary;assert(locked);*r=-3;if(!AgxwAllocationValid(p,a)||!p->mapped)return -3;*o=p->source_base;*r=0;return 0;}
static NTSTATUS AgxwCddMapSpanLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION*p,uint64_t base,uint64_t off,SIZE_T n,PAGXW_CDD_ALIAS_MDL m,PAGXW_CDD_MAPPED_SPAN v){(void)a;assert(locked&&base==p->source_base&&p->mapped&&off+n<=p->Plan.allocation_size);if(++map_calls==fail_map)return -1;if(n>65536)n=65536;v->Bytes=p->source_bytes+off;v->ByteCount=n;v->Mdl=&m->Mdl;return 0;}
static void AgxwCddUnmapSpan(PAGXW_CDD_ALIAS_MDL m,PAGXW_CDD_MAPPED_SPAN v){(void)m;(void)v;assert(locked);}
static NTSTATUS AgxwCddCopyLinearApertureLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION*s,uint64_t sb,const AGXW_ALLOCATION*d,uint64_t db,SIZE_T n){(void)a;assert(locked&&sb==s->source_base&&db==d->source_base&&n<=s->Plan.allocation_size&&n<=d->Plan.allocation_size);memcpy(d->source_bytes,s->source_bytes,fail_copy?n/2:n);return fail_copy?-8:0;}
static NTSTATUS AgxwCddCopyRowLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION*s,uint64_t sb,uint64_t so,const AGXW_ALLOCATION*d,uint64_t db,uint64_t doff,SIZE_T n){(void)a;assert(locked&&sb==s->source_base&&db==d->source_base&&so+n<=s->Plan.allocation_size&&doff+n<=d->Plan.allocation_size);memcpy(d->source_bytes+doff,s->source_bytes+so,n);return 0;}
static NTSTATUS AgxwCddFillRowLocked(PAGXW_ADAPTER a,const AGXW_ALLOCATION*d,uint64_t db,uint64_t off,SIZE_T pixels,UINT color){(void)a;assert(locked&&db==d->source_base&&off+pixels*4<=d->Plan.allocation_size);for(SIZE_T i=0;i<pixels;i++)((UINT32*)(d->source_bytes+off))[i]=color;return 0;}
typedef struct {uint64_t PhysicalAddress;PAGXW_ALLOCATION Allocation;uint64_t Generation;SIZE_T AperturePage;PVOID Record;uint8_t Fallback,Retained;} AGXW_DISPLAY_PHYSICAL_REFERENCE,*PAGXW_DISPLAY_PHYSICAL_REFERENCE;
typedef struct {PAGXW_ALLOCATION Allocation;SIZE_T PageIndex;} AGXW_SUBMISSION_SHADOW_REFERENCE;
static NTSTATUS AgxwValidateAllocationShadowReferenceForSubmissionLocked(PAGXW_ADAPTER a,const AGXW_SUBMISSION_SHADOW_REFERENCE*r){return AgxwAllocationValid(r->Allocation,a)&&r->Allocation->mapped?0:-3;}
static void AgxwDereferenceAllocationShadowForSubmissionLocked(PAGXW_ADAPTER a,AGXW_SUBMISSION_SHADOW_REFERENCE*r){(void)a;if(r->Allocation){r->Allocation->SubmissionReferenceCount--;r->Allocation=NULL;}}
static NTSTATUS AgxwMemoryPagingVirtualWalkLocked(PAGXW_ADAPTER a,uint32_t vm,uint64_t va,unsigned perm,void*x,uint64_t*out){(void)a;(void)vm;(void)perm;(void)x;*out=va;return 0;}
