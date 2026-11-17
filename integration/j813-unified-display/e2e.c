/* Actual Mu publisher -> AML resources -> actual KMD admission -> embedded
 * backend setter. OS/ADT/registry effects only are modeled; no hardware. */
#include "shim.h"
static uint32_t chip=0x8142,board=0x24;
static bool missing,ram_overlap;
static uint64_t base[6]={0x20000000000ULL,0x20000100000ULL,0x20000200000ULL,
                         0x20000300000ULL,0x20000400000ULL,0x20000600000ULL};
static uint64_t size[6]={0x4000,0x4000,0x44000,0x4000,0x134000,0x130000};
static const char *names[]={"gfx-handoff","gpu-region","gfx-shared-region","gfx-shared-l2-region","gfx-data","gfx1-data"};
bool PcdAppleG17GpuProbe=true,PcdAppleJ813DisplayDevice=true,PcdAppleJ813UnifiedDisplay=true; /* allow gate */
/* /chosen marker aura,windows-unified-display-v1: 0 absent, 1 exactly 4 bytes LE 1,
 * 2 wrong length (3 bytes), 3 wrong value (2). */
static int marker_mode=1;static unsigned marker_warnings,marker_reads;
static uint8_t marker_bytes[4];struct aura_dt_node{int chosen;};static struct aura_dt_node chosen_node={1};
dt_node_t *dt_get(const char*n){return !strcmp(n,"/chosen")?&chosen_node:NULL;}
void *dt_prop(dt_node_t*node,const char*k,size_t*n){
 if(node!=&chosen_node||strcmp(k,"aura,windows-unified-display-v1")||marker_mode==0)return NULL;
 marker_reads++;uint32_t v=marker_mode==3?2u:1u;memcpy(marker_bytes,&v,4);*n=marker_mode==2?3u:4u;return marker_bytes;}
void aura_debug(unsigned level,const char*fmt,...){
 if((level&DEBUG_WARN)&&!strncmp(fmt,"Aura display: unified marker",28))marker_warnings++;}
static int map(UINTN*n,EFI_GCD_MEMORY_SPACE_DESCRIPTOR**p){*n=1;*p=calloc(1,sizeof(**p));(*p)->GcdMemoryType=EfiGcdMemoryTypeSystemMemory;(*p)->BaseAddress=ram_overlap?base[0]:0x30000000000ULL;(*p)->Length=0x10000;return 0;}
static EFI_DXE_SERVICES ds={map};EFI_DXE_SERVICES *gDS=&ds;
const void *dt_get_prop(const char *node,const char *name,size_t*n){
 *n=4;if(!strcmp(name,"chip-id"))return &chip;if(!strcmp(name,"board-id"))return &board;
 if(!strcmp(name,"compatible")){if(missing)return NULL;return "test";}
 if(strcmp(node,"/arm-io/sgx"))return NULL;
 for(unsigned i=0;i<6;i++){char v[64];snprintf(v,sizeof(v),"%s-base",names[i]);if(!strcmp(v,name)){*n=8;return base+i;}snprintf(v,sizeof(v),"%s-size",names[i]);if(!strcmp(v,name)){*n=8;return size+i;}}
 return NULL;
}
int AsciiSPrint(char*out,size_t n,const char*fmt,...){char f[128];size_t i;for(i=0;fmt[i]&&i+1<sizeof(f);i++)f[i]=(fmt[i]=='a'&&i&&fmt[i-1]=='%')?'s':fmt[i];f[i]=0;va_list v;va_start(v,fmt);int r=vsnprintf(out,n,f,v);va_end(v);return r;}
static unsigned get_info,reg_writes,setter_calls;
static CM_RESOURCE_LIST resources;
static unsigned char record[1024];static size_t record_size;
int KeGetCurrentIrql(void){return 0;}int AppleDisplayJ813OwnerActive(void){return 0;}
void RtlInitUnicodeString(UNICODE_STRING*u,const WCHAR*s){u->Buffer=(WCHAR*)s;size_t n=0;while(s[n])n++;u->Length=n*2;u->MaximumLength=u->Length+2;}
int RtlEqualUnicodeString(const UNICODE_STRING*a,const UNICODE_STRING*b,BOOLEAN ci){(void)ci;return a->Length==b->Length&&!memcmp(a->Buffer,b->Buffer,a->Length);}
NTSTATUS IoGetDeviceProperty(void*p,int k,ULONG cap,void*out,ULONG*n){(void)p;assert(k==DevicePropertyHardwareID);const WCHAR ids[]=L"ACPI\\AURA8171\0";*n=sizeof(ids);assert(cap>=*n);memcpy(out,ids,*n);return 0;}
NTSTATUS IoOpenDeviceRegistryKey(void*p,int t,int a,HANDLE*k){(void)p;(void)t;(void)a;*k=(void*)1;return 0;}
NTSTATUS ZwSetValueKey(HANDLE k,UNICODE_STRING*n,int t,int type,void*v,ULONG bytes){(void)k;(void)n;(void)t;assert(type==REG_BINARY&&bytes<=sizeof(record));memcpy(record,v,bytes);record_size=bytes;reg_writes++;return 0;}
NTSTATUS ZwFlushKey(HANDLE k){(void)k;return 0;}void ZwClose(HANDLE k){(void)k;}
PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(void){PPHYSICAL_MEMORY_RANGE p=calloc(2,sizeof(*p));p[0].BaseAddress.QuadPart=ram_overlap?base[0]:0x30000000000ULL;p[0].NumberOfBytes.QuadPart=0x10000;return p;}
void ExFreePool(void*p){free(p);}int AgxwReadStartMode(void*p){(void)p;return 2;}
static NTSTATUS info(void*h,DXGK_DEVICE_INFO*i){(void)h;get_info++;i->TranslatedResourceList=&resources;return 0;}
static PAPPLE_DISPLAY_DEVICE AppleDisplayJ813EmbeddedDevice;
static volatile LONG AppleDisplayJ813EmbeddedClaimed;
static struct asi_j813_range AppleDisplayJ813EmbeddedMemory[ASI_J813_RESOURCE_COUNT];
#include "setter.inc"
#include "g17.inc"
static uint8_t *load(const char*p,size_t*n){FILE*f=fopen(p,"rb");assert(f);fseek(f,0,SEEK_END);*n=ftell(f);rewind(f);uint8_t*b=malloc(*n);assert(fread(b,1,*n,f)==*n);fclose(f);return b;}
static bool admitted(uint8_t*b,size_t n){return AppleG17GpuTableAdmitted((void*)b,n)&&AppleJ813DisplayTableAdmitted((void*)b,n);}
static void descriptors(uint8_t*b,size_t n){resources.Count=1;resources.List[0].PartialResourceList.Count=0;for(size_t i=36;i+46<=n;i++)if(b[i]==0x8a&&b[i+1]==0x2b&&b[i+2]==0&&b[i+3]==0){unsigned x=resources.List[0].PartialResourceList.Count++;assert(x<17);CM_PARTIAL_RESOURCE_DESCRIPTOR*d=&resources.List[0].PartialResourceList.PartialDescriptors[x];d->Type=CmResourceTypeMemory;memcpy(&d->u.Memory.Start.QuadPart,b+i+14,8);uint64_t len;memcpy(&len,b+i+38,8);assert(len<=UINT32_MAX);d->u.Memory.Length=len;d->Flags=((b[i+5]>>1)&3)==1?0x20:0;i+=45;}}
int main(int argc,char**argv){assert(argc==5);size_t n[3];uint8_t*t[3];for(int i=0;i<3;i++)t[i]=load(argv[i+1],n+i);const char*c=argv[4];
 marker_mode=!strcmp(c,"legacy")?0:!strcmp(c,"marker-length")?2:!strcmp(c,"marker-value")?3:1;
 const bool legacy=marker_mode!=1;
 if(!strcmp(c,"missing-dcp"))missing=true;if(!strcmp(c,"wrong-chip"))chip++;
 if(!strcmp(c,"reserved-ram"))ram_overlap=true;if(!strcmp(c,"reserved-overlap"))base[1]=base[0];
 if(!strcmp(c,"reserved-wrap"))base[0]=UINT64_MAX-0x3fff;
 if(!strcmp(c,"data-size"))size[4]+=0x4000;
 bool a[3];for(int i=0;i<3;i++)a[i]=admitted(t[i],n[i]);
 bool malformed=!strcmp(c,"missing-dcp")||!strcmp(c,"wrong-chip")||!strcmp(c,"reserved-ram")||!strcmp(c,"reserved-overlap")||!strcmp(c,"reserved-wrap")||!strcmp(c,"data-size");
 /* Selection is latched: every table admission above read the marker once. */
 assert(marker_reads==(marker_mode==0?0u:1u));
 assert(marker_warnings==(marker_mode>=2?1u:0u));
 if(legacy){assert(a[0]&&a[1]&&!a[2]);}
 else if(malformed){assert(!a[0]&&!a[1]&&!a[2]);}
 else {assert(!a[0]&&!a[1]&&a[2]);descriptors(t[2],n[2]);assert(resources.List[0].PartialResourceList.Count==16);
 CM_PARTIAL_RESOURCE_DESCRIPTOR*d=resources.List[0].PartialResourceList.PartialDescriptors;
 bool bad=strcmp(c,"unified")&&strcmp(c,"duplicate-owner");
 if(!strcmp(c,"driver-extra"))resources.List[0].PartialResourceList.Count++;
 if(!strcmp(c,"driver-irq"))d[10].Type=2;
 if(!strcmp(c,"driver-flags"))d[3].Flags=0;
 if(!strcmp(c,"driver-dcp"))d[10].u.Memory.Start.QuadPart+=0x4000;
 if(!strcmp(c,"driver-reorder")){CM_PARTIAL_RESOURCE_DESCRIPTOR tmp=d[9];d[9]=d[10];d[10]=tmp;}
 if(!strcmp(c,"driver-ram"))ram_overlap=true;
 if(!strcmp(c,"driver-overlap"))d[4].u.Memory.Start=d[3].u.Memory.Start;
 AGXW_ADAPTER adapter={.PhysicalDeviceObject=(void*)1};DXGKRNL_INTERFACE dx={sizeof(dx),NULL,info};BOOLEAN handled=false;
 int r=AgxwJ813UnifiedPreflight(&adapter,&dx,&handled);assert(handled&&get_info==1&&reg_writes==1&&record_size>24);assert(((ULONG*)record)[3]==7);
 if(bad){assert(r==STATUS_DEVICE_CONFIGURATION_ERROR&&!adapter.Display.EmbeddedResourceInventoryReady&&AppleDisplayJ813EmbeddedDevice==NULL);}
 else {assert(r==STATUS_NOT_SUPPORTED&&adapter.Display.EmbeddedResourceInventoryReady&&AppleDisplayJ813EmbeddedDevice==&adapter.Display&&((LONG*)record)[4]==0);
 assert(adapter.J813UnifiedResourcesReady);
 if(!strcmp(c,"unified")){
  static const struct agxw_hardware_profile j813={.id=AGXW_PROFILE_J813},g14={.id=AGXW_PROFILE_G14};
  struct agxw_g17_platform cached={0};unsigned queries=get_info;
  adapter.StartMode=AGXW_START_MODE_FULL;adapter.HardwareProfile=&j813;
  assert(AgxwIsJ813UnifiedOwner(&adapter)&&!AgxwUsesG17Backend(&adapter));
  /* Corrupt the live callback result after admission: startup must use the
     immutable snapshot and must not invoke that callback again. */
  uint64_t live=d[0].u.Memory.Start.QuadPart;d[0].u.Memory.Start.QuadPart=1;
  assert(AgxwG17AdmitUnifiedResources(&cached,&adapter)==0&&get_info==queries);
  assert(cached.resources.count==9&&cached.resources.base[0]==live);
  for(unsigned i=0;i<AGXW_G17_REGIONS;i++)assert(cached.config.regions[i].physical==adapter.J813UnifiedResources.gpu[i+3].start);
  struct agxw_g17_platform legacy={0};assert(AgxwG17AdmitResources(&legacy,&dx,sizeof(dx))==STATUS_DEVICE_CONFIGURATION_ERROR);
  d[0].u.Memory.Start.QuadPart=live;resources.List[0].PartialResourceList.Count=9;
  assert(AgxwG17AdmitResources(&legacy,&dx,sizeof(dx))==0);
  assert(!memcmp(cached.resources.base,legacy.resources.base,sizeof(cached.resources.base)));
  resources.List[0].PartialResourceList.Count=16;
  adapter.G17Session=(void*)1;assert(AgxwUsesG17Backend(&adapter)&&!AgxwIsG17Render(&adapter));
  assert(AgxwG17AdmitUnifiedResources(&cached,&adapter)==STATUS_INVALID_DEVICE_STATE);
  adapter.G17Session=NULL;adapter.Started=true;assert(AgxwG17AdmitUnifiedResources(&cached,&adapter)==STATUS_INVALID_DEVICE_STATE);adapter.Started=false;
  adapter.HardwareProfile=&g14;assert(!AgxwIsJ813UnifiedOwner(&adapter)&&AgxwG17AdmitUnifiedResources(&cached,&adapter)==STATUS_INVALID_DEVICE_STATE);adapter.HardwareProfile=&j813;
  adapter.J813UnifiedResourcesReady=false;adapter.G17Session=(void*)1;assert(!AgxwUsesG17Backend(&adapter));
  adapter.StartMode=AGXW_START_MODE_G17_RENDER;assert(AgxwUsesG17Backend(&adapter)&&AgxwIsG17Render(&adapter));
  adapter.StartMode=AGXW_START_MODE_FULL;adapter.G17Session=NULL;adapter.J813UnifiedResourcesReady=true;
  adapter.J813UnifiedResources.gpu[0].start=1;assert(AgxwG17AdmitUnifiedResources(&cached,&adapter)==STATUS_DEVICE_CONFIGURATION_ERROR);adapter.J813UnifiedResources.gpu[0].start=live;
  queries=get_info;assert(AgxwJ813UnifiedPreflight(&adapter,&dx,&handled)==STATUS_INVALID_DEVICE_STATE&&get_info==queries);
 }

 if(!strcmp(c,"duplicate-owner")){AGXW_ADAPTER other={.PhysicalDeviceObject=(void*)2};r=AgxwJ813UnifiedPreflight(&other,&dx,&handled);assert(r==STATUS_INVALID_DEVICE_STATE&&!other.Display.EmbeddedResourceInventoryReady&&AppleDisplayJ813EmbeddedDevice==&adapter.Display);}}
 }
 printf("{\"case\":\"%s\",\"result\":\"PASS\",\"marker\":%d,\"marker_warnings\":%u,\"published\":[%d,%d,%d],\"dxgk_queries\":%u,\"adapter_started\":false,\"hardware\":false}\n",c,marker_mode,marker_warnings,a[0],a[1],a[2],get_info);
 for(int i=0;i<3;i++)free(t[i]);return 0;}
