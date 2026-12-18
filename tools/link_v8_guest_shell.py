"""Strict static link of the pinned V8 shell; never execute or install its output."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from build_chromium_port import zig_tool
from build_chromium_skcms import verify_native
from build_native_cxx import build, run, ROOT
from build_v8_guest_startup import ENGINE_FLAGS, PORT, REV, staged_flags
from v8_startup_asset import describe, write_policy


def link(a):
    zig = zig_tool(a.zig)
    libraries = [p.resolve(strict=True) for p in a.archive]
    blob = describe(a.snapshot.read_bytes())
    expected = json.loads(a.startup_manifest.read_text(encoding="utf-8"))
    if (not isinstance(expected, dict) or expected.get("layout_reference_revision") != REV or
            expected.get("sha256") != blob["sha256"]):
        raise ValueError("startup blob does not match supplied manifest")
    out = a.output.resolve()
    if out in {a.embedded.resolve(), a.snapshot.resolve(), a.startup_manifest.resolve(), *libraries}:
        raise ValueError("output must not overwrite a link input")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix="link-v8-") as t:
        w = Path(t)
        flags, _ = staged_flags(a.v8_dir.resolve(), w)
        policy = w / "policy.h"
        write_policy(blob, policy)
        asm = a.embedded.read_bytes()
        if hashlib.sha256(asm).hexdigest() != expected.get("embedded_src_sha256"):
            raise ValueError("embedded assembly does not match supplied manifest")
        (w / "embedded.s").write_bytes(asm)
        embed = w / "embedded.o"
        run(["as", "--32", "--noexecstack", "-o", embed, w / "embedded.s"])
        flags += ("-msse2", "-mfpmath=sse", "-include", policy, *("-D" + flag for flag in ENGINE_FLAGS))
        # Only the static CRT and requested Cerulia archives participate. Failed
        # links are not published and never overwrite a previous working ELF.
        elf = build([PORT / "v8_shell.cpp", PORT / "cooperative_platform.cpp",
                     PORT / "page_allocator.cpp", PORT / "startup_asset.c",
                     ROOT / "user/libcxx_port/native_abort.cpp"],
                    w / "V8SHELL.ELF", w / "obj", zig=zig, cxx_flags=flags,
                    archives=[embed, *libraries])
        verify_native(elf)
        if subprocess.check_output(["nm", "-u", elf]).strip():
            raise ValueError("unresolved symbols in native shell")
        elf.replace(out)
    print(f"Static shell linked: {out}. Not executed; manifest hashes do not prove ABI compatibility.")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("v8-dir", "embedded", "snapshot", "startup-manifest", "output"):
        p.add_argument("--" + name, type=Path, required=True)
    p.add_argument("--archive", action="append", type=Path, required=True,
                   help="repeat for native V8 core, third-party and runtime archives")
    p.add_argument("--zig")
    if os.name != "nt":
        os.environ.setdefault("EZOS_NASM", "nasm")
        os.environ.setdefault("EZOS_LD", "ld")
    try:
        link(p.parse_args())
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"[V8 shell link] {exc}\n")
