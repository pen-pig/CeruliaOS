"""Build a genuine upstream libc++ synchronization/threads smoke for Cerulia/i686."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from build_chromium_port import zig_tool
from build_chromium_skcms import verify_native
from build_native_cxx import ROOT, build, run, tool


def build_threads(zig: Path, out: Path, work: Path, archive: Path | None = None) -> Path:
    libcxx = Path(os.environ.get("ZIG_LIB_DIR", zig.parent / "lib")) / "libcxx"
    port = ROOT / "user/libcxx_port"
    upstream = ("mutex.cpp", "mutex_destructor.cpp", "condition_variable.cpp",
                "condition_variable_destructor.cpp", "call_once.cpp", "thread.cpp",
                "memory.cpp", "future.cpp")
    flags = ("-DCERULIA_USE_STDLIB_DECLS", "-D_LIBCPP_BUILDING_LIBRARY",
             "-U_LIBCPP_HAS_LOCALIZATION", "-D_LIBCPP_HAS_LOCALIZATION=0",
             "-D_LIBCPP_HAS_THREAD_API_EXTERNAL=1", "-I", str(port))
    sources = [port / "native_threads.cpp", port / "signed_div.c", ROOT / "kernel/div64.c",
               ROOT / "tests/libcxx_threads_probe.cpp",
               *(libcxx / "src" / f for f in upstream)]
    if not all(f.is_file() for f in sources):
        raise ValueError("missing libc++ source files from Zig 0.15.1 or the native port")
    elf = build(sources, out, work, zig=zig, cxx_flags=flags)
    if archive:
        # Do not put an executable entry point, heap implementation or the
        # fixture in the library. Re-link the probe using the archive itself.
        def obj(stem):
            (path,) = work.glob(f"*-{stem}.o")
            return path
        members = [obj(f.stem) for f in sources if f.name != "libcxx_threads_probe.cpp"]
        run([zig, "ar", "rcs", archive, *members])
        run([tool("ld"), "-m", "elf_i386", "--no-undefined", "--gc-sections",
             "--defsym=__cerulia_image_base=0x10000000", "-T", ROOT / "user/user.ld",
             "-o", elf, work / "runtime_start.o",
             *(obj(name) for name in ("runtime_crt", "runtime_heap", "runtime_memory",
                                       "runtime_new", "libcxx_threads_probe")),
             "--start-group", archive, "--end-group"])
    verify_native(elf)
    return elf


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--zig", type=str)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--archive", type=Path, help="also save the link-tested native support archive")
    args = p.parse_args()
    try:
        out = args.out.resolve()
        archive = args.archive.resolve() if args.archive else None
        if archive and out == archive:
            raise ValueError("--out and --archive must name distinct files")
        out.parent.mkdir(parents=True, exist_ok=True)
        if os.name != "nt":
            os.environ.setdefault("EZOS_NASM", "nasm")
            os.environ.setdefault("EZOS_LD", "ld")
        with tempfile.TemporaryDirectory(prefix="libcxx-native-", dir=out.parent) as tmp:
            work = Path(tmp)
            library = work / "libcerulia_cxx_threads.a" if archive else None
            if library and library.name == out.name:
                raise ValueError("--out must name the executable, not the archive")
            elf = build_threads(zig_tool(args.zig), work / out.name, work, library)
            elf.replace(out)
            if archive:
                archive.parent.mkdir(parents=True, exist_ok=True)
                library.replace(archive)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
