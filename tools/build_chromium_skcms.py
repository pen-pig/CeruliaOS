"""Build the Chromium-pinned Skia color component for Cerulia i686."""
import argparse
import hashlib
from pathlib import Path
import struct
import tempfile

from build_native_cxx import ROOT, build

VENDOR = ROOT / "third_party/skcms"
PORT = ROOT / "user/skcms_port"
SOURCES = ("upstream/skcms.cc", "upstream/src/skcms_TransformBaseline.cc")
INPUTS = (
    "LICENSE", "upstream/skcms.h", *SOURCES, "upstream/src/skcms_Transform.h",
    "upstream/src/skcms_internals.h", "upstream/src/skcms_public.h", "upstream/src/Transform_inl.h",
)


def verify_sources():
    entries = dict(reversed(line.split("  ", 1)) for line in
                   (VENDOR / "SHA256SUMS").read_text(encoding="ascii").splitlines())
    if set(entries) != set(INPUTS):
        raise ValueError("unexpected files in skcms source manifest")
    for name in INPUTS:
        if hashlib.sha256((VENDOR / name).read_bytes()).hexdigest() != entries[name]:
            raise ValueError(f"skcms source checksum mismatch: {name}")


def verify_native(elf):
    data = Path(elf).read_bytes()
    if data[:7] != b"\x7fELF\x01\x01\x01" or struct.unpack_from("<HH", data, 16) != (2, 3):
        raise ValueError("skcms not a static i386 ELF executable")
    start = struct.unpack_from("<I", data, 28)[0]
    size, count = struct.unpack_from("<HH", data, 42)
    types = {struct.unpack_from("<I", data, start + i * size)[0] for i in range(count)}
    if 1 not in types or types & {2, 3}:  # PT_LOAD, PT_DYNAMIC, PT_INTERP
        raise ValueError("skcms has no loader segments or depends on a dynamic loader")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--clang", default="clang", help="Clang executable on the build host")
    p.add_argument("-o", "--output", required=True, type=Path)
    a = p.parse_args()
    verify_sources()
    with tempfile.TemporaryDirectory(prefix="cerulia-skcms-") as work:
        elf = build([PORT / "main.cpp", *(VENDOR / name for name in SOURCES)], a.output, work,
                    clang=a.clang, cxx_flags=(
                        "-nostdinc++", "-nostdlibinc", "-mno-sse", "-mno-sse2",
                        "-DSKCMS_PORTABLE=1", "-I", str(PORT / "include"),
                        "-I", str(VENDOR / "upstream"),
                    ))
    verify_native(elf)
    print(f"Verified static freestanding i386 ELF: {elf}")


if __name__ == "__main__":
    main()
