#!/usr/bin/env bash
set -Eeuo pipefail

if [[ $# -ne 2 ]]; then
    echo "usage: $0 <windows-esp-dir> <windows-payload-dir>" >&2
    exit 2
fi

capsule_dir="$1"
payload_dir="$2"
esp_image="$payload_dir/windows-esp.img"

[[ -d "$capsule_dir/EFI" ]] || {
    echo "WIN-E01 boot capsule has no EFI directory: $capsule_dir" >&2
    exit 1
}
command -v mkfs.vfat >/dev/null || {
    echo "WIN-E02 mkfs.vfat is required" >&2
    exit 1
}
command -v mcopy >/dev/null || {
    echo "WIN-E03 mcopy is required" >&2
    exit 1
}

mkdir -p "$payload_dir"
# windows_platform.c exposes the FAT volume starting at byte 1 MiB of
# this file. A FAT superfloppy at offset zero loses its BPB in the guest.
stage=$(mktemp -d "$payload_dir/.capsule.XXXXXXXX")
trap 'rm -f -- "$stage/windows-esp.img" "$stage/loader" "$stage/bcd"; rmdir "$stage"' EXIT
candidate=$stage/windows-esp.img
truncate -s 261M "$candidate"
sfdisk --no-reread "$candidate" >/dev/null <<'GPT'
label: dos
start=2048, size=532480, type=ef
GPT
mkfs.vfat -F 32 -h 2048 --offset=2048 -n DWINBOOT "$candidate" >/dev/null
volume="$candidate@@1048576"
mcopy -i "$volume" -s "$capsule_dir/EFI" ::/
mcopy -i "$volume" ::/EFI/Boot/BOOTX64.EFI "$stage/loader"
mcopy -i "$volume" ::/EFI/Microsoft/Boot/BCD "$stage/bcd"
cmp "$stage/loader" "$capsule_dir/EFI/Boot/BOOTX64.EFI"
cmp "$stage/bcd" "$capsule_dir/EFI/Microsoft/Boot/BCD"

ovmf_code=""
ovmf_vars=""
for ovmf_file in \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/edk2/ovmf/OVMF_CODE_4M.fd; do
    if [[ -f "$ovmf_file" ]]; then ovmf_code="$ovmf_file"; break; fi
done
for ovmf_file in \
    /usr/share/OVMF/OVMF_VARS_4M.fd \
    /usr/share/OVMF/OVMF_VARS_4M.ms.fd \
    /usr/share/edk2/ovmf/OVMF_VARS_4M.fd; do
    if [[ -f "$ovmf_file" ]]; then ovmf_vars="$ovmf_file"; break; fi
done
[[ -n "$ovmf_code" ]] || {
    echo "WIN-E04 OVMF_CODE_4M.fd was not found" >&2
    exit 1
}
[[ -n "$ovmf_vars" ]] || {
    echo "WIN-E05 OVMF_VARS_4M.fd was not found" >&2
    exit 1
}

install -m 0644 "$ovmf_code" "$payload_dir/OVMF_CODE_4M.fd"
install -m 0644 "$ovmf_vars" "$payload_dir/OVMF_VARS_4M.fd"
mv -fT "$stage/windows-esp.img" "$esp_image"

test -s "$esp_image"
test -s "$payload_dir/OVMF_CODE_4M.fd"
test -s "$payload_dir/OVMF_VARS_4M.fd"
echo "[windows] memory ESP: $esp_image"
echo "[windows] OVMF CODE: $payload_dir/OVMF_CODE_4M.fd"
echo "[windows] OVMF VARS: $payload_dir/OVMF_VARS_4M.fd"
