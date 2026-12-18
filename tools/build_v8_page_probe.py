"""Compile the native PageAllocator against the Chromium-pinned public V8 API."""
import argparse
from pathlib import Path
import hashlib
import tempfile

from build_native_cxx import ROOT, build, run
from build_chromium_skcms import verify_native
from v8_startup_asset import describe, write_policy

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
    p.add_argument("--zig", help="use Zig 0.15.1 and its libc++ declarations instead of Clang")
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
    p.add_argument("--trusted-snapshot", type=Path,
                   help="optional startup blob from the same trusted native engine build")
    p.add_argument("-o", "--output", required=True, type=Path)
    a = p.parse_args()
    verify_sources()
    zig = None
    if a.zig:
        # Imported lazily because the default component builder imports this module.
        from build_chromium_port import zig_tool
        import os
        zig = zig_tool(a.zig)
        if os.name != "nt":
            os.environ.setdefault("EZOS_NASM", "nasm")
            os.environ.setdefault("EZOS_LD", "ld")
        cxx_flags = ("-DCERULIA_USE_STDLIB_DECLS", "-D_LIBCPP_HAS_THREAD_API_EXTERNAL=1",
                     "-I", str(ROOT / "user/libcxx_port"), "-isystem", str(VENDOR / "include"))
    else:
        if not (a.libcxx_include / "__config").is_file():
            p.error(f"not a libc++ include directory: {a.libcxx_include}")
        c_headers = a.c_include or [Path("/usr/include/x86_64-linux-gnu"), Path("/usr/include")]
        paths = [a.libcxx_include, *c_headers]
        for path in paths:
            if not path.is_dir():
                p.error(f"header directory missing: {path}")
        cxx_flags = (
            "-nostdinc++", "-nostdlibinc", "-D_LIBCPP_HAS_NO_THREADS", "-D_LIBCPP_DISABLE_AVAILABILITY",
            # Declare FILE before either wrapper imports it into std.
            "-include", "stdio.h",
            "-isystem", str(VENDOR / "include"),
            *(value for path in paths for value in ("-isystem", str(path.resolve()))),
        )
    if bool(a.shell) != bool(a.engine_archive):
        p.error("--shell requires one or more --engine-archive inputs")
    if a.trusted_snapshot and not (a.shell or a.shell_object):
        p.error("--trusted-snapshot requires --shell or --shell-object")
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
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-pages-") as scratch:
        if a.trusted_snapshot:
            try:
                info = describe(a.trusted_snapshot.read_bytes())
                policy = Path(scratch) / "snapshot-policy.h"
                write_policy(info, policy)
            except (OSError, ValueError) as exc:
                p.error(str(exc))
            print(f"Pinned external startup blob SHA-256 {info['sha256']}", flush=True)
            cxx_flags += ("-include", str(policy))
        if a.shell_object:
            driver = [zig, "c++", "-target", "x86-linux-musl"] if zig else [
                a.clang, "--target=i686-unknown-none-elf",
            ]
            run([*driver, "-ffreestanding", "-fno-pic", "-fno-pie",
                 "-fno-exceptions", "-fno-rtti", "-std=c++20", *cxx_flags, "-I", ROOT / "user", "-c",
                 ROOT / "user/v8_platform/v8_shell.cpp", "-o", a.output.resolve()])
            print("V8 shell entry compiled to an object; V8 engine not linked.")
            return
        sources = [ROOT / "user/v8_platform/page_allocator.cpp"]
        if a.platform or a.shell:
            if zig:
                memory = Path(os.environ.get("ZIG_LIB_DIR", zig.parent / "lib")) / "libcxx/src/memory.cpp"
            else:
                verify_sources(SHARED, {"LICENSE.TXT", "src/memory.cpp", "src/include/atomic_support.h"})
                memory = SHARED / "src/memory.cpp"
            sources += [ROOT / "user/v8_platform/cooperative_platform.cpp", memory,
                        ROOT / ("user/v8_platform/v8_shell.cpp" if a.shell else "tests/v8_platform_probe.cpp")]
        else:
            sources.append(ROOT / "tests/v8_page_allocator_probe.cpp")
        if a.trusted_snapshot:
            sources.append(ROOT / "user/v8_platform/startup_asset.c")
        out = build(sources, a.output, scratch, clang=None if zig else a.clang, zig=zig, cxx_flags=cxx_flags,
                    archives=a.engine_archive)
    verify_native(out)
    what = "V8 shell link (execution not tested)" if a.shell else (
        "cooperative platform probe" if a.platform else "PageAllocator probe")
    print(f"Verified native {what}: {out}")


if __name__ == "__main__":
    main()
