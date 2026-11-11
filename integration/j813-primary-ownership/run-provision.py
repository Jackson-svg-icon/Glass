#!/usr/bin/env python3
"""Extend primary ownership with actual pool→records→retired reuse workflow."""
import argparse,hashlib,json,os,subprocess,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
from run import function
H=Path(__file__).resolve().parent;S=H.parents[1];D=S/'drivers/AppleAgxWddm'
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def main():
 p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=False)
 src=D/'km/AppleAgxWddmMemory.c';t=src.read_text()
 block=t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
 pool=t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
 g=o/'provision-actual.h';g.write_text('#include "provision-shim.h"\n'+block+pool+function(t,'AgxwMemoryFallbackRecordsProvision')+'\n'+function(t,'AgxwMemoryFallbackRecordsDestroy')+'\n'+function((D/'km/AppleAgxWddmG17Render.c').read_text(),'AgxwG17RenderCpuAccessReadyLocked')+'\n'+function(t,'AgxwPrimaryWriteAllocationValid')+'\n'+function(t,'AgxwLeafTransactionValidateOldBindingLocked')+'\n'+'\n'.join(function(t,n)for n in ['AgxwPrimaryCpuBeginLocked','AgxwPrimaryCpuRowLocked','AgxwPrimaryCpuEndLocked'])+'\n')
 # Actual CreateAllocation and teardown call placement remains a separately
 # stated source binding, not a claim to emulate the entire Windows DDI.
 create=function(t,'AgxwCreateAllocationImpl');assert create.index('AgxwG17PrimaryPlanValid(&plan)')<create.index('ExAllocatePool2(')<create.index('AgxwMemoryFallbackRecordsProvision(')<create.index('allocation->Magic =')
 cdd=function(t,'AgxwExecuteCddPresentInternal');assert cdd.index('Adapter->G17PrimaryWriteContract')<cdd.index('AgxwAdoptNoteCddTouchLocked')
 assert 'AgxwPrimaryCpuEndLocked(destination, status)'in cdd
 transfer=function(t,'AgxwMemoryPagingTransferLocked');assert transfer.index('Adapter->G17PrimaryWriteContract')<transfer.index('AgxwPagingTransferSideBegin(')
 transaction=function(t,'AgxwPrepareAllocationLeafTransactionLocked');assert transaction.index('if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY)')<transaction.index('AgxwLeafTransactionValidateOldBindingLocked(')
 copy=function(t,'AgxwMemoryCopyPrimaryIntoFallbackBackingLocked');assert copy.index('Adapter->G17PrimaryWriteContract')<copy.index('RtlCopyMemory')
 files=[src,D/'km/AppleAgxWddmG17Render.c',D/'core/agxw_dma_copy.c',D/'core/agxw_dma_copy.h',D/'core/agxw_profile.c',D/'core/agxw_profile.h',D/'core/agxw_contract.c',S/'drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c',S/'drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.h',D/'km/AppleAgxWddm.h',D/'core/agxw_memory.h',D/'core/agxw_contract.h',H/'run.py',H/'run-provision.py',H/'provision-shim.h',H/'provision-e2e.c',H/'provision-copy.h',H/'PROVISIONING.md',S/'integration/j813-unified-display/PRIMARY-PROVISIONING-FAILURES.md']
 sources={str(x):sha(x)for x in files};cc='/usr/bin/clang';actual=subprocess.check_output(['xcrun','--find','clang'],text=True).strip()
 cmd=[cc,'-std=c11','-g','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-multichar','-fsanitize=address,undefined','-I'+str(H),'-I'+str(o),'-I'+str(D/'core'),'-I'+str(S/'drivers/AppleAgxGpu/cores/agx-uat-core'),str(H/'provision-e2e.c'),str(D/'core/agxw_dma_copy.c'),str(D/'core/agxw_profile.c'),str(D/'core/agxw_contract.c'),str(S/'drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c'),'-o',str(o/'e2e')]
 j=dict(schema=1,result='INCOMPLETE',sources=sources,generated_sha256=sha(g),argv=cmd,tools={cc:sha(cc),actual:sha(actual)},hardware_qualified=False,full_enabled=False,model=['Windows noncached chunk allocator and PFNs; interlocked/DeviceLock/bitmap primitives','Actual initializer, complete fallback provision/destruction, plan predicate and pool lease/release','CreateAllocation and CDD refusal placement source-bound; whole Windows DDI and firmware not executed'])
 try:
  r=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(o/'build.log').write_bytes(r.stdout);assert not r.returncode,'build'
  r=subprocess.run([o/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(o/'trace.log').write_bytes(r.stdout);assert not r.returncode,'workflow'
  j['checks']=sum(x.startswith(b'PASS ')for x in r.stdout.splitlines())
  original=g.read_text();j['mutants']=[]
  for name,needle,replacement,witness in [
   ('skip_dcp_transaction','Adapter->G17PrimaryWriteContract && allocation != NULL &&','FALSE && allocation != NULL &&','actual leaf admission refuses retained DCP allocation'),
   ('skip_cpu_retirement','!agxw_g17_job_retirement_proven(vm->Job)','FALSE','retained later owner slot also requires retirement'),
   ('skip_cpu_poison','else Allocation->PrimaryCpuWriteFailed = TRUE;','else Allocation->PrimaryCpuWriteFailed = FALSE;','partial CPU failure poisons exact allocation and releases CPU flag'),
   ('skip_lease_zero','RtlZeroMemory(Cpu[i], NTASI_AGX_BO_UAT_PAGE_SIZE);',';','reused surface bytes zero before new owner publication')]:
   assert original.count(needle)==1,name
   md=o/name;md.mkdir();(md/'provision-actual.h').write_text(original.replace(needle,replacement))
   mc=[('-I'+str(md))if x=='-I'+str(o)else str(md/'e2e')if x==str(o/'e2e')else x for x in cmd]
   r=subprocess.run(mc,stdout=subprocess.PIPE,stderr=subprocess.STDOUT);(md/'build.log').write_bytes(r.stdout);assert not r.returncode,name+' build'
   r=subprocess.run([md/'e2e'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));(md/'trace.log').write_bytes(r.stdout)
   rejected=r.returncode!=0 and ('FAIL '+witness).encode()in r.stdout;j['mutants'].append(dict(name=name,rejected=rejected,exit=r.returncode,witness=witness));assert rejected,name+' survived'
  j['result']='PASS'
  assert all(sha(p)==h for p,h in sources.items()),'drift'
 except Exception as e:j['result']='FAIL';j['error']=str(e)
 j['artifacts']={str(p.relative_to(o)):sha(p)for p in o.rglob('*')if p.is_file()};(o/'result.json').write_text(json.dumps(j,indent=2)+'\n');print(j['result'],j.get('error'),j.get('checks'));return j['result']!='PASS'
if __name__=='__main__':sys.exit(main())
