"""Build all currently runnable Cerulia Chromium port components using Zig 0.15.1."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import build_chromium_skcms as skcms
import build_v8_page_probe as v8
from build_native_cxx import ROOT, build, tool


def zig_tool(name):
    command = name or os.environ.get("EZOS_ZIG") or os.environ.get("ZIG")
    if not command:
        command = tool("zig") if os.name == "nt" else "zig"
    found = shutil.which(command)
    if not found:
        raise ValueError(f"Zig not found: {command}; set EZOS_ZIG to Zig 0.15.1")
    zig = Path(found).resolve()
    version = subprocess.check_output([zig, "version"], text=True).strip()
    if version != "0.15.1":
        raise ValueError(f"Zig 0.15.1 is required for the bundled libc++ source; got {version}")
    return zig


def build_port(zig, output, guest_libc=None):
    libcxx = Path(os.environ.get("ZIG_LIB_DIR", zig.parent / "lib")) / "libcxx"
    memory = libcxx / "src/memory.cpp"
    if not memory.is_file() or not (libcxx / "include/__config").is_file():
        raise ValueError(f"missing bundled Zig libc++ headers or sources: {libcxx}")
    if os.name != "nt":
        os.environ.setdefault("EZOS_NASM", "nasm")
        os.environ.setdefault("EZOS_LD", "ld")

    skcms.verify_sources()
    v8.verify_sources()
    v8_flags = ("-DCERULIA_USE_STDLIB_DECLS", "-U_LIBCPP_HAS_THREADS", "-D_LIBCPP_HAS_THREADS=0",
                "-U_LIBCPP_HAS_LOCALIZATION", "-D_LIBCPP_HAS_LOCALIZATION=0",
                "-isystem", str(v8.VENDOR / "include"))
    port = ROOT / "user/v8_platform"
    tests = ROOT / "tests"
    targets = (
        ("SKCMS.ELF", [skcms.PORT / "main.cpp", *(skcms.VENDOR / n for n in skcms.SOURCES)],
         ("-nostdinc++", "-nostdlibinc", "-mno-sse", "-mno-sse2", "-DSKCMS_PORTABLE=1",
          "-I", str(skcms.PORT / "include"), "-I", str(skcms.VENDOR / "upstream"))),
        ("V8PAGES.ELF", [port / "page_allocator.cpp", tests / "v8_page_allocator_probe.cpp"], v8_flags),
        ("V8PLAT.ELF", [port / "page_allocator.cpp", port / "cooperative_platform.cpp",
                        memory, tests / "v8_platform_probe.cpp"], v8_flags),
    )
    if guest_libc:
        adapter = ROOT / "user/chromium_port"
        targets += (("POLL.ELF", [tests / "chromium_poll.c", adapter / "native_events.c",
                                  adapter / "native_assets.c"], ()),)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="port-", dir=output.parent) as scratch:
        work = Path(scratch)
        for name, sources, flags in targets:
            print(f"[Chromium port] Building {name}", flush=True)
            elf = build(sources, work / name, work / ("obj-" + name), zig=zig, cxx_flags=flags,
                        archives=[guest_libc] if name == "POLL.ELF" else [])
            skcms.verify_native(elf)
        for name, _, _ in targets:
            (work / name).replace(output / name)
    print(f"[Chromium port] Built native components: {output}", flush=True)
    print("[Chromium port] Full browser and V8 engine are not linked; no CHROMIUM.ELF was produced.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--zig", help="path to official Zig 0.15.1")
    parser.add_argument("--out-dir", type=Path, default=ROOT / "temp/chromium/bin")
    parser.add_argument("--guest-libc", type=Path, help="also build the event probe with the Cerulia C archive")
    args = parser.parse_args()
    try:
        build_port(zig_tool(args.zig), args.out_dir.resolve(), args.guest_libc)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"[Chromium port] {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
