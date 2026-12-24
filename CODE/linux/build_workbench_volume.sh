#!/usr/bin/env bash
# Build a NEW /dev/vdc candidate. Never mount or modify an existing user's volume.
# Usage on Arch Linux: sudo bash build_workbench_volume.sh /staging/devsec.img
set -Eeuo pipefail
out=${1:?usage: build_workbench_volume.sh NEW-OUTPUT.img}
[[ $EUID == 0 && ! -e $out && ! -L $out ]] || { echo "Need root and a new output path" >&2; exit 1; }
for tool in pacstrap arch-chroot mkfs.ext4 truncate mktemp; do command -v "$tool" >/dev/null; done
size=${WORKBENCH_GIB:-6}
[[ $size =~ ^[1-9][0-9]*$ ]] || exit 2
tmp=$(mktemp -d)
image=$(mktemp -- "$(dirname -- "$out")/.workbench.XXXXXXXX")
trap 'rm -f -- "$image"; rm -rf --one-file-system -- "$tmp"' EXIT
root=$tmp/volume/workbench
mkdir -p "$root" "$tmp/volume/bin"
# pacstrap uses the build host's mirror list and configured keyring policy.
pacstrap -c -K "$root" base gcc make cmake ninja pkgconf git python qt6-base gtk4 \
    sqlite jq file diffutils
arch-chroot "$root" pkg-config --modversion Qt6Widgets gtk4
arch-chroot "$root" sh -ec '
  cd /tmp
  printf "#include <QWidget>\nint main(){return QWidget::staticMetaObject.className()==nullptr;}\n" > desk.cc
  c++ -fPIC desk.cc $(pkg-config --cflags --libs Qt6Widgets) -o qt-check
  printf "#include <gtk/gtk.h>\nint main(void){return gtk_get_major_version()!=4;}\n" > desk.c
  cc desk.c $(pkg-config --cflags --libs gtk4) -o gtk-check
  ./qt-check && ./gtk-check
  rm -f desk.cc desk.c qt-check gtk-check
'
arch-chroot "$root" pacman -Q > "$tmp/volume/packages.txt"
install -m 0755 "$(dirname -- "$0")/guest/workbench" "$tmp/volume/bin/workbench"
truncate -s "${size}G" "$image"
mkfs.ext4 -q -F -O ^has_journal -L deshab-persist -d "$tmp/volume" "$image"
# Same-filesystem, no-clobber publication after the filesystem was populated.
ln -- "$image" "$out"
echo "Built $out. Stage as DATA/persist/deshab-persist.img on a NEW install."
