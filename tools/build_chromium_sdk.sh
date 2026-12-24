#!/usr/bin/env bash
# Build an IA32 target SDK, not the browser. Linux/WSL + Zig 0.15.1.
set -euo pipefail
if [[ $# != 3 && $# != 4 ]]; then
  echo "usage: $0 SDK_DIR CERULIA_C.a CHROMIUM_SRC" >&2
  echo "standalone mode: $0 SDK_DIR CERULIA_C.a CERULIA_CXX_THREADS.a CERULIA_CXX_SUPPORT.a" >&2
  exit 2
fi
root=$(cd "$(dirname "$0")/.."; pwd)
sdk=$(realpath -m "$1")
zig=$(realpath "$(command -v "${EZOS_ZIG:-zig}")")
[[ "$("$zig" version)" == 0.15.1 ]]
mkdir -p "$sdk"/{bin,lib,include}
# Compile the arithmetic intrinsics for the guest; do not pull libgcc or
# a Linux compiler-rt from the build machine into browser executables.
rt_source="${ZIG_LIB_DIR:-$(dirname "$zig")/lib}/compiler_rt.zig"
[[ -f "$rt_source" ]] || { echo "Set ZIG_LIB_DIR to Zig 0.15.1's lib directory" >&2; exit 1; }
"$zig" build-lib "$rt_source" -target x86-freestanding-none -mcpu=pentium4 \
  -O ReleaseSmall -fno-compiler-rt -fno-PIC -femit-bin="$sdk/lib/compiler_rt.a"
# Keep unchanged ABI header timestamps: Chromium tracks these in depfiles.
for input in "$root"/user/runtime*.h "$root/user/libcxx_port/__external_threading"; do
  cmp -s "$input" "$sdk/include/${input##*/}" || cp "$input" "$sdk/include/"
done
cp "$root/user/user.ld" "$sdk/lib/user.ld"
cp "$2" "$sdk/lib/c.a"
if [[ $# == 3 ]]; then
  # Chromium's libc++ uses its own ABI namespace (__Cr). Never mix it with
  # objects from the standalone Zig SDK (std::__1) or Linux startup files.
  src=$(realpath "$3")
  llvm="$src/third_party/llvm-build/Release+Asserts/bin"
  headers="$(dirname "$rt_source")/libc/include"
  [[ -x "$llvm/clang++" && -x "$llvm/ld.lld" && -d "$headers/x86-linux-musl" ]]
  grep -q '__cerulia__' "$src/buildtools/third_party/libc++/__config_site"
  printf '%s\n' "$llvm" > "$sdk/bin/llvm-path"
  printf '%s\n' "$headers" > "$sdk/bin/header-path"
  # Zig musl compares size_t to ptrdiff_t inside the expanded CMSG_NXTHDR
  # macro. Keep diagnostics enabled for callers; compare bounded byte counts
  # of the same type in our private copy of the declaration header.
  mkdir -p "$sdk/include/sys"
  # Existing Dawn sources include this historical spelling. Use the same
  # declarations without musl's migration warning becoming a hard error.
  printf '#include <poll.h>\n' > "$sdk/include/sys/poll.h"
  python3 - "$headers/generic-musl/sys/socket.h" "$sdk/include/sys/socket.h" <<'PY'
from pathlib import Path
import sys
src, dst = map(Path, sys.argv[1:])
text = src.read_text()
old = '__CMSG_LEN(cmsg) + sizeof(struct cmsghdr) >= __MHDR_END(mhdr) - (unsigned char *)(cmsg)'
if text.count(old) != 1:
    raise SystemExit("unexpected musl CMSG_NXTHDR definition")
text = text.replace('~(long)(sizeof(long) - 1)', '~(size_t)(sizeof(long) - 1)')
text = text.replace(old, '((unsigned char *)(cmsg) >= __MHDR_END(mhdr) || '
                    '__CMSG_LEN(cmsg) + sizeof(struct cmsghdr) >= '
                    '(size_t)(__MHDR_END(mhdr) - (unsigned char *)(cmsg)))')
if not dst.exists() or dst.read_text() != text:
    dst.write_text(text)
PY
  cat > "$sdk/bin/compiler" <<'WRAPPER'
#!/usr/bin/env bash
set -eu
bin=$(cd "$(dirname "$0")"; pwd)
llvm=$(cat "$bin/llvm-path")
inc=$(cat "$bin/header-path")
driver=clang
if [[ ${0##*/} == c++ ]]; then
  driver=clang++
fi
# Strict C23 also needs the POSIX declarations (e.g. libjpeg's setenv).
set -- -D_GNU_SOURCE "$@"
# These are declaration-only headers; target objects use Cerulia's static CRT.
# Match GCC's i386 SysV calls and Rust S128. The bare-metal Clang default
# only guarantees four bytes; aligned SSE stores in guest libc then fault.
# Pass the real compiler and the complete target command to ccache.
compiler=("$llvm/$driver")
if command -v ccache >/dev/null && [[ ${CERULIA_USE_CCACHE:-1} != 0 ]]; then
  export CCACHE_COMPILERCHECK=${CCACHE_COMPILERCHECK:-content}
  # Share the existing AOSP cache; respect explicit overrides and its quota.
  if [[ -z ${CCACHE_DIR:-} && -d /aosp/.ccache && -w /aosp/.ccache ]]; then
    export CCACHE_DIR=/aosp/.ccache
  fi
  compiler=(ccache "${compiler[@]}")
fi
exec "${compiler[@]}" "$@" --target=i686-unknown-none-elf -ffreestanding \
  -mstack-alignment=16 \
  -fno-pic -fno-pie -fno-stack-protector -fno-emulated-tls -ftls-model=local-exec \
  -D__cerulia__ -I "$bin/../include" -nostdlibinc \
  -isystem "$inc/x86-linux-musl" -isystem "$inc/generic-musl" \
  -isystem "$inc/x86-linux-any" -isystem "$inc/any-linux-any"
WRAPPER
  cat > "$sdk/bin/link" <<'WRAPPER'
#!/usr/bin/env bash
set -eu
bin=$(cd "$(dirname "$0")"; pwd)
lib="$bin/../lib"
llvm=$(cat "$bin/llvm-path")
exec "$llvm/clang++" "$lib/start.o" "$@" --target=i686-unknown-none-elf \
  --ld-path="$llvm/ld.lld" -nostdlib -static \
  -Wl,--threads=1,--no-undefined,--gc-sections,--defsym=__cerulia_image_base=0x10000000 \
  -Wl,-T,"$lib/user.ld" -Wl,--start-group "$lib/crt.a" "$lib/c.a" \
  "$lib/compiler_rt.a" -Wl,--end-group
WRAPPER
else
if [[ -f "$sdk/include/sys/socket.h" ]]; then
  echo "Use a separate directory for the standalone SDK" >&2
  exit 1
fi
cp "$3" "$sdk/lib/threads.a"; cp "$4" "$sdk/lib/cxx.a"
# Use the native CRT. Zig provides target declarations and compiles objects;
# the final linker never searches for Linux libc, crti, crtn, or an interpreter.
printf '%s\n' "$zig" > "$sdk/bin/zig-path"
cat > "$sdk/bin/compiler" <<'WRAPPER'
#!/usr/bin/env bash
set -eu
bin=$(cd "$(dirname "$0")"; pwd)
zig=$(cat "$bin/zig-path")
driver=$(basename "$0")
exec "$zig" "$driver" "$@" -target x86-linux-musl -march=i686 -msse2 -mfpmath=sse \
  -ffreestanding -fno-pic -fno-pie -fno-stack-protector -fno-emulated-tls \
  -ftls-model=local-exec -fno-sanitize=all -D__cerulia__ -U__linux__ -U__linux -Ulinux \
  -D_LIBCPP_HAS_THREAD_API_EXTERNAL=1 -I "$bin/../include"
WRAPPER
cat > "$sdk/bin/link" <<'WRAPPER'
#!/usr/bin/env bash
set -eu
lib=$(cd "$(dirname "$0")/../lib"; pwd)
exec clang++ --target=i386-unknown-none-elf -m32 -fuse-ld=lld -nostdlib -static \
  -Wl,--no-undefined,--gc-sections,--defsym=__cerulia_image_base=0x10000000 -Wl,-T,"$lib/user.ld" \
  "$lib/start.o" "$@" -Wl,--start-group "$lib/crt.a" "$lib/c.a" "$lib/cxx.a" "$lib/threads.a" "$lib/compiler_rt.a" -Wl,--end-group
WRAPPER
fi
chmod +x "$sdk/bin/compiler" "$sdk/bin/link"
ln -sf compiler "$sdk/bin/cc"; ln -sf compiler "$sdk/bin/c++"
w=$(mktemp -d)
trap 'rm -f "$w"/*.o; rmdir "$w"' EXIT
nasm -f elf32 "$root/user/runtime_start.asm" -o "$sdk/lib/start.o"
for name in runtime_heap runtime_crt runtime_memory; do
  "$sdk/bin/cc" -std=c11 -Os -fno-builtin -ffunction-sections -fdata-sections -c "$root/user/$name.c" -o "$w/$name.o"
done
cxx_flags=(-std=c++20)
cxx_sources=(runtime_new libcxx_port/native_abort)
if [[ $# == 3 ]]; then
  for name in native_clock native_sync native_events native_vm native_process native_assets native_compat native_socket; do
    "$sdk/bin/cc" -std=c11 -Os -ffunction-sections -fdata-sections -c \
      "$root/user/chromium_port/$name.c" -o "$w/$name.o"
  done
  cxx_flags=(-std=c++23 -nostdinc++ -DCERULIA_FULL_LIBCXX -msse2 -mfpmath=sse
    -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE
    -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCPP_INSTRUMENTED_WITH_ASAN=0
    -I "$src/buildtools/third_party/libc++" -isystem "$src/third_party/libc++/src/include"
    -isystem "$src/third_party/libc++abi/src/include")
  cxx_sources=(runtime_new libcxx_port/native_threads)
fi
for name in "${cxx_sources[@]}"; do
  "$sdk/bin/c++" "${cxx_flags[@]}" -Os -fno-builtin -fno-exceptions -fno-rtti -DCERULIA_USE_STDLIB_DECLS \
    -ffunction-sections -fdata-sections -c "$root/user/$name.cpp" -o "$w/${name##*/}.o"
done
# Recreate rather than update; switching modes must not leave stale members.
ar rcsD "$w/crt.a" "$w"/*.o
mv "$w/crt.a" "$sdk/lib/crt.a"
