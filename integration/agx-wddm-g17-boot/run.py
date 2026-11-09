#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline replay of the production J813 G17 startup core against a hardware/firmware model."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
MIN_CHECKS = 150
EXPECTED_DOORBELLS = ["ap  -> fw1 ep 20 00810c20001b0000", "ap  -> fw0 ep 20 00810c20001a8000"]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    core = ROOT / "drivers/AppleAgxWddm/core"
    uat = ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core"
    sources = [HERE / "replay.c", HERE / "run.py", HERE / "FAILURE-MODEL.md",
               core / "agxw_g17_boot.c", core / "agxw_g17_boot.h", core / "agxw_g17_graph.c",
               core / "agxw_g17_graph.h", core / "agxw_g17_generated.h", core / "agxw_kernel_uat.c",
               core / "agxw_kernel_uat.h", uat / "agx_uat.c", uat / "agx_uat.h"]
    report = {"result": "incomplete",
              "scope": "offline production C startup core against a modelled J813; "
                       "not hardware qualification",
              "linux_reference": REVISION,
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in sources},
              "commands": []}

    def run(command, name, timeout=600):
        command = list(map(str, command))
        report["commands"].append(command)
        with (out / name).open("wb") as log:
            return subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=timeout).returncode

    try:
        cc = os.environ.get("CC", "clang")
        build = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-fno-omit-frame-pointer", "-I", core, "-I", uat, HERE / "replay.c",
                 core / "agxw_g17_boot.c", core / "agxw_g17_graph.c", core / "agxw_kernel_uat.c",
                 uat / "agx_uat.c", "-o", out / "replay"]
        assert run(build, "build.log") == 0, "build failed"
        rc = run([out / "replay", out], "replay.log")
        log = (out / "replay.log").read_text()
        report["replay_returncode"] = rc
        report["failures"] = [line for line in log.splitlines()
                              if line.startswith(("FAIL", "VIOLATION"))]
        result = [line for line in log.splitlines() if line.startswith("RESULT ")]
        assert rc == 0 and result and result[-1].startswith("RESULT PASS "), "replay failed"
        report["checks"] = int(result[-1].split()[-1])
        assert report["checks"] >= MIN_CHECKS, "too few checks"
        transcript = (out / "transcript.txt").read_text().splitlines()
        doorbells = [line for line in transcript if " ep 20 0081" in line]
        assert doorbells == EXPECTED_DOORBELLS, f"doorbells {doorbells}"
        trace = (out / "trace.bin").read_bytes()
        magic, version, size, stage, failed = struct.unpack_from("<5I", trace)
        assert (magic, version, size, failed) == (0x42373147, 1, len(trace), 0), "trace header"
        assert stage == 20, "trace stage is not RUNNING"
        report["trace"] = {"bytes": len(trace), "sha256": sha(out / "trace.bin"), "stage": stage}
        report["transcript"] = {"messages": len(transcript),
                                "sha256": sha(out / "transcript.txt")}
        report["result"] = "passed"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"result": report["result"], "receipt": str(out / "result.json")}))


if __name__ == "__main__":
    main()
