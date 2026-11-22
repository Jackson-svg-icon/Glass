#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The dry run of the gears test program, on this Mac: one check per row of
# FAILURE-MODES.md marked "host" or "source". It cannot draw: nothing here
# touches a GPU.
#
#   1. gears_core_tests.c with gears_core.c and ../offscreen-test/otest_core.c,
#      /usr/bin/cc -std=c11 -Wall -Wextra -Werror; it reads the two fxc
#      containers of umd/vendor/triton/tritonBlitShaders.h as reference data.
#   2. The same under ASan/UBSan.
#
# Writes only under a fresh folder in $TMPDIR. Exit 0 only when all pass.

set -u

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
core=$here/gears_core.c
otest=$here/../offscreen-test/otest_core.c
fxc=$repo/umd/vendor/triton/tritonBlitShaders.h

out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-gears-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

failed=0

flags="-std=c11 -Wall -Wextra -Werror"
srcs="$core $otest $here/gears_core_tests.c"
inc="-I$here -I$here/../offscreen-test"
compiler=/usr/bin/cc

# shellcheck disable=SC2086 # word splitting of the flag lists is intended
if "$compiler" $flags $inc $srcs -o "$out/gears" -lm; then
    "$out/gears" "$fxc" || failed=1
else
    echo "gears core: FAIL (does not build with $compiler)"
    failed=1
fi

echo "gears core: re-running under ASan/UBSan"
# shellcheck disable=SC2086
if "$compiler" $flags -fsanitize=address,undefined -fno-sanitize-recover=all \
       -fno-omit-frame-pointer -g $inc $srcs -o "$out/gears-san" -lm; then
    "$out/gears-san" "$fxc" || failed=1
else
    echo "gears core (sanitizers): FAIL (does not build with $compiler)"
    failed=1
fi

if [ "$failed" -ne 0 ]; then
    echo "gears test host run: FAIL"
    exit 1
fi
echo "gears test host run: OK"
