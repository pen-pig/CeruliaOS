#!/usr/bin/env bash
# Resume or prepare the native Cerulia browser from a pinned, dedicated checkout.
set -euo pipefail
usage() {
  printf '%s\n' 'usage: bash tools/build_chromium_wsl.sh {check|build|prepare-build} [CHROMIUM_SRC]' \
    'check: read-only source and graph check; build: reuse an existing native graph' \
    'prepare-build: apply reviewed port patches if pristine, build SDK, generate graph and build'
}
die() { printf 'Cerulia Chromium: %s\n' "$*" >&2; exit 1; }
case "${1:-}" in
  -h|--help) usage; exit 0 ;;
  check|build|prepare-build) mode=$1 ;;
  *) usage >&2; exit 2 ;;
esac
[[ $# -le 2 ]] || die 'too many arguments'
[[ $(uname -s) == Linux ]] || die 'run this script inside Linux or WSL, not Windows PowerShell'
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
src=${2:-${CHROMIUM_SRC:-"$HOME/cerulia-modern/source-160"}}
[[ -f "$src/DEPS" && -f "$src/chrome/BUILD.gn" ]] || die "not a Chromium src checkout: $src"
src=$(cd -- "$src" && pwd -P)
out="$src/out/Cerulia"
[[ ! -L "$src/out" && ! -L "$out" ]] || die 'refusing a symlinked output directory'
for tool in git python3 df; do command -v "$tool" >/dev/null || die "missing $tool"; done
df -hP -- "$src" "$root"
config=(python3 "$root/tools/configure_chromium_native.py")
native=(python3 "$root/tools/build_chromium_native.py" --require --build-dir "$out")
resume_sdk() {
  # A regenerated graph must keep the SDK it was built with, even after
  # clearing the CeruliaOS packaging directory or starting a fresh shell.
  CERULIA_SDK=$("${config[@]}" graph-sdk "$src") || die 'could not resume the native SDK; use prepare-build'
  export CERULIA_SDK
  printf 'Native SDK: %s\n' "$CERULIA_SDK"
}
if [[ "$mode" == check ]]; then
  "${config[@]}" check "$src"
  if [[ -f "$out/build.ninja" ]]; then
    resume_sdk
    "${native[@]}" --dry-run
  else
    printf '%s\n' 'No Cerulia GN graph yet. Nothing was built.'
  fi
  exit 0
fi
# Never start two builds through this launcher in the same output directory.
command -v flock >/dev/null || die 'missing flock (util-linux)'
if [[ $(id -u) == 0 ]]; then
  [[ ${CERULIA_ALLOW_ROOT:-0} == 1 ]] || die 'use a normal user, or explicitly set CERULIA_ALLOW_ROOT=1 for a trusted local checkout'
  printf '%s\n' 'Warning: build tools run as root; only build a trusted checkout.' >&2
fi
mkdir -p -- "$out"
exec 9>"$out/.cerulia-build.lock"
flock -n 9 || die 'another Cerulia build already holds the lock'
logdir=${CERULIA_LOG_DIR:-"$out/cerulia-logs"}
mkdir -p -- "$logdir"
log=$(mktemp "$logdir/build-XXXXXX.log")
printf 'Build log: %s\n' "$log"
exec > >(tee -a "$log") 2>&1
trap 'rc=$?; if (( rc != 0 )); then printf "Build stopped (%s). See %s\n" "$rc" "$log" >&2; fi' EXIT
state=$("${config[@]}" check "$src")
if [[ "$mode" == prepare-build ]]; then
  export CERULIA_SDK=${CERULIA_SDK:-"$out/cerulia-sdk"}
  for tool in gn ninja pkg-config nasm nice ionice; do
    command -v "$tool" >/dev/null || die "missing $tool"
  done
  zig=${EZOS_ZIG:-zig}
  command -v "$zig" >/dev/null || die 'missing Zig 0.15.1'
  [[ $("$zig" version) == 0.15.1 ]] || die 'expected Zig 0.15.1'
  for tool in clang++ ld.lld; do
    [[ -x "$src/third_party/llvm-build/Release+Asserts/bin/$tool" ]] || die "missing Chromium host $tool"
  done
  if [[ "$state" == pristine ]]; then "${config[@]}" apply "$src"; fi
  python3 "$root/tools/build_guest_libc.py" --out "$CERULIA_SDK/guest-c.a"
  bash "$root/tools/build_chromium_sdk.sh" "$CERULIA_SDK" "$CERULIA_SDK/guest-c.a" "$src"
  "${config[@]}" gen "$src"
else
  [[ "$state" == prepared && -f "$out/build.ninja" ]] || die 'no prepared native graph; use prepare-build after reviewing the source'
  resume_sdk
fi
EZOS_CHROMIUM_JOBS=${EZOS_CHROMIUM_JOBS:-10} "${native[@]}"
printf '%s\n' 'Native ELF packaged. Chromium has not yet been boot-tested in CeruliaOS.'
