#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
driver_dir="$repo_dir/drivers/AppleXhciAffinity"
out=${1:-"$repo_dir/build/apple-xhci-affinity-package"}

mkdir -p "$out"
rm -f "$out/AppleXhciAffinity.inf" "$out/AppleXhciAffinity.cdf" \
    "$out/AppleXhciAffinity.cat" "$out/PACKAGE-STATIC-VALIDATION.json"
sed 's/\$ARCH\$/ARM64/g' "$driver_dir/AppleXhciAffinity.inx" \
    > "$out/AppleXhciAffinity.inf"
cp "$driver_dir/AppleXhciAffinity.cdf" "$out/AppleXhciAffinity.cdf"
python3 "$driver_dir/validate-package.py" \
    --inf "$out/AppleXhciAffinity.inf" \
    --cdf "$out/AppleXhciAffinity.cdf" \
    --package "$out" --json > "$out/PACKAGE-STATIC-VALIDATION.json"

printf 'Apple xHCI affinity extension package: %s\n' "$out"
printf '%s\n' '  INF-only; catalog generation/signing still required before deployment'
