#!/bin/sh
# OmerataOS - virtio variant. Falls back to ATA automatically if the virtio
# block device cannot be driven on this host.
IMG="$(dirname "$0")/out/conlyes.img"
exec qemu-system-i386 \
    -drive file="$IMG",format=raw,if=virtio,file.locking=off \
    -m 256 -smp 4 -accel tcg,thread=single \
    -vga std -boot c \
    -netdev user,id=n0,guestfwd=tcp:10.0.2.100:8888-cmd:/home/user/OmerataOS/tools/proxy.sh \
    -device e1000,netdev=n0
