#!/usr/bin/env bash
# Build the ordinary, freestanding EFI applications with native COFF tools.
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$src/esp/EFI/BOOT}"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/ia32.obj" "$tmp/x64.obj" "$tmp/handoff.obj"; rmdir "$tmp"' EXIT
cc="${CLANG:-clang}"
ld="${LLD_LINK:-lld-link}"
asm="${NASM:-nasm}"
flags=(-ffreestanding -fno-builtin -fno-stack-protector -fno-ident
       -fno-asynchronous-unwind-tables -mno-sse -mno-mmx -O2 -Wall -Wextra)
"$cc" --target=i686-pc-windows-msvc "${flags[@]}" -c "$src/main.c" -o "$tmp/ia32.obj"
"$cc" --target=x86_64-pc-windows-msvc "${flags[@]}" -mno-red-zone -c "$src/main.c" -o "$tmp/x64.obj"
"$asm" -f win64 "$src/handoff_x64.asm" -o "$tmp/handoff.obj"
"$ld" /nologo /subsystem:efi_application /nodefaultlib /entry:EfiMain /timestamp:0 \
    /machine:x86 /safeseh:no "/out:$out/BOOTIA32.EFI" "$tmp/ia32.obj"
"$ld" /nologo /subsystem:efi_application /nodefaultlib /entry:EfiMain /timestamp:0 \
    /machine:x64 "/out:$out/BOOTX64.EFI" "$tmp/x64.obj" "$tmp/handoff.obj"
printf 'EFI applications built: %s\n' "$out"
