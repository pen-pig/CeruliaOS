"""Build the Chromium-pinned V8 libbase PageAllocator using Cerulia OS primitives."""
import argparse
import hashlib
from pathlib import Path
import tarfile
import tempfile

from build_chromium_skcms import verify_native
from build_native_cxx import ROOT, build
from build_v8_page_probe import verify_sources

REV = "9172040972f8859c52faca4cad2c0eb54fb673c9"
# From https://codeload.github.com/v8/v8/tar.gz/9172040972f8859c52faca4cad2c0eb54fb673c9
SHA256 = "345a409773a9a275470dd03392c9c1ea9e390fe717aa1685b61ab5879445ca21"


def unpack(archive, work):
    with archive.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != SHA256:
            raise ValueError(f"not the expected V8 {REV} archive: {archive}")
    with tarfile.open(archive) as tar:
        prefix = f"v8-{REV}/"
        needed = (prefix + "include/", prefix + "src/base/", prefix + "testing/gtest/")
        tar.extractall(work, (m for m in tar if m.name.startswith(needed)), filter="data")
    return work / prefix


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--v8-source", type=Path, required=True)
    p.add_argument("--libcxx-include", type=Path, required=True)
    p.add_argument("--c-include", type=Path, action="append")
    p.add_argument("--clang", default="clang")
    p.add_argument("-o", "--output", type=Path, required=True)
    args = p.parse_args()
    verify_sources()
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-libbase-") as tmp:
        work = Path(tmp)
        v8 = unpack(args.v8_source, work)
        shim = work / "third_party/googletest/src/googletest/include/gtest"
        shim.mkdir(parents=True)
        # platform.h needs only the friend declaration; no tests or gtest
        # binaries are used. The V8 production translation unit is unchanged.
        (shim / "gtest_prod.h").write_text(
            "#pragma once\n#define FRIEND_TEST(suite, name) friend class suite##_##name##_Test\n")
        includes = [args.libcxx_include,
                    *(args.c_include or map(Path, ["/usr/include/x86_64-linux-gnu", "/usr/include"]))]
        # V8_OS_POSIX here only selects compatible declarations (e.g. sem_t).
        # Do not enable V8_OS_LINUX or compile any POSIX implementation.
        flags = ("-nostdinc++", "-nostdlibinc", "-DNDEBUG", "-DV8_OS_POSIX=1",
                 "-D_GNU_SOURCE", "-DCERULIA_USE_STDLIB_DECLS", "-D_LIBCPP_HAS_NO_THREADS",
                 "-D_LIBCPP_DISABLE_AVAILABILITY", "-include", "stdio.h",
                 "-I", str(v8), "-I", str(work), "-I", str(v8 / "include"),
                 *(item for d in includes for item in ("-isystem", str(d.resolve()))))
        port = ROOT / "user/v8_platform"
        elf = build([v8 / "src/base/page-allocator.cc", port / "page_allocator.cpp",
                     port / "base_os_memory.cpp", ROOT / "tests/v8_base_memory_probe.cpp"],
                    args.output, work / "objects", clang=args.clang, cxx_flags=flags)
    verify_native(elf)
    print(f"Verified V8 libbase allocator ELF: {elf} (not a V8 engine)")


if __name__ == "__main__":
    main()
