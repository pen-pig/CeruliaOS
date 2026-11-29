"""Compile the native PageAllocator against the Chromium-pinned public V8 API."""
import argparse
from pathlib import Path
import hashlib
import tempfile

from build_native_cxx import ROOT, build, run
from build_chromium_skcms import verify_native

VENDOR = ROOT / "third_party/v8_page_api"
SHARED = ROOT / "third_party/libcxx_shared"
INPUTS = {"LICENSE", "include/v8-platform.h", "include/v8-source-location.h", "include/v8config.h"}


def verify_sources(root=VENDOR, files=INPUTS):
    entries = dict(reversed(row.split("  ", 1)) for row in
                   (root / "SHA256SUMS").read_text(encoding="ascii").splitlines())
    if entries.keys() != files:
        raise ValueError(f"incorrect source manifest: {root}")
    for path, digest in entries.items():
        if hashlib.sha256((root / path).read_bytes()).hexdigest() != digest:
            raise ValueError(f"input does not match the pinned source: {root / path}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--clang", default="clang")
    p.add_argument("--libcxx-include", type=Path, default=Path("/usr/lib/llvm-18/include/c++/v1"))
    p.add_argument("--c-include", type=Path, action="append",
                   help="target-compatible C declaration headers; repeat to override Ubuntu paths")
    target = p.add_mutually_exclusive_group()
    target.add_argument("--platform", action="store_true", help="link the cooperative platform probe")
    target.add_argument("--shell-object", type=Path,
                        help="compile-check the engine entry with this pinned V8 include directory")
    target.add_argument("--shell", type=Path, help="pinned V8 include directory for a static shell link")
    p.add_argument("--engine-archive", type=Path, action="append", default=[],
                   help="Cerulia-target i386 V8 archive; repeat for native dependencies")
    p.add_argument("-o", "--output", required=True, type=Path)
    a = p.parse_args()
    if not (a.libcxx_include / "__config").is_file():
        p.error(f"not a libc++ include directory: {a.libcxx_include}")
    c_headers = a.c_include or [Path("/usr/include/x86_64-linux-gnu"), Path("/usr/include")]
    paths = [a.libcxx_include, *c_headers]
    for path in paths:
        if not path.is_dir():
            p.error(f"header directory missing: {path}")
    verify_sources()
    cxx_flags = (
        "-nostdinc++", "-nostdlibinc", "-D_LIBCPP_HAS_NO_THREADS", "-D_LIBCPP_DISABLE_AVAILABILITY",
        # Declare FILE before either wrapper imports it into std.
        "-include", "stdio.h",
        "-isystem", str(VENDOR / "include"),
        *(value for path in paths for value in ("-isystem", str(path.resolve()))),
    )
    if bool(a.shell) != bool(a.engine_archive):
        p.error("--shell requires one or more --engine-archive inputs")
    for path in a.engine_archive:
        if not path.is_file() or path.suffix != ".a":
            p.error(f"native static archive missing: {path}")
    engine_headers = a.shell or a.shell_object
    if engine_headers:
        for name in INPUTS - {"LICENSE"}:
            short = Path(name).name
            if (engine_headers / short).read_bytes() != (VENDOR / name).read_bytes():
                p.error(f"V8 header does not match Chromium's pinned API: {short}")
        cxx_flags += ("-D_LIBCPP_HAS_NO_LOCALIZATION", "-isystem", str(engine_headers.resolve()))
    if a.shell_object:
        run([a.clang, "--target=i686-unknown-none-elf", "-ffreestanding", "-fno-pic", "-fno-pie",
             "-fno-exceptions", "-fno-rtti", "-std=c++20", *cxx_flags, "-I", ROOT / "user", "-c",
             ROOT / "user/v8_platform/v8_shell.cpp", "-o", a.output.resolve()])
        print("V8 shell entry compiled to an object; V8 engine not linked.")
        return
    sources = [ROOT / "user/v8_platform/page_allocator.cpp"]
    if a.platform or a.shell:
        verify_sources(SHARED, {"LICENSE.TXT", "src/memory.cpp", "src/include/atomic_support.h"})
        sources += [ROOT / "user/v8_platform/cooperative_platform.cpp", SHARED / "src/memory.cpp",
                    ROOT / ("user/v8_platform/v8_shell.cpp" if a.shell else "tests/v8_platform_probe.cpp")]
    else:
        sources.append(ROOT / "tests/v8_page_allocator_probe.cpp")
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-pages-") as scratch:
        out = build(sources, a.output, scratch, clang=a.clang, cxx_flags=cxx_flags,
                    archives=a.engine_archive)
    verify_native(out)
    what = "V8 shell link (execution not tested)" if a.shell else (
        "cooperative platform probe" if a.platform else "PageAllocator probe")
    print(f"Verified native {what}: {out}")


if __name__ == "__main__":
    main()
