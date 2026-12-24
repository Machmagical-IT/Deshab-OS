#!/usr/bin/env bash
#
# INSTALL/build_installer.sh —— 构建 DeshabOS 安装器 Hybrid ISO（BIOS + UEFI）
#
# 产物：
#   INSTALL/installer/bzImage            最简安装内核（内置 virtio/NVMe/AHCI/USB，无网络栈）
#   INSTALL/installer/initrd.gz          busybox initramfs（图形安装器 + 文本后备）
#   ISO/deshab-installer.iso             grub-mkrescue 生成的混合镜像
#
# 安装方式 = 文件化部署：① 宿主机（ISO/run_installer.bat）把每个 deshab-*.img
# 以只读 virtio-blk 磁盘直通进 guest（serial=文件名）；② U 盘数据分区
# （exFAT/VFAT/ext4）挂载到 /mnt/usbN，直接读取其中的 *.img。
# 安装器只读解析源三分区，按比例重建目标 GPT/文件系统，逐文件复制并校验；
# 不把源镜像整盘 dd 到目标。全程不联网。
# （不用 9p/virtio-fs：Windows 版 QEMU 11.0.0 未启用 fsdev，
#   -fsdev local 报 "fsdev support is disabled"。）
#
# 启动后默认进入自绘 framebuffer 图形安装器（installer/gui，Go 静态程序）；
# 没有 framebuffer 或显式传 installer.console=serial 时回退到文本安装器
# （installer/initramfs/init.text）。
#
# 用法（WSL 内）：
#   bash INSTALL/build_installer.sh
#   LINUX_SRC=/path/to/linux-6.6 bash INSTALL/build_installer.sh   # 指定内核源码树
#
# 注意：O= 外部构建要求源码树干净（不能有 in-tree .config）。本仓库使用的
# ~/linux-6.6 是 guest 内核的 in-tree 工作树，已有 .config，故这里直接对
# LINUX_SRC 指定的树做 in-tree 构建——请指向一份专用副本，例如：
#   cp -a ~/linux-6.6 ~/linux-6.6-installer && make -C ~/linux-6.6-installer mrproper
#
# 依赖：build-essential bc flex bison libelf-dev libssl-dev cpio gzip \
#       grub-pc-bin grub-efi-amd64-bin xorriso mtools util-linux \
#       dosfstools e2fsprogs ntfs-3g rsync libc-bin
set -Eeuo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LINUX_SRC="${LINUX_SRC:-$HOME/linux-6.6-installer}"
OUT_DIR="$SCRIPT_DIR/installer"
ISOTREE="$SCRIPT_DIR/.isotree"
INITRAMFS_SRC="$SCRIPT_DIR/installer/initramfs"
ISO_OUT="$REPO_ROOT/ISO/deshab-installer.iso"
BUSYBOX_URL="https://busybox.net/downloads/binaries/1.35.0-x86_64-linux-musl/busybox"
BUSYBOX_CACHE="$REPO_ROOT/CODE/linux/.cache/busybox"

log() { echo "[installer-build] $*"; }
die() { echo "[installer-build] ERROR: $*" >&2; exit 1; }

# ---------- initramfs 用户态工具与动态库 ----------
# 外部工具保持宿主绝对路径（/usr/bin、/usr/sbin、/lib64 等），与 GUI 的
# PATH 一致。复制时解引用符号链接，因此无需在 cpio 中重建工具的链接链。
declare -A STAGED_DIRS=( [/bin]=1 [/dev]=1 [/proc]=1 [/sys]=1 [/tmp]=1 )
declare -A STAGED_FILES=()
declare -a DIR_SPEC=()
declare -a FILE_SPEC=()

ensure_guest_dir() {
    local dir=$1
    if [ "$dir" = "/" ] || [ -n "${STAGED_DIRS[$dir]+x}" ]; then
        return 0
    fi
    ensure_guest_dir "$(dirname "$dir")"
    STAGED_DIRS["$dir"]=1
    DIR_SPEC+=("dir $dir 755 0 0")
}

stage_file() {
    local src=$1 dst=$2 mode=${3:-755}
    [[ "$src" = /* && "$dst" = /* ]] || die "内部错误：非绝对路径 $src -> $dst"
    [[ "$src$dst" != *[[:space:]]* ]] || die "构建或 initramfs 路径含空白，gen_init_cpio 无法可靠解析: $src -> $dst"
    [ -f "$src" ] || die "要装入 initramfs 的文件不存在: $src"
    if [ -n "${STAGED_FILES[$dst]+x}" ]; then
        return 0
    fi
    ensure_guest_dir "$(dirname "$dst")"
    mkdir -p "$STAGE$(dirname "$dst")"
    cp -L -- "$src" "$STAGE$dst"
    chmod "$mode" "$STAGE$dst"
    STAGED_FILES["$dst"]=1
    FILE_SPEC+=("file $dst $STAGE$dst $mode 0 0")
}

copy_tool_with_libs() {
    local tool=$1 tool_path ldd_output current lib
    local -a pending
    local -A visited=()
    local -A lib_seen=()
    local index=0
    local re_arrow='=>[[:space:]]+(/[^[:space:]]+)[[:space:]]+\(0x[0-9a-fA-F]+\)'
    local re_loader='^[[:space:]]+(/[^[:space:]]+)[[:space:]]+\(0x[0-9a-fA-F]+\)$'

    tool_path=$(command -v "$tool" 2>/dev/null || true)
    [[ -n "$tool_path" && "$tool_path" = /* ]] \
        || die "缺少 $tool；请安装 Task2 所需的分区/文件系统/rsync 工具"
    stage_file "$tool_path" "$tool_path" 755
    pending=("$tool_path")
    visited["$tool_path"]=1

    while [ "$index" -lt "${#pending[@]}" ]; do
        current=${pending[$index]}
        index=$((index + 1))
        if ! ldd_output=$(ldd "$current" 2>&1); then
            if [[ "$ldd_output" == *"not a dynamic executable"* ]] \
               || [[ "$ldd_output" == *"statically linked"* ]]; then
                continue
            fi
            die "ldd 解析 $current 失败: $ldd_output"
        fi
        while IFS= read -r line; do
            lib=""
            if [[ "$line" =~ $re_arrow ]]; then
                lib=${BASH_REMATCH[1]}
            elif [[ "$line" =~ $re_loader ]]; then
                lib=${BASH_REMATCH[1]}
            elif [[ "$line" == *"not found"* ]]; then
                die "$current 存在未解析的共享库: $line"
            else
                # linux-vdso、linux-gate 等由内核提供，无需复制。
                continue
            fi
            [ -f "$lib" ] || die "$current 依赖的共享库不存在: $lib"
            if [ -z "${lib_seen[$lib]+x}" ]; then
                lib_seen["$lib"]=1
                stage_file "$lib" "$lib" 755
            fi
            if [ -z "${visited[$lib]+x}" ]; then
                visited["$lib"]=1
                pending+=("$lib")
            fi
        done <<< "$ldd_output"
    done
}

install_installer_userland() {
    local tool
    # losetup 供 GUI 只读绑定 *.img；其余为文件化安装的分区、格式化、
    # 复制与校验工具。sha256sum/sync 由静态 BusyBox applet 提供。
    for tool in sfdisk partx losetup mkfs.vfat mkfs.ext4 mkfs.ntfs rsync blkid lsblk; do
        log "收集用户态工具及共享库: $tool"
        copy_tool_with_libs "$tool"
    done
    if [ -f /etc/mke2fs.conf ]; then
        stage_file /etc/mke2fs.conf /etc/mke2fs.conf 644
    else
        die "mkfs.ext4 需要 /etc/mke2fs.conf（安装 e2fsprogs）"
    fi
}

# ---------- 0. 依赖检查 ----------
[ -f "$LINUX_SRC/Makefile" ] || die "找不到内核源码树: $LINUX_SRC（设置 LINUX_SRC）"
for t in gcc make cpio gzip grub-mkrescue xorriso go; do
    command -v "$t" >/dev/null 2>&1 || die "缺少工具: $t（apt install build-essential bc flex bison libelf-dev libssl-dev cpio gzip grub-pc-bin grub-efi-amd64-bin xorriso mtools golang-go）"
done
[ -d /usr/lib/grub/i386-pc ]    || die "缺少 grub-pc-bin（BIOS 引导）"
[ -d /usr/lib/grub/x86_64-efi ] || die "缺少 grub-efi-amd64-bin（UEFI 引导）"

mkdir -p "$OUT_DIR"

# ---------- 1. 内核 ----------
log "配置内核（installer_defconfig）..."
cp "$SCRIPT_DIR/configs/installer_defconfig" "$LINUX_SRC/arch/x86/configs/installer_defconfig"
make -C "$LINUX_SRC" installer_defconfig >/dev/null

log "编译 bzImage（-j$(nproc)）..."
make -C "$LINUX_SRC" -j"$(nproc)" bzImage
cp -f "$LINUX_SRC/arch/x86/boot/bzImage" "$OUT_DIR/bzImage"
log "bzImage: $(du -h "$OUT_DIR/bzImage" | cut -f1)"

# ---------- 2. initramfs ----------
BUSYBOX="$BUSYBOX_CACHE"
if [ ! -x "$BUSYBOX" ]; then
    log "下载静态 busybox ..."
    mkdir -p "$(dirname "$BUSYBOX")"
    curl -fL --retry 3 -o "$BUSYBOX" "$BUSYBOX_URL"
    chmod +x "$BUSYBOX"
fi

STAGE="$SCRIPT_DIR/.build/initramfs"
rm -rf "$STAGE"
mkdir -p "$STAGE/bin" "$STAGE/dev" "$STAGE/proc" "$STAGE/sys" "$STAGE/tmp"
cp "$BUSYBOX" "$STAGE/bin/busybox"
chmod +x "$STAGE/bin/busybox"
cp "$INITRAMFS_SRC/init"      "$STAGE/init"
cp "$INITRAMFS_SRC/init.text" "$STAGE/init.text"
chmod +x "$STAGE/init" "$STAGE/init.text"

install_installer_userland

log "编译安装器（Go 静态，GUI/文本共用文件化分区、复制与校验核心）..."
( cd "$SCRIPT_DIR/installer/gui" && CGO_ENABLED=0 GOOS=linux GOARCH=amd64 \
    go build -buildvcs=false -trimpath -ldflags '-s -w' -o "$STAGE/bin/installer-gui" . ) || die "图形安装器构建失败"
chmod +x "$STAGE/bin/installer-gui"

log "生成 initramfs ..."
GEN_INIT_CPIO="$LINUX_SRC/usr/gen_init_cpio"
if [ ! -x "$GEN_INIT_CPIO" ]; then
    make -C "$LINUX_SRC" usr/ >/dev/null
fi
[ -x "$GEN_INIT_CPIO" ] || die "gen_init_cpio 构建失败"

SPEC="$SCRIPT_DIR/.build/initramfs.spec"
{
    echo "dir /bin 755 0 0"
    echo "dir /dev 755 0 0"
    echo "dir /proc 755 0 0"
    echo "dir /sys 755 0 0"
    echo "dir /tmp 1777 0 0"
    echo "nod /dev/console 600 0 0 c 5 1"
    echo "nod /dev/null 666 0 0 c 1 3"
    echo "nod /dev/ttyS0 600 0 0 c 4 64"
    echo "file /init $STAGE/init 755 0 0"
    echo "file /init.text $STAGE/init.text 755 0 0"
    echo "file /bin/busybox $STAGE/bin/busybox 755 0 0"
    echo "file /bin/installer-gui $STAGE/bin/installer-gui 755 0 0"
    for dir in "${DIR_SPEC[@]}"; do
        echo "$dir"
    done
    for file in "${FILE_SPEC[@]}"; do
        echo "$file"
    done
    for app in sh mount umount mkdir rm cat ls sed grep awk sort head tail \
               wc dd mdev poweroff reboot sleep clear tr cut basename printf \
               dmesg sync stty sha256sum; do
        echo "slink /bin/$app /bin/busybox 777 0 0"
    done
} > "$SPEC"

INITRD_TMP="${TMPDIR:-/tmp}/deshab-initrd-$$.gz"
"$GEN_INIT_CPIO" "$SPEC" | gzip -9 > "$INITRD_TMP"
# 某些 Windows/WSL 9p 环境对直接截断正在使用的 gz 文件返回 EINVAL；
# 在 Linux 临时目录生成后再复制，避免把半截 initrd 当成成功产物。
cp -f "$INITRD_TMP" "$OUT_DIR/initrd.gz"
rm -f "$INITRD_TMP"
log "initrd.gz: $(du -h "$OUT_DIR/initrd.gz" | cut -f1)"

# ---------- 3. ISO ----------
log "组装 ISO 目录树 ..."
rm -rf "$ISOTREE"
mkdir -p "$ISOTREE/boot/grub"
cp "$OUT_DIR/bzImage"   "$ISOTREE/boot/bzImage"
cp "$OUT_DIR/initrd.gz" "$ISOTREE/boot/initrd.gz"

cat > "$ISOTREE/boot/grub/grub.cfg" <<'EOF'
# 串口终端：无显示器装机 / 自动化测试都能操作 grub
serial --unit=0 --speed=115200
terminal_input  console serial
terminal_output console serial

set timeout=10
set default=0

# BIOS 下必须有 bootloader 设置的 VBE 模式才会出现 /dev/fb0（vesafb）；
# UEFI 下同样保留 GOP framebuffer。没有 framebuffer 时 /init 自动回退文本安装器。
insmod all_video
set gfxmode=1024x768x32,auto
set gfxpayload=keep

# console= 的顺序决定"首选控制台"（最后一个 = 首选）：/dev/console 会
# 指向它。真机没有串口时，若 ttyS0 是首选，/init 的 echo/read 全部写到
# 不存在的串口 —— 屏幕上只剩内核日志，随后静默关机（表现为"卡在内核"）。
# 因此默认项把 tty0 放最后；串口项反过来并显式告诉 /init 用串口做交互。
menuentry "DeshabOS Installer (graphical, local image)" {
    linux /boot/bzImage console=ttyS0,115200 console=tty0 vga=792
    initrd /boot/initrd.gz
}

menuentry "DeshabOS Installer (text, VGA console)" {
    linux /boot/bzImage console=ttyS0,115200 console=tty0 vga=792 installer.console=text
    initrd /boot/initrd.gz
}

menuentry "DeshabOS Installer (text, serial console 115200)" {
    linux /boot/bzImage console=tty0 console=ttyS0,115200 vga=792 installer.console=serial
    initrd /boot/initrd.gz
}
EOF

log "grub-mkrescue ..."
mkdir -p "$REPO_ROOT/ISO"
rm -f "$ISO_OUT" "$SCRIPT_DIR/deshab-installer.iso"
grub-mkrescue -o "$ISO_OUT" "$ISOTREE" -- -volid DESHAB_INSTALL >/dev/null 2>&1 \
    || die "grub-mkrescue 失败"

log "完成：$ISO_OUT ($(du -h "$ISO_OUT" | cut -f1))"
log "本地安装：双击 ISO/run_installer.bat（本文件夹的 deshab-*.img 只读直通，装进 deshab-target.img）"
log "写 U 盘：Rufus（DD 模式）或  dd if=$ISO_OUT of=/dev/sdX bs=4M conv=fsync"
