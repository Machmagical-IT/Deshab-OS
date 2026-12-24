#!/usr/bin/env bash
# Exercise the real Arch launcher and packages with Deshab's guest kernel.
# Writes go to a disposable qcow2 overlay. Logs survive in the output directory.
set -Eeuo pipefail
vol=$(realpath "${1:?usage: test_workbench_qemu.sh volume.img NEW-LOG-DIR}")
logs=${2:?missing log directory}
mkdir -- "$logs"
logs=$(realpath "$logs")
repo=$(cd "$(dirname "$0")/../.." && pwd)
boot=$repo/SYSTEM/ESP/boot
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/rd"
(cd "$tmp/rd"; gzip -dc "$boot/linux-initrd.img" | cpio --quiet -id --no-absolute-filenames bin/busybox bin/sh)
cat > "$tmp/rd/init" <<'SH'
#!/bin/sh
export PATH=/bin
b=/bin/busybox
$b mkdir -p /dev /proc /sys /base /vol
$b mount -t devtmpfs none /dev
exec </dev/console >/dev/console 2>&1
$b mount -t proc none /proc
$b mount -t sysfs none /sys
run() {
    for i in 1 2 3 4 5; do [ -b /dev/vdb ] && break; $b sleep 1; done
    $b mount -t ext4 -o ro /dev/vda /base || return 1
    $b mount -t tmpfs tmpfs /base/tmp || return 1
    $b mkdir -p /base/tmp/persist
    $b mount -t ext4 /dev/vdb /base/tmp/persist || return 1
    launch=/tmp/persist/bin/workbench
    $b chroot /base "$launch" pkg-config --modversion Qt6Widgets gtk4 || return 1
    if $b grep -qw wb_write /proc/cmdline; then
        $b chroot /base "$launch" sh -ec 'echo devsec-persist > /root/cold-boot-probe' || return 1
        echo WB_WRITE_OK
    else
        $b chroot /base "$launch" grep -Fx devsec-persist /root/cold-boot-probe || return 1
        echo WB_READ_OK
    fi
    $b sync
    $b umount /base/tmp/persist
}
if run; then echo WB_PASS; else echo WB_FAIL; fi
$b poweroff -f
SH
chmod 0755 "$tmp/rd/init"
(cd "$tmp/rd"; find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > "$tmp/test.gz")
qemu-img create -q -f qcow2 -F raw -b "$vol" "$tmp/data.qcow2"
accel=tcg
[[ ! -w /dev/kvm ]] || accel=kvm
for mode in write read; do
    timeout 90 qemu-system-x86_64 -accel "$accel" -m 1G -smp 2 -display none -monitor none \
        -serial "file:$logs/$mode.log" -no-reboot -nic none \
        -kernel "$boot/linux-bzImage" -initrd "$tmp/test.gz" \
        -append "console=ttyS0 panic=-1 rdinit=/init wb_$mode" \
        -drive "if=virtio,file=$boot/linux-rootfs.img,format=raw,readonly=on" \
        -drive "if=virtio,file=$tmp/data.qcow2,format=qcow2"
    grep -aFxq WB_PASS <(tr -d '\r' < "$logs/$mode.log")
done
echo "Two cold boots passed: $logs"
