#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay Mesa's three native generators from a pinned, Linux-built set.

build-windows.sh points Meson's mesa_clc, vtn_bindgen2 and asahi_clc at this
script (a native file's [binaries]) when HONEYKRISP_PINNED_GENERATED is set.
None of the three tools runs: each invocation copies the pinned files for the
outputs ninja asked for, after checking the pin's SHA256SUMS against the
expected hash and every file involved against SHA256SUMS. Inputs (the SPIR-V
a bindgen/precompile step reads) must equal the pinned SPIR-V. An output the
pin does not list, or any hash mismatch, fails the build step.

  pinned-generated-replay.py --verify PIN_DIR SUMS_SHA256
  pinned-generated-replay.py PIN_DIR SUMS_SHA256 {mesa_clc|vtn_bindgen2|asahi_clc} ARGS...

PIN_DIR holds SHA256SUMS (sha256sum format, paths relative to the build
directory) and files/<path> for each listed path.
"""
import hashlib
import os
import shutil
import sys


def die(msg):
    sys.exit(f"pinned-generated-replay: {msg}")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_pin(pin_dir, sums_sha256):
    sums_path = os.path.join(pin_dir, "SHA256SUMS")
    actual = sha256(sums_path)
    if actual != sums_sha256:
        die(f"{sums_path} is {actual}, expected {sums_sha256}")
    sums = {}
    with open(sums_path, encoding="utf-8") as f:
        for line in f:
            if not line.strip():
                continue
            digest, rel = line.split(None, 1)
            rel = os.path.normpath(rel.strip().lstrip("*"))
            if rel in sums or os.path.isabs(rel) or rel.startswith(".."):
                die(f"bad SHA256SUMS entry: {line.strip()}")
            sums[rel] = digest
    return sums


def pinned_file(pin_dir, sums, rel):
    path = os.path.join(pin_dir, "files", rel)
    if rel not in sums:
        die(f"{rel} is not in the pinned set")
    actual = sha256(path)
    if actual != sums[rel]:
        die(f"{path} is {actual}, SHA256SUMS says {sums[rel]}")
    return path


def build_relative(path):
    return os.path.normpath(os.path.relpath(path) if os.path.isabs(path)
                            else path)


def main(argv):
    if len(argv) == 4 and argv[1] == "--verify":
        pin_dir, sums_sha256 = argv[2], argv[3]
        sums = load_pin(pin_dir, sums_sha256)
        for rel in sorted(sums):
            pinned_file(pin_dir, sums, rel)
        print(f"pinned generated set verified: {len(sums)} files")
        return 0

    if len(argv) < 4:
        die("usage: PIN_DIR SUMS_SHA256 TOOL ARGS...")
    pin_dir, sums_sha256, tool, args = argv[1], argv[2], argv[3], argv[4:]
    sums = load_pin(pin_dir, sums_sha256)

    inputs, outputs, depfile = [], [], None
    if tool == "mesa_clc":
        if "-o" not in args:
            die("mesa_clc without -o")
        outputs.append(args[args.index("-o") + 1])
        if "--depfile" in args:
            depfile = args[args.index("--depfile") + 1]
    elif tool in ("vtn_bindgen2", "asahi_clc"):
        if len(args) != 3:
            die(f"{tool} expects SPIRV OUT OUT, got {args}")
        inputs.append(args[0])
        outputs.extend(args[1:3])
    else:
        die(f"unknown tool {tool}")

    for path in inputs:
        rel = build_relative(path)
        if sha256(path) != sums.get(rel):
            die(f"{tool} input {rel} does not match the pinned set")

    sources = []
    for path in outputs:
        rel = build_relative(path)
        src = pinned_file(pin_dir, sums, rel)
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        shutil.copyfile(src, path)
        sources.append(src)

    if depfile is not None:
        with open(depfile, "w", encoding="utf-8") as f:
            f.write(f"{outputs[0]}: {' '.join(sources)}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
