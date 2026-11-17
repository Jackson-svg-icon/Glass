#!/usr/bin/env python3
"""Present-recopy acceptance workflow (SNAPSHOT-FLIP-FAILURES.md, fix (b)).

Builds the actual display bodies of AppleAgxWddmDisplay.c (flip start, per-blt
flip trigger, flip worker, surface cache and snapshot-slot decision, present
completion, quiesce, finalize) twice: from the worktree (the code under test)
and from --base (default 96fbc24, the parent of the fix), each against the
same models (model-kmd.c) and the same DCP (dcp-model.c on the AppleDisplay
session core and simulated DCP). Every case runs on both; result.json records
which cases fail on the base and pass on the code, pins every input and keeps
each run's output. Offline; create-only output folder.
"""
import argparse, hashlib, json, os, pathlib, subprocess, sys

H = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(H))
import build_kmd  # noqa: E402

CASES = ['fresh-each-present']


def pin(p):
    b = pathlib.Path(p).read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def run_cases(exe, where):
    out = {}
    for c in CASES:
        r = subprocess.run([str(exe), c], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        (where / ('case-%s.log' % c)).write_text(r.stdout + r.stderr)
        lines = r.stdout.strip().splitlines()
        try:
            j = json.loads(lines[-1])
        except (ValueError, IndexError):
            j = {'case': c, 'result': 'FAIL', 'error': 'no result line, rc %d' % r.returncode}
        j['returncode'] = r.returncode
        j['lines'] = [l for l in lines if l.startswith(('PASS ', 'FAIL '))]
        if r.returncode != 0:
            j['result'] = 'FAIL'
        out[c] = j
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=pathlib.Path, required=True)
    ap.add_argument('--base', default='96fbc24')
    a = ap.parse_args()
    o = a.out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    rels = ['drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c', 'drivers/AppleAgxWddm/km/AppleAgxWddm.h',
            'drivers/AppleDisplay/AppleDisplayGpuInterface.h', 'drivers/AppleDisplay/AppleDisplay.h',
            'drivers/AppleDisplay/AppleDisplayPresentCore.h',
            'integration/j813-unified-display/SNAPSHOT-FLIP-FAILURES.md']
    inputs = [build_kmd.R / r for r in rels] + [H / n for n in ('run-present-recopy.py', 'build_kmd.py', 'slicer.py',
                                                                'shim.h', 'model-kmd.c', 'dcp-model.c', 'dcp-model.h',
                                                                'present-e2e.c')]
    inputs += build_kmd.display_cores() + [build_kmd.R / 'drivers/AppleDisplay/tests/AppleDisplayJ813SessionCoreTests.c']
    before = {str(p): pin(p) for p in inputs}
    head = subprocess.run(['git', '-C', str(build_kmd.R), 'rev-parse', 'HEAD'], capture_output=True, text=True,
                          env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout.strip()
    base = subprocess.run(['git', '-C', str(build_kmd.R), 'rev-parse', a.base], capture_output=True, text=True,
                          env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout.strip()
    runs = {}
    for label, rev in (('code', None), ('base', a.base)):
        where = o / label
        exe, cmds = build_kmd.build(where, rev)
        runs[label] = {'rev': rev or 'worktree', 'commands': cmds, 'cases': run_cases(exe, where)}
    code_ok = all(c['result'] == 'PASS' for c in runs['code']['cases'].values())
    fails_on_base = sorted(c for c, v in runs['base']['cases'].items() if v['result'] != 'PASS')
    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    result = {
        'result': 'PASS' if code_ok else 'FAIL', 'hardware_qualified': False, 'head': head, 'base': base,
        'cases_passing_on_code': sorted(c for c, v in runs['code']['cases'].items() if v['result'] == 'PASS'),
        'cases_failing_on_base': fails_on_base, 'runs': runs, 'inputs': before,
        'modelled': ['Windows kernel services, work items (run by a pump), DPC requests, DXGK callbacks',
                     'Memory.c: the byte copy into a snapshot slot (fix: FillLocked/SlotPages; base: the '
                     'acquire on a cache miss), allocation views; exact, counted, lock state recorded',
                     'the DCP: AppleDisplay session core + simulated DCP (dcp-model.c), per-word byte check'],
    }
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'result': result['result'], 'code': result['cases_passing_on_code'],
                      'fails_on_base': fails_on_base}))
    return 0 if code_ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
