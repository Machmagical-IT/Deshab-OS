#!/bin/sh
# OmerataOS Preview 0.9 - Virtio-GPU 2D scanout.
# Long mode is mandatory, so use the 64-bit QEMU binary, not qemu-system-i386.
ROOT="$(cd "$(dirname "$0")" && pwd)"
IMG="$ROOT/out/conlyes.img"
QEMU="${QEMU:-$ROOT/tools/qemu/usr/bin/qemu-system-x86_64}"
export LD_LIBRARY_PATH="$ROOT/tools/qemu/usr/lib/x86_64-linux-gnu:$ROOT/tools/qemu/lib/x86_64-linux-gnu"
export QEMU_MODULE_DIR="$ROOT/tools/qemu/usr/lib/x86_64-linux-gnu/qemu"

exec "$QEMU" \
    -L "$ROOT/tools/qemu/usr/share/qemu" \
    -machine pc \
    -cpu qemu64 \
    -m 256 \
    -smp 2 \
    -accel tcg,thread=multi \
    -drive file="$IMG",format=raw,if=ide,file.locking=off \
    -boot c \
    -vga none \
    -device virtio-vga \
    -display gtk \
    -netdev user,id=n0,guestfwd=tcp:10.0.2.100:8888-cmd:"$ROOT/tools/proxy.sh" \
    -device piix3-usb-uhci \
    -device usb-tablet \
    -device e1000,netdev=n0
