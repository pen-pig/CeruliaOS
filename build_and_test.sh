#!/usr/bin/env bash
# Linux/WSL entry point. Use the freestanding Linux CI build, not the Windows
# Ninja rules (cmd.exe, .exe paths). The linker input order is shared.
set -euo pipefail
cd "$(dirname "$0")"

mode="${1:-run}"
export PYTHON="${EZOS_PYTHON:-python3}"
export ZIG="${EZOS_ZIG:-${ZIG:-zig}}"

if [[ -n "${EZOS_TOOLS:-}" ]]; then
    export PATH="$EZOS_TOOLS:$EZOS_TOOLS/bin:$PATH"
fi

case "$mode" in
    clean)
        rm -f boot/boot.bin boot/stage2.bin boot/kernel_entry.o boot/task_switch.o \
              kernel/*.o kernel_raw.bin kernel.bin os-image.bin
        exit 0
        ;;
    run|build-only|no-run) ;;
    *)
        echo "Usage: $0 [run|build-only|no-run|clean]" >&2
        exit 2
        ;;
esac

if [[ "${EZOS_SKIP_CHROMIUM:-}" == 1 ]]; then
    echo "[Chromium port] skipped by EZOS_SKIP_CHROMIUM=1."
else
    "$PYTHON" -u tools/build_chromium_port.py
fi
bash ci/build.sh

if [[ "$mode" != run ]]; then
    echo "[build-only] Built os-image.bin and usb-image.bin."
    exit 0
fi
"$PYTHON" tools/gen_diskimg.py disk.vhd --if-missing
exec "${EZOS_QEMU:-qemu-system-x86_64}" -cpu max -vga std \
    -drive format=raw,file=os-image.bin -drive format=raw,file=disk.vhd \
    -netdev user,id=n0 -device e1000,netdev=n0
