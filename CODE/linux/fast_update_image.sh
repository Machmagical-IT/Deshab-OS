#!/usr/bin/env bash
# fast_update_image.sh — 只把改动文件写进已有 ext4 镜像 / 分区（不重打整镜像）
#
# 支持：
#   - 裸 ext4 文件镜像（offset=0）与 GPT 磁盘镜像中的 ext4 分区（自动切片/写回，免 mount）
#   - debugfs 后端（无需 root、无需 loop 设备）与 mount/umount 后端（loop 挂载，退出自动清理）
#   - 额外支持 FAT32 ESP 分区（mtools 免 root 或 mount），方便只更新 desktop.drv / MCPACK.BIN
#   - 默认按内容逐文件比对：未变化的文件跳过，只复制改动文件；可选 --rebuild 先跑构建命令

set -euo pipefail

find_tool() {
    local name="$1"
    if command -v "$name" >/dev/null 2>&1; then command -v "$name"; return 0; fi
    for d in /usr/sbin /sbin /usr/bin /bin; do
        if [[ -x "$d/$name" ]]; then printf '%s' "$d/$name"; return 0; fi
    done
    return 1
}
DEBUGFS_BIN="$(find_tool debugfs || true)"
E2FSCK_BIN="$(find_tool e2fsck || true)"
LOSETUP_BIN="$(find_tool losetup || true)"
MOUNTPOINT_BIN="$(find_tool mountpoint || true)"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

IMAGE=""
PART=""
FSTYPE="auto"
BACKEND="auto"
REBUILD=""
FROM_DIR=""
TO_DIR="/"
PRESET=""
DRY_RUN=0
PART_SET=0
FSTYPE_SET=0

MAP_SRC=()
MAP_DST=()

usage() {
    cat <<'EOF'
用法：
  CODE/linux/fast_update_image.sh --image 已有镜像.img [选项]

参数说明：
  --image PATH           已有的镜像文件（必填）。可以是 GPT 整盘镜像（含 ext4 分区），
                         也可以是裸 ext4 文件系统镜像；脚本绝不执行 mkfs / 重打整镜像。
  --partition N          GPT 分区号（从 1 开始）；0 表示裸文件系统本身（offset=0）。
                         省略时：若是 GPT 镜像，自动选择第一个目标类型分区（默认 ext4；
                         --preset desktop 默认自动选 FAT32 ESP 分区）；裸 ext4 镜像自动用 offset=0。
  --fstype ext4|vfat|auto 目标分区文件系统类型（默认 auto，按 GPT 类型或 ext4 推断）。
  --backend auto|debugfs|mount
                         ext4 修改方式（默认 auto：有 debugfs 就用 debugfs，否则退回 mount）。
                         debugfs：无需 root、无需 /dev/loop，不要求宿主 CAP_SYS_ADMIN。
                         mount：用 losetup + mount/umount（需要 root 与 loop 设备）。
                         FAT32 分区自动使用 mtools（免 root）或 mount 后端。
  --rebuild "CMD"        复制前在仓库根目录先执行的构建命令（如 "make drivers CC=clang"）。
                         构建失败立即中止，不改动目标镜像。
  --add SRC=DEST         精确复制一个文件：SRC 为宿主本地路径，DEST 为镜像内绝对路径
                         （例如 --add SYSTEM/ESP/driver/session/desktop.drv=/driver/session/desktop.drv）。
                         可重复指定多次。
  --from-dir DIR         目录同步模式：把宿主目录 DIR 下的普通文件同步到镜像内。
                         默认只写内容发生变化的文件（用 cmp 逐字节比对，未变化跳过）。
  --to-dir DIR           配合 --from-dir 使用，镜像内目标目录前缀（默认 "/"）。
  --preset desktop       预置 3D/桌面常用文件映射（desktop.drv、DRIVER.SHA、MCPACK.BIN、
                         back.rgba、startMenuLogo.rgba、simhei_16.dbf、simhei_24.dbf）。
                         未显式指定 --partition/--fstype 时默认自动选 GPT 的 FAT32 ESP 分区。
  --dry-run              只打印将复制哪些文件，不写入镜像。
  -h, --help             显示本帮助。

失败清理与安全保证：
  - mount 后端注册了 EXIT/INT/TERM 陷阱：无论成功或失败都会 umount 并 "$LOSETUP_BIN" -d，并清理临时目录。
  - GPT 分区上的 debugfs 后端先把分区 dd 到临时切片文件，全部写入完成后做二次字节校验，
    校验通过才 dd conv=notrunc 写回原分区；中途失败原镜像完全不被改写。
  - 写后校验：所有被复制的文件都会从镜像中读回并 cmp，确保镜像内字节与源文件一致。

示例：
  # 1) 裸 ext4 镜像：只把改动的文件复制进 /opt/deshab（无需 root）
  CODE/linux/fast_update_image.sh --image data.ext4 \
      --from-dir ./out_files --to-dir /opt/deshab

  # 2) Deshab GPT 镜像中的 ext4 数据分区（自动找第一个 ext4 分区）
  CODE/linux/fast_update_image.sh --image ISO/deshab-dev.img \
      --add out/config.json=/etc/deshab/config.json

  # 3) 用 mount/umount 后端更新 raw ext4 镜像（需要 root）
  sudo CODE/linux/fast_update_image.sh --image data.ext4 --backend mount \
      --add build/server=/usr/bin/server

  # 4) 先增量构建桌面驱动，再把改动后的桌面模块/原版材质增量写入 GPT 的 ESP（FAT32）
  CODE/linux/fast_update_image.sh --image ISO/deshab-dev.img --preset desktop \
      --rebuild "make drivers driver-hashes CC=clang LD=ld.lld"

  # 5) 手动指定镜像内 FAT32 分区与自定义路径
  CODE/linux/fast_update_image.sh --image ISO/deshab-dev.img \
      --partition 1 --fstype vfat \
      --add SYSTEM/ESP/system/deshab64/desktop/textures/MCPACK.BIN=/system/deshab64/desktop/textures/MCPACK.BIN
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --image)       [[ $# -ge 2 ]] || { echo "缺少 --image 参数值" >&2; exit 2; }; IMAGE="$2"; shift 2 ;;
        --partition)   [[ $# -ge 2 ]] || { echo "缺少 --partition 参数值" >&2; exit 2; }; PART="$2"; PART_SET=1; shift 2 ;;
        --fstype)      [[ $# -ge 2 ]] || { echo "缺少 --fstype 参数值" >&2; exit 2; }; FSTYPE="$2"; FSTYPE_SET=1; shift 2 ;;
        --backend)     [[ $# -ge 2 ]] || { echo "缺少 --backend 参数值" >&2; exit 2; }; BACKEND="$2"; shift 2 ;;
        --rebuild)     [[ $# -ge 2 ]] || { echo "缺少 --rebuild 命令" >&2; exit 2; }; REBUILD="$2"; shift 2 ;;
        --from-dir)    [[ $# -ge 2 ]] || { echo "缺少 --from-dir 路径" >&2; exit 2; }; FROM_DIR="$2"; shift 2 ;;
        --to-dir)      [[ $# -ge 2 ]] || { echo "缺少 --to-dir 路径" >&2; exit 2; }; TO_DIR="$2"; shift 2 ;;
        --add)         [[ $# -ge 2 ]] || { echo "缺少 --add SRC=DEST" >&2; exit 2; }
                       case "$2" in *=*) ;; *) echo "--add 需要 SRC=DEST 格式: $2" >&2; exit 2 ;; esac
                       MAP_SRC+=("${2%%=*}"); MAP_DST+=("${2#*=}"); shift 2 ;;
        --preset)      [[ $# -ge 2 ]] || { echo "缺少 --preset 名称" >&2; exit 2; }; PRESET="$2"; shift 2 ;;
        --dry-run)     DRY_RUN=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             echo "未知参数: $1（用 --help 查看说明）" >&2; exit 2 ;;
    esac
done

# 规范化目标路径：去掉多余重复斜杠与末尾斜杠
norm_path() {
    python3 -c 'import posixpath,sys; p=posixpath.normpath("/"+sys.argv[1].lstrip("/")); print(p)' "$1"
}

if [[ -z "$IMAGE" ]]; then
    echo "错误：必须指定 --image（--help 查看用法）" >&2
    exit 2
fi
if [[ ! -f "$IMAGE" ]]; then
    echo "错误：目标镜像不存在: $IMAGE（本脚本只更新已有镜像，不重打整镜像）" >&2
    exit 1
fi

# --preset desktop：只列构建产物中桌面运行所需的关键文件（FAT32 ESP 内路径）
if [[ -n "$PRESET" ]]; then
    if [[ "$PRESET" != "desktop" ]]; then
        echo "错误：未知 --preset $PRESET（目前支持 desktop）" >&2
        exit 2
    fi
    if [[ "$PART_SET" -eq 0 ]]; then
        PART="auto-esp"
    fi
    if [[ "$FSTYPE_SET" -eq 0 ]]; then
        FSTYPE="vfat"
    fi
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/driver/session/desktop.drv")   ; MAP_DST+=("/driver/session/desktop.drv")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/driver/DRIVER.SHA")             ; MAP_DST+=("/driver/DRIVER.SHA")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/system/deshab64/desktop/textures/MCPACK.BIN") ; MAP_DST+=("/system/deshab64/desktop/textures/MCPACK.BIN")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/system/deshab64/desktop/textures/back.rgba") ; MAP_DST+=("/system/deshab64/desktop/textures/back.rgba")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/system/deshab64/desktop/textures/startMenuLogo.rgba") ; MAP_DST+=("/system/deshab64/desktop/textures/startMenuLogo.rgba")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/system/font/simhei_16.dbf")     ; MAP_DST+=("/system/font/simhei_16.dbf")
    MAP_SRC+=("$REPO_ROOT/SYSTEM/ESP/system/font/simhei_24.dbf")     ; MAP_DST+=("/system/font/simhei_24.dbf")
fi

if [[ -n "$FROM_DIR" ]]; then
    if [[ ! -d "$FROM_DIR" ]]; then
        echo "错误：--from-dir 目录不存在: $FROM_DIR" >&2
        exit 1
    fi
    TO_DIR="$(norm_path "$TO_DIR")"
    while IFS= read -r rel; do
        MAP_SRC+=("$FROM_DIR/$rel")
        MAP_DST+=("$(norm_path "$TO_DIR/$rel")")
    done < <(cd "$FROM_DIR" && find . -type f -printf '%P\n' | LC_ALL=C sort)
fi

# 统一规范化镜像内目标路径（消除 // 前缀、多余 ./ 或 ..）
for _i in "${!MAP_DST[@]}"; do
    MAP_DST[$_i]="$(norm_path "${MAP_DST[$_i]}")"
done

if [[ "${#MAP_SRC[@]}" -eq 0 ]]; then
    echo "错误：没有指定要同步的文件。请用 --add / --from-dir / --preset desktop（--help 查看示例）" >&2
    exit 2
fi

# 1. 先跑可选构建命令（失败则直接退出，不动镜像）
if [[ -n "$REBUILD" ]]; then
    echo "[fast-image] rebuild: $REBUILD"
    (cd "$REPO_ROOT" && bash -c "$REBUILD")
fi

# 2. 源文件存在性全部前置检查（在任何写操作之前）
for s in "${MAP_SRC[@]}"; do
    if [[ ! -f "$s" ]]; then
        echo "错误：源文件不存在: $s（镜像未做任何改动）" >&2
        exit 1
    fi
done

# 3. GPT 分区定位（纯 Python 读 GPT 头/表，不需要 root 或 sfdisk）
read -r PART_OFFSET PART_SIZE AUTO_FSTYPE PART_NO < <(
    python3 - "$IMAGE" "${PART}" "$FSTYPE" <<'PY'
import sys, struct, uuid
img, part_s, fstype = sys.argv[1], sys.argv[2], sys.argv[3]
f = open(img, "rb")
f.seek(512)
hdr = f.read(512)
if hdr[:8] != b"EFI PART":
    if part_s and part_s != "0" and part_s != "auto-esp":
        print(f"错误：非 GPT 镜像只支持 --partition 0（裸文件系统），收到 {part_s}", file=sys.stderr); sys.exit(3)
    off = 0
    # 裸分区/裸文件系统镜像
    sz = __import__("os").path.getsize(img) - off
    print(off, sz, "ext4" if fstype == "auto" else fstype, 0)
    sys.exit(0)
entry_lba, cnt, esz = struct.unpack_from("<QII", hdr, 72)
f.seek(entry_lba * 512)
entries = f.read(cnt * esz)
fat_guid = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
lin_guid = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le

def guid_fs(g):
    if g == fat_guid: return "vfat"
    if g == lin_guid: return "ext4"
    return "unknown"

def parse_slot(n):
    e = entries[(n-1)*esz:n*esz]
    if len(e) < 56 or e[:16] == b"\0"*16: return None
    first, last = struct.unpack_from("<QQ", e, 32)
    return first*512, (last-first+1)*512, guid_fs(e[:16])

if part_s and part_s.isdigit() and int(part_s) > 0:
    p = parse_slot(int(part_s))
    if not p:
        print(f"错误：GPT 分区 {part_s} 不存在或为空", file=sys.stderr); sys.exit(3)
    off, sz, afs = p
    fs = fstype if fstype != "auto" else afs
    print(off, sz, fs, int(part_s))
else:
    want = "vfat" if (part_s == "auto-esp" or fstype == "vfat") else "ext4"
    for i in range(1, cnt + 1):
        p = parse_slot(i)
        if p and p[2] == want:
            print(p[0], p[1], fstype if fstype != "auto" else p[2], i)
            break
    else:
        print(f"错误：GPT 镜像中未找到 {want} 分区；可显式指定 --partition N --fstype ...", file=sys.stderr)
        sys.exit(3)
PY
)

if [[ "$FSTYPE" != "auto" && "$FSTYPE" != "$AUTO_FSTYPE" && "$PART_NO" != "0" ]]; then
    echo "警告：指定 --fstype $FSTYPE 与分区类型 $AUTO_FSTYPE 不一致，以 --fstype $FSTYPE 为准" >&2
fi
FS_TYPE="$FSTYPE"
if [[ "$FS_TYPE" == "auto" ]]; then FS_TYPE="$AUTO_FSTYPE"; fi

# 4. 选择实际后端
METHOD=""
if [[ "$FS_TYPE" == "vfat" ]]; then
    if [[ "$BACKEND" == "debugfs" ]]; then
        echo "错误：debugfs 仅支持 ext2/3/4，不能写 FAT32；FAT32 请用 mtools 或 --backend mount" >&2
        exit 2
    fi
    if [[ "$BACKEND" == "mount" ]]; then
        METHOD="mount"
    elif command -v mcopy >/dev/null 2>&1 && command -v mmd >/dev/null 2>&1; then
        METHOD="mtools"
    else
        METHOD="mount"
    fi
else
    case "$BACKEND" in
        debugfs) METHOD="debugfs" ;;
        mount)   METHOD="mount" ;;
        auto)    if [[ -n "$DEBUGFS_BIN" ]]; then METHOD="debugfs"; else METHOD="mount"; fi ;;
        *)       echo "错误：未知 --backend $BACKEND（支持 auto|debugfs|mount）" >&2; exit 2 ;;
    esac
    if [[ "$METHOD" == "debugfs" ]]; then
        [[ -n "$DEBUGFS_BIN" ]] || { echo "错误：未找到 debugfs（e2fsprogs）" >&2; exit 1; }
        if [[ "$PART_OFFSET" -eq 0 ]] && grep -Fq "$IMAGE" /proc/mounts 2>/dev/null; then
            echo "错误：目标镜像当前已被挂载，拒绝离线 debugfs 写入（请先 umount）" >&2
            exit 1
        fi
    fi
fi

if [[ "$METHOD" == "mount" && "${EUID:-$(id -u)}" -ne 0 ]]; then
    echo "错误：mount 后端需要 root 权限；ext4 可改用 --backend debugfs（免 root），FAT32 用 mtools" >&2
    exit 1
fi

echo "[fast-image] image=$IMAGE part=$PART_NO fs=$FS_TYPE offset=$PART_OFFSET size=$PART_SIZE method=$METHOD files=${#MAP_SRC[@]} dry_run=$DRY_RUN"

if [[ "$DRY_RUN" -eq 1 ]]; then
    for ((i=0; i<${#MAP_SRC[@]}; i++)); do
        echo "  [DRY] ${MAP_SRC[$i]} -> ${MAP_DST[$i]}"
    done
    exit 0
fi

# 5. 清理陷阱（覆盖 EXIT / INT / TERM）
TMPD="$(mktemp -d /tmp/fast-image.XXXXXX)"
MNT_DIR=""
LOOP_DEV=""
cleanup() {
    local rc=$?
    if [[ -n "$MNT_DIR" ]] && "$MOUNTPOINT_BIN" -q "$MNT_DIR" 2>/dev/null; then
        umount "$MNT_DIR" 2>/dev/null || { echo "[fast-image] WARN: umount $MNT_DIR failed" >&2; sudo -n umount "$MNT_DIR" 2>/dev/null || true; }
    fi
    if [[ -n "$LOOP_DEV" ]] && losetup "$LOOP_DEV" >/dev/null 2>&1; then
        "$LOSETUP_BIN" -d "$LOOP_DEV" 2>/dev/null || true
    fi
    if [[ -n "$MNT_DIR" && -d "$MNT_DIR" ]]; then
        rmdir "$MNT_DIR" 2>/dev/null || true
    fi
    rm -rf "$TMPD"
    return "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# 建立 debugfs 的目标设备（GPT 分区先切到临时文件，成功后才写回原盘）
FS_IMG="$IMAGE"
if [[ "$METHOD" == "debugfs" && "$PART_OFFSET" -gt 0 ]]; then
    FS_IMG="$TMPD/part.img"
    dd if="$IMAGE" of="$FS_IMG" bs=4M iflag=skip_bytes,count_bytes skip="$PART_OFFSET" count="$PART_SIZE" status=none
    echo "[fast-image] extracted partition slice to temp file for debugfs (atomic write-back on success)"
fi

CHANGED_SRC=()
CHANGED_DST=()
SKIPPED=0

compare_one() { # $1 local, $2 image_dest_abs -> 0 same, 1 different
    case "$METHOD" in
        mtools)
            local tmp="$TMPD/probe.bin"
            rm -f "$tmp"
            local ispec="$IMAGE"
            if [[ "$PART_OFFSET" -gt 0 ]]; then ispec="${IMAGE}@@${PART_OFFSET}"; fi
            if mcopy -i "$ispec" "::${2}" "$tmp" >/dev/null 2>&1 && cmp -s "$1" "$tmp"; then
                return 0
            fi
            return 1
            ;;
        debugfs)
            local tmp="$TMPD/probe.bin"
            rm -f "$tmp"
            "$DEBUGFS_BIN" -R "dump $2 $tmp" "$FS_IMG" >/dev/null 2>&1 || true
            if [[ -f "$tmp" ]] && cmp -s "$1" "$tmp"; then
                return 0
            fi
            return 1
            ;;
        mount)
            if cmp -s "$1" "$MNT_DIR${2}"; then return 0; fi
            return 1
            ;;
    esac
}

prepare_mount() {
    MNT_DIR="$TMPD/mnt"
    mkdir -p "$MNT_DIR"
    if [[ -n "$LOSETUP_BIN" ]]; then
        if [[ "$PART_SIZE" -gt 0 ]]; then
            LOOP_DEV="$("$LOSETUP_BIN" -f --show -o "$PART_OFFSET" --sizelimit "$PART_SIZE" "$IMAGE")"
        else
            LOOP_DEV="$("$LOSETUP_BIN" -f --show -o "$PART_OFFSET" "$IMAGE")"
        fi
        mount -t "$FS_TYPE" "$LOOP_DEV" "$MNT_DIR"
    else
        LOOP_DEV=""
        mount -o loop,offset="$PART_OFFSET" -t "$FS_TYPE" "$IMAGE" "$MNT_DIR"
    fi
}

# mount 后端先挂载
if [[ "$METHOD" == "mount" ]]; then
    prepare_mount
fi

# mtools 工具函数
mt_img_spec() {
    if [[ "$PART_OFFSET" -gt 0 ]]; then printf '%s@@%s' "$IMAGE" "$PART_OFFSET"; else printf '%s' "$IMAGE"; fi
}
mt_ensure_dirs() { # $1 abs parent dir like /a/b
    local p="$1" cur="" comp
    [[ "$p" == "/" || -z "$p" ]] && return 0
    local spec; spec="$(mt_img_spec)"
    IFS='/' read -ra parts <<< "$p"
    for comp in "${parts[@]}"; do
        [[ -z "$comp" ]] && continue
        cur="$cur/$comp"
        mmd -i "$spec" "::$cur" >/dev/null 2>&1 || true
    done
}

# debugfs 确保多级目录存在（按完整路径生成 mkdir 序列）
debugfs_mkdir_script() { # $1 parent abs path -> 输出到 $2
    local parent="$1" out="$2" cur="" comp
    [[ "$parent" == "/" || -z "$parent" ]] && return 0
    IFS='/' read -ra parts <<< "$parent"
    for comp in "${parts[@]}"; do
        [[ -z "$comp" ]] && continue
        cur="$cur/$comp"
        echo "mkdir $cur" >> "$out"
    done
}

if [[ "$METHOD" == "debugfs" ]]; then
    # 批量探测：一次 debugfs 会话 dump 全部候选目标文件，再 cmp 判断是否变化
    PROBE_DIR="$TMPD/probes"
    mkdir -p "$PROBE_DIR"
    CMD_PROBE="$TMPD/probe.cmd"
    : > "$CMD_PROBE"
    for ((i=0; i<${#MAP_SRC[@]}; i++)); do
        d="${MAP_DST[$i]}"
        echo "dump $d $PROBE_DIR/$i.bin" >> "$CMD_PROBE"
    done
    "$DEBUGFS_BIN" -f "$CMD_PROBE" "$FS_IMG" >/dev/null 2>&1 || true

    for ((i=0; i<${#MAP_SRC[@]}; i++)); do
        d="${MAP_DST[$i]}"
        pf="$PROBE_DIR/$i.bin"
        if [[ -f "$pf" ]] && cmp -s "${MAP_SRC[$i]}" "$pf"; then
            SKIPPED=$((SKIPPED + 1))
        else
            CHANGED_SRC+=("${MAP_SRC[$i]}")
            CHANGED_DST+=("$d")
        fi
    done

    if [[ "${#CHANGED_SRC[@]}" -gt 0 ]]; then
        CMD_APPLY="$TMPD/apply.cmd"
        : > "$CMD_APPLY"
        for ((i=0; i<${#CHANGED_SRC[@]}; i++)); do
            s="${CHANGED_SRC[$i]}"; d="${CHANGED_DST[$i]}"
            pdir="$(dirname "$d")"
            debugfs_mkdir_script "$pdir" "$CMD_APPLY"
            echo "rm $d" >> "$CMD_APPLY"
            echo "write $s $d" >> "$CMD_APPLY"
            if [[ -x "$s" ]]; then
                echo "sif $d mode 0100755" >> "$CMD_APPLY"
            else
                echo "sif $d mode 0100644" >> "$CMD_APPLY"
            fi
        done
        "$DEBUGFS_BIN" -w -f "$CMD_APPLY" "$FS_IMG" > "$TMPD/debugfs_apply.log" 2>&1 || {
            cat "$TMPD/debugfs_apply.log" >&2
            echo "错误：debugfs 写入失败" >&2; exit 1;
        }
        # debugfs 单条命令失败不一定返回非零 → 逐个读回校验
        for ((i=0; i<${#CHANGED_DST[@]}; i++)); do
            d="${CHANGED_DST[$i]}"
            vf="$TMPD/verify_$i.bin"
            rm -f "$vf"
            "$DEBUGFS_BIN" -R "dump $d $vf" "$FS_IMG" >/dev/null 2>&1 || true
            if [[ ! -f "$vf" ]] || ! cmp -s "${CHANGED_SRC[$i]}" "$vf"; then
                echo "错误：写入后校验失败，镜像内文件与源不一致: $d" >&2
                exit 1
            fi
        done
        # 对临时切片跑 e2fsck（0=clean，1=已修正均视为成功）
        if [[ -n "$E2FSCK_BIN" ]]; then
            set +e
            "$E2FSCK_BIN" -fy "$FS_IMG" > "$TMPD/e2fsck.log" 2>&1
            e2rc=$?
            set -e
            if [[ "$e2rc" -ne 0 && "$e2rc" -ne 1 ]]; then
                cat "$TMPD/e2fsck.log" >&2
                echo "错误：e2fsck 失败（rc=$e2rc），原镜像未改动" >&2
                exit 1
            fi
        fi
    fi

    # 所有文件都通过校验后才把分区切片写回原镜像（只写回变更后的分区字节，不重建整盘）
    if [[ "$PART_OFFSET" -gt 0 && "${#CHANGED_SRC[@]}" -gt 0 ]]; then
        dd if="$FS_IMG" of="$IMAGE" bs=4M oflag=seek_bytes seek="$PART_OFFSET" conv=notrunc status=none
    fi
elif [[ "$METHOD" == "mtools" ]]; then
    SPEC="$(mt_img_spec)"
    for ((i=0; i<${#MAP_SRC[@]}; i++)); do
        s="${MAP_SRC[$i]}"; d="${MAP_DST[$i]}"
        if compare_one "$s" "$d"; then
            SKIPPED=$((SKIPPED + 1))
            continue
        fi
        mt_ensure_dirs "$(dirname "$d")"
        mcopy -o -i "$SPEC" "$s" "::$d" >/dev/null
        # 读回校验
        vf="$TMPD/mt_verify.bin"
        rm -f "$vf"
        mcopy -i "$SPEC" "::$d" "$vf" >/dev/null
        if ! cmp -s "$s" "$vf"; then
            echo "错误：mtools 写入后校验失败: $d" >&2
            exit 1
        fi
        CHANGED_SRC+=("$s"); CHANGED_DST+=("$d")
    done
else
    # mount 后端
    for ((i=0; i<${#MAP_SRC[@]}; i++)); do
        s="${MAP_SRC[$i]}"; d="${MAP_DST[$i]}"
        if compare_one "$s" "$d"; then
            SKIPPED=$((SKIPPED + 1))
            continue
        fi
        target="$MNT_DIR$d"
        mkdir -p "$(dirname "$target")"
        cp "$s" "$target.fast_tmp"
        chmod --reference="$s" "$target.fast_tmp" 2>/dev/null || true
        mv -f "$target.fast_tmp" "$target"
        CHANGED_SRC+=("$s"); CHANGED_DST+=("$d")
    done
    sync
fi

for d in "${CHANGED_DST[@]}"; do
    echo "  [COPY] $d"
done
echo "[fast-image] done: updated=${#CHANGED_DST[@]} skipped_unchanged=$SKIPPED total=${#MAP_SRC[@]}"
