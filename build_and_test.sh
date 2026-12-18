#!/usr/bin/env bash
# Linux/WSL entry point. Use the freestanding Linux CI build, not the Windows
# Ninja rules (cmd.exe, .exe paths). The linker input order is shared.
set -euo pipefail
cd "$(dirname "$0")"

mode="${1:-run}"
export PYTHON="${EZOS_PYTHON:-python3}"
export ZIG="${EZOS_ZIG:-${ZIG:-zig}}"
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-2}"

if [[ -n "${EZOS_TOOLS:-}" ]]; then
    export PATH="$EZOS_TOOLS:$EZOS_TOOLS/bin:$PATH"
fi

case "$mode" in
    clean)
        rm -f boot/boot.bin boot/stage2.bin boot/kernel_entry.o boot/task_switch.o \
              boot/mbr_usb.bin kernel/*.o kernel_raw.bin kernel.bin os-image.bin usb-image.bin
        exit 0
        ;;
    run|build-only|no-run|chromium) ;;
    *)
        echo "Usage: $0 [run|build-only|no-run|chromium|clean]" >&2
        exit 2
        ;;
esac

if [[ "${EZOS_SKIP_CHROMIUM:-}" == 1 ]]; then
    if [[ "$mode" == chromium ]]; then
        echo "[ERROR] chromium mode conflicts with EZOS_SKIP_CHROMIUM=1." >&2
        exit 1
    fi
    echo "[Chromium port] skipped by EZOS_SKIP_CHROMIUM=1."
else
    if [[ "$mode" == chromium ]]; then
        "$PYTHON" -u tools/build_chromium_native.py --require
    else
        "$PYTHON" -u tools/build_chromium_native.py
    fi
    "$PYTHON" -u tools/build_chromium_port.py
fi
bash ci/build.sh

if [[ "$mode" == chromium ||
      ( "$mode" == run && ${EZOS_SKIP_CHROMIUM:-} != 1 && -n "${EZOS_CHROMIUM_OUT:-}" ) ]]; then
    exec "$PYTHON" -u tools/build_chromium_native.py --run
fi
if [[ "$mode" != run ]]; then
    echo "[build-only] Built os-image.bin and usb-image.bin."
    exit 0
fi
"$PYTHON" tools/gen_diskimg.py disk.vhd --if-missing
exec "${EZOS_QEMU:-qemu-system-x86_64}" -cpu max -vga std \
    -drive format=raw,file=os-image.bin -drive format=raw,file=disk.vhd \
    -netdev user,id=n0 -device e1000,netdev=n0
