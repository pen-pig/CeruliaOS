#!/usr/bin/env bash
# ============================================================
#  Cerulia - Linux/macOS 一键启动脚本（QEMU）
#  要求: os-image.bin 与本脚本同目录
#  未装 QEMU 时 Debian/Ubuntu 系尝试 apt 自动安装
# ============================================================
set -euo pipefail
cd "$(dirname "$0")"

[ -f "os-image.bin" ] || {
    echo "[ERROR] os-image.bin not found next to this script."
    echo "        Please download the full Cerulia release zip."
    exit 1
}

QEMU="${QEMU:-qemu-system-x86_64}"
if ! command -v "$QEMU" >/dev/null 2>&1; then
    echo "[INFO] ${QEMU} not found."
    if command -v apt-get >/dev/null 2>&1; then
        echo "[INFO] installing qemu-system-x86 via apt..."
        sudo apt-get update
        sudo apt-get install -y qemu-system-x86
    else
        echo "[ERROR] Please install QEMU manually (https://www.qemu.org/download/) and retry."
        exit 1
    fi
fi

if [[ "${1:-}" == chromium ]]; then
    test -f chromium/chromium.vhd || {
        echo "[ERROR] This archive does not contain the Chromium data disk." >&2
        exit 1
    }
    exec "$QEMU" -m 1024 -cpu max -vga std \
        -drive format=raw,file=os-image.bin,snapshot=on \
        -drive format=raw,file=chromium/chromium.vhd,snapshot=on \
        -netdev user,id=n0 -device e1000,netdev=n0
fi

if [ ! -f "disk.vhd" ]; then
    echo "[INFO] disk.vhd missing, regenerating with gen_diskimg.py..."
    (command -v python3 >/dev/null 2>&1 && python3 gen_diskimg.py disk.vhd) \
        || python gen_diskimg.py disk.vhd
fi

echo "[INFO] Booting Cerulia in QEMU..."
"$QEMU" -icount shift=auto -vga std -m 128 -drive format=raw,file=os-image.bin -drive format=raw,file=disk.vhd
