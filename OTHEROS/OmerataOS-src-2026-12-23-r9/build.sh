#!/usr/bin/env bash
# ---------------------------------------------------------------------------
#  OmerataOS build script
#    - assembles the two bootloader stages
#    - compiles the freestanding 32-bit C kernel
#    - builds a 64 MiB raw disk image with an ext4 partition in it
# ---------------------------------------------------------------------------
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
OUT="$ROOT/out"
IMG="$OUT/omerata.img"

KERNEL_LBA=64
EXT4_LBA=8256
PART_BYTES=46104576          # 90048 sectors: ext4 LBA 8256..98303, ESP starts at 98304
ESP_LBA=98304
KERNEL_MAX_BYTES=4194304     # 4 MiB flat image window: 0x100000..0x500000

CFLAGS="-m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin
        -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Ikernel
        -Ithird_party/bearssl-0.6/inc -Ikernel/bearssl_compat"

cd "$ROOT"
mkdir -p "$BUILD" "$OUT"
rm -rf "$BUILD"/*
mkdir -p "$BUILD/obj"

echo "==> assembling bootloaders"
nasm -f bin boot/stage1.asm -o "$BUILD/stage1.bin"
nasm -f bin boot/stage1_floppy.asm -o "$BUILD/stage1_floppy.bin"
nasm -f bin boot/stage2_floppy.asm -o "$BUILD/stage2_floppy.bin"
nasm -f bin boot/stage2.asm -o "$BUILD/stage2.bin"
nasm -f bin boot/ap.asm -o "$BUILD/ap.bin"

echo "==> assembling kernel stubs"
nasm -f elf32 kernel/entry.asm -o "$BUILD/obj/entry.o"
nasm -f elf32 kernel/isr.asm   -o "$BUILD/obj/isr.o"
nasm -f elf32 kernel/user.asm  -o "$BUILD/obj/user.o"
nasm -f elf32 kernel/apblob.asm -o "$BUILD/obj/apblob.o"
nasm -f elf32 -I "$ROOT"/kernel/ kernel/embed.asm -o "$BUILD/obj/embed.o"
nasm -f elf32 -I "$BUILD"/ kernel/apblob.asm -o "$BUILD/obj/apblob.o"

echo "==> compiling kernel"
for src in kernel/*.c; do
    obj="$BUILD/obj/$(basename "${src%.c}").o"
    gcc $CFLAGS -c "$src" -o "$obj"
done

echo "==> compiling Rust kernel module (kernel/rust/netcodec.rs)"
RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    if command -v rustc >/dev/null 2>&1; then RUSTC="$(command -v rustc)"
    elif [ -x "$HOME/.cargo/bin/rustc" ]; then RUSTC="$HOME/.cargo/bin/rustc"
    else
        echo "rustc not found. Install Rust and run: rustup target add i586-unknown-linux-gnu" >&2
        exit 1
    fi
fi
export OMERTA_RUSTC_VER="$("$RUSTC" --version | awk '{print $2}')"
# i586 (not i686) so LLVM never emits SSE2: the kernel does not initialise
# CR4.OSFXSR or save XMM state on context switches.
"$RUSTC" --edition 2021 --target i586-unknown-linux-gnu --crate-type=lib \
    --emit=obj -C opt-level=s -C panic=abort \
    -C relocation-model=static -C code-model=small \
    -o "$BUILD/obj/rust_netcodec.o" kernel/rust/netcodec.rs
# --emit=obj does not bring in libcore, so cold panic helpers stay undefined.
# Stub every unresolved Rust-mangled symbol to a logging halt (unreachable paths).
RUST_UNDEF="$(nm -u "$BUILD/obj/rust_netcodec.o" | awk '{print $NF}' | grep -E '^_R' || true)"
if [ -n "$RUST_UNDEF" ]; then
    {
        echo '    .section .text'
        for sym in $RUST_UNDEF; do
            echo "    .globl $sym"
            echo "    .type $sym, @function"
            echo "$sym:"
            echo "    jmp omerta_rust_cold_panic"
        done
    } > "$BUILD/rust_stubs.s"
    gcc -m32 -c "$BUILD/rust_stubs.s" -o "$BUILD/obj/rust_stubs.o"
    echo "    stubbed: $(echo $RUST_UNDEF)"
fi
echo "    rust_netcodec.o: $(stat -c%s "$BUILD/obj/rust_netcodec.o") bytes"

echo "==> compiling BearSSL (TLS 1.2 client)"
mkdir -p "$BUILD/obj/bearssl" "$BUILD/bearssl_inc"
cat > "$BUILD/bearssl_inc/string.h" <<'EOF'
#ifndef BR_STRING_STUB_H
#define BR_STRING_STUB_H
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
#endif
EOF
cat > "$BUILD/bearssl_inc/limits.h" <<'EOF'
#ifndef BR_LIMITS_STUB_H
#define BR_LIMITS_STUB_H
#define CHAR_BIT 8
#define INT_MAX 2147483647
#define INT_MIN (-INT_MAX-1)
#define UINT_MAX 4294967295U
#define LONG_MAX 2147483647L
#define ULONG_MAX 4294967295UL
#endif
EOF
for src in third_party/bearssl-0.6/src/aead/*.c third_party/bearssl-0.6/src/codec/*.c \
           third_party/bearssl-0.6/src/ec/*.c third_party/bearssl-0.6/src/hash/*.c \
           third_party/bearssl-0.6/src/int/*.c third_party/bearssl-0.6/src/kdf/*.c \
           third_party/bearssl-0.6/src/mac/*.c third_party/bearssl-0.6/src/rsa/*.c third_party/bearssl-0.6/src/rand/hmac_drbg.c \
           third_party/bearssl-0.6/src/ssl/*.c third_party/bearssl-0.6/src/symcipher/*.c \
           third_party/bearssl-0.6/src/x509/*.c; do
    case "$src" in *x86ni*|*sse2*|*pclmul*) continue ;; esac
    obj="$BUILD/obj/bearssl/$(basename "${src%.c}").o"
    gcc $CFLAGS -nostdinc -DBR_USE_UNIX_TIME=0 -DBR_SSE2=0 -DBR_AES_X86NI=0 \
        -I"$BUILD/bearssl_inc" -I"$(gcc -m32 -print-file-name=include)" \
        -Ithird_party/bearssl-0.6/inc -Ithird_party/bearssl-0.6/src \
        -c "$src" -o "$obj"
done

echo "==> linking"
ld -m elf_i386 -T kernel/link.ld -o "$BUILD/kernel.elf" "$BUILD"/obj/*.o "$BUILD"/obj/bearssl/*.o
objcopy -O binary "$BUILD/kernel.elf" "$BUILD/kernel.bin"

KERNEL_SIZE=$(stat -c%s "$BUILD/kernel.bin")
if [ "$KERNEL_SIZE" -gt "$KERNEL_MAX_BYTES" ]; then
    echo "kernel too big: $KERNEL_SIZE bytes (must fit 4 MiB / 8192 sectors ending at 0x500000)"; exit 1
fi
echo "    kernel.bin: $KERNEL_SIZE bytes ($(( (KERNEL_SIZE + 511) / 512 )) sectors, $(awk "BEGIN{printf \"%.1f\", $KERNEL_SIZE*100/$KERNEL_MAX_BYTES}")% of 4 MiB window)"
python3 - "$BUILD/stage2.bin" "$KERNEL_SIZE" <<'PY'
import struct, sys
path, size = sys.argv[1], int(sys.argv[2])
sectors = (size + 511) // 512
if sectors > 8192:
    raise SystemExit("kernel exceeds 8192 sectors")
data = bytearray(open(path, 'rb').read())
marker = struct.pack('<I', 0x4B534543)
if data.count(marker) != 1:
    raise SystemExit("stage2 k_sectors marker not found exactly once")
data[data.index(marker):data.index(marker) + 4] = struct.pack('<I', sectors)
open(path, 'wb').write(data)
print("    stage2 sector count patched:", sectors)
PY

echo "==> building the UEFI loader (BOOTX64.EFI)"
nasm -f bin boot/uefi_tramp.asm -o "$BUILD/uefi_tramp.bin"
nasm -f bin -I "$BUILD"/ boot/uefi.asm -o "$BUILD/uefi.bin"
python3 tools/mkpe.py "$BUILD/uefi.bin" "$BUILD/BOOTX64.EFI"
python3 tools/mkfat.py "$BUILD/BOOTX64.EFI" "$BUILD/esp.img"

echo "==> building loadable apps"
mkdir -p "$BUILD/apps" "$ROOT/tools/rootfs/bin"
gcc -m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin -O2 \
    -fno-zero-initialized-in-bss -Ikernel -c apps/browser_app.c -o "$BUILD/apps/browser.o"
cc  -m32 -nostdlib -fno-builtin -fno-pic -fno-pie -fno-stack-protector -O2 \
    -fno-zero-initialized-in-bss -Ikernel -c apps/todo_app.c -o "$BUILD/apps/todo.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/todo.elf" "$BUILD/apps/todo.o"
objcopy -O binary "$BUILD/apps/todo.elf" "$BUILD/apps/todo.app"
cp "$BUILD/apps/todo.app" "$ROOT/tools/rootfs/bin/todo.app"
echo "    todo.app: $(stat -c%s "$BUILD/apps/todo.app") bytes"
cc  -m32 -nostdlib -fno-builtin -fno-pic -fno-pie -fno-stack-protector -O2 \
    -fno-zero-initialized-in-bss -Ikernel -c apps/notes_app.c -o "$BUILD/apps/notes.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/notes.elf" "$BUILD/apps/notes.o"
objcopy -O binary "$BUILD/apps/notes.elf" "$BUILD/apps/notes.app"
cp "$BUILD/apps/notes.app" "$ROOT/tools/rootfs/bin/notes.app"
echo "    notes.app: $(stat -c%s "$BUILD/apps/notes.app") bytes"

cc $CFLAGS -Ikernel -c apps/sysmon_app.c -o "$BUILD/apps/sysmon.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/sysmon.elf" "$BUILD/apps/sysmon.o"
objcopy -O binary "$BUILD/apps/sysmon.elf" "$BUILD/apps/sysmon.app"
cp "$BUILD/apps/sysmon.app" "$ROOT/tools/rootfs/bin/sysmon.app"
echo "    sysmon.app: $(stat -c%s "$BUILD/apps/sysmon.app") bytes"
cc $CFLAGS -Ikernel -c apps/device_app.c -o "$BUILD/apps/device.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/device.elf" "$BUILD/apps/device.o"
objcopy -O binary "$BUILD/apps/device.elf" "$BUILD/apps/device.app"
cp "$BUILD/apps/device.app" "$ROOT/tools/rootfs/bin/device.app"
echo "    device.app: $(stat -c%s "$BUILD/apps/device.app") bytes"
MUJS_CFLAGS="-m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin
             -fno-asynchronous-unwind-tables -O2 -nostdinc
             -Iapps/mujs_port/include -Iapps/mujs
             -I$(gcc -m32 -print-file-name=include) -U__unix__ -U__linux__ -Ulinux"
gcc $MUJS_CFLAGS -c apps/mujs/one.c -o "$BUILD/apps/mujs.o"
gcc $MUJS_CFLAGS -c apps/mujs_port/mujs_port.c -o "$BUILD/apps/mujs_port.o"
gcc -m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
    -fno-asynchronous-unwind-tables -O2 -nostdinc \
    -Iapps -Iapps/mujs_port/include -Iapps/mujs \
    -I$(gcc -m32 -print-file-name=include) \
    -c apps/mujs_bridge.c -o "$BUILD/apps/mujs_bridge.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/browser.elf" \
    "$BUILD/apps/browser.o" "$BUILD/apps/mujs_bridge.o" \
    "$BUILD/apps/mujs.o" "$BUILD/apps/mujs_port.o"
objcopy -O binary "$BUILD/apps/browser.elf" "$BUILD/apps/browser.app"
cp "$BUILD/apps/browser.app" "$ROOT/tools/rootfs/bin/browser.app"
echo "    browser.app: $(stat -c%s "$BUILD/apps/browser.app") bytes"

echo "==> building QuickJS app (qjs.app, ring-3)"
mkdir -p "$BUILD/qjs"
QJS_CFLAGS="-m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin
            -fno-asynchronous-unwind-tables -O2 -nostdinc -D__OMERATA__
            -DCONFIG_VERSION=\"2026-06-04\"
            -Iapps/qjs_port/include -Iapps/quickjs
            -I$(gcc -m32 -print-file-name=include) -U__unix__ -U__linux__ -Ulinux"
for src in apps/quickjs/quickjs.c apps/quickjs/cutils.c apps/quickjs/dtoa.c \
           apps/quickjs/libregexp.c apps/quickjs/libunicode.c \
           apps/qjs_port/qjs_port.c apps/qjs_port/qjs_math.c apps/qjs_port/qjs_libgcc.c; do
    gcc $QJS_CFLAGS -c "$src" -o "$BUILD/qjs/$(basename "${src%.c}").o"
done
gcc $QJS_CFLAGS -Ikernel -c apps/qjs_app.c -o "$BUILD/qjs/qjs_app.o"
ld -m elf_i386 -T apps/app.ld -o "$BUILD/qjs/qjs.elf" "$BUILD"/qjs/*.o
objcopy -O binary "$BUILD/qjs/qjs.elf" "$BUILD/qjs/qjs.app"
cp "$BUILD/qjs/qjs.app" "$ROOT/tools/rootfs/bin/qjs.app"
echo "    qjs.app: $(stat -c%s "$BUILD/qjs/qjs.app") bytes"

echo "==> app trust manifest + signed demo packages"
python3 tools/mk_app_manifest.py "$ROOT/tools/rootfs/bin"
python3 tools/mk_signed_copk.py "$ROOT/tools/rootfs/home/user/Apps/hello.copk" \
    "$ROOT/tools/rootfs/home/user/Apps/unsigned-demo.copk"
for pkg in "$ROOT"/tools/rootfs/home/user/Apps/*.copk; do
    case "$pkg" in *unsigned-demo.copk) continue ;; esac
    python3 tools/sign_copk.py "$pkg"
done

echo "==> building the ext4 partition"
rm -f "$BUILD/part.ext4"
truncate -s "$PART_BYTES" "$BUILD/part.ext4"
# the project volume does not support xattrs, so populate from a /tmp copy
ROOTFS_TMP="$(mktemp -d)"
trap 'rm -rf "$ROOTFS_TMP"' EXIT
cp -a "$ROOT/tools/rootfs/." "$ROOTFS_TMP/"
mkfs.ext4 -q -F -b 4096 -L OMERATA -I 256 \
          -O ^64bit,^has_journal,^flex_bg,^metadata_csum \
          -d "$ROOTFS_TMP" "$BUILD/part.ext4"

echo "==> writing the disk image"
dd if=/dev/zero of="$IMG" bs=1M count=64 status=none
dd if="$BUILD/stage1.bin" of="$IMG" bs=512 seek=0    conv=notrunc status=none
dd if="$BUILD/stage2.bin" of="$IMG" bs=512 seek=1    conv=notrunc status=none
dd if="$BUILD/kernel.bin" of="$IMG" bs=512 seek="$KERNEL_LBA" conv=notrunc status=none
dd if="$BUILD/part.ext4"  of="$IMG" bs=512 seek="$EXT4_LBA"   conv=notrunc status=none
dd if="$BUILD/esp.img"    of="$IMG" bs=512 seek="$ESP_LBA"    conv=notrunc status=none

echo "==> done"
ls -lh "$IMG"
echo
echo "run it with:  qemu-system-i386 -drive file=$IMG,format=raw,if=ide -m 128 -vga std"
