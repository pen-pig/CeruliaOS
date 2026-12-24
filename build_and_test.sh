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
    run|build-only|no-run|chromium|chromium-build) ;;
    *)
        echo "Usage: $0 [run|build-only|no-run|chromium|chromium-build|clean]" >&2
        exit 2
        ;;
esac

require_chromium=${EZOS_REQUIRE_CHROMIUM:-0}
chromium_run=
if [[ "$mode" == chromium || "$mode" == chromium-build ]]; then require_chromium=1; fi
if [[ "${EZOS_SKIP_CHROMIUM:-}" == 1 ]]; then
    if [[ "$require_chromium" == 1 ]]; then
        echo "[ERROR] full Chromium was requested but EZOS_SKIP_CHROMIUM=1." >&2
        exit 1
    fi
    echo "[Chromium port] skipped by EZOS_SKIP_CHROMIUM=1."
else
    if [[ -n "${CHROMIUM_SRC:-}" && -z "${EZOS_CHROMIUM_OUT:-}" ]]; then
        # Reuse the prepared graph when possible; the launcher validates the pinned
        # inputs and serializes builds sharing the same output directory.
        src=$(cd -- "$CHROMIUM_SRC" && pwd -P)
        native_mode=prepare-build
        if [[ -f "$src/out/Cerulia/build.ninja" && "${EZOS_PREPARE_CHROMIUM:-}" != 1 ]]; then
            native_mode=build
        fi
        bash tools/build_chromium_wsl.sh "$native_mode" "$src"
        export EZOS_CHROMIUM_OUT="$src/out/Cerulia"
        chromium_run=--run
    elif [[ -n "${EZOS_CHROMIUM_OUT:-}" ]]; then
        "$PYTHON" -u tools/build_chromium_native.py --require
        chromium_run=--run
    elif [[ -e dist/chromium/native-build.json || -e dist/chromium/chromium.vhd ]]; then
        chromium_run=--run-package
        if [[ "$mode" != chromium && "$mode" != run ]]; then
            "$PYTHON" -u tools/build_chromium_native.py --check-package
        fi
    elif [[ "$require_chromium" == 1 ]]; then
        "$PYTHON" -u tools/build_chromium_native.py --require
    else
        "$PYTHON" -u tools/build_chromium_native.py
    fi
    if [[ "$mode" == chromium-build ]]; then exit 0; fi
    "$PYTHON" -u tools/build_chromium_port.py
fi
bash ci/build.sh

if [[ -n "$chromium_run" && ( "$mode" == chromium || "$mode" == run ) ]]; then
    exec "$PYTHON" -u tools/build_chromium_native.py "$chromium_run"
fi
if [[ "$mode" != run ]]; then
    echo "[build-only] Built os-image.bin and usb-image.bin."
    exit 0
fi
"$PYTHON" tools/gen_diskimg.py disk.vhd --if-missing
exec "${EZOS_QEMU:-qemu-system-x86_64}" -cpu max -vga std \
    -drive format=raw,file=os-image.bin -drive format=raw,file=disk.vhd \
    -netdev user,id=n0 -device e1000,netdev=n0
