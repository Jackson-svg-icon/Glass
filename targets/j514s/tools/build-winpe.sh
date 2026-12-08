#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build the automated J514s WinPE RAMdisk (both QEMU-bootable GPT FAT32 image
# and Mu-appended NTASIRDK v2 image) from scratch using sandbox-friendly tools.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: build-winpe.sh [options]

Options:
  --base-boot-wim PATH   Source Windows 11 ARM64 boot.wim (index 2 = Setup)
  --iso-boot-tree PATH   Directory containing efi/ and boot/ from Windows ISO
  --drivers-dir PATH     Directory containing signed aic-hal/ and AppleNvme/
  --install-wim PATH     Optional install.wim to extract certutil.exe into WinPE
  --output-dir PATH      Output directory for built WinPE artifacts
  --slack-mib N          Extra FAT32 free space in MiB (default: 96)
  -h, --help             Show this help
EOF
}

script_dir=${0:A:h}
target_dir=${script_dir:h}
glass_dir=${target_dir:h:h}

base_boot_wim=""
iso_boot_tree=""
drivers_dir=""
install_wim=""
output_dir=""
slack_mib=96

while (($# > 0)); do
    case "$1" in
        --base-boot-wim) base_boot_wim=${2:?missing --base-boot-wim}; shift 2 ;;
        --iso-boot-tree) iso_boot_tree=${2:?missing --iso-boot-tree}; shift 2 ;;
        --drivers-dir)   drivers_dir=${2:?missing --drivers-dir}; shift 2 ;;
        --install-wim)   install_wim=${2:?missing --install-wim}; shift 2 ;;
        --output-dir)    output_dir=${2:?missing --output-dir}; shift 2 ;;
        --slack-mib)     slack_mib=${2:?missing --slack-mib}; shift 2 ;;
        -h|--help)       usage; exit 0 ;;
        *)               print -u2 "Unknown option: $1"; usage >&2; exit 2 ;;
    esac
done

for req_arg in base_boot_wim iso_boot_tree drivers_dir output_dir; do
    [[ -n ${(P)req_arg} ]] || { print -u2 "ERROR: --${req_arg//_/-} is required"; exit 2; }
done

hal_dll="$drivers_dir/aic-hal/HalExtAppleInterruptController.dll"
nvme_inf="$drivers_dir/AppleNvme/AppleNvme.inf"
nvme_sys="$drivers_dir/AppleNvme/AppleNvme.sys"
nvme_cat="$drivers_dir/AppleNvme/AppleNvme.cat"
test_cer="$drivers_dir/cert/aurora-j514s-test.cer"
winpeshl_src="$target_dir/winpe/winpeshl.ini"
installer_src="$target_dir/winpe/aurora-j514s-install.cmd"
wrap_tool="$glass_dir/tools/wrap-fat-ramdisk-gpt.py"
header_tool="$glass_dir/tools/prepare-appended-fat-ramdisk.py"

for f in \
    "$base_boot_wim" \
    "$iso_boot_tree/efi/boot/bootaa64.efi" \
    "$iso_boot_tree/efi/microsoft/boot/bcd" \
    "$iso_boot_tree/boot/boot.sdi" \
    "$hal_dll" \
    "$nvme_inf" \
    "$nvme_sys" \
    "$winpeshl_src" \
    "$installer_src" \
    "$wrap_tool" \
    "$header_tool"; do
    [[ -f $f ]] || { print -u2 "ERROR: missing required input: $f"; exit 2; }
done

export PATH="/opt/homebrew/opt/dosfstools/sbin:/opt/homebrew/sbin:/opt/homebrew/bin:$PATH"
for cmd in wimlib-imagex hivexsh mkfs.fat mcopy mmd python3 shasum; do
    command -v "$cmd" >/dev/null || { print -u2 "ERROR: required tool not found: $cmd"; exit 2; }
done

mkdir -p "$output_dir"
work="$output_dir/work"
rm -rf "$work"
mkdir -p "$work/runtime" "$work/fat-root/sources" "$work/nvme"

# 1. Prepare canonical CRLF WinPE scripts.
python3 - "$winpeshl_src" "$work/runtime/winpeshl.ini" \
    "$installer_src" "$work/runtime/aurora-j514s-install.cmd" <<'PY'
from pathlib import Path
import sys
for src, dst in zip(sys.argv[1::2], sys.argv[2::2]):
    text = Path(src).read_text(encoding="utf-8").replace("\r\n", "\n")
    Path(dst).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY

# 2. Copy base boot.wim and patch offline SYSTEM hive for AicHal (VEN_APPL&DEV_0008).
boot_wim="$output_dir/boot.wim"
rm -f "$boot_wim"
cp "$base_boot_wim" "$boot_wim"
chmod u+w "$boot_wim"

print "[1/5] Patching WinPE SYSTEM hive with Apple AIC HAL Extension (VEN_APPL&DEV_0008)..."
wimlib-imagex extract "$boot_wim" 2 Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$work/runtime" >/dev/null
system_hive="$work/runtime/Windows/System32/config/SYSTEM"
chmod u+w "$system_hive"

{
    print -r -- 'cd \ControlSet001\Control\OSExtensionDatabase'
    print -r -- 'add VEN_APPL&DEV_0008'
    print -r -- 'cd VEN_APPL&DEV_0008'
    print -r -- 'setval 1'
    print -r -- 'HALExtension'
    print -r -- 'string:HalExtAppleInterruptController.dll'
    print -r -- 'commit'
    print -r -- 'quit'
} > "$work/runtime/bind-aichal.hivex"
hivexsh -w -f "$work/runtime/bind-aichal.hivex" "$system_hive"

readback_hal=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | hivexsh "$system_hive")
[[ $readback_hal == "HalExtAppleInterruptController.dll" ]] || {
    print -u2 "ERROR: WinPE SYSTEM OSEDB readback mismatch: $readback_hal"
    exit 3
}

# 3. Update boot.wim index 2 with AicHal, patched SYSTEM, AppleNvme (+cat), certs, winpeshl.ini, and installer.
print "[2/5] Updating boot.wim index 2 with AicHal, AppleNvme, and automated installer..."
cp "$nvme_inf" "$nvme_sys" "$work/nvme/"
[[ -f $nvme_cat ]] && cp "$nvme_cat" "$work/nvme/"
mkdir -p "$work/certs"
[[ -f $test_cer ]] && cp "$test_cer" "$work/certs/"
certutil_bin=""
if [[ -n $install_wim && -f $install_wim ]]; then
    mkdir -p "$work/tools-extract"
    wimlib-imagex extract "$install_wim" 2 Windows/System32/certutil.exe \
        --preserve-dir-structure --dest-dir="$work/tools-extract" >/dev/null
    certutil_bin="$work/tools-extract/Windows/System32/certutil.exe"
fi
{
    print -r -- "add '$hal_dll' '\\Windows\\System32\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$work/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$work/runtime/aurora-j514s-install.cmd' '\\Windows\\System32\\aurora-j514s-install.cmd'"
    print -r -- "add '$work/nvme' '\\aurora\\drivers\\AppleNvme'"
    [[ -f $test_cer ]] && print -r -- "add '$work/certs' '\\aurora\\certs'"
    [[ -n $certutil_bin && -f $certutil_bin ]] && print -r -- "add '$certutil_bin' '\\Windows\\System32\\certutil.exe'"
} > "$work/runtime/wim-update.txt"

wimlib-imagex update "$boot_wim" 2 --check < "$work/runtime/wim-update.txt" >/dev/null
wimlib-imagex verify "$boot_wim" >/dev/null

# Verify readback from updated WIM.
mkdir -p "$work/readback"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/HalExtAppleInterruptController.dll \
    Windows/System32/winpeshl.ini \
    Windows/System32/aurora-j514s-install.cmd \
    aurora/drivers/AppleNvme/AppleNvme.sys \
    --preserve-dir-structure --dest-dir="$work/readback" >/dev/null
cmp -s "$hal_dll" "$work/readback/Windows/System32/HalExtAppleInterruptController.dll"
cmp -s "$nvme_sys" "$work/readback/aurora/drivers/AppleNvme/AppleNvme.sys"
cmp -s "$work/runtime/winpeshl.ini" "$work/readback/Windows/System32/winpeshl.ini"
cmp -s "$work/runtime/aurora-j514s-install.cmd" "$work/readback/Windows/System32/aurora-j514s-install.cmd"

# 4. Patch WinPE BCD for testsigning=Yes (16000049) & nointegritychecks=Yes (16000048).
print "[3/5] Patching WinPE BCD with testsigning=Yes and nointegritychecks=Yes..."
cp -R "$iso_boot_tree/efi" "$work/fat-root/efi"
cp -R "$iso_boot_tree/boot" "$work/fat-root/boot"
chmod -R u+w "$work/fat-root"
cp "$work/fat-root/efi/boot/bootaa64.efi" "$work/fat-root/efi/microsoft/boot/bootmgfw.efi"

bcd_file="$work/fat-root/efi/microsoft/boot/bcd"
{
    for obj in '{7619dcc9-fafe-11d9-b411-000476eba25f}' '{9dea862c-5cdd-4e70-acc1-f32b344d4795}'; do
        print -r -- "cd \\Objects\\$obj\\Elements"
        print -r -- 'add 16000048'
        print -r -- 'cd 16000048'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
        print -r -- 'cd ..'
        print -r -- 'add 16000049'
        print -r -- 'cd 16000049'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
    done
    print -r -- 'commit'
    print -r -- 'quit'
} > "$work/runtime/patch-bcd.hivex"
hivexsh -w -f "$work/runtime/patch-bcd.hivex" "$bcd_file"

bcd_ts=$(printf 'cd \\Objects\\{7619dcc9-fafe-11d9-b411-000476eba25f}\\Elements\\16000049\nlsval\nquit\n' | hivexsh "$bcd_file")
print -r -- "$bcd_ts" | grep -Fq '"Element"=hex(3):01' || {
    print -u2 "ERROR: WinPE BCD testsigning readback failed: $bcd_ts"
    exit 3
}

cp "$boot_wim" "$work/fat-root/sources/boot.wim"

# 5. Build flat FAT32 image with mkfs.fat + mcopy, wrap in GPT, prepend NTASIRDK v2 header.
print "[4/5] Creating FAT32 image and wrapping in Mu-compatible GPT..."
content_bytes=$(python3 - "$work/fat-root" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
print(sum(p.stat().st_size for p in root.rglob("*") if p.is_file()))
PY
)
image_bytes=$((content_bytes + slack_mib * 1024 * 1024))
# Round up to 16 MiB boundary.
image_bytes=$((((image_bytes + 0xFFFFFF) / 0x1000000) * 0x1000000))
((image_bytes <= 0x3F000000)) || {
    print -u2 "ERROR: FAT image exceeds Mu 1 GiB limit: $image_bytes bytes"
    exit 3
}

flat_img="$work/winpe-flat.img"
rm -f "$flat_img"
mkfs.fat -F 32 -S 512 -a -g 64/32 --mbr=n -n AURORA_PE -C "$flat_img" "$((image_bytes / 1024))" >/dev/null
MTOOLS_SKIP_CHECK=1 mcopy -s -i "$flat_img" "$work/fat-root/efi" "$work/fat-root/boot" "$work/fat-root/sources" ::/

gpt_img="$output_dir/winpe-gpt.img"
header_bin="$output_dir/winpe-header.bin"
appended_img="$output_dir/winpe-appended.img"
rm -f "$gpt_img" "$header_bin" "$appended_img"

python3 "$wrap_tool" --input "$flat_img" --output "$gpt_img" --label AURORAPE >/dev/null

print "[5/5] Validating GPT+FAT image and generating NTASIRDK v2 appended RAMdisk..."
python3 "$header_tool" --input "$gpt_img" --header-output "$header_bin" > "$output_dir/winpe-header.json"
cat "$header_bin" "$gpt_img" > "$appended_img"

# Clean bulky intermediate work directory.
rm -rf "$work"

print ""
print "=== WinPE RAMdisk Build Complete ==="
shasum -a 256 "$boot_wim" "$gpt_img" "$appended_img"
