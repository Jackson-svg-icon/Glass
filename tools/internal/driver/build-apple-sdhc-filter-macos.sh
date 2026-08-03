#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build, embed-sign, and stage the J414s SD card reader start filter:
#
#   package/  AppleSdhc  (WDM upper filter, PCI\VEN_17A0&DEV_9755 -- repairs
#             the raw interrupt descriptor inbox sdbus.sys refuses, then
#             restores it before the START IRP leaves the stack)
#
# Follows the AppleKbdBacklight signing order
# (tools/build-apple-kbd-backlight-package.sh, originally
# tools/stage-apple-nvme-windows.sh): the .sys is Authenticode-signed on the
# host first, then WinPE's makecat hashes the signed binary into the catalog,
# then the catalog itself is signed
# (tools/make-apple-sdhc-filter-catalog-qemu.sh).
#
# This script builds and signs only.  It deploys nothing.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleSdhc
input_dir=$project_dir/integration/hardware/m2-pro/sdhc-filter
driver_build=${SDHC_FILTER_BUILD_DIR:-$project_dir/build/apple-sdhc-filter}
stage=${STAGE_DIR:-$project_dir/build/apple-sdhc-filter-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-sdhc-filter-stage.dmg}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

[[ $stage == $project_dir/build/apple-sdhc-filter-stage ]] || {
    print -u2 "refusing an unexpected SD filter stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-sdhc-filter-stage.dmg ]] || {
    print -u2 "refusing an unexpected SD filter stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" \
    "$input_dir/AppleSdhc.cdf" \
    "$input_dir/make-apple-sdhc-filter-catalog.cmd" \
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 "missing osslsigncode; set OSSLSIGNCODE to its executable"; exit 2
}
for command_name in hdiutil diskutil; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$driver_build" "$driver_dir/build-macos.sh"
for artifact in "$driver_build/AppleSdhc.sys" "$driver_build/AppleSdhc.inf"; do
    [[ -f $artifact ]] || { print -u2 "driver build did not produce $artifact"; exit 3; }
done

# A stale DriverVer makes dism silently keep an old package, so pin the one
# the INX is supposed to carry rather than trusting a hand edit.
expected_driver_ver=${NTASI_SDHC_DRIVER_VER:-08/01/2026,0.7.0.0}
grep -Fxq "DriverVer = $expected_driver_ver" "$driver_build/AppleSdhc.inf" || {
    print -u2 "AppleSdhc.inf does not carry DriverVer $expected_driver_ver"
    exit 3
}
grep -Fq 'PCI\VEN_17A0&DEV_9755' "$driver_build/AppleSdhc.inf" || {
    print -u2 'AppleSdhc.inf does not bind PCI\VEN_17A0&DEV_9755'
    exit 3
}

# Embed the test signature before catalog generation, exactly like
# build-apple-kbd-backlight-package.sh: WinPE cannot run SignTool, so the host
# signs and the catalog then covers the signed bytes.
sign_dir=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-sdhc-filter-sign.XXXXXX")
trap '[[ -d $sign_dir ]] && rm -rf "$sign_dir"' EXIT HUP INT TERM
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple SD host controller start filter' \
    -in "$driver_build/AppleSdhc.sys" -out "$sign_dir/AppleSdhc.sys"
mv "$sign_dir/AppleSdhc.sys" "$driver_build/AppleSdhc.sys"

rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$driver_build/AppleSdhc.sys" "$driver_build/AppleSdhc.inf" \
    "$input_dir/AppleSdhc.cdf" "$stage/package/"
cp -f "$input_dir/make-apple-sdhc-filter-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon Apple SD host controller filter WinPE catalog stage v1' \
    > "$stage/NTASI-APPLE-SDHC-FILTER-STAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_SDHC -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount SD filter catalog stage"; exit 3; }
cleanup() {
    diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    diskutil eject "$device" >/dev/null 2>&1 || true
    [[ -d $sign_dir ]] && rm -rf "$sign_dir"
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
trap - EXIT HUP INT TERM

STAGE_DIR="$stage" STAGE_IMAGE="$stage_image" zsh "$script_dir/make-apple-sdhc-filter-catalog-qemu.sh"
print "Apple SD host controller filter signed package ready:"
print "  $stage/package (AppleSdhc, PCI\\VEN_17A0&DEV_9755)"
