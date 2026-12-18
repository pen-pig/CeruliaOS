"""Offline V8 3.28 bootstrap, NOT the Chromium-pinned engine. Requires GCC 13 multilib."""
import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from build_chromium_skcms import verify_native
from build_native_cxx import ROOT, run

NODE = "6b48461dff7a002cedba45a016af81f66a79b465cee1d7bfe5bd74910c1a7bfa"
MUSL = "a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"
PORT = ROOT / "user/v8_bootstrap"
COMMON = ("-m32 -march=i686 -Os -ffreestanding -fno-pic -fno-pie -fno-stack-protector "
          "-fno-unwind-tables -fno-asynchronous-unwind-tables -ffunction-sections "
          "-fdata-sections -ftls-model=local-exec -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0").split()
CPP = ["-fno-exceptions", "-fno-rtti"]
SSE = ["-msse2", "-mfpmath=sse"]


def check(path, digest):
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError(f"SHA256 mismatch: {path}")


def sources():
    gyp = ast.literal_eval(Path("tools/gyp/v8.gyp").read_text())
    targets = {t["target_name"]: t for t in gyp["targets"]}
    # Adapt only the build-time Python 2 generator. Compare both generated
    # translation units with the original Python 2 outputs byte-for-byte.
    tool = Path("tools/js2c.py").read_text()
    tool = tool.replace("lambda l,r: IsDebuggerFile(r) - IsDebuggerFile(l)",
                        "key=lambda f: not IsDebuggerFile(f)")
    tool = tool.replace("len(line) is 0", "len(line) == 0")
    prelude = ("from functools import reduce\nxrange = range\n"
               "from builtins import filter as lazy_filter\n"
               "def filter(*args): return list(lazy_filter(*args))\n")
    Path("tools/py3_js2c.py").write_text(prelude + tool)
    files = ["src/snapshot-common.cc", "src/snapshot-empty.cc"]
    for kind, key, digest in (
        ("CORE", "library_files", "80d178f8c72d207f187e4b07c48620165991152bee3e4159d92a34b2381d5331"),
        ("EXPERIMENTAL", "experimental_library_files",
         "976f895ab5dce442879a96d1d91d7b156a2599e2335c665b9225aad7cb9c5b76"),
    ):
        output = kind + ".cc"
        js = [p.removeprefix("../../") for p in targets["js2c"]["variables"][key]]
        run([sys.executable, "tools/py3_js2c.py", output, kind, "off", *js])
        check(Path(output), digest)
        files.append(output)
    for name in ("v8_base", "v8_libbase"):
        target = targets[name]
        entries = target["sources"][:]
        for cond, branch, *_ in target["conditions"]:
            if cond in ('v8_target_arch=="ia32"', 'OS=="linux"'):
                entries += branch.get("sources", [])
        excluded = {"i18n.cc", "platform-linux.cc", "platform-posix.cc", "mutex.cc", "semaphore.cc"}
        files.extend(p.removeprefix("../../") for p in entries
                     if p.endswith(".cc") and Path(p).name not in excluded)
    return files


def engine(jobs):
    # Expose vector/string declarations without changing __STDC_HOSTED__ or
    # linking a hosted runtime. Thread-local accesses use Cerulia ELF TLS.
    Path("templates.h").write_text("#include <bits/c++config.h>\n#undef _GLIBCXX_HOSTED\n"
                                   "#define _GLIBCXX_HOSTED 1\n")
    flags = [*COMMON, *CPP, "-std=gnu++11", "-fno-strict-aliasing", "-fwrapv",
             "-fno-delete-null-pointer-checks", "-DNDEBUG", "-DV8_TARGET_ARCH_IA32",
             "-DV8_NO_FAST_TLS", "-include", "templates.h", "-I.", "-Iinclude"]

    def compile_one(src):
        obj = src.replace("/", "_") + ".o"
        run(["g++", *flags, *SSE, "-w", "-c", src, "-o", obj])
        return obj

    with ThreadPoolExecutor(jobs) as pool:
        objs = list(pool.map(compile_one, sources()))
    run(["ar", "rcs", "engine.a", *objs])
    for name in ("entry", "platform"):
        run(["g++", *flags, "-I", ROOT / "user", "-c", PORT / (name + ".cpp"), "-o", name + ".o"])


def portable_library(musl):
    # Build a source whitelist, not musl's Linux libc, loader or syscall code.
    subprocess.run(["./configure", "--target=i386", "CC=gcc -m32"], cwd=musl, check=True)
    subprocess.run(["make", "obj/include/bits/alltypes.h"], cwd=musl, check=True)
    includes = ["-I" + str(musl / d) for d in ("obj/include", "arch/i386", "arch/generic",
                                               "src/internal", "src/include", "include")]
    math = ("acos asin atan atan2 ceil exp exp_data floor fmod ldexp log log_data "
            "pow pow_data scalbn sqrt sqrt_data rint fabs copysign").split()
    strings = "strlen strcmp strncmp memchr strchr strchrnul strncpy stpncpy".split()
    files = [musl / "src/math" / (s + ".c") for s in math]
    files += sorted((musl / "src/math").glob("__math_*.c"))
    files += [musl / "src/string" / (s + ".c") for s in strings]
    for f in files:
        run(["gcc", *COMMON, *SSE, "-nostdinc", *includes, "-c", f, "-o", f.name + ".o"])
    run(["ar", "rcs", "portable.a", *(f.name + ".o" for f in files)])


def link():
    run(["nasm", "-f", "elf32", ROOT / "user/runtime_start.asm", "-o", "start.o"])
    objects = ["start.o", "entry.o", "platform.o"]
    for src in ("runtime_heap.c", "runtime_crt.c", "runtime_memory.c", "runtime_new.cpp",
                "webcompat.c", "v8_bootstrap/compat.c"):
        obj = Path(src).stem + ".o"
        cc = ["g++", *CPP, "-std=c++20"] if src.endswith(".cpp") else ["gcc"]
        run([*cc, *COMMON, "-DCERULIA_FORMAT_ONLY", "-I", ROOT / "user",
             "-c", ROOT / "user" / src, "-o", obj])
        objects.append(obj)
    # Only the red-black tree algorithms and compiler arithmetic helpers.
    lib = subprocess.check_output(["g++", "-m32", "-print-file-name=libstdc++.a"], text=True).strip()
    gcc = subprocess.check_output(["gcc", "-m32", "-print-libgcc-file-name"], text=True).strip()
    run(["ar", "x", lib, "tree.o"])
    run(["ld", "-m", "elf_i386", "--no-undefined", "--gc-sections", "-Map=V8BOOT.map",
         "--defsym=__cerulia_image_base=0x10000000", "-T", ROOT / "user/user.ld",
         "-o", "V8BOOT.ELF", *objects, "tree.o", "--start-group", "engine.a", "portable.a",
         gcc, "--end-group"])
    verify_native("V8BOOT.ELF")
    if subprocess.check_output(["nm", "-u", "V8BOOT.ELF"]).strip():
        raise ValueError("unresolved symbols")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--node-source", type=Path, required=True)
    p.add_argument("--musl-source", type=Path, default=ROOT / "third_party/webjs/musl-1.2.5.tar.gz")
    p.add_argument("--out-dir", type=Path, required=True)
    p.add_argument("-j", type=int, default=4)
    a = p.parse_args()
    out = a.out_dir.resolve()
    if a.j < 1:
        p.error("-j must be positive")
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-") as work:
        work = Path(work)
        for src, digest, paths in ((a.node_source, NODE, ["node-v0.12.18/deps/v8"]),
                                   (a.musl_source, MUSL, [])):
            archive = work / "source.tar.gz"
            shutil.copyfile(src, archive)
            check(archive, digest)
            run(["tar", "xzf", archive, "-C", work, *paths])
        original = Path.cwd()
        try:
            os.chdir(work / "node-v0.12.18/deps/v8")
            musl = work / "musl-1.2.5"
            engine(a.j)
            portable_library(musl)
            link()
            out.mkdir(parents=True, exist_ok=True)
            for src in ["V8BOOT.ELF", "V8BOOT.map", "engine.a", *Path(".").glob("LICENSE*")]:
                shutil.copy(src, out)
            shutil.copy(musl / "COPYRIGHT", out / "musl-COPYRIGHT")
            gcc_notice = Path("/usr/share/doc/gcc-13-base/copyright")
            if gcc_notice.exists():
                shutil.copy(gcc_notice, out / "gcc-runtime-COPYRIGHT")
            print("Built offline V8 3.28:", out / "V8BOOT.ELF")
        finally:
            os.chdir(original)


if __name__ == "__main__":
    main()
