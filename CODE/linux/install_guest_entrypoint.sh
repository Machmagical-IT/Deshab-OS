#!/usr/bin/env bash
# Install the real IPC server and its PID 1 wrapper in a mounted guest root.
set -Eeuo pipefail
root=$(realpath "${1:?mounted guest root}")
[[ $root != / && -d $root/usr/local/bin ]]
entry="$root/usr/local/bin/utsm_exec_daemon"
binary=${2:-$entry.real}
# Never promote an old shell wrapper to daemon.real (would recurse at boot).
[[ $(od -An -tx1 -N4 "$binary" | tr -d ' \n') == 7f454c46 ]]
tmp=$(mktemp -d "$(dirname "$entry")/.entry.XXXXXXXX")
trap 'rm -f -- "$tmp/wrapper" "$tmp/daemon"; rmdir "$tmp"' EXIT
install -m 0755 "$binary" "$tmp/daemon"
sed -e 's/\r$//' -e 's|%DAEMON%|/usr/local/bin/utsm_exec_daemon.real|g' \
    "$(dirname "$0")/initramfs/guest_boot.sh" > "$tmp/wrapper"
bash -n "$tmp/wrapper"
chmod 0755 "$tmp/wrapper"
mv -fT "$tmp/daemon" "$entry.real"
mv -fT "$tmp/wrapper" "$entry"
