#!/usr/bin/env python3
import argparse,hashlib,importlib.util,json,pathlib,subprocess
HERE=pathlib.Path(__file__).resolve().parent;ROOT=HERE.parents[1];B=ROOT/'gpu/honeykrisp-port/bridge';U=ROOT/'umd/compat'
spec=importlib.util.spec_from_file_location('extract',ROOT/'integration/agx-wddm-query-allocation/run.py');x=importlib.util.module_from_spec(spec);spec.loader.exec_module(x)
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def main():
 p=argparse.ArgumentParser();p.add_argument('--mesa',required=True);p.add_argument('--output',required=True);a=p.parse_args();lib=pathlib.Path(a.mesa)/'src/asahi/lib';out=pathlib.Path(a.output).resolve();out.mkdir(parents=True,exist_ok=False)
 receipt={'hardware_accessed':False,'scope':'complete production publisher/resource ABI plus exact production consumer lease functions, host pthread/Win32 primitive model; actual Win64 ABI is checked separately against WDK','commands':[]}
 try:
  publisher=(U/'tritonBridge.c').read_text();publisher=publisher.replace('#include "triton.h"','#include "host-windows.h"').replace('#include "triton_log.h"','')
  consumer=(B/'agx_d3dkmt_bridge.c').read_text();guards='\n'.join(('static void\n' if n=='bridge_leave' else 'static bool\n')+x.function(consumer,n) for n in ['provider_revoked','bridge_enter','bridge_leave']);start=consumer.index('#define BRIDGE_INVOKE');end=consumer.index('#define PROVIDER',start);guards+=consumer[start:end]
  guards+='\nstatic struct agxw_bridge_registry g_registry;\nstatic volatile LONG g_local_calls[AGXW_BRIDGE_MAX_DEVICES],g_local_closing[AGXW_BRIDGE_MAX_DEVICES];\n'
  for name in ['consumer_enter','consumer_leave','consumer_close']:guards+=('static bool\n' if name=='consumer_enter' else 'static void\n')+x.function(consumer,name)+'\n'
  start=consumer.index('#define CONSUMER_INVOKE');end=consumer.index('static SRWLOCK g_ctx_lock',start);guards+=consumer[start:end]
  generated='#include "host-windows.h"\n#include "agxw_bridge_core.h"\n#define AGXW_STATUS_DEVICE_REMOVED ((agx_kmt_status)0xC00002B6)\n'+publisher+'\n'+guards+'\n#include "publisher.c"\n';(out/'production-publisher.c').write_text(generated)
  cmd=['clang','-std=c11','-g','-fsanitize=address,undefined','-Wno-incompatible-pointer-types','-I',str(HERE),'-I',str(U),'-I',str(B),'-I',str(lib),str(out/'production-publisher.c'),'-pthread','-o',str(out/'replay')]
  receipt['source_sha256']={str(p):sha(p) for p in [U/'tritonBridge.c',U/'tritonBridge.h',U/'aurora_gpu_bridge.h',B/'agx_d3dkmt_bridge.c',B/'agxw_bridge_core.h',B/'agxw_bridge_ddi.h',lib/'agx_d3dkmt.h',HERE/'publisher.c',HERE/'host-windows.h',HERE/'run-publisher.py']}
  for name,command in [('build',cmd),('run',[str(out/'replay')])]:
   r=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30);(out/(name+'.log')).write_text(r.stdout);receipt['commands'].append({'argv':command,'returncode':r.returncode})
   if r.returncode:raise RuntimeError(name+' failed: '+str(out/(name+'.log')))
  receipt['checks']=sum(l.startswith('PASS ') for l in (out/'run.log').read_text().splitlines());receipt['verdict']='PASS'
 except Exception as e:receipt['verdict']='FAIL';receipt['error']=str(e)
 receipt['artifacts_sha256']={p.name:sha(p) for p in out.iterdir() if p.is_file()};(out/'result.json').write_text(json.dumps(receipt,indent=2)+'\n');print(json.dumps({'verdict':receipt['verdict'],'checks':receipt.get('checks'),'error':receipt.get('error'),'result':str(out/'result.json')}));return receipt['verdict']!='PASS'
if __name__=='__main__':raise SystemExit(main())
