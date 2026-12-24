#!/usr/bin/env bash
# Build local candidates from a staged ESP, a verified workbench and a serviced
# Windows WIM. All loop devices below refer to NEW files in the output directory.
set -Eeuo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
esp=$(realpath "${1:?compiled ESP}")
volume=$(realpath "${2:?workbench volume}")
wim=$(realpath "${3:?Windows WIM}")
out=$(realpath "${4:?output directory}")
[[ $EUID == 0 && -f $volume && -f $wim && -s $esp/boot/utsm.elf ]]
# Check inside index 1 before allocating three disks. INF DIRID 13 keeps the
# boot driver in FileRepository; checking only System32/drivers is incorrect.
driverdir=$(wimlib-imagex dir "$wim" 1 --path=/Windows/System32/DriverStore/FileRepository)
if ! printf '%s\n' "$driverdir" | grep -Ei '/viostor\.inf_amd64_[^/]+/?$' >/dev/null; then
    echo "Windows WIM is missing the amd64 viostor driver package. Service a copy using tools/windows/service_guest_wim.ps1." >&2
    exit 1
fi
for v in dev release ne; do [[ ! -e $out/deshab-$v.img ]] || exit 2; done
work=$(mktemp -d "$out/.packing.XXXXXXXX")
mnt=$(mktemp -d)
mkdir "$mnt"/{esp,data,win}
loops=()
cleanup() {
    for part in esp data win; do
        if mountpoint -q "$mnt/$part"; then umount "$mnt/$part" || return 1; fi
    done
    for lp in "${loops[@]}"; do losetup -d "$lp" || return 1; done
    loops=()
}
trap 'cleanup' EXIT
attach() {
    local image=$1 start=$2 size=$3
    attached=$(losetup --find --show --offset "$((start*512))" --sizelimit "$((size*512))" "$image")
    loops+=("$attached")
}
st1=2048; sz1=$((4*2097152)); st2=$((st1+sz1)); sz2=$((9*2097152))
st3=$((st2+sz2)); sz3=$((32*2097152-st3-2048))
cfg() {
    local variant=$1
    sed -E 's/^(vmm|linux_guest|windows_guest|windows_autostart)=0$/\1=1/;s/^(vmm|linux_guest|windows_guest|windows_autostart)=0\r$/\1=1\r/' \
        "$repo/build/configs/$variant/FUCK" > "$mnt/esp/system/deshab64/FUCK"
    for key in vmm linux_guest windows_guest windows_autostart; do
        tr -d '\r' < "$mnt/esp/system/deshab64/FUCK" | grep -Fx "$key=1" >/dev/null
    done
    cp "$repo/build/configs/$variant/firstInit.txt" "$mnt/esp/system/user/use/"
    cp "$mnt/esp/system/deshab64/FUCK" "$mnt/data/system/deshab64/FUCK"
}
base=$work/dev.img
truncate -s 32G "$base"
sfdisk --no-reread "$base" <<EOF
label: gpt
label-id: 64657368-6162-4000-8000-000000000001
start=$st1,size=$sz1,type=U,uuid=64657368-6162-4000-8000-0000000000b1,name=DESHABBOOT
start=$st2,size=$sz2,type=L,uuid=64657368-6162-4000-8000-0000000000e2,name=DESHAB
start=$st3,size=$sz3,type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7,uuid=64657368-6162-4000-8000-0000000000c3,name=DESHABWIN
EOF
attach "$base" "$st1" "$sz1"; p1=$attached
attach "$base" "$st2" "$sz2"; p2=$attached
attach "$base" "$st3" "$sz3"; p3=$attached
mkfs.vfat -F32 -s4 -n DESHABBOOT "$p1"
mkfs.ext4 -q -F -L DESHAB -U 64657368-6162-4000-8000-000000000002 -b 4096 -I 256 -m 1 -O ^has_journal,^metadata_csum,^64bit,resize_inode "$p2"
mkfs.ntfs -F -Q -L DESHABWIN -p "$st3" -H 255 -S 63 "$p3" >/dev/null
mount "$p1" "$mnt/esp"; mount "$p2" "$mnt/data"
cp -r "$esp"/. "$mnt/esp"/
bash "$repo/CODE/linux/stage_workbench_boot.sh" "$mnt/esp/boot"
python3 "$repo/tools/build/dualguest_boot_config.py" "$mnt/esp"
mkdir -p "$mnt/data"/{system/deshab64,persist}
cp -r "$esp/driver" "$mnt/data/"
# Guest block writes require initialized extents, not holes in the outer file.
cp --sparse=never "$volume" "$mnt/data/persist/deshab-persist.img"
cfg dev
# Apply directly to NTFS, preserving Windows ACLs, reparse points and hardlinks.
wimlib-imagex apply "$wim" 1 "$p3" --quiet
mount -t ntfs-3g "$p3" "$mnt/win"
test -s "$mnt/win/Windows/explorer.exe"
mkdir -p "$mnt/win/Program Files/Deshab" "$mnt/win/Users/Public/Desktop"
cp "$repo/tools/windows/guest/ReturnToDeshab.ps1" "$mnt/win/Program Files/Deshab/"
cp "$repo/tools/windows/guest/ReturnToDeshab.cmd" "$mnt/win/Users/Public/Desktop/Return to Deshab.cmd"
cleanup
for v in release ne; do
    next=$work/$v.img
    cp --reflink=auto --sparse=always "$base" "$next"
    attach "$next" "$st1" "$sz1"; mount "$attached" "$mnt/esp"
    attach "$next" "$st2" "$sz2"; mount "$attached" "$mnt/data"
    cfg "$v"; cleanup
done
for v in dev release ne; do
    sfdisk --verify "$work/$v.img"
    ln "$work/$v.img" "$out/deshab-$v.img"
    rm -- "$work/$v.img"
done
rmdir "$work" "$mnt"/{esp,data,win} "$mnt"
