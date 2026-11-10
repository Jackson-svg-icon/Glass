/* SPDX-License-Identifier: MIT */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <ctype.h>
#include "vkshared.h"
static const char *icd_pin="0d280580a3a15cdcf83a9a15911776753b4d833d41a8bc2db123148ddc582d1b";
static FILE *logfile;static const char *directory;
static void logline(const char *fmt,...){va_list a;va_start(a,fmt);vprintf(fmt,a);va_end(a);fflush(stdout);
 if(logfile){va_start(a,fmt);vfprintf(logfile,fmt,a);va_end(a);fflush(logfile);}}
static int dump(unsigned phase,const void *data,size_t bytes){char path[2048];
 int n=snprintf(path,sizeof(path),"%s\\shared-phase%u.bin",directory,phase);if(n<0||(size_t)n>=sizeof(path))return 0;
 HANDLE f=CreateFileA(path,GENERIC_WRITE,0,NULL,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,NULL);if(f==INVALID_HANDLE_VALUE)return 0;
 DWORD wrote=0;BOOL okay=WriteFile(f,data,(DWORD)bytes,&wrote,NULL);BOOL flushed=FlushFileBuffers(f),closed=CloseHandle(f);
 char hash[65];vksha256_hex(data,bytes,hash);logline("SHARED_DUMP phase=%u bytes=%u sha256=%s complete=%u\n",phase,(unsigned)bytes,hash,okay&&wrote==bytes&&flushed&&closed);
 return okay&&wrote==bytes&&flushed&&closed;}
static int close_nt(HANDLE h){return CloseHandle(h)!=0;}
static int filehash(const char *path,char out[65]){HANDLE f=CreateFileA(path,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
 if(f==INVALID_HANDLE_VALUE)return 0;struct vksha256 s;vksha256_init(&s);unsigned char b[65536];DWORD n;BOOL okay;
 while((okay=ReadFile(f,b,sizeof(b),&n,NULL))&&n)vksha256_update(&s,b,n);BOOL closed=CloseHandle(f);if(!okay||!closed)return 0;vksha256_final_hex(&s,out);return 1;}
static int luid_parse(const char *s,uint32_t v[2]){if(!s||strlen(s)!=17||s[8]!=':')return 0;
 for(unsigned i=0;i<17;i++)if(i!=8&&!isxdigit((unsigned char)s[i]))return 0;
 unsigned hi=0,lo=0;if(sscanf(s,"%8x:%8x",&hi,&lo)!=2||!(hi|lo))return 0;v[0]=lo;v[1]=hi;return 1;}
int main(int argc,char **argv){
 const char *icd=NULL,*hasharg=NULL,*luid=NULL;uint32_t expected[2];
 for(int i=1;i<argc;i++){if(i+1>=argc){fprintf(stderr,"FAIL: missing value\n");return 1;}
  if(!strcmp(argv[i],"--icd"))icd=argv[++i];else if(!strcmp(argv[i],"--icd-sha256"))hasharg=argv[++i];
  else if(!strcmp(argv[i],"--adapter-luid"))luid=argv[++i];else if(!strcmp(argv[i],"--output-dir"))directory=argv[++i];
  else{fprintf(stderr,"FAIL: unknown option\n");return 1;}}
 if(!icd||!hasharg||strcmp(hasharg,icd_pin)||!luid_parse(luid,expected)||!directory||strlen(directory)>1500){fprintf(stderr,"FAIL: exact ICD, LUID and fresh output directory required\n");return 1;}
 /* Exclusive output directory is the run identity; never replace an older run. */
 if(!CreateDirectoryA(directory,NULL)){fprintf(stderr,"FAIL: output directory already exists or cannot be created\n");return 1;}
 char lp[2048];snprintf(lp,sizeof(lp),"%s\\client.log",directory);logfile=fopen(lp,"wb");if(!logfile)return 1;
 int rc=23;HMODULE module=NULL;VkInstance instance=VK_NULL_HANDLE;PFN_vkDestroyInstance destroy_instance=NULL;
 char full[4096],loaded[4096],digest[65];DWORD len=GetFullPathNameA(icd,sizeof(full),full,NULL);
 if(!len||len>=sizeof(full)||!filehash(full,digest)||strcmp(digest,icd_pin)){logline("SHARED_FAIL stage=icd_file_pin\n");goto out;}
 logline("SHARED_ICD file_sha256=%s\n",digest);
 module=LoadLibraryExA(full,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
 if(!module){logline("SHARED_FAIL stage=icd_load error=%lu\n",GetLastError());goto out;}
 len=GetModuleFileNameA(module,loaded,sizeof(loaded));if(!len||len>=sizeof(loaded)||!filehash(loaded,digest)||strcmp(digest,icd_pin))goto out;
 logline("SHARED_ICD module_sha256=%s loader_present=%u\n",digest,GetModuleHandleA("vulkan-1.dll")!=NULL);
 if(GetModuleHandleA("vulkan-1.dll"))goto out;
 typedef VkResult (VKAPI_PTR *negotiate_fn)(uint32_t*);
 negotiate_fn negotiate=(negotiate_fn)(void*)GetProcAddress(module,"vk_icdNegotiateLoaderICDInterfaceVersion");
 PFN_vkGetInstanceProcAddr gipa=(PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(module,"vk_icdGetInstanceProcAddr");
 uint32_t version=7;if(!negotiate||!gipa||negotiate(&version)!=VK_SUCCESS||version<3||version>7)goto out;
 PFN_vkCreateInstance create_instance=(PFN_vkCreateInstance)gipa(NULL,"vkCreateInstance");if(!create_instance)goto out;
 VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="j813-shared-aperture",.apiVersion=VK_API_VERSION_1_1};
 VkInstanceCreateInfo ii={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
 if(create_instance(&ii,NULL,&instance)!=VK_SUCCESS){instance=NULL;goto out;}
 destroy_instance=(PFN_vkDestroyInstance)gipa(instance,"vkDestroyInstance");if(!destroy_instance){rc=24;goto out;}
#define GET(n) PFN_##n n=(PFN_##n)gipa(instance,#n);if(!n){logline("SHARED_FAIL stage=missing_%s\n",#n);goto out;}
 GET(vkEnumeratePhysicalDevices);GET(vkGetPhysicalDeviceProperties2);GET(vkGetPhysicalDeviceQueueFamilyProperties);
 GET(vkEnumerateDeviceExtensionProperties);
 uint32_t count=0;if(vkEnumeratePhysicalDevices(instance,&count,NULL)!=VK_SUCCESS||count!=1)goto out;
 VkPhysicalDevice pd=NULL;if(vkEnumeratePhysicalDevices(instance,&count,&pd)!=VK_SUCCESS||count!=1||!pd)goto out;
 VkPhysicalDeviceIDProperties id={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
 VkPhysicalDeviceProperties2 properties={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,.pNext=&id};
 vkGetPhysicalDeviceProperties2(pd,&properties);uint32_t got[2]={0};memcpy(got,id.deviceLUID,sizeof(got));
 int identity=id.deviceLUIDValid==VK_TRUE&&id.deviceNodeMask==1&&got[0]==expected[0]&&got[1]==expected[1]&&
   properties.properties.vendorID==0x10005&&properties.properties.deviceID==0x8142&&
   !memcmp(properties.properties.deviceName,"Apple M5 (G17G C0)",sizeof "Apple M5 (G17G C0)");
 logline("SHARED_IDENTITY valid=%u node_mask=%u luid=%08x:%08x expected=%08x:%08x result=%s\n",
  id.deviceLUIDValid,id.deviceNodeMask,got[1],got[0],expected[1],expected[0],identity?"PASS":"FAIL");if(!identity)goto out;
 uint32_t numq=0;vkGetPhysicalDeviceQueueFamilyProperties(pd,&numq,NULL);if(!numq||numq>16)goto out;
 VkQueueFamilyProperties queues[16]={0};vkGetPhysicalDeviceQueueFamilyProperties(pd,&numq,queues);uint32_t family=UINT32_MAX;
 for(uint32_t i=0;i<numq;i++)if(queues[i].queueCount&&(queues[i].queueFlags&VK_QUEUE_COMPUTE_BIT)){family=i;break;}
 if(family==UINT32_MAX)goto out;
 uint32_t ne=0;if(vkEnumerateDeviceExtensionProperties(pd,NULL,&ne,NULL)!=VK_SUCCESS||!ne||ne>512)goto out;
 VkExtensionProperties exts[512];uint32_t capacity=ne;if(vkEnumerateDeviceExtensionProperties(pd,NULL,&ne,exts)!=VK_SUCCESS||ne>capacity)goto out;
 int external=0;for(uint32_t i=0;i<ne;i++)external|=!strcmp(exts[i].extensionName,VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);if(!external)goto out;
 struct shared_api api={.log=logline,.dump=dump,.close_handle=close_nt};
#define BIND(n) api.n=(PFN_##n)gipa(instance,#n);
 SHARED_API(BIND)
#undef BIND
 rc=shared_run(&api,pd,family);
#undef GET
out:
 if(rc!=24){if(instance&&destroy_instance){logline("SHARED_INSTANCE_DESTROY>\n");destroy_instance(instance,NULL);instance=NULL;logline("SHARED_INSTANCE_DESTROY< complete=1\n");}
  if(module)FreeLibrary(module);}
 logline("SHARED_EXIT code=%d cleanup_complete=%u hardware_qualified=0\n",rc,rc!=24);
 if(logfile){int okay=fclose(logfile)==0;logfile=NULL;if(!okay&&rc==0)rc=23;}
 return rc;
}
