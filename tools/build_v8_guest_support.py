"""Build the native Unicode and C++ string/hash objects required by pinned V8."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

from build_chromium_port import zig_tool
from build_native_cxx import ROOT, run


def checked(path, expected):
    if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
        raise ValueError(f"wrong source revision: {path}")
    return path


def build(zig, simd, absl, output):
    cpp = Path(os.environ.get("ZIG_LIB_DIR", zig.parent / "lib")) / "libcxx/src"
    simd = simd.resolve()
    absl = absl.resolve()
    checked(simd / "simdutf.h", "0ace8c5b81085678b586e12ca6a99a6ea65a707f007a1121ee54356ff1991359")
    files = [
        checked(simd / "simdutf.cpp", "0fba908670006a7e22d7a602e8cd348763502f3b95e5880f2a131e43ed5af0e2"),
        checked(cpp / "hash.cpp", "63890063c9f5b28bdfe5168bc2777ccc19586d27a05465f25dfa04ef51e1a6e4"),
        checked(cpp / "string.cpp", "e00d2ba81df72a1070a5aa7571efc9b2f3779859685280358a806f3c1a7a9ce5"),
        ROOT / "user/libcxx_port/native_nothrow.cpp",
    ]
    for name, digest in {
        "algorithm.cpp": "25f1a668e2dd910b546b868988f92b272fa41ab30fb884ab07b445a76dcefa20",
        "ios.cpp": "f225a3936371f9714e7e28ae1da393925dcdd6ab70949e616b8960c3a25bfc7b",
        "ios.instantiations.cpp": "056091dc3a95f5e6a978fb7c0f4f41dce9affe9d84de16597cc90a008a73f597",
        "iostream.cpp": "b58f5de253a5e4ee6de110f34faec580d1c0ff6d46515f5b39a791b06e604fdc",
        "locale.cpp": "cc1d8953179006b66c2e1544a47532255e8f715044862fbc0a7fe66a79de1469",
        "memory.cpp": "0651cc87e5122dedf070b116e7cd921d68d3cf9e1642c89a3bfc0477cece8283",
        "ostream.cpp": "d6d55652b11b601b2b499679a517aa648a4927d37ac80ac219345fbda5bd7420",
    }.items():
        files.append(checked(cpp / name, digest))
    for name, digest in {
        "container/internal/raw_hash_set.cc": "2b2712db8e45319a2f9e1f942f29908e6fa182c9f55d052ad00b921a5b58e5b2",
        "container/internal/hashtablez_sampler.cc": "b2b10e6065a80e77a921389fee72af7e758cc2acdf91e169be084e677ec7c2a7",
        "hash/internal/hash.cc": "c1e12d50f5ca2e93820ce34929c3bfe1e3db3c397c3eb609ca7ba1df2bc76357",
        "hash/internal/city.cc": "b1293c086b1d8b5f7a24e850c4939fbb0b19eb304e92c53e86dfc9d671f68200",
        "base/log_severity.cc": "efaaf59cd5f5eca44f828b7c9c8743e65f4f2d57d22623679c9863091c28dfa5",
        "base/internal/raw_logging.cc": "d9963fd759bf19228a95fad38dc7866ee7807ee6b9bbec64d8cefbbbf1344d2a",
    }.items():
        files.append(checked(absl / "absl" / name, digest))
    output = output.resolve()
    if output in files:
        raise ValueError("output overlaps source")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as scratch:
        w = Path(scratch)
        objects = []
        for source in files:
            # libc++ and Abseil both call a translation unit "hash".
            obj = w / (str(len(objects)) + "-" + source.stem + ".o")
            if source.name == "raw_logging.cc":
                # Preserve Abseil's formatting, hooks and abort semantics. Use
                # the Cerulia write ABI even if stdout/stdio are unavailable.
                body = source.read_text()
                body = body.replace("namespace absl {", '#include "runtime_threads.h"\n'
                                    '#define ABSL_LOW_LEVEL_WRITE_SUPPORTED 1\nnamespace absl {', 1)
                body = body.replace("#elif defined(ABSL_HAVE_SYSCALL_WRITE)",
                                    "#elif defined(__cerulia__)\n"
                                    "  cerulia_call3(1, 2, (uintptr_t)s, len);\n"
                                    "#elif defined(ABSL_HAVE_SYSCALL_WRITE)", 1)
                source = w / source.name
                source.write_text(body)
            run([zig, "c++", "-target", "x86-linux-musl", "-march=i686", "-msse2",
                 "-std=c++20", "-ffreestanding", "-fno-exceptions", "-fno-rtti",
                 "-fno-pic", "-fno-pie", "-fno-stack-protector", "-fno-sanitize=all",
                 "-ftls-model=local-exec", "-fno-emulated-tls", "-ffunction-sections",
                 "-fdata-sections", "-Os", "-g0", "-DNDEBUG", "-D__cerulia__",
                 "-U__linux__", "-U__linux", "-Ulinux", "-D_LIBCPP_HAS_THREAD_API_EXTERNAL=1",
                 "-I", ROOT / "user", "-I", ROOT / "user/libcxx_port", "-I", absl,
                 "-DSIMDUTF_IMPLEMENTATION_ICELAKE=0",
                 "-DSIMDUTF_IMPLEMENTATION_HASWELL=0", "-DSIMDUTF_IMPLEMENTATION_WESTMERE=0",
                 *(["-D_LIBCPP_BUILDING_LIBRARY"] if source.parent == cpp else []),
                 "-c", source, "-o", obj])
            objects.append(obj)
        archive = w / "support.a"
        run(["ar", "rcsD", archive, *objects])
        archive.replace(output)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--zig")
    p.add_argument("--simdutf-dir", type=Path, required=True)
    p.add_argument("--abseil-dir", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    a = p.parse_args()
    try:
        build(zig_tool(a.zig), a.simdutf_dir, a.abseil_dir, a.out)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"[V8 support] {exc}\n")
