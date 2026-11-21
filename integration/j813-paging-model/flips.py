"""The fifth program, flips (item 178-flips): the REAL flip DDIs of km/AppleAgxWddmDisplay.c compiled on the host.

Called by run.py (build_and_run). The bodies are copied from the file's text by name, unchanged; the driver types
and the AGXW_ADAPTER members they use are sliced from the real headers by integration/j813-present-recopy/slicer.py
(reused as it is); the WDK basics are flips-shim.h; the kernel services with observable effects are flips-model.c;
the cases are flips-cases.c. The drop helpers of the fix are found by their prefix (AgxwDisplayFlipDrop), so an
older tree builds without them and the cases that need them FAIL. Failure modes: FAILURE-MODES-178-flips.md.
"""
import importlib.util
import re
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location('slicer', HERE.parent / 'j813-present-recopy/slicer.py')
slicer = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(slicer)

# The real code taken, by name (file order is restored from the text).
FUNCTIONS = [
    'AgxwDisplayRecordScanoutEvent', 'AgxwDisplayPublicationEnter', 'AgxwDisplayPublicationLeave',
    'AgxwDisplayReserveFlipSlot', 'AgxwDisplayReleaseFlipSlot', 'AgxwDisplayReleaseCompletionSlot',
    'AgxwDisplayFreeSurfaceStorage', 'AgxwDisplayReleaseSurfacePages', 'AgxwDisplayDereferenceV3',
    'AgxwInitializeDisplayFlip', 'AgxwDisplayDrainZero', 'AgxwDisplayCancelPark', 'AgxwQuiesceDisplayFlip',
    'AgxwFinalizeDisplayFlip',
    'AgxwDisplayNotifyVsyncSynchronized', 'AgxwDisplayMpoStateForSlot', 'AgxwDisplayPublishActiveMpoState',
    'AgxwDisplayReadActiveMpoState',
    'AgxwDisplayAccountRetirementPublished', 'AgxwDisplayNotifyMpo3PresentId', 'AgxwDisplayPublishLatchedMpoState',
    'AgxwDisplayVsyncCanNotify',
    'AgxwDisplayVsyncWorker', 'AgxwControlDisplayVsync', 'AgxwTraceSetAddressEntry', 'AgxwTraceSetAddressAllocationView',
    'AgxwTraceSetAddressResult', 'AgxwMpoRectIsFullMode', 'AgxwMpoAllocationIsScanoutCompatible',
    'AgxwMpo3AttributesSupported', 'AgxwDisplayQueueMpoPlaneDisable',
    'AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3', 'AgxwSetVidPnSourceAddressWithMultiPlaneOverlay',
    'AgxwSetVidPnSourceAddressInternal', 'AgxwSetVidPnSourceAddress',
]
NEW_PREFIX = 'AgxwDisplayFlipDrop'
HEADER_INLINES = {'AgxwDiagnosticsCountersEnabled', 'AgxwDisplayAccountWait', 'AgxwIsJ813UnifiedOwner',
                  'AgxwDiagnosticsLevel', 'AgxwKmdWaitBegin', 'AgxwKmdWaitExpired', 'AgxwKmdWaitStep',
                  'AgxwKmdWaitDone', 'AgxwDiagnosticsPersistenceEnabled'}
CORE_INCLUDES = ['agx_time.h', 'agxw_j813_snapshot_copy.h', 'agxw_j813_snapshot_slot.h', 'agxw_contract.h',
                 'agxw_completion.h', 'agxw_clock.h', 'agxw_cdd_copy.h', 'agxw_kmd_wait.h', 'agxw_j813_admission.h',
                 'agxw_memory.h', 'agxw_startmode.h', 'agxw_resources.h', 'agxw_j813_resources.h', 'agxw_lifecycle.h',
                 'agxw_profile.h']
DEF = re.compile(r'(?m)^(?:static\s+|FORCEINLINE\s+|__forceinline\s+|inline\s+)*'
                 r'[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\(([^;{}]*?)\)\s*\{')


def definitions(text):
    out = {}
    for m in DEF.finditer(text):
        if m.group(1) in ('if', 'for', 'while', 'switch'):
            continue
        end = text.find('\n}\n', m.start())
        if end > 0:
            out.setdefault(m.group(1), (m.start(), end + 3))
    return out


def include_flags(tree):
    """Every driver header directory except km/ (the real AppleAgxWddm.h stays out)."""
    km = tree / 'drivers/AppleAgxWddm/km'
    dirs = sorted({str(p.parent) for p in (tree / 'drivers').rglob('*.h') if p.parent != km})
    return [x for d in dirs for x in ('-I', d)]


def generate(tree, out):
    d = tree / 'drivers/AppleAgxWddm'
    disp = (d / 'km/AppleAgxWddmDisplay.c').read_text()
    hdr = (d / 'km/AppleAgxWddm.h').read_text()
    a = tree / 'drivers/AppleDisplay'
    gpu_if, adisp, core = ((a / n).read_text() for n in ('AppleDisplayGpuInterface.h', 'AppleDisplay.h',
                                                         'AppleDisplayPresentCore.h'))
    defs = definitions(disp)
    names = [f for f in FUNCTIONS if f in defs] + sorted(f for f in defs if f.startswith(NEW_PREFIX))
    absent = [f for f in FUNCTIONS if f not in defs]
    names = sorted(set(names), key=lambda f: defs[f][0])
    bodies = [disp[defs[f][0]:defs[f][1]] for f in names]
    protos = []
    for body in bodies:
        sig = re.sub(r'(?m)^_Use_decl_annotations_\s*', '', body[:body.index('{')].strip())
        sig = re.sub(r'(?s)^/\*.*?\*/\s*', '', sig)
        protos.append(sig + ';')
    model, cases = (HERE / 'flips-model.c').read_text(), (HERE / 'flips-cases.c').read_text()
    # File-scope defines, enums, typedefs and tables of Display.c the bodies use, transitively.
    pool = [c for c in slicer.chunks(disp) if c[0] in ('define', 'typedef', 'struct', 'var')]
    todo, chosen = set(slicer.IDENT.findall('\n'.join(bodies) + model + cases)), set()
    changed = True
    while changed:
        changed = False
        for i, (kind, nm, txt) in enumerate(pool):
            if i not in chosen and nm & todo:
                chosen.add(i)
                todo |= set(slicer.IDENT.findall(txt))
                changed = True
    local = [pool[i][2] for i in sorted(chosen)]
    code = '\n'.join(bodies + local)
    used_display = set(re.findall(r'\bDisplay\.(\w+)', code + cases))
    display, display_decls = slicer.reduce_struct(adisp, '_APPLE_DISPLAY_DEVICE', 'APPLE_DISPLAY_DEVICE', used_display)
    emitted, inlines, adapter = slicer.slice_headers(
        code + '\n'.join(display_decls) + model + cases, [core, gpu_if, adisp, hdr], HEADER_INLINES, hdr,
        skip={'AGXW_ADAPTER', 'APPLE_DISPLAY_DEVICE', 'PAPPLE_DISPLAY_DEVICE', '_APPLE_DISPLAY_DEVICE'})
    emitted.append(display)
    parts = ['/* GENERATED by run.py (flips.py): the real code of km/AppleAgxWddmDisplay.c, copied unchanged. */\n',
             '#include "flips-shim.h"\n']
    parts += ['#include "%s"\n' % h for h in CORE_INCLUDES]
    if (d / 'core/agxw_j813_refill_origin.h').exists():
        parts += ['#include "agxw_j813_refill_origin.h"\n']
    parts += ['typedef struct _AGXW_ADAPTER AGXW_ADAPTER, *PAGXW_ADAPTER;\n']
    parts += emitted + [adapter] + inlines + local
    parts += ['\n/* ---- the real bodies, km/AppleAgxWddmDisplay.c ---- */\n']
    parts += [p + '\n' for p in protos] + ['#include "flips-model.c"\n'] + bodies
    parts += ['#define HARNESS_FLIP_DROP_HELPERS %d\n' % sum(1 for f in names if f.startswith(NEW_PREFIX))]
    parts += ['\n#include "flips-cases.c"\n']
    (out / 'gen-flips.c').write_text(''.join(parts))
    return names, absent


def build_and_run(tree, out):
    """Generate, compile and run; returns (CompletedProcess of the run, names copied, names absent, inputs)."""
    names, absent = generate(tree, out)
    cc = '/opt/homebrew/opt/llvm/bin/clang'
    timecore = tree / 'drivers/AppleAgxGpu/cores/agx-time-core'
    cmd = [cc, '-std=c17', '-g', '-O1', '-fshort-wchar', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
           '-Wno-unused-but-set-variable', '-Wno-missing-braces', '-Wno-unused-value', '-Wno-gnu-empty-struct',
           '-Wno-c23-extensions', '-Werror=implicit-function-declaration', '-Werror=incompatible-pointer-types',
           '-Werror=int-conversion', '-Werror=return-type', '-fsanitize=address,undefined',
           '-fno-sanitize-recover=all', '-I', str(HERE), '-I', str(out)] + include_flags(tree) + [
           str(out / 'gen-flips.c'), str(timecore / 'agx_time.c'), '-o', str(out / 'flips')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'build-flips.log').write_text(' '.join(cmd) + '\n' + b.stdout + b.stderr)
    if b.returncode != 0:
        print((b.stdout + b.stderr)[-4000:])
        raise SystemExit('flips build failed; see build-flips.log')
    r = subprocess.run([str(out / 'flips')], capture_output=True, text=True, timeout=600)
    (out / 'run-flips.log').write_text(r.stdout + r.stderr)
    inputs = [tree / 'drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c', HERE / 'flips.py', HERE / 'flips-shim.h',
              HERE / 'flips-model.c', HERE / 'flips-cases.c', HERE.parent / 'j813-present-recopy/slicer.py']
    return r, names, absent, inputs
