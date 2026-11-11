#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-display-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" brightness \
    "$root/AppleDisplayBrightnessCore.c" \
    "$root/tests/AppleDisplayBrightnessCoreTests.c"
build_and_run "$compiler" j813 \
    "$root/AppleDisplayJ813Core.c" "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
    "$root/tests/AppleDisplayJ813CoreTests.c"
if command -v clang >/dev/null 2>&1; then
    build_and_run clang j813-sanitize -fsanitize=address,undefined \
        "$root/AppleDisplayJ813Core.c" "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
        "$root/tests/AppleDisplayJ813CoreTests.c"
fi
j813_session_sources="$root/AppleDisplayJ813SessionCore.c
    $root/AppleDisplayJ813ScanoutCore.c
    $root/AppleDisplayJ813Core.c
    $root/../AppleDart/AppleDartCore.c
    $root/../AppleDart/AppleDartHandoffCore.c
    $root/../AppleDart/AppleDartT8110HandoffMmioCore.c
    $root/../AppleRtkit/AppleAscCore.c
    $root/../AppleRtkit/AppleRtkitCore.c
    $root/../AppleRtkit/AppleRtkitRuntimeCore.c
    $root/../AppleRtkit/AppleAfkCore.c
    $root/../AppleRtkit/AppleAfkRuntimeCore.c
    $root/../AppleDcp/AppleDcpRtkitTransportCore.c
    $root/../AppleDcp/AppleDcpAfkTransportCore.c
    $root/../AppleDcp/AppleDcpDcpepCore.c
    $root/../AppleDcp/AppleDcpDcpepRuntimeCore.c
    $root/../AppleDcp/AppleDcpIomfbH17gClientCore.c
    $root/../AppleDcp/AppleDcpIomfbH17gCore.c
    $root/../AppleDcp/AppleDcpH17gSystemCore.c
    $root/tests/AppleDisplayJ813SessionCoreTests.c"
# Simulated-DCP replay of the J813 session. J813_SESSION_REPLAY_DIR, if set,
# receives one JSONL transcript per run (the repeatable artifact).
J813_SESSION_REPLAY_DIR=${J813_SESSION_REPLAY_DIR:-$out/j813-replay}
export J813_SESSION_REPLAY_DIR
mkdir -p "$J813_SESSION_REPLAY_DIR"
# shellcheck disable=SC2086
build_and_run "$compiler" j813-session $j813_session_sources
if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    build_and_run clang j813-session-sanitize -fsanitize=address,undefined \
        $j813_session_sources
fi
# The gate records the replay wrote must decode to what the run did.
if command -v python3 >/dev/null 2>&1; then
    for record in "$J813_SESSION_REPLAY_DIR"/*.record.bin; do
        python3 -I "$root/../../tools/decode-apple-display-j813-session-v7.py" \
            "$record" --expect "${record%.record.bin}.expect.json"
    done
    for record in "$J813_SESSION_REPLAY_DIR"/*.crashlog.bin; do
        python3 -I "$root/../../tools/decode-apple-display-j813-crashlog.py" \
            "$record" --expect "${record%.crashlog.bin}.expect.json"
    done
    # Items 80-84: boot 109's real crashlog region, decoded raw. Set by
    # tests/check-j813-crashlog-capture.sh; the harness above already failed
    # if the file is missing or its SHA-256 differs.
    if [ -n "${J813_CRASHLOG_CAPTURE:-}" ]; then
        python3 -I "$root/../../tools/decode-apple-display-j813-crashlog.py" \
            "$J813_CRASHLOG_CAPTURE" --expect \
            "$J813_SESSION_REPLAY_DIR/j813-crashlog-b109-raw.expect.json"
    fi
fi
build_and_run "$compiler" cursor \
    "$root/AppleDisplayCursorCore.c" \
    "$root/tests/AppleDisplayCursorCoreTests.c"
build_and_run "$compiler" iomfb-mode \
    "$root/AppleDisplayIomfbModeCore.c" \
    "$root/tests/AppleDisplayIomfbModeCoreTests.c"
build_and_run "$compiler" gpu-interface \
    "$root/tests/AppleDisplayGpuInterfaceTests.c"
build_and_run "$compiler" direct-v3-diagnostics \
    "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c"
build_and_run "$compiler" start-telemetry \
    "$root/tests/AppleDisplayStartTelemetryTests.c"
build_and_run "$compiler" mode-set-rebuild \
    "$root/tests/AppleDisplayModeSetRebuildTests.c"
build_and_run "$compiler" mode-set-census \
    "$root/tests/AppleDisplayModeSetCensusTests.c"
build_and_run "$compiler" j813-dmm \
    "$root/AppleDisplayJ813DmmCore.c" "$root/tests/AppleDisplayJ813DmmTests.c"
build_and_run "$compiler" mode \
    "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c"
build_and_run "$compiler" edid \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
    "$root/tests/AppleDisplayEdidCoreTests.c"
build_and_run "$compiler" present \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
    "$root/tests/AppleDisplayPresentCoreTests.c"
build_and_run "$compiler" dcp-resources \
    "$root/AppleDisplayDcpResourceCore.c" \
    "$root/tests/AppleDisplayDcpResourceCoreTests.c"
build_and_run "$compiler" scanout-map \
    "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartHandoffCore.c" \
    "$root/AppleDisplayScanoutMapCore.c" \
    "$root/tests/AppleDisplayScanoutMapCoreTests.c"
build_and_run "$compiler" scanout-state \
    "$root/AppleDisplayScanoutStateCore.c" \
    "$root/tests/AppleDisplayScanoutStateCoreTests.c"
build_and_run "$compiler" swap \
    "$root/AppleDisplaySwapCore.c" \
    "$root/tests/AppleDisplaySwapCoreTests.c"
build_and_run "$compiler" transaction \
    "$root/AppleDisplayTransactionCore.c" \
    "$root/tests/AppleDisplayTransactionCoreTests.c"
build_and_run "$compiler" isr \
    "$root/AppleDisplayIsrCore.c" \
    "$root/tests/AppleDisplayIsrCoreTests.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang brightness-sanitize \
        "$root/AppleDisplayBrightnessCore.c" \
        "$root/tests/AppleDisplayBrightnessCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang cursor-sanitize \
        "$root/AppleDisplayCursorCore.c" \
        "$root/tests/AppleDisplayCursorCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang iomfb-mode-sanitize \
        "$root/AppleDisplayIomfbModeCore.c" \
        "$root/tests/AppleDisplayIomfbModeCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang gpu-interface-sanitize \
        "$root/tests/AppleDisplayGpuInterfaceTests.c" \
        -fsanitize=address,undefined
    build_and_run clang direct-v3-diagnostics-sanitize \
        "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c" \
        -fsanitize=address,undefined
    build_and_run clang start-telemetry-sanitize \
        "$root/tests/AppleDisplayStartTelemetryTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-rebuild-sanitize \
        "$root/tests/AppleDisplayModeSetRebuildTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-census-sanitize \
        "$root/tests/AppleDisplayModeSetCensusTests.c" \
        -fsanitize=address,undefined
    build_and_run clang j813-dmm-sanitize \
        "$root/AppleDisplayJ813DmmCore.c" \
        "$root/tests/AppleDisplayJ813DmmTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang edid-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
        "$root/tests/AppleDisplayEdidCoreTests.c" -fsanitize=address,undefined
    build_and_run clang present-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
        "$root/tests/AppleDisplayPresentCoreTests.c" -fsanitize=address,undefined
    build_and_run clang dcp-resources-sanitize \
        "$root/AppleDisplayDcpResourceCore.c" \
        "$root/tests/AppleDisplayDcpResourceCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-map-sanitize \
        "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartHandoffCore.c" \
        "$root/AppleDisplayScanoutMapCore.c" \
        "$root/tests/AppleDisplayScanoutMapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-state-sanitize \
        "$root/AppleDisplayScanoutStateCore.c" \
        "$root/tests/AppleDisplayScanoutStateCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang swap-sanitize \
        "$root/AppleDisplaySwapCore.c" \
        "$root/tests/AppleDisplaySwapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang transaction-sanitize \
        "$root/AppleDisplayTransactionCore.c" \
        "$root/tests/AppleDisplayTransactionCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang isr-sanitize \
        "$root/AppleDisplayIsrCore.c" \
        "$root/tests/AppleDisplayIsrCoreTests.c" \
        -fsanitize=address,undefined
fi
