#!/usr/bin/env bash
# Patch ONLY a staged boot directory (not the repository's base image).
set -Eeuo pipefail
src=$(realpath "$(dirname "$0")")
boot=$(realpath "${1:?private staged boot directory}")
rootfs=$boot/linux-rootfs.img
rd=$boot/linux-initrd.img
[[ $EUID == 0 && -f $rd && -f $rootfs ]]
[[ ! "$rootfs" -ef "$src/../../SYSTEM/ESP/boot/linux-rootfs.img" ]]
tmp=$(mktemp -d)
mkdir "$tmp/root" "$tmp/initrd"
cleanup() {
    if mountpoint -q "$tmp/root"; then umount "$tmp/root" || return 1; fi
    rm -rf -- "$tmp"
}
trap cleanup EXIT
(cd "$tmp/initrd"; gzip -dc "$rd" | cpio --quiet -idm --no-absolute-filenames)
test -x "$tmp/initrd/bin/busybox"
sed 's/\r$//' "$src/initramfs/init" > "$tmp/initrd/init"
chmod 0755 "$tmp/initrd/init"
sh -n "$tmp/initrd/init"
(cd "$tmp/initrd"; find . -print0 | cpio --null -o -H newc --quiet | gzip -9 > "$tmp/initrd.gz")
mount -o loop "$rootfs" "$tmp/root"
bash "$src/install_guest_entrypoint.sh" "$tmp/root"
install -d "$tmp/root/usr/local/share/deshab"
touch "$tmp/root/usr/local/share/deshab/workbench-volume"
umount "$tmp/root"
install -m 0644 "$tmp/initrd.gz" "$rd"
