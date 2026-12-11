#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build and stage the AppleDisplayExt kernel driver package.
set -euo pipefail
script_dir="$(cd "$(dirname "$0")" && pwd)"
project_dir="${AURORA_REPO_ROOT:-$(cd "$script_dir/../../.." && pwd)}"
driver_dir="$project_dir/drivers/AppleDisplayExt"
stage="${STAGE_DIR:-$project_dir/build/apple-display-ext-stage}"
"$driver_dir/build-macos.sh"
mkdir -p "$stage"
cp -f "$driver_dir/build/AppleDisplayExt.sys" "$stage/AppleDisplayExt.sys"
cp -f "$driver_dir/AppleDisplayExt.inf" "$stage/AppleDisplayExt.inf"
echo "Staged AppleDisplayExt package in $stage"
