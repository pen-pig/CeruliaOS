"""Build a static Cerulia/i686 C++ executable without a host CRT or libc."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import tool


def run(cmd):
    print("command:", subprocess.list2cmdline(list(map(str, cmd))), flush=True)
    subprocess.run(cmd, check=True)


def build(sources, output, work, *, clang=None, cxx_flags=(), archives=()):
    work = Path(work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    sources = [Path(p).resolve() for p in sources]
    output = Path(output).resolve()
    cc = str(clang) if clang else tool("cc")
    target = ["--target=i686-unknown-none-elf", "-fno-emulated-tls"] if clang else []
    flags = [*target, "-m32", "-march=i686", "-ffreestanding", "-fno-pic", "-fno-pie",
             "-fno-stack-protector", "-fno-builtin", "-fno-unwind-tables",
             "-fno-asynchronous-unwind-tables", "-ftls-model=local-exec", "-ffunction-sections",
             "-fdata-sections", "-Os", "-I", str(ROOT / "user")]
    entry = work / "runtime_start.o"
    run([tool("nasm"), "-f", "elf32", "-o", entry, ROOT / "user/runtime_start.asm"])
    objects = [entry]
    internal = ("runtime_crt.c", "runtime_heap.c", "runtime_memory.c", "runtime_new.cpp")
    for index, src in enumerate([*(ROOT / "user" / f for f in internal), *sources]):
        obj = work / f"{index}-{src.stem}.o"
        language = ["-std=c11"] if src.suffix == ".c" else [
            "-std=c++20", "-fno-exceptions", "-fno-rtti", "-fuse-cxa-atexit", *cxx_flags,
        ]
        run([cc, *flags, *language, "-c", src, "-o", obj])
        objects.append(obj)
    run([tool("ld"), "-m", "elf_i386", "--no-undefined", "--gc-sections",
         "--defsym=__cerulia_image_base=0x10000000", "-T", ROOT / "user/user.ld",
         "-o", output, *objects, *(["--start-group", *map(lambda p: Path(p).resolve(), archives),
                                    "--end-group"] if archives else [])])
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clang", help="Clang driver path; select the explicit none-elf target")
    parser.add_argument("-o", "--output", required=True, type=Path)
    parser.add_argument("sources", nargs="+", type=Path)
    args = parser.parse_args()
    # Let build tool environment use the same EZOS_NASM/EZOS_LD defaults as CI.
    with tempfile.TemporaryDirectory(prefix="cerulia-cxx-") as work:
        build(args.sources, args.output, work, clang=args.clang)


if __name__ == "__main__":
    main()
