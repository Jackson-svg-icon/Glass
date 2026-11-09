#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E replay of the production J813 G17 first render job against a firmware model.

The private bundle and the Linux J813 output are local test inputs: they are
read by path and hashed, never copied into the output directory.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
PRIVATE = Path("/Volumes/Untitled/aurora-silicon/j813/j813-linux/artifacts/gpu")
DEFAULT_BUNDLE = PRIVATE / "m5-25g76-graphics.bin"
DEFAULT_RGBA = PRIVATE / "m5-drm-application-triangle-20260912.rgba"
BUNDLE_SHA256 = "915c3c1e1bf7c679bd95f552a1a6a41d4eba86048a3a746a2d3a2ecbb1aa708c"
RGBA_SHA256 = "ce4e527e102b5e2f3f0585a6c045bc3eca14e5d225da0a8f3dc24b53f8c60a13"
MIN_REPLAY_CHECKS = 330
MIN_BUNDLE_CHECKS = 17
STAGE_DONE = 21
TRACE_MAGIC = 0x4A373147

# J813 2026-09-12 hardware log (m5-drm-all-reference-qualified-render-20260912.log).
LOGGED = {
    "placements": {
        0: 0x1100000000, 1: 0x1100408000, 4: 0x1000400000, 5: 0x1000488000,
        6: 0x1000510000, 7: 0x1000598000, 8: 0x10005C0000, 9: 0x10005D0000,
        10: 0x10005E0000, 11: 0x10005F0000, 12: 0x10005F1000, 13: 0x1000600000,
        14: 0x1000610000, 15: 0x1000620000, 16: 0x1000630000, 17: 0x1000640000,
    },
    "before_install": {"outer": [0, 0, 0], "inner": [0, 0, 1, 0, 0, 1],
                       "progress": [2, 0, 0, 0, 0],
                       "registration": [[0] * 5, [0] * 5],
                       "scheduler_pointer": [0, 0], "control": [0xFFFF, 0]},
    "first_install_poll_outer": [0, 0, 2],
    "installed": {"registration": [[1, 0xFFFFFC2000390000, 0x70005F0000, 0x400000000, 0],
                                   [1, 0xFFFFFC20003B0000, 0x7000610000, 0x400000000, 1]],
                  "scheduler_pointer": [0xFFFFFC20C0018000] * 2,
                  "control": [0x2040000, 0xC00]},
    "unsolicited": 0x0042000000000000,
    "oracle": [18432, 47104, 0, 0],
}
# M5_COMPLETION_HANDOFF_20260911.md and spec 2.5 F.
RETIRED = {"outer": [4, 4, 4], "inner": [4] * 6, "progress": [2, 0x100, 0, 0x100, 0],
           "scheduler": [2, 0], "job_list": [0, 0xFFFFFC20C0020000]}
# Item 89 (boot 97): each way the split rule, the descriptors and completion
# can disagree about the TA's stamp or end timestamp, applied to a copy of the
# job core. The device-VM "stamps" case must fail on every one. "unguarded"
# also disables the core's own check (owned_stamps), so the model must catch it.
GUARD_OFF = ("            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x89000000u | (s << 16) | (generation & 0xffffu));\n",
             "            continue;\n")
FIRST_STAMP_0 = ("    put32(ta, 0x8b6, 0x100u);\n", "    put32(ta, 0x8b6, 0u);\n")
# Item 92: the scrub's open encoders, and its rewrite of the descriptor slots.
REINIT = ("    encode_usc_pool(j);\n    if ((status = encode_page_list(j)) != 0 || (status = encode_deflake(j)) != 0 ||\n"
          "        (status = encode_allocator_records(j, g)) != 0 || (status = encode_slots(j, pb, umad)) != 0)\n")
SLOTS = "    /* Item 92: the firmware's ring counters, in step with the lists. */\n    write_slots(j, pb, umad);\n"
MUTANTS = [
    ("split_waits_for_ta_stamp", "stamps",  # 1cfc4c3's rule, the boot 97 stall
     [("    if (!same3(outer, j->outer_head) || end == 0u)\n",
       "    if (!same3(outer, j->outer_head) || end == 0u ||\n"
       "        get32(j->signals.cpu, STAMPS_A + queue_ids[0] * 4u) != j->inflight_generation * 0x100u)\n")]),
    ("first_submit_stamps_generation_0", "stamps", [FIRST_STAMP_0]),
    ("first_submit_stamps_generation_0_unguarded", "stamps", [FIRST_STAMP_0, GUARD_OFF]),
    ("ta_end_elsewhere_unguarded", "stamps",
     [("    p->ta_timestamp_end = p->ta_timestamp_start + 8u;\n"
       "    p->fragment_timestamp_start = p->ta_timestamp_start;\n"
       "    p->fragment_timestamp_end = p->ta_timestamp_end;\n    return 0;\n",
       "    p->ta_timestamp_end = p->ta_timestamp_start + 16u;\n"
       "    p->fragment_timestamp_start = p->ta_timestamp_start;\n"
       "    p->fragment_timestamp_end = p->ta_timestamp_end;\n    return 0;\n"), GUARD_OFF]),
    # Item 90 (render-start A11, boot 98): the "handoff" case must fail on each.
    # The collision itself: a second device opens its own graph (boot 98's
    # MAPPING at JOB_GRAPH, after the user objects were allocated and mapped).
    ("second_device_opens_second_graph", "handoff",
     [("    if (graph_owned(job))\n        return fail(job, AGXW_G17_JOB_ERR_BUSY,\n"
       "                    AGXW_G17_JOB_GRAPH_OWNED | ((boot->job_contexts >> 5) & 0xffffu));\n", "")]),
    # A hand-off that aliases nothing into the new VM.
    ("handoff_without_aliases", "handoff",
     [("    /* The same pages at the same addresses: nothing the firmware reads moves. */\n"
       "    for (uint32_t i = 0; i < count; i++)\n",
       "    /* The same pages at the same addresses: nothing the firmware reads moves. */\n"
       "    for (uint32_t i = count; i < count; i++)\n")]),
    # A hand-off onto the new device's own slot (the queues name slot 5).
    ("handoff_to_another_context", "handoff",
     [("        vm->mapper->geometry_id != 1u || vm->context != j->context ||\n",
       "        vm->mapper->geometry_id != 1u ||\n")]),
    # Item 91 (render-start A12): B would read A's driver scratch. The scrub
    # claims success without writing anything.
    # Items 51, 71: no cap on the boot's 64 generation records (generation 65
    # writes past generations[]).
    ("generation_cap_removed", "cap",
     [("        j->generation_count >= AGXW_G17_JOB_GENERATIONS || j->inflight_generation != 0u)\n",
       "        j->inflight_generation != 0u)\n")]),
    # Item 91 (render-start A12): the bring-up opt-out honoured in a build
    # without AGXW_G17_BRINGUP_UNSAFE_HANDOFF (fail-open).
    ("unsafe_opt_out_without_define", "handoff-unsafe",
     [("#else\n    (void)j;\n    return 1;\n#endif\n",
       "#else\n    return j == NULL || (j->ops.flags & AGXW_G17_JOB_UNSAFE_NO_SCRUB) == 0u;\n#endif\n")]),
    ("handoff_without_scrub", "handoff",
     [("    j->scrubbed = 0;\n    for (uint32_t i = 0; i < count; i++)\n",
       "    j->scrubbed = 1;\n    j->scrubs++;\n    j->needs_command = 1;\n    return 0;\n"
       "    for (uint32_t i = 0; i < count; i++)\n")]),
    # The scrub zeroes but does not re-run the open's encoders (lists, deflake,
    # allocator records, slots): the firmware takes empty entries.
    ("scrub_without_reinit", "handoff",
     [(REINIT, "    if (0)\n"), (SLOTS, "")]),
    # Item 92 (render-start A13, boot 101): the lists rebuilt, the firmware's
    # ring counters in PB slot 0 / UMA slot 1 kept (0.19.13.0's scrub).
    ("scrub_keeps_ring_counters", "handoff", [(SLOTS, "")]),
    ("scrub_keeps_uma_counters", "handoff",
     [(SLOTS, "    write_slots(j, pb, NULL);\n")]),
    ("scrub_keeps_pb_counters", "handoff",
     [(SLOTS, "    write_slots(j, NULL, umad);\n")]),
    # The malicious client's lists (directory, free list, page list) kept as A
    # left them, with everything else reset: B takes A's entries.
    ("scrub_keeps_client_allocator_lists", "handoff",
     [("        memset(objects[i]->memory.cpu, 0, (size_t)objects[i]->bytes);\n",
       "        if (objects[i] != &j->usc_directory && objects[i] != &j->usc_freelist &&\n"
       "            objects[i] != &j->page_list)\n"
       "            memset(objects[i]->memory.cpu, 0, (size_t)objects[i]->bytes);\n"),
      ("    encode_usc_pool(j);\n    if ((status = encode_page_list(j)) != 0 || (status = encode_deflake(j)) != 0 ||\n",
       "    if ((status = encode_deflake(j)) != 0 ||\n")]),
]
# Item 92 (boot 101): a shipped job core run against this replay. Its "handoff"
# case must fail the way the hardware did: device B's first `good` generations
# draw the Linux image, the next one retires with no fault and a wrong image.
REGRESSIONS = [("0.19.13.0_scrub", "42ae01e", 5)]
DOORBELL = "ap  -> fw0 ep 21 008300000000000a"
UNSOLICITED = "fw0 -> ep 20 0042000000000000"
STARTUP_DOORBELLS = ["ap  -> fw1 ep 20 00810c20001b0000", "ap  -> fw0 ep 20 00810c20001a8000"]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, default=DEFAULT_BUNDLE)
    parser.add_argument("--rgba", type=Path, default=DEFAULT_RGBA)
    parser.add_argument("--synthetic", action="store_true",
                        help="ignore the private inputs even when present")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    core = ROOT / "drivers/AppleAgxWddm/core"
    uat = ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core"
    kmd = ROOT / "drivers/AppleAgxGpu/cores/kmd-uapi-core"
    boot_model = ROOT / "integration/agx-wddm-g17-boot/replay.c"
    c_sources = [core / f"agxw_g17_{n}.c" for n in ("job", "boot", "graph", "render", "sksm", "bundle", "translate")]
    c_sources += [core / "agxw_kernel_uat.c", uat / "agx_uat.c"]
    hashed = [HERE / "replay.c", HERE / "bundle-check.c", HERE / "run.py", HERE / "README.md",
              HERE / "FAILURE-MODEL.md", boot_model] + c_sources
    hashed += [core / f"agxw_g17_{n}.h" for n in ("job", "boot", "graph", "generated", "render",
                                                   "sksm", "bundle")]
    hashed += [core / "agxw_kernel_uat.h", uat / "agx_uat.h"]
    bundle = None if args.synthetic or not args.bundle.is_file() else args.bundle
    rgba = None if args.synthetic or not args.rgba.is_file() else args.rgba
    report = {"result": "incomplete",
              "scope": "offline production C first-job runtime (on the production startup core) "
                       "against a modelled J813 25G76 firmware; not hardware qualification",
              "linux_reference": REVISION,
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in hashed},
              "inputs": {
                  "bundle": {"kind": "private" if bundle else "synthetic",
                             "path": str(bundle) if bundle else "synthetic-bundle.bin (generated)",
                             "sha256": sha(bundle) if bundle else None,
                             "copied": False},
                  "linux_output": {"kind": "linux-j813" if rgba else "synthetic",
                                   "path": str(rgba) if rgba else None,
                                   "sha256": sha(rgba) if rgba else None,
                                   "copied": False}},
              "commands": [], "checks": {}, "failures": []}

    def run(command, name, timeout=1200):
        command = list(map(str, command))
        report["commands"].append(command)
        with (out / name).open("wb") as log:
            return subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=timeout).returncode

    def result_of(name, rc, minimum):
        lines = (out / name).read_text().splitlines()
        report["failures"] += [f"{name}: {line}" for line in lines
                               if line.startswith(("FAIL", "VIOLATION"))]
        result = [line for line in lines if line.startswith("RESULT ")]
        assert rc == 0 and result and result[-1].startswith("RESULT PASS "), f"{name} failed"
        count = int(result[-1].split()[-1])
        assert count >= minimum, f"{name}: {count} checks < {minimum}"
        return count

    try:
        cc = os.environ.get("CC", "clang")
        flags = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-fno-omit-frame-pointer", "-I", core, "-I", uat, "-I", kmd]
        assert run(flags + [HERE / "bundle-check.c", core / "agxw_g17_bundle.c", "-o",
                            out / "bundle-check"], "build-bundle-check.log") == 0, "build bundle-check"
        assert run(flags + [HERE / "replay.c"] + c_sources + ["-o", out / "replay"],
                   "build-replay.log") == 0, "build replay"
        rc = run([out / "bundle-check"] + ([bundle, rgba] if bundle and rgba else []),
                 "bundle-check.log")
        report["checks"]["bundle-check"] = result_of("bundle-check.log", rc, MIN_BUNDLE_CHECKS)
        rc = run([out / "replay", out] + ([bundle] if bundle else []) + ([rgba] if bundle and rgba else []),
                 "replay.log")
        report["replay_returncode"] = rc
        report["checks"]["replay"] = result_of("replay.log", rc, MIN_REPLAY_CHECKS)
        report["checks"]["total"] = report["checks"]["replay"] + report["checks"]["bundle-check"]
        # Item 91 (render-start A12): the same replay built with the bring-up
        # define, the only build that honours the unsafe hand-off.
        assert run(flags + ["-DAGXW_G17_BRINGUP_UNSAFE_HANDOFF", HERE / "replay.c"] + c_sources +
                   ["-o", out / "replay-bringup"], "build-replay-bringup.log") == 0, "build replay-bringup"
        (out / "bringup").mkdir()
        rc = run([out / "replay-bringup", out / "bringup"] + ([bundle] if bundle else []) +
                 ([rgba] if bundle and rgba else []), "replay-bringup.log")
        report["checks"]["replay-bringup"] = result_of("replay-bringup.log", rc, MIN_REPLAY_CHECKS)
        assert "PASS handoff-unsafe: a build without AGXW_G17_BRINGUP_UNSAFE_HANDOFF ignores the opt-out" in \
            (out / "replay.log").read_text(), "default build: opt-out not ignored"
        assert "PASS handoff-unsafe: bring-up build: the opt-out is honoured" in \
            (out / "replay-bringup.log").read_text(), "bring-up build: opt-out not honoured"

        # Independent second layer: the trace blob and the receipt values.
        blob = (out / "job-trace.bin").read_bytes()
        magic, version, size, stage, failed = struct.unpack_from("<5I", blob)
        assert (magic, version, size, failed) == (TRACE_MAGIC, 2, len(blob), 0), "trace header"
        assert stage == STAGE_DONE, f"trace stage {stage} is not DONE"
        t = json.loads((out / "job-trace.json").read_text())
        assert (t["magic"], t["size"], t["stage"]) == (TRACE_MAGIC, len(blob), STAGE_DONE)
        for index, va in LOGGED["placements"].items():
            assert t["placements"][index] == va, f"placement {index}: {t['placements'][index]:#x}"
        snap = t["snapshots"]
        before = LOGGED["before_install"]
        for key in ("outer", "inner", "progress", "registration", "scheduler_pointer", "control"):
            assert snap[0][key] == before[key], f"before-install {key}"
        assert snap[1]["outer"] == LOGGED["first_install_poll_outer"], "first install poll"
        for key, value in LOGGED["installed"].items():
            assert snap[2][key] == value, f"installed {key}"
        for key in ("outer", "inner", "progress"):
            assert snap[4][key] == RETIRED[key], f"retired {key}"
        assert t["scheduler"] == RETIRED["scheduler"] and t["job_list"] == RETIRED["job_list"]
        assert t["signalled"][0] & 0xC00 == 0xC00, "signalled 0xc00"
        assert t["unsolicited"] == 1 and t["unsolicited_message"] == LOGGED["unsolicited"]
        assert t["oracle"] == LOGGED["oracle"] and t["oracle_passed"] and t["output_matches"]
        assert t["context_id"] == 5 and t["ttbat"][0] == (t["user_root"] | 1 | 5 << 48) \
            and t["ttbat"][1] == (t["empty_root"] | 1 | 5 << 48), "TTBAT[5]"
        output_sha = sha(out / "output.rgba")
        assert output_sha == t["output_sha256"], "trace output hash vs read-back file"
        if rgba:
            assert output_sha == RGBA_SHA256 == sha(rgba), "read-back RGBA != Linux J813 output"
        bundle_file = bundle if bundle else out / "synthetic-bundle.bin"
        assert t["bundle_sha256"] == sha(bundle_file), "trace bundle hash"
        if bundle:
            assert t["bundle_sha256"] == BUNDLE_SHA256, "private bundle is not the spec 5.1 one"
            assert t["bundle_pages"] == 334, "bundle pages"
        transcript = (out / "transcript.txt").read_text().splitlines()
        assert [l for l in transcript if " ep 20 0081" in l] == STARTUP_DOORBELLS, "startup doorbells"
        assert [l for l in transcript if l == DOORBELL] == [DOORBELL] * 2, "job doorbells"
        assert transcript.count(UNSOLICITED) == 1, "unsolicited EP 0x20 message"
        report["trace"] = {"bytes": len(blob), "sha256": sha(out / "job-trace.bin"), "stage": stage,
                           "context": t["context_id"],
                           "ttbat": [f"{w:#018x}" for w in t["ttbat"]],
                           "placements": [f"{w:#x}" for w in t["placements"]],
                           "install_polls": t["install_polls"], "draw_polls": t["draw_polls"],
                           "registration_installed": [[f"{w:#x}" for w in s]
                                                      for s in snap[2]["registration"]],
                           "control_installed": [f"{w:#x}" for w in snap[2]["control"]],
                           "oracle": t["oracle"], "output_sha256": t["output_sha256"],
                           "bundle_sha256": t["bundle_sha256"]}
        # Item 86: the device-VM open's allocation sequence, as the WDDM prewarm makes it.
        plan = (out / "memory-plan.txt").read_text().splitlines()
        rows = [line.split() for line in plan[:-1]]
        _, count, total = plan[-1].split()
        assert int(count) == len(rows) and [int(r[0]) for r in rows] == list(range(len(rows))), \
            "memory plan rows"
        assert sum(int(r[2], 16) for r in rows) == int(total, 16), "memory plan total"
        report["memory_plan"] = {"requests": len(rows), "bytes": int(total, 16),
                                 "by_purpose": {p: sum(1 for r in rows if r[1] == p)
                                                for p in sorted({r[1] for r in rows})}}
        report["artifacts"] = {name: sha(out / name) for name in
                               ("job-trace.bin", "job-trace.json", "output.rgba", "transcript.txt",
                                "memory-plan.txt")}
        report["transcript"] = {"messages": len(transcript), "job_doorbells": 2}

        # Items 89, 90 mutation runs (MUTANTS): the named case itself must fail.
        job_c = core / "agxw_g17_job.c"
        mutant_flags = [cc, "-std=c11", "-w", "-g", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer",
                        "-I", core, "-I", uat, "-I", kmd]
        mutants = []
        for name, case, edits in MUTANTS:
            text = job_c.read_text()
            for old, new_text in edits:
                assert text.count(old) == 1, f"mutant {name}: anchor not unique"
                text = text.replace(old, new_text)
            work = out / "mutants" / name
            work.mkdir(parents=True)
            (work / "agxw_g17_job.c").write_text(text)
            sources = [work / "agxw_g17_job.c" if p == job_c else p for p in c_sources]
            built = run(mutant_flags + [HERE / "replay.c"] + sources + ["-o", work / "replay"],
                        f"mutant-{name}-build.log") == 0
            rc = run([work / "replay", work] + ([bundle] if bundle else []) +
                     ([rgba] if bundle and rgba else []), f"mutant-{name}.log") if built else None
            lines = (out / f"mutant-{name}.log").read_text().splitlines() if built else []
            caught = [line for line in lines if line.startswith(f"FAIL {case}")]
            mutants.append({"name": name, "case": case, "built": built, "exit": rc,
                            "case_failures": len(caught), "first": caught[0] if caught else None,
                            "killed": bool(built and rc != 0 and caught)})
        report["mutants"] = {"total": len(mutants), "killed": sum(m["killed"] for m in mutants),
                             "runs": mutants}

        regressions = []
        for name, revision, good in REGRESSIONS:
            work = out / "regressions" / name
            work.mkdir(parents=True)
            text = subprocess.run(["git", "show", f"{revision}:drivers/AppleAgxWddm/core/agxw_g17_job.c"],
                                  cwd=ROOT, capture_output=True, text=True, check=True).stdout
            appended_gate = "agxw_g17_job_scrub_enforced" not in text
            if appended_gate:
                # Before 278017c the scrub was always required: that gate, so
                # the replay (handoff-unsafe calls it) links.
                text += ("\nint agxw_g17_job_scrub_enforced(const struct agxw_g17_job *j)\n"
                         "{\n    (void)j;\n    return 1;\n}\n")
            (work / "agxw_g17_job.c").write_text(text)
            sources = [work / "agxw_g17_job.c" if p == job_c else p for p in c_sources]
            built = run(mutant_flags + [HERE / "replay.c"] + sources + ["-o", work / "replay"],
                        f"regression-{name}-build.log") == 0
            rc = run([work / "replay", work] + ([bundle] if bundle else []) +
                     ([rgba] if bundle and rgba else []), f"regression-{name}.log") if built else None
            lines = (out / f"regression-{name}.log").read_text().splitlines() if built else []
            drew, retired = {}, {}
            for line in lines:
                hit = re.match(r"(PASS|FAIL) handoff: generation \d+ \(device B's (\d+)\) drew", line)
                if hit:
                    drew[int(hit.group(2))] = hit.group(1) == "PASS"
                hit = re.match(r"(PASS|FAIL) handoff: generation \d+ \(device B's (\d+), B's command\) retired",
                               line)
                if hit:
                    retired[int(hit.group(2))] = hit.group(1) == "PASS"
            first_wrong = min((n for n, ok in drew.items() if not ok), default=None)
            regressions.append({
                "name": name, "revision": revision, "appended_gate": appended_gate,
                "source_sha256": hashlib.sha256(text.encode()).hexdigest(),
                "built": built, "exit": rc, "device_b_drawn": sorted(n for n, ok in drew.items() if ok),
                "first_wrong_device_b_generation": first_wrong,
                "first_wrong_retired_without_fault": retired.get(first_wrong) if first_wrong else None,
                "reproduced": bool(built and rc != 0 and first_wrong == good + 1 and
                                   all(drew.get(n) for n in range(1, good + 1)) and retired.get(first_wrong))})
        report["regressions"] = regressions
        assert all(r["reproduced"] for r in regressions), \
            "regression not reproduced: " + ", ".join(r["name"] for r in regressions if not r["reproduced"])
        assert all(m["built"] for m in mutants), "a mutant did not build"
        assert all(m["killed"] for m in mutants), \
            "mutant survived its case: " + ", ".join(m["name"] for m in mutants if not m["killed"])
        report["result"] = "passed"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"result": report["result"], "checks": report["checks"].get("total"),
                          "mutants_killed": report.get("mutants", {}).get("killed"),
                          "inputs": report["inputs"]["bundle"]["kind"],
                          "receipt": str(out / "result.json")}))


if __name__ == "__main__":
    main()
