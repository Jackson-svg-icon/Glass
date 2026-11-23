#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
driver=$(CDPATH= cd -- "$dir/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cc -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$driver/AppleCpuFreqJ813Core.c" \
    "$dir/AppleCpuFreqJ813CoreTests.c" \
    -o "$tmp/tests-plain"
"$tmp/tests-plain"

if command -v clang >/dev/null 2>&1; then
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        "$driver/AppleCpuFreqJ813Core.c" \
        "$dir/AppleCpuFreqJ813CoreTests.c" \
        -o "$tmp/tests-san"
    "$tmp/tests-san"
fi
