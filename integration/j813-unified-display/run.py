#!/usr/bin/env python3
"""Actual Mu admission/compiled AML -> KMD admission -> embedded owner routing.
No firmware-model GPU/DCP startup and no hardware. Outputs are create-only.
"""
import argparse, hashlib, json, pathlib, re, shutil, subprocess
R = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent

def digest(p):
    b=p.read_bytes();return {'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest()}
def function(text,name):
    m=re.search(r'(?m)^(?:static )?[^\n]*\b'+re.escape(name)+r'\(',text)
    assert m,name
    end=text.index('\n}\n',m.start())+3
    return text[m.start():end]
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--mu',type=pathlib.Path,required=True);ap.add_argument('--out',type=pathlib.Path,required=True)
    a=ap.parse_args();mu=a.mu.resolve();out=a.out.resolve();out.mkdir(parents=True,exist_ok=False)
    sources={};commands=[]
    def bind(p):sources[str(p.resolve())]=digest(p)
    def run(cmd,label):
        commands.append(cmd);r=subprocess.run(cmd,capture_output=True,text=True)
        (out/(label+'.log')).write_text(r.stdout+r.stderr)
        assert r.returncode==0,(label,r.returncode,r.stderr[-1000:]);return r.stdout
    for p in HERE.iterdir():
        if p.is_file():bind(p)
    amls=[]
    for name in ['GPU','DISP','GPUF']:
        p=mu/'Platform/MacBookAir2026Pkg/AcpiTables'/f'{name}.asl';bind(p)
        run(['/opt/homebrew/bin/iasl','-p',str(out/name),str(p)],name);amls.append(str(out/(name+'.aml')))
    compiled=[]
    # Merged Mu (codex/j813-mu-quiet-unified): selection by the /chosen marker.
    for name in ['AuraG17GpuDevice','AuraJ813DisplayDevice','AuraJ813UnifiedDisplay']:
        p=mu/'Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe'/f'{name}.c';bind(p)
        text=re.sub(r'^#include[^\n]*\n','',p.read_text(),flags=re.M)
        q=out/f'{name}.c';q.write_text('#include "shim.h"\n'+text);compiled.append(str(q))
    h=mu/'Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AuraJ813UnifiedDisplay.h';bind(h)
    assert '#define AURA_J813_UNIFIED_DISPLAY_MARKER  "aura,windows-unified-display-v1"' in h.read_text(),'marker name drift'
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddmJ813.c';bind(p)
    # The no-producer gate in AppleAgxWddmJ813.c uses the driver's own owner predicate.
    owner=function((R/'drivers/AppleAgxWddm/km/AppleAgxWddm.h').read_text(),'AgxwIsJ813UnifiedOwner')
    q=out/'kmd.c';q.write_text('#include "shim.h"\n'+owner+re.sub(r'^#include[^\n]*\n','',p.read_text(),flags=re.M));compiled.append(str(q))
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddmG17.c';bind(p);g=p.read_text()
    p=R/'drivers/AppleAgxWddm/km/AppleAgxWddm.h';bind(p);h=p.read_text()
    def declaration(text,start):
        a=text.index(start);b=text.index('};',a)+2;return text[a:b]
    selected=['#define AGXW_G17_RESOURCES 9u',declaration(g,'struct agxw_g17_resource_record\n'),
        'struct agxw_g17_platform { struct agxw_g17_resource_record resources; struct agxw_g17_boot_config config; };',
        declaration(g,'static const uint64_t AgxwG17WindowBase'),declaration(g,'static const uint64_t AgxwG17WindowSize')]
    selected += [function(h,n) for n in ['AgxwIsJ813UnifiedOwner','AgxwUsesG17Backend','AgxwIsG17Render']]
    selected += [function(g,n) for n in ['AgxwG17FinalizeResources','AgxwG17AdmitUnifiedResources','AgxwG17AdmitResources']]
    (out/'g17.inc').write_text('\n'.join(selected)+'\n')
    p=R/'drivers/AppleDisplay/AppleDisplay.c';bind(p)
    display=p.read_text();begin=display.index('enum {\n    AppleDisplayJ813ClaimFree');end=display.index('};',begin)+2
    (out/'setter.inc').write_text(display[begin:end]+'\n'+function(display,'AppleDisplayLibrarySetJ813ResourceInventory'))
    p=R/'drivers/AppleDisplay/AppleDisplayJ813Core.c';bind(p);text=p.read_text();start=text.index('static const struct asi_j813_range j813_windows');end=text.index('\n};',start)+3
    q=out/'display-resources.c';q.write_text('#include "shim.h"\n'+text[start:end]+'\n'+function(text,'asi_j813_resources_validate'));compiled.append(str(q))
    p=R/'drivers/AppleAgxWddm/core/agxw_j813_resources.c';bind(p);compiled.append(str(p))
    # Stage E: the preflight's per-blocker admission.
    p=R/'drivers/AppleAgxWddm/core/agxw_j813_admission.c';bind(p);compiled.append(str(p))
    p=R/'drivers/AppleAgxWddm/core/agxw_j813_noprod.c';bind(p);compiled.append(str(p))
    includes={str(HERE),str(out)}
    for p in (R/'drivers').rglob('*.h'):
        includes.add(str(p.parent))
    compiler='/opt/homebrew/opt/llvm/bin/clang';bind(pathlib.Path(compiler).resolve());bind(pathlib.Path('/opt/homebrew/bin/iasl').resolve())
    cmd=[compiler,'-std=c17','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-Wno-unused-variable','-Wno-unused-parameter','-fshort-wchar','-fsanitize=address,undefined','-g','-MMD','-o',str(out/'e2e')]
    for i in sorted(includes):cmd+=['-I',i]
    cmd+=compiled+[str(HERE/'e2e.c')];run(cmd,'build')
    # Bind exact selected non-system headers from compiler dependency output.
    for d in out.glob('*.d'):
        for name in d.read_text().replace('\\\n',' ').split()[1:]:
            p=pathlib.Path(name)
            if p.is_file():bind(p)
    cases=['legacy','marker-length','marker-value','unified','missing-dcp','wrong-chip','reserved-ram','reserved-overlap','reserved-wrap','data-size','driver-extra','driver-irq','driver-flags','driver-dcp','driver-reorder','driver-ram','driver-overlap','duplicate-owner','armed','armed-no-dcp','armed-bad-dcp','armed-unknown','armed-no-parameters']
    results=[json.loads(run([str(out/'e2e'),*amls,c],c)) for c in cases]
    # The shipping ABI stays closed: the actual preflight always fails Start;
    # source inspection guards accidental legacy G17R startup changes.
    current=(R/'drivers/AppleAgxWddm/km/AppleAgxWddm.c').read_text();bind(R/'drivers/AppleAgxWddm/km/AppleAgxWddm.c')
    assert 'if (!NT_SUCCESS(unifiedStatus)) return unifiedStatus;' in current
    assert 'return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;' in (R/'drivers/AppleAgxWddm/km/AppleAgxWddmJ813.c').read_text()
    manifest={'result':'PASS','hardware_qualified':False,'full_enabled':False,'cases':results,'commands':commands,'sources':sources,'limits':['OS ADT/RAM/registry/CM descriptors modeled; complete owning Mu/KMD/parser/setter bodies compiled.','Actual AML compiled; OS enumeration/resource translation remains hardware gate.','No GPU/DCP MMIO or primary ownership/cadence claim.'],'artifacts':{str(p.relative_to(out)):digest(p) for p in out.rglob('*') if p.is_file()}}
    (out/'result.json').write_text(json.dumps(manifest,indent=2)+'\n');print(json.dumps({'result':'PASS','cases':len(results),'sources':len(sources)}))
if __name__=='__main__':main()
