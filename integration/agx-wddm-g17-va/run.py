#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential E2E: the J813 KMD's client VA rules vs Linux e50ba38's on M5.

The Rust reference (reference.rs: verbatim e50ba38 excerpts, SHA-pinned) gives
Linux's verdict for VM_BIND, the pages a byte range touches, command pointers
(user_range_contains), the USC window (QueueUscWindow::validate), VM_CREATE and
GET_PARAMS. The C replay (replay.c) gives the production verdicts: the winsys
bind/read validators over the layout the published params describe, the J813
profile's v3/v5 submit-record and DMA-range checks, the paging guard, the
job's translate_covers and the USC context validator. Every verdict must
equal Linux's except the one documented USC difference, and every KMD-owned
range in a client device VM (the driver range, its parts, every job object and
guard span) must be refused at its first byte, its last byte, straddling
either edge and whole. Mutants that each weaken one check must be caught.
See FAILURE-MODEL.md. Offline: no hardware, nothing fetched."""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
CORE = ROOT / "drivers/AppleAgxWddm/core"
KMD = ROOT / "drivers/AppleAgxGpu/cores/kmd-uapi-core"
UAT = ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core"
PROFILE_C = CORE / "agxw_profile.c"
CONTRACT_C = CORE / "agxw_contract.c"
PAGING_C = CORE / "agxw_paging.c"
PARAMS_C = CORE / "agxw_g17_params.c"
JOB_C = CORE / "agxw_g17_job.c"
C_SOURCES = [PROFILE_C, CONTRACT_C, PAGING_C, PARAMS_C, UAT / "agx_uat.c"]
HEADERS = [CORE / n for n in ("agxw_profile.h", "agxw_contract.h", "agxw_paging.h",
                              "agxw_g17_params.h", "agxw_g17_translate.h")]
JOB_REPLAY = ROOT / "integration/agx-wddm-g17-job/replay.c"

LINUX_REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
DEFAULT_LINUX = "/Volumes/Untitled/aurora-silicon/linux"
ASAHI = "drivers/gpu/drm/asahi"
LINUX_SHA = {
    "pgtable.rs": "ca3557b9a1c8c421b131fb7cb8a252ad510f8d1648208164ec6e9ea730e4c7ab",
    "util.rs": "a2a661f64f9c57d9fd154bb6bcb033a3ed2fd73c2cea826afec92946c7a5b68d",
    "m5/drm.rs": "d1b26bb5cd3cdc3747d465f6b59bf3de2bca52dd13709220c11ad465e271e509",
    "m5/command.rs": "401f084a3feb20bbd8f31bc5f2a280f80ac2e9b13acb27e45cd91a2a4ea336e3",
    "m5/vm_layout.rs": "88616d01f96b22b532f8f1fa70ec7da7cfec5a03496b4e9598d3c67f0c9d84b6",
    "m5/live_boot.rs": "6685175785c11a2d6cd839130d33425dc11d17d883f8249513ce549dee495873",
    "file.rs": "f6e0f13f1f8c332b2f923dfc3bd1218cd9cf340d07f1bd810c48576b686d181f",
}
MIN_EXCERPTS = 13

P = 0x4000
G4 = 1 << 32
M64 = (1 << 64) - 1
DRIVER_BASE = 0x10_0000_0000
KS, KE = 0x10_0040_0000, 0x18_0000_0000           # the KMD's driver range
COMPACT_END = 0x11_0000_0000
LEAF = 2048 * P                                   # one AGX leaf table, 32 MiB
RESERVED = (KS + LEAF - 1) & ~(LEAF - 1)          # DxgkCbReserveGpuVirtualAddressRange base
DATA_START, DATA_END = 0x40_0000_0000, 0x80_0000_0000
USC = 0x100_0000_0000
USER_START, USER_END = 0x4000, (1 << 42) - 0x8000
ZERO_PAGES = (0x1_0000_0000, 0x1_0002_0000)       # Honeykrisp's zero + scratch pages

# The job core's objects in the client VM (va, bytes, guard pages), as the job
# suite proves the core places them for the J813 first job (its x_objects and
# the J813 2026-09-12 hardware log). Parsed from the job replay and held here:
# a placement change is a failure (FAILURE-MODEL 11).
OBJECTS = [
    ("usc_directory", 0x11_0000_0000, 0x400000, 2), ("usc_freelist", 0x11_0040_8000, 0x4000, 1),
    ("pb_block0", 0x10_0040_0000, 0x80000, 2), ("pb_block1", 0x10_0048_8000, 0x80000, 2),
    ("pb_block2", 0x10_0051_0000, 0x80000, 2), ("page_list", 0x10_0059_8000, 0x1c000, 2),
    ("metrics", 0x10_005c_0000, 0x4000, 2), ("scene", 0x10_005d_0000, 0x4000, 2),
    ("discard", 0x10_005e_0000, 0x8000, 2), ("target", 0x10_005f_0000, 0x4000, 2),
    ("tpc", 0x10_0060_0000, 0x4000, 2), ("deflake", 0x10_0061_0000, 0x4000, 2),
    ("ta_status", 0x10_0062_0000, 0x4000, 2), ("fragment_status", 0x10_0063_0000, 0x4000, 2),
    ("auxiliary", 0x10_0064_0000, 0x8000, 2), ("compute", 0x10_0065_0000, 0x28000, 2),
] + [(f"usc_block{k}", 0x11_0041_0000 + k * 0x208000, 0x200000, 2) for k in range(19)]

# One plausible weakening per check (FAILURE-MODEL 13); each must change a verdict.
MUTANTS = [
    (PROFILE_C, "profile_user_start_driver_base",
     "     UINT64_C(0x4000),\n     (UINT64_C(1) << 42) - UINT64_C(0x8000),",
     "     UINT64_C(0x1000000000),\n     (UINT64_C(1) << 42) - UINT64_C(0x8000),"),
    (PROFILE_C, "profile_private_start_late", "     AGXW_J813_DRIVER_START,\n",
     "     AGXW_J813_DRIVER_START + UINT64_C(0x4000),\n"),
    (PROFILE_C, "profile_private_end_short", "     AGXW_J813_DRIVER_END,\n",
     "     AGXW_J813_DRIVER_END - UINT64_C(0x4000),\n"),
    (PROFILE_C, "profile_overlap_low_edge",
     "return end <= profile->private_start || address >= profile->private_end;",
     "return end <= profile->private_start + 1u || address >= profile->private_end;"),
    (PROFILE_C, "profile_overlap_high_edge",
     "return end <= profile->private_start || address >= profile->private_end;",
     "return end <= profile->private_start || address + 1u >= profile->private_end;"),
    (PROFILE_C, "usc_below_driver_base", "        ctx->usc_exec_base < profile->driver_base ||\n", ""),
    (PROFILE_C, "usc_any_alignment",
     "(profile->id == AGXW_PROFILE_J813 && (ctx->usc_exec_base & (usc_window - 1u)) != 0u)", "0"),
    (PROFILE_C, "usc_base_page_only",
     "return agxw_profile_user_range(profile, ctx->usc_exec_base, usc_window) ? 0 : -1;",
     "return agxw_profile_user_range(profile, ctx->usc_exec_base, AGXW_PAGE_SIZE) ? 0 : -1;"),
    (PROFILE_C, "submit_read_ranges_unchecked",
     "        !agxw_profile_ranges_valid(profile, read, reads) ||\n", ""),
    (PROFILE_C, "reservation_short",
     "end = profile->private_end & ~(leaf_coverage - 1u);",
     "end = (profile->private_end - 1u) & ~(leaf_coverage - 1u);"),
    (CONTRACT_C, "layout_internal_from_kernel_min",
     "    out->internal_start = AGXW_J813_DRIVER_START;",
     "    out->internal_start = AGXW_J813_DRIVER_END - vm_kernel_min_size;"),
    (CONTRACT_C, "layout_overlap_low_edge",
     "    /* Half-open intervals overlap iff each start is below the other's end. */\n"
     "    if (base < layout->internal_end && layout->internal_start < end)",
     "    /* Half-open intervals overlap iff each start is below the other's end. */\n"
     "    if (base < layout->internal_end && layout->internal_start + AGXW_PAGE_SIZE < end)"),
    (CONTRACT_C, "layout_user_start_unchecked",
     "    if (base < layout->user_start || end > layout->user_end)\n        return 0;\n"
     "    /* Half-open",
     "    if (end > layout->user_end)\n        return 0;\n    /* Half-open"),
    (PAGING_C, "guard_misses_last_page", "hi = va_end < range_end ? va_end : range_end;",
     "hi = va_end < range_end ? va_end : range_end - native;"),
    (PAGING_C, "guard_misses_first_page", "lo = va0 > range_start ? va0 : range_start;",
     "lo = va0 > range_start ? va0 : range_start + native;"),
    (JOB_C, "cmd_below_driver_base", "address < DRIVER_BASE ||\n        ", ""),
    (JOB_C, "cmd_driver_range_low_edge", "address + size > KERNEL_START))",
     "address + size > KERNEL_START + 1u))"),
    (JOB_C, "cmd_driver_range_high_edge", "(address < KERNEL_END && address + size > KERNEL_START)",
     "(address + 1u < KERNEL_END && address + size > KERNEL_START)"),
    (JOB_C, "cmd_past_user_end", "address + size > USER_END ||", "address + size > USER_END + PAGE ||"),
    (PARAMS_C, "params_vm_start_driver_base", "out->vm_start = profile->user_start;",
     "out->vm_start = profile->driver_base;"),
    (PARAMS_C, "params_kernel_min_driver_range", "out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;",
     "out->vm_kernel_min_size = profile->private_end - profile->private_start;"),
]
SANITIZED = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Rng:
    """splitmix64: identical on every Python version."""

    def __init__(self, seed):
        self.state = seed & M64

    def next(self):
        self.state = (self.state + 0x9E3779B97F4A7C15) & M64
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
        return z ^ (z >> 31)


def extract_covers(job_text):
    """job.c's address constants and translate_covers, for replay.c."""
    want = ("PAGE", "PHYS42", "DRIVER_BASE", "COMPACT_END", "USER_START", "USER_END",
            "KERNEL_START", "KERNEL_END")
    defines = [m.group(0) for m in re.finditer(r"^#define (\w+) .*$", job_text, re.M)
               if m.group(1) in want]
    assert len(defines) == len(want), f"agxw_g17_job.c: constants {len(defines)}/{len(want)}"
    start = job_text.index("static int translate_covers(")
    depth, i = 0, job_text.index("{", start)
    while True:
        depth += {"{": 1, "}": -1}.get(job_text[i], 0)
        i += 1
        if depth == 0:
            break
    return ("/* Generated by run.py from agxw_g17_job.c; do not edit. */\n" +
            "\n".join(defines) + "\n" + job_text[start:i] + "\n")


def parse_job_objects(text):
    """x_objects and the USC blocks from the job suite's replay."""
    defs = {m.group(1): int(m.group(2), 16) for m in
            re.finditer(r"^#define (X_\w+) UINT64_C\((0x[0-9a-fA-F]+)\)", text, re.M)}
    body = re.search(r"\} x_objects\[\] = \{(.*?)\};", text, re.S).group(1)
    objects = []
    for va, nbytes, guards in re.findall(r"\{(\w+|UINT64_C\(0x[0-9a-fA-F]+\)), (0x[0-9a-fA-F]+), (\d)\}",
                                         body):
        v = defs[va] if va in defs else int(re.search(r"0x[0-9a-fA-F]+", va).group(0), 16)
        objects.append((v, int(nbytes, 16), int(guards)))
    for k in range(19):
        objects.append((defs["X_USC_BLOCK0"] + k * defs["X_USC_BLOCK_STRIDE"], 0x200000, 2))
    return sorted(objects)


def kmd_ranges():
    """Every range the KMD owns in a client device VM: (name, start, end)."""
    ranges = [("driver_range", KS, KE), ("compact_aperture", KS, COMPACT_END),
              ("usc_pool_range", COMPACT_END, KE), ("guarded_head", KS, RESERVED),
              ("reserved_per_process", RESERVED, KE)]
    for name, va, nbytes, guards in OBJECTS:
        ranges.append((name, va, va + nbytes))
        ranges.append((f"{name}+guards", va, va + nbytes + guards * P))
        ranges.append((f"{name}.guards", va + nbytes, va + nbytes + guards * P))
    return ranges


def overlap_pages(va, size):
    lo, hi = max(va, KS), min(va + size, KE)
    if lo >= hi:
        return 0
    return (((hi - 1) // P) - (lo // P)) + 1


def window_overlaps_driver(base):
    return base < KE and base + G4 > KS


def generate_cases():
    """(id, kind, va, size, class) rows; class is 'walk:<range>:<probe>', 'grid' or 'random'."""
    rows, seen = [], set()

    def add(cls, kind, va, size):
        if va < 0 or va > M64 or size < 0 or size > M64 or (kind, va, size) in seen and cls == "grid":
            return
        seen.add((kind, va, size))
        rows.append((f"c{len(rows)}", kind, va, size, cls))

    for name, a, b in kmd_ranges():
        page_probes = {"first_page": (a, P), "last_page": (b - P, P), "straddle_low": (a - P, 2 * P),
                       "straddle_high": (b - P, 2 * P), "whole": (a, b - a)}
        byte_probes = {"first_byte": (a, 1), "last_byte": (b - 1, 1), "straddle_low_byte": (a - 1, 2),
                       "straddle_high_byte": (b - 1, 2)}
        for probe, (va, size) in page_probes.items():
            for kind in ("bind", "pages", "cmd"):
                add(f"walk:{name}:{probe}", kind, va, size)
        for probe, (va, size) in byte_probes.items():
            for kind in ("pages", "cmd"):
                add(f"walk:{name}:{probe}", kind, va, size)
        for base in sorted({a & ~(G4 - 1), (b - 1) & ~(G4 - 1)}):
            add(f"walk:{name}:usc_window", "usc", base, 0)

    boundaries = [0, P, 2 * P, G4 - P, G4, ZERO_PAGES[0] + 0x10000, ZERO_PAGES[1], DRIVER_BASE - P,
                  DRIVER_BASE, DRIVER_BASE + 0x18000, KS - P, KS, KS + P, RESERVED - P, RESERVED,
                  RESERVED + P, COMPACT_END - P, COMPACT_END, COMPACT_END + P, KE - P, KE, KE + P,
                  DATA_START, DATA_END, USC - P, USC, USC + G4, USER_END - P, USER_END,
                  USER_END + P, (1 << 42) - P, 1 << 42, M64 + 1 - P]
    sizes = [0, 1, 4, 8, P - 1, P, 2 * P, 0x10000, 0x20000, 0x400000, LEAF, G4, 1 << 40, 1 << 63,
             M64 + 1 - P]
    for boundary in boundaries:
        for offset in (-P, -1, 0, 1, P):
            for size in sizes:
                for kind in ("bind", "pages", "cmd"):
                    add("grid", kind, boundary + offset, size)
    for k in range(1 << 10):
        for offset in (0, P, -P, G4 >> 1):
            add("grid", "usc", k * G4 + offset, 0)
    for base in (M64 + 1 - G4, M64 + 1 - 2 * G4, 1 << 42, (1 << 42) - G4):
        add("grid", "usc", base, 0)
    for start, end in ((KS, KE), (DRIVER_BASE, KE), (DRIVER_BASE, KE + P), (KS, COMPACT_END),
                       (COMPACT_END - P, KE), (KS + 1, KE), (KS, KS + 0x1fffc000)):
        add("grid", "vmcreate", start, end - start)

    rng = Rng(0x4731_3756_4100_0001)
    points = [ZERO_PAGES[0], DRIVER_BASE, KS, RESERVED, COMPACT_END, KE, DATA_START, USC, USER_END]
    for _ in range(6000):
        r = rng.next()
        if r & 3 == 0:
            va = rng.next() & ((1 << 43) - 1)
        else:
            va = points[rng.next() % len(points)] + ((rng.next() % (1 << 26)) - (1 << 25))
        if r & 4:
            va &= ~(P - 1)
        size = [P, 2 * P, 0x10000, rng.next() % (1 << 24), rng.next() % (1 << 34), 1][rng.next() % 6]
        if r & 8:
            size = (size + P - 1) & ~(P - 1)
        add("random", ["bind", "pages", "cmd"][rng.next() % 3], va & M64, size)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--linux", type=Path, default=Path(DEFAULT_LINUX))
    parser.add_argument("--no-mutants", action="store_true")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    cc = os.environ.get("CC", "clang")
    rustc = os.environ.get("RUSTC", "rustc")
    report = {"result": "incomplete",
              "scope": "offline verdict equality of the J813 KMD's client VA rules with Linux "
                       "e50ba38 on M5, and refusal of every KMD-owned range; not hardware",
              "sources": {str(p.relative_to(ROOT)): sha(p.read_bytes()) for p in
                          [HERE / n for n in ("FAILURE-MODEL.md", "README.md", "run.py",
                                              "reference.rs", "replay.c")] + C_SOURCES +
                          [JOB_C, JOB_REPLAY] + HEADERS},
              "linux": {"revision": LINUX_REVISION, "files": {}},
              "commands": [], "failures": []}
    failures = report["failures"]

    def run(command, log, check=True):
        command = [str(c) for c in command]
        report["commands"].append(command)
        with (out / log).open("wb") as handle:
            rc = subprocess.run(command, cwd=ROOT, stdout=handle, stderr=subprocess.STDOUT,
                                timeout=900).returncode
        if check and rc != 0:
            raise RuntimeError(f"{command[0]} failed ({rc}); see {log}")
        return rc

    def build_replay(directory, sources, flags, log):
        (directory / "job_covers.inc").write_text(extract_covers((directory / JOB_C.name).read_text()
                                                                 if (directory / JOB_C.name).exists()
                                                                 else JOB_C.read_text()))
        return run([cc] + flags + ["-I", directory, "-I", CORE, "-I", KMD, "-I", UAT,
                                   HERE / "replay.c"] + sources + ["-o", directory / "replay"],
                   log, check=False) == 0

    try:
        # 1. Pinned Linux sources and verbatim excerpts.
        linux = {}
        for name, pinned in LINUX_SHA.items():
            data = subprocess.run(["git", "-C", str(args.linux), "show",
                                   f"{LINUX_REVISION}:{ASAHI}/{name}"],
                                  capture_output=True, check=True).stdout
            report["linux"]["files"][name] = {"sha256": sha(data), "pinned": pinned}
            assert sha(data) == pinned, f"{name}: SHA-256 differs from the pin"
            linux[name] = data.decode()
        ref_text = (HERE / "reference.rs").read_text()
        blocks = re.findall(r"// BEGIN EXCERPT (\S+) (\d+)-(\d+)\n(.*?)\n\s*// END EXCERPT",
                            ref_text, re.S)
        report["excerpts"] = []
        for name, first, last, body in blocks:
            want = linux[name].splitlines()[int(first) - 1:int(last)]
            ok = [l.strip() for l in body.splitlines()] == [l.strip() for l in want]
            report["excerpts"].append({"file": name, "lines": f"{first}-{last}", "equal": ok})
            if not ok:
                failures.append({"reason": f"excerpt {name}:{first}-{last} differs"})
        if len(blocks) < MIN_EXCERPTS:
            failures.append({"reason": f"only {len(blocks)} excerpts"})

        # 2. The KMD's objects in the client VM are where the job suite proves them.
        parsed = parse_job_objects(JOB_REPLAY.read_text())
        held = sorted((va, n, g) for _, va, n, g in OBJECTS)
        report["objects"] = {"count": len(held), "equal_job_suite": parsed == held,
                             "span": [hex(min(v for v, _, _ in held)),
                                      hex(max(v + n + g * P for v, n, g in held))]}
        if parsed != held:
            failures.append({"reason": "job objects moved: the job suite's placements differ"})
        for name, va, nbytes, guards in OBJECTS:
            if not (KS <= va and va + nbytes + guards * P <= KE):
                failures.append({"reason": f"{name} is outside the driver range"})

        # 3. Builds.
        for mode, checks in (("checked", "on"), ("wrapping", "off")):
            run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}",
                 HERE / "reference.rs", "-o", out / f"reference-{mode}"], f"rust-{mode}.log")
        if not build_replay(out, C_SOURCES, SANITIZED, "c-build.log"):
            raise RuntimeError("replay build failed; see c-build.log")

        # 4. Params and structural checks.
        run([out / "reference-checked", "--params", out / "linux-params.txt"], "rust-params.log")
        linux_params = dict(kv.split("=") for kv in (out / "linux-params.txt").read_text().split())
        rc = run([out / "replay", "--checks", out / "checks.txt"], "checks.log", check=False)
        check_lines = (out / "checks.txt").read_text().splitlines()
        kmd_params = dict(kv.split("=") for kv in check_lines[0].split()[1:])
        report["params"] = {"linux": linux_params, "kmd": kmd_params}
        for field in ("vm_start", "vm_end", "vm_kernel_min_size"):
            if int(linux_params[field], 16) != int(kmd_params[field], 16):
                failures.append({"reason": f"GET_PARAMS {field}: KMD {kmd_params[field]} "
                                           f"Linux {linux_params[field]}"})
        report["checks"] = check_lines[1:]
        if rc != 0 or not check_lines[-1].startswith("RESULT PASS"):
            failures.append({"reason": "replay --checks failed"})

        # 5. Cases through both engines.
        rows = generate_cases()
        (out / "cases.txt").write_text("".join(f"{cid} {kind} {va:x} {size:x}\n"
                                               for cid, kind, va, size, _ in rows))
        results = {}
        for name in ("reference-checked", "reference-wrapping", "replay"):
            run([out / name, out / "cases.txt", out / f"results-{name}.txt"], f"{name}-run.log")
            results[name] = (out / f"results-{name}.txt").read_text().splitlines()
            assert len(results[name]) == len(rows), f"{name}: {len(results[name])} results"
        stats = collections.Counter()
        walk = collections.defaultdict(lambda: {"cases": 0, "refused": 0})
        usc_differences = set()
        for (cid, kind, va, size, cls), lin, lin2, kmd in zip(rows, results["reference-checked"],
                                                               results["reference-wrapping"],
                                                               results["replay"]):
            lin_v, lin2_v = lin.split()[1], lin2.split()[1]
            kv = dict(p.split("=") for p in kmd.split()[1:] if "=" in p)
            assert lin.split()[0] == cid and kmd.split()[0] == cid, "case order"
            if lin_v != lin2_v:
                failures.append({"case": cid, "reason": "checked and wrapping Rust differ"})
            ok = lin_v == "OK"
            stats[f"{kind}_{'accepted' if ok else 'refused'}"] += 1
            bad = []
            if kind == "bind":
                if int(kv["winsys"]) != ok:
                    bad.append(f"winsys bind {kv['winsys']}")
                for g in ("guard4", "guard64"):
                    if int(kv[g]) == -1 or (int(kv[g]) >= 0 and int(kv[g]) != overlap_pages(va, size)):
                        bad.append(f"{g} {kv[g]} != {overlap_pages(va, size)} driver-range pages")
                kmd_refused = kv["winsys"] == "0"
            elif kind == "pages":
                aligned = size != 0 and (va | size) & (P - 1) == 0
                for key in ("read3", "read5", "dma"):
                    if int(kv[key]) != ok:
                        bad.append(f"{key} {kv[key]}")
                if int(kv["winsys_read"]) != (ok and aligned):
                    bad.append(f"winsys_read {kv['winsys_read']}")
                kmd_refused = all(kv[k] == "0" for k in ("read3", "read5", "dma", "winsys_read"))
            elif kind == "cmd":
                if int(kv["cmd"]) != ok:
                    bad.append(f"cmd {kv['cmd']}")
                kmd_refused = kv["cmd"] == "0"
            elif kind == "usc":
                want = ok and not window_overlaps_driver(va)
                if ok and window_overlaps_driver(va):
                    usc_differences.add(va)
                if int(kv["usc"]) != want:
                    bad.append(f"usc {kv['usc']}")
                kmd_refused = kv["usc"] == "0"
            else:
                kmd_refused = True
                stats[f"vmcreate_{hex(va)}_{hex(va + size)}"] = lin_v
            if cls.startswith("walk:"):
                rng_name = cls.split(":")[1]
                walk[rng_name]["cases"] += 1
                walk[rng_name]["refused"] += kmd_refused
                if not kmd_refused:
                    bad.append("KMD-owned range admitted")
                if kind in ("bind", "pages", "cmd") and ok:
                    bad.append("Linux admits a KMD-owned range")
                if kind == "bind" and int(kv["guard4"]) == 0:
                    bad.append("guard wrote a driver-range page")
            if bad:
                failures.append({"case": cid, "kind": kind, "va": hex(va), "size": hex(size),
                                 "class": cls, "linux": lin_v, "kmd": kmd, "why": bad})
        if stats["vmcreate_0x1000400000_0x1800000000"] != "OK":
            failures.append({"reason": "Linux refuses the KMD's driver range as a VM_CREATE range"})
        if len(rows) < 15000 or stats["bind_accepted"] < 500 or stats["bind_refused"] < 500:
            failures.append({"reason": f"too few cases {len(rows)} {dict(stats)}"})
        if usc_differences != set(range(DRIVER_BASE, KE, G4)):
            failures.append({"reason": "USC differences beyond the documented set: "
                                       f"{sorted(hex(b) for b in usc_differences)}"})

        # 6. The artifact: every KMD-owned range and how it is refused.
        lines = ["# range start end probes refused"]
        for name, a, b in kmd_ranges():
            w = walk[name]
            lines.append(f"{name} {a:#x} {b:#x} {w['cases']} {w['refused']}")
            if w["cases"] == 0 or w["refused"] != w["cases"]:
                failures.append({"reason": f"walk {name}: {w['refused']}/{w['cases']} refused"})
        (out / "kmd-owned-ranges.txt").write_text("\n".join(lines) + "\n")
        report["walk"] = {"ranges": len(kmd_ranges()),
                          "probes": sum(w["cases"] for w in walk.values()),
                          "refused": sum(w["refused"] for w in walk.values()),
                          "artifact_sha256": sha((out / "kmd-owned-ranges.txt").read_bytes())}

        # 7. Mutants.
        mutants = []
        baseline_checks = (out / "checks.txt").read_text()
        baseline_results = results["replay"]
        if not args.no_mutants:
            for source, name, old, new in MUTANTS:
                work = out / "mutants" / name
                work.mkdir(parents=True)
                text = source.read_text()
                if text.count(old) != 1:
                    failures.append({"reason": f"mutant {name}: anchor not unique ({text.count(old)})"})
                    continue
                for s in C_SOURCES + [JOB_C]:
                    shutil.copyfile(s, work / s.name)
                (work / source.name).write_text(text.replace(old, new))
                built = build_replay(work, [work / s.name for s in C_SOURCES],
                                     ["-std=c11", "-w", "-O1"], f"mutant-{name}-build.log")
                killed, how = not built, "did not build" if not built else ""
                if built:
                    rc1 = run([work / "replay", "--checks", work / "checks.txt"],
                              f"mutant-{name}-checks.log", check=False)
                    rc2 = run([work / "replay", out / "cases.txt", work / "results.txt"],
                              f"mutant-{name}-run.log", check=False)
                    got = (work / "results.txt").read_text().splitlines() if rc2 == 0 else []
                    differing = sum(1 for x, y in zip(got, baseline_results) if x != y) + \
                        abs(len(got) - len(baseline_results))
                    checks_changed = not (work / "checks.txt").exists() or \
                        (work / "checks.txt").read_text() != baseline_checks
                    killed = rc1 != 0 or rc2 != 0 or differing > 0 or checks_changed
                    how = f"checks rc {rc1}, {differing} verdicts changed"
                mutants.append({"name": name, "file": source.name, "built": built, "killed": killed,
                                "how": how})
                if not killed:
                    failures.append({"reason": f"mutant survived: {name}"})
        report.update({
            "cases": {"total": len(rows), **{k: v for k, v in stats.items()
                                             if not k.startswith("vmcreate")},
                      "vmcreate": {k[9:]: v for k, v in stats.items() if k.startswith("vmcreate")}},
            "documented_differences": {
                "usc_window_over_driver_range": {
                    "bases": [hex(b) for b in sorted(usc_differences)],
                    "why": "Linux admits these USC bases at queue creation (QueueUscWindow::validate) "
                           "and refuses every command pointer into the overlap; the KMD refuses the "
                           "window at CreateContext."},
                "paging_outside_user_window": "the paging guard does not refuse VidMm PTEs in "
                                              "[0, 0x4000) or [2^42 - 0x8000, 2^42); nothing the KMD "
                                              "owns is there; every validator refuses them.",
                "command_pointers_in_client_compact_prefix": "Linux refuses command pointers in the "
                    "client's whole VM_CREATE range (Mesa: from 0x10_0000_0000); the KMD's is fixed "
                    "from 0x10_0040_0000, so [0x10_0000_0000, 0x10_0040_0000) stays the client's "
                    "(the J813 reference reserves exactly the KMD's range)."},
            "mutants": {"total": len(mutants), "killed": sum(m["killed"] for m in mutants),
                        "detail": mutants},
            "toolchain": {"rustc": subprocess.run([rustc, "--version"], capture_output=True,
                                                  text=True).stdout.strip(),
                          "cc": subprocess.run([cc, "--version"], capture_output=True,
                                               text=True).stdout.splitlines()[0],
                          "host": platform.platform()},
        })
        if len(failures) > 200:
            report["failures_truncated"] = len(failures)
            del failures[200:]
        report["result"] = "passed" if not failures else "failed"
    except Exception as error:
        report["result"] = "failed"
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=1) + "\n")
        print(("PASS " if report["result"] == "passed" else "FAIL ") + json.dumps({
            "cases": report.get("cases", {}).get("total"),
            "walk_probes": report.get("walk", {}).get("probes"),
            "failures": len(failures),
            "mutants_killed": f"{report.get('mutants', {}).get('killed')}/"
                              f"{report.get('mutants', {}).get('total')}",
            "receipt": str(out / "result.json")}))
    sys.exit(0 if report["result"] == "passed" else 1)


if __name__ == "__main__":
    main()
