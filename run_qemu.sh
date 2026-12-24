#!/usr/bin/env bash
# Deshab QEMU launcher entry point.
#
# Usage:
#   ./run_qemu.sh [dev|release|realtest|ne]
#   ./run_qemu.sh [1|2|3|4]
#
# Examples:
#   ./run_qemu.sh release
#   QEMU_ACCEL=tcg QEMU_DISPLAY=none ./run_qemu.sh dev
#   QEMU_SERIAL_LOG=.build_tmp/qemu.log ./run_qemu.sh release
#
# See ISO/run_qemu_kvm.sh for all QEMU_* environment overrides.
set -Eeuo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
LAUNCHER="$ROOT/ISO/run_qemu_kvm.sh"

if [[ ! -f "$LAUNCHER" ]]; then
    printf '[qemu] launcher not found: %s\n' "$LAUNCHER" >&2
    exit 1
fi

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"
    exit 0
fi

exec bash "$LAUNCHER" "$@"
