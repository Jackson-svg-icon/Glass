#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-bcm-common-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I "$root" "$@" "$root/AppleBcmMsiDiag.c" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" msi-diag AppleBcmMsiDiagTests.c

if command -v clang >/dev/null 2>&1; then
    build_and_run clang msi-diag-sanitize AppleBcmMsiDiagTests.c \
        -fsanitize=address,undefined
fi

echo "AppleBcmCommon host tests: all suites passed"
