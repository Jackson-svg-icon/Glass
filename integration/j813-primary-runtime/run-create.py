#!/usr/bin/env python3
"""Create-path primary kind (umd rebuild R23): the real tritonCreateAliasedTexture2D, tritonIsDirectScanoutCandidate,
tritonAllocateDirectScanout and tritonDxgiToD3dFormat bodies, compiled against modeled runtime callbacks, bridge and
backend (create-shim.h, create-model.h) and driven over swap-chain and shared shapes (create-e2e.c).

Variants:
  change          this tree's umd/compat/tritonResource.c: must request no DIRECT_SCANOUT/NO_CPU_MAP allocation for
                  any shape, bridge on or off, and must still create every flip buffer as a standard primary.
  without-change  ff94438's tritonResource.c (the mutant): must fail on the flip-buffer shape.
Writes only under --out. No Windows, GPU or scanout runs.
"""
from pathlib import Path
import argparse, hashlib, json, os, re, shutil, subprocess, sys

sys.dont_write_bytecode = True
H = Path(__file__).resolve().parent
R = H.parents[1]
U = R / 'umd/compat/tritonResource.c'
K = R / 'drivers/AppleAgxWddm/core'
MUTANT_REF = 'ff944386d658a3d4e383a89bd8e70f9e65aad601'
NAMES = ['tritonDxgiToD3dFormat', 'tritonIsDirectScanoutCandidate', 'tritonAllocateDirectScanout',
         'tritonCreateAliasedTexture2D']
MUTANT_FAILURE = 'FAIL no direct-scanout flags for shape flip-buffer bridge=1'


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def function(s, name):
    pattern = (r'(?m)^(?:static )?(?:void(?: APIENTRY)?|BOOL|HRESULT|DXGI_FORMAT)[ \t\n]+' + re.escape(name) +
               r'\([^;{]*\)\n\{')
    matches = list(re.finditer(pattern, s))
    assert len(matches) == 1, (name, len(matches))
    start = matches[0].start()
    brace = s.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (s[end] == '{') - (s[end] == '}')
        end += 1
    return s[start:end] + '\n'


def program(source):
    prelude = source[source.index('typedef uint64_t TRITON_VK_IMAGE;'):source.index('SIZE_T APIENTRY')]
    return ('#include "create-shim.h"\n' + prelude + '#include "create-model.h"\n' +
            ''.join(function(source, n) for n in NAMES) + '#include "create-e2e.c"\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True)
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    files = [U, K / 'agxw_contract.c', K / 'agxw_contract.h', H / 'create-shim.h', H / 'create-model.h',
             H / 'create-e2e.c', H / 'run-create.py']
    pins = {str(p): sha(p) for p in files}
    mutant = subprocess.check_output(['git', 'show', f'{MUTANT_REF}:umd/compat/tritonResource.c'], cwd=R, text=True)
    variants = [('change', U.read_text(), True), ('without-change', mutant, False)]
    cc = Path(shutil.which(os.environ.get('CC', 'clang'))).resolve()
    result = {'scope': 'actual Triton create-path bodies; runtime callbacks, bridge, DXVK textures and layout measurement '
                       'modeled; no Windows/GPU/scanout execution',
              'hardware_accessed': False, 'source_pins': pins, 'mutant_source': f'{MUTANT_REF}:umd/compat/tritonResource.c',
              'mutant_source_sha256': hashlib.sha256(mutant.encode()).hexdigest(),
              'compiler': {'path': str(cc), 'sha256': sha(cc)}, 'cases': []}
    for name, text, success in variants:
        p = out / name
        p.mkdir()
        src = p / 'workflow.c'
        src.write_text(program(text))
        exe = p / 'workflow'
        cmd = [str(cc), '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-const-variable',
               '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-g', '-fsanitize=address,undefined',
               '-fno-omit-frame-pointer', '-I', str(H), '-I', str(K), str(src), str(K / 'agxw_contract.c'), '-o', str(exe)]
        b = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        (p / 'build.log').write_text(b.stdout)
        if b.returncode:
            raise RuntimeError('compile failed ' + str(p / 'build.log'))
        rr = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        (p / 'run.log').write_text(rr.stdout)
        passed = (rr.returncode == 0 and 'RESULT PASS' in rr.stdout) if success else \
                 (rr.returncode != 0 and MUTANT_FAILURE in rr.stdout)
        result['cases'].append({'case': name, 'passed': passed, 'returncode': rr.returncode,
                                'checks': sum(x.startswith('PASS ') for x in rr.stdout.splitlines()),
                                'observations': [x for x in rr.stdout.splitlines() if x.startswith('OBS ')],
                                'expectation': 'success' if success else MUTANT_FAILURE, 'argv': cmd})
    assert pins == {str(p): sha(p) for p in files}, 'source changed'
    result['result'] = 'PASS' if all(x['passed'] for x in result['cases']) else 'FAIL'
    result['artifacts'] = {str(p.relative_to(out)): sha(p) for p in out.rglob('*') if p.is_file()}
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(result['result'], [(x['case'], x['passed'], x['checks']) for x in result['cases']])
    return result['result'] != 'PASS'


if __name__ == '__main__':
    raise SystemExit(main())
