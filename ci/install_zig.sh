#!/usr/bin/env bash
# Install the same pinned Zig release for both workflow jobs.
set -euo pipefail
dir="${RUNNER_TEMP:?}/cerulia-zig"
mkdir -p "$dir"
cd "$dir"
curl -fsSL --retry 3 --retry-all-errors -o zig.tar.xz \
    https://ziglang.org/download/0.15.1/zig-x86_64-linux-0.15.1.tar.xz
echo 'c61c5da6edeea14ca51ecd5e4520c6f4189ef5250383db33d01848293bfafe05  zig.tar.xz' | sha256sum -c -
tar -xJf zig.tar.xz
exe="$dir/zig-x86_64-linux-0.15.1/zig"
echo "ZIG=$exe" >> "${GITHUB_ENV:?}"
"$exe" version
