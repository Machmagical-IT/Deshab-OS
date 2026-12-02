#!/usr/bin/env bash
# 构建 Windows guest 纯 QEMU 测试镜像 ISO/wintest.img（16GB GPT）
#   p1 [LBA 2048]   boot capsule FAT：取 windows-esp.img 的 FAT 段（镜像自带
#                   MBR，跳过 1MiB 以免双层嵌套），BOOTX64.EFI 换成
#                   bootmgfw.efi（绕开 windows_bootstrap 的 ACPI 覆盖）
#   p2 [LBA 536576] NTFS：wimlib 全新 apply deshab-windows.wim index 1，
#                   参数与 CODE/linux/pack_system_image.sh 一致
# 分区 GUID 对齐 BCD device 元素（CODE/UTSM/vmm/windows_platform.c）。
#
# 构建先落在 WSL 原生 ext4（/var/tmp）：ntfs-3g(FUSE) 叠 9p 只有 ~4.5MB/s，
# 原生盘上同一 apply 能跑满速；完成后 cp --sparse 拷回 ISO/（9p 裸写 ~72MB/s）。
# 用法：wsl -u root bash build_wintest.sh
set -Eeuo pipefail
cd "$(dirname "$0")"

NATIVE=/var/tmp/wintest.img
IMG=ISO/wintest.img
ESP_SRC=SYSTEM/ESP/boot/windows-vm/windows-esp.img
WIM=SYSTEM/windows/deshab-windows.wim
OS_LBA=536576
OS_SECTORS=31453184
TOTAL=31989793
ESP_MIB=260 # capsule FAT 段 = 532480 扇区

die() { echo "[wintest-E] $*" >&2; exit 1; }
[[ -f "$ESP_SRC" ]] || die "missing $ESP_SRC"
[[ -f "$WIM" ]] || die "missing $WIM"
for t in mkntfs wimlib-imagex mcopy python3 losetup; do
    command -v "$t" >/dev/null || die "tool missing: $t"
done

# 清理上一次被中断的残留（wimlib 与 mount.ntfs-3g 是两个进程，都要收掉）
pkill -f wimlib-imagex 2>/dev/null || true
sleep 1
fusermount -u /mnt/wintest_win 2>/dev/null || true
umount /mnt/wintest_win 2>/dev/null || true
losetup -D 2>/dev/null || true

echo "[wintest] create $NATIVE (16GB sparse, native ext4)"
rm -f "$NATIVE" "$IMG"
truncate -s $((TOTAL * 512)) "$NATIVE"

echo "[wintest] p1 <- boot capsule FAT (offset 1MiB, ${ESP_MIB}MiB)"
dd if="$ESP_SRC" of="$NATIVE" bs=1M skip=1 seek=1 count=$ESP_MIB conv=notrunc status=none

echo "[wintest] GPT"
python3 mk_gpt.py "$NATIVE"

echo "[wintest] BOOTX64.EFI <- bootmgfw.efi"
OFF="$NATIVE@@1048576"
rm -f /tmp/bootmgfw.efi
mcopy -i "$OFF" ::/EFI/Microsoft/Boot/bootmgfw.efi /tmp/bootmgfw.efi \
    || die "bootmgfw.efi not found in capsule"
mcopy -o -i "$OFF" /tmp/bootmgfw.efi ::/EFI/Boot/BOOTX64.EFI
rm -f /tmp/bootmgfw.efi

echo "[wintest] p2 mkntfs + wimlib apply (index 1)"
DEV=$(losetup -f --show -o $((OS_LBA * 512)) --sizelimit $((OS_SECTORS * 512)) "$NATIVE")
mkntfs -F -Q -L DESHABWIN -p "$OS_LBA" -H 255 -S 63 "$DEV" >/dev/null
mkdir -p /mnt/wintest_win
# big_writes：不加时 FUSE 把写切成 4KB 碎片（实测 4~9MB/s 瓶颈），加上后
# 单笔最多 128KB。
mount -t ntfs-3g -o big_writes "$DEV" /mnt/wintest_win || die "ntfs mount failed"
wimlib-imagex apply "$WIM" 1 /mnt/wintest_win --no-acls --no-attributes --rpfix --quiet
sync
umount /mnt/wintest_win
losetup -d "$DEV"

echo "[wintest] copy $NATIVE -> $IMG (9p ~72MB/s, few minutes)"
cp --sparse=always "$NATIVE" "$IMG"
rm -f "$NATIVE"
echo "[wintest] OK -> $IMG"
