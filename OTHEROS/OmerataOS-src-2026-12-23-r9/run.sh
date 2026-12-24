#!/bin/sh
# OmerataOS - default boot: 4 CPUs, qemu64 baseline CPU, single-threaded TCG (most compatible under
# nested virtualisation), IDE disk so the image also works on plain QEMU.
IMG="$(dirname "$0")/out/conlyes.img"
exec qemu-system-i386 \
    -drive file="$IMG",format=raw,if=ide,file.locking=off \
    -m 256 -smp 4 -accel tcg,thread=single -cpu qemu64 \
    -vga std -boot c \
    -netdev user,id=n0,guestfwd=tcp:10.0.2.100:8888-cmd:/home/user/OmerataOS/tools/proxy.sh \
    -device e1000,netdev=n0
