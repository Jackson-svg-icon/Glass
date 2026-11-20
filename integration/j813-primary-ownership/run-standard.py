#!/usr/bin/env python3
"""Actual standard primary ownership transaction; Windows PFN/CPU maps modeled."""
import argparse,hashlib,json,re,subprocess,sys,os
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
from run import function
H=Path(__file__).resolve().parent;R=H.parents[1];D=R/'drivers/AppleAgxWddm'
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=False)
 t=(D/'km/AppleAgxWddmMemory.c').read_text();g17=(D/'km/AppleAgxWddmG17Render.c').read_text()
 block=t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
 pool=t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
 funcs=['AgxwMemoryFallbackRecordsProvision','AgxwMemoryFallbackRecordsDestroy','AgxwMemoryCopySourceIntoShadowLocked','AgxwMemoryCopyShadowBytesToSourcePageLocked','AgxwStandardNativeReadyLocked','AgxwStandardNativeCopyLocked','AgxwPrimaryWriteAllocationValid','AgxwPrimaryWritesQuarantineLocked','AgxwPrimaryWritesCancelLocked','AgxwPrimaryWritesValidateLocked','AgxwPrimaryWritesPublishedLocked','AgxwPrimaryWritesCompleteLocked','AgxwCddRectInside','AgxwCddFormatsByteCompatible','AgxwStandardShadow','AgxwStandardCpuReadyLocked','AgxwStandardCddLocked','AgxwDisplayAllocationNeedsSnapshot','AgxwCddMapSpanLocked','AgxwCddUnmapSpan','AgxwStandardSnapshotCopyLocked','AgxwStandardSnapshotAcquireLocked','AgxwDereferenceDisplayPhysicalPagesLocked']
 write=t[t.index('struct _AGXW_PRIMARY_WRITE_SET {'):t.index('/* DeviceLock held. CPU source identity',t.index('struct _AGXW_PRIMARY_WRITE_SET {'))]
 # 0.20.3.0 U1b expectation: the real span mapper and its types run on standard-shim.h's Mm-level model
 # (AGXW_SHIM_MM_MODEL); the two constants it checks PFNs against are taken from the driver's own text.
 hdr=(D/'km/AppleAgxWddm.h').read_text();cdd=t[t.index('#define AGXW_CDD_ALIAS_PAGE_CAPACITY'):t.index('static ULONG AgxwCddAllocationStateLocked(')]
 (o/'aperture-consts.h').write_text(re.search(r'(?m)^#define AGXW_APERTURE_INVALID_PFN .*$',hdr).group(0)+'\n'+re.search(r'(?m)^#define AGXW_PHYSICAL_ADDRESS_LIMIT .*$',t).group(0)+'\n')
 code='#include "standard-shim.h"\n#include "agxw_cdd_copy.h"\n'+block+pool+cdd+function(g17,'AgxwG17RenderCpuAccessReadyLocked')+'\ntypedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;\n'+write+'\n#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3\n'+'\n'.join(function(t,n)for n in funcs)
 (o/'actual.h').write_text(code)
 # Exact real callers are bound, distinct from the modeled Windows scheduler.
 cdd=function(t,'AgxwExecuteCddPresentInternal');assert cdd.index('AgxwStandardCddLocked(')<cdd.index('AgxwAdoptNoteCddTouchLocked(')
 publish=function(g17,'AgxwG17rPublish');assert publish.index('AgxwPrimaryWritesValidateLocked(')<publish.index('AgxwPrimaryWritesPublishedLocked(')
 submit=(D/'km/AppleAgxWddmSubmit.c').read_text();assert 'NT_SUCCESS(execute_status) && (!Adapter->G17PrimaryWriteContract || referenced)'in submit
 files=[D/'km/AppleAgxWddmMemory.c',D/'km/AppleAgxWddmSubmit.c',D/'km/AppleAgxWddmPaging.c',D/'km/AppleAgxWddmG17Render.c',D/'km/AppleAgxWddm.h',D/'core/agxw_memory.h',D/'core/agxw_contract.h',D/'core/agxw_contract.c',D/'core/agxw_profile.c',D/'core/agxw_cdd_copy.h',D/'core/agxw_cdd_copy.c',H/'run.py',H/'run-standard.py',H/'standard-shim.h',H/'standard-e2e.c',R/'integration/j813-unified-display/STANDARD-PRIMARY-FAILURES.md']
 pins={str(p):sha(p)for p in files};cc=subprocess.check_output(['xcrun','--find','clang'],text=True).strip()
 cmd=['/usr/bin/clang','-std=c11','-g','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-multichar','-DAGXW_SHIM_MM_MODEL','-fsanitize=address,undefined','-I'+str(H),'-I'+str(o),'-I'+str(D/'core'),'-I'+str(R/'drivers/AppleAgxGpu/cores/agx-uat-core'),str(H/'standard-e2e.c'),str(D/'core/agxw_cdd_copy.c'),str(D/'core/agxw_profile.c'),str(D/'core/agxw_contract.c'),'-o',str(o/'e2e')]
 j=dict(result='INCOMPLETE',sources=pins,argv=cmd,compiler={cc:sha(cc)},hardware_qualified=False,model=['Windows allocations/PFNs, source mapping, CPU copy primitives and page-table walk/submit refs modeled','Actual pool/provision, CDD preflight/publication, v6 validate/publish/retire/copy, immutable snapshot acquire/release run together','G17 real retirement owner helper exercised; firmware produces modeled bytes after retirement boundary, no hardware claim'])
 try:
  r=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'build.log').write_bytes(r.stdout);assert not r.returncode,'build'
  r=subprocess.run([o/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'trace.log').write_bytes(r.stdout);assert not r.returncode,'workflow';j['checks']=sum(x.startswith(b'PASS ')for x in r.stdout.splitlines())
  j['result']='PASS';assert all(sha(p)==h for p,h in pins.items()),'source drift'
 except Exception as e:j['result']='FAIL';j['error']=str(e)
 j['artifacts']={str(p.relative_to(o)):sha(p)for p in o.rglob('*')if p.is_file()};(o/'result.json').write_text(json.dumps(j,indent=2)+'\n');print(j['result'],j.get('checks'),j.get('error'));return j['result']!='PASS'
if __name__=='__main__':sys.exit(main())
