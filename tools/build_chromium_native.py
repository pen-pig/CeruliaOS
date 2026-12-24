"""Build and package a configured, native Cerulia/i686 Chromium GN target."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

from build_native_cxx import ROOT
import ezos_env
from gen_diskimg import EXFAT_DISK_SIZE, exfat_files, gen_exfat

MIB = 1024 * 1024
NOTE_TYPE = 0x43524301
NOTE_NAME = b"Cerulia\0"
NOTE_DESC = b"Chromium-i686-v1\0"
GUEST_NAME = "CHROMIUM.ELF"
DATA_DISK = "chromium.vhd"
MANIFEST = "native-build.json"
DEFAULT_PACKAGE_DIR = ROOT / "dist/chromium"
# Required by the pinned desktop GN target (external ICU and V8 snapshot).
STARTUP_ASSETS = ("resources.pak", "chrome_100_percent.pak", "icudtl.dat",
                  "locales/en-US.pak")


def hash_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(MIB), b""):
            digest.update(chunk)
    return digest.hexdigest()


def align4(value):
    return (value + 3) & ~3


def read_note(data):
    at = 0
    while at + 12 <= len(data):
        name_n, desc_n, kind = struct.unpack_from("<III", data, at)
        name = at + 12
        desc = align4(name + name_n)
        end = align4(desc + desc_n)
        if end > len(data):
            break
        if (kind == NOTE_TYPE and name_n == len(NOTE_NAME) and desc_n == len(NOTE_DESC)
                and data[name: name + name_n] == NOTE_NAME
                and data[desc: desc + desc_n] == NOTE_DESC):
            return True
        at = end
    return False


def guest_range(address, size):
    return any(lo <= address < address + size <= hi for lo, hi in
               ((0x00400000, 0x00800000), (0x10000000, 0x40000000)))


def verify_chromium(data):
    """Sanity-check the native contract; this does not attest the program's provenance."""
    if len(data) < 52 or data[:7] != b"\x7fELF\x01\x01\x01" or struct.unpack_from("<HH", data, 16) != (2, 3):
        raise ValueError("expected a static Cerulia i386 executable, not a host browser or a library")
    entry, phoff = struct.unpack_from("<II", data, 24)
    phsize, count = struct.unpack_from("<HH", data, 42)
    if phsize != 32 or not 1 <= count <= 16 or phoff + count * phsize > len(data):
        raise ValueError("invalid guest ELF program-header table")
    mapped = []
    loads = tls = 0
    executable_entry = native = False
    for i in range(count):
        typ, offset, addr, _, filesz, memsz, flags, align = struct.unpack_from(
            "<8I", data, phoff + 32 * i)
        if typ in (2, 3):
            raise ValueError("PT_DYNAMIC/PT_INTERP are not supported by Cerulia")
        if typ in (1, 4, 7) and filesz and offset + filesz > len(data):
            raise ValueError("ELF segment reads past the executable")
        if typ == 4 and filesz:
            native |= read_note(memoryview(data)[offset:offset + filesz])
        if typ == 7:
            tls += 1
            if (tls > 1 or filesz > memsz or memsz > 0x10000 or
                (memsz and (not guest_range(addr, memsz) or align > 4096 or
                            (align and (align & (align - 1) or addr % align))))):
                raise ValueError("unsupported Cerulia static TLS")
        if typ != 1:
            continue
        loads += 1
        if filesz > memsz or (memsz and not guest_range(addr, memsz)):
            raise ValueError("ELF load segment is outside Cerulia's image ranges")
        if not memsz:
            continue
        executable_entry |= bool(flags & 1 and addr <= entry < addr + filesz)
        low, high = addr & ~4095, (addr + memsz + 4095) & ~4095
        if any(lo < high and low < hi for lo, hi in mapped):
            raise ValueError("overlapping Cerulia ELF load pages")
        mapped.append((low, high))
    if not native or not executable_entry or loads > 8:
        raise ValueError("missing Cerulia Chromium ABI note or unsupported entry/load layout")


def verify_config(out):
    if not (out / "build.ninja").is_file() or not (out / "args.gn").is_file():
        raise ValueError(f"{out} does not contain a configured native GN/Ninja build")
    args = (out / "args.gn").read_text(encoding="utf-8")
    for name, value in (("target_os", '"cerulia"'), ("target_cpu", '"x86"'),
                        ("is_component_build", "false")):
        found = re.findall(rf"(?m)^\s*{name}\s*=\s*([^\n#]+)", args)
        if len(found) != 1 or found[0].strip() != value:
            raise ValueError(f"native args.gn must explicitly set {name} = {value}")


def build_command(build_dir, ninja, *, dry_run=False):
    jobs = os.environ.get("EZOS_CHROMIUM_JOBS", "1")
    if not re.fullmatch(r"[1-9][0-9]*", jobs):
        raise ValueError("EZOS_CHROMIUM_JOBS must be a positive integer")
    cmd = [str(ninja), "-C", str(build_dir), f"-j{jobs}"]
    if dry_run:
        cmd.append("-n")
    cmd.append("chrome")
    options = {}
    if os.name == "nt":
        options["creationflags"] = subprocess.BELOW_NORMAL_PRIORITY_CLASS
    elif shutil.which("nice"):
        cmd[:0] = ["nice", "-n", "15"]
        if shutil.which("ionice"):
            cmd[3:3] = ["ionice", "-c", "3"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    subprocess.run(cmd, check=True, **options)


def bounded_file(build_dir, name):
    path = (build_dir / name).resolve()
    if not path.is_relative_to(build_dir) or not path.is_file():
        raise ValueError(f"not a file in the native build directory: {name}")
    return path


def asset_names(build_dir):
    assets = [p.name for p in build_dir.glob("*.pak") if p.is_file()]
    assets += [n for n in ("icudtl.dat", "snapshot_blob.bin", "v8_context_snapshot.bin")
               if (build_dir / n).is_file()]
    locales = build_dir / "locales"
    if locales.exists():
        if not locales.is_dir() or not locales.resolve().is_relative_to(build_dir):
            raise ValueError("invalid Chromium locales directory")
        assets += ["locales/" + p.name for p in locales.glob("*.pak") if p.is_file()]
    if any(not re.fullmatch(r"(?:locales/)?[A-Za-z0-9_.-]{1,255}", n) for n in assets):
        raise ValueError("invalid Chromium resource name")
    return sorted(assets)


def package(build_dir, output, binary):
    browser = bounded_file(build_dir, binary)
    if browser.stat().st_size > 384 * MIB:
        raise ValueError("test package requires a stripped native executable (384 MiB maximum)")
    image = browser.read_bytes()
    verify_chromium(image)
    assets = asset_names(build_dir)
    # Cerulia currently uses the standard V8 startup snapshot, without the
    # optional prebuilt Blink context snapshot.
    if not any(name in assets and bounded_file(build_dir, name).stat().st_size
               for name in ("snapshot_blob.bin", "v8_context_snapshot.bin")):
        raise ValueError("missing or empty V8 startup snapshot")
    for name in STARTUP_ASSETS:
        if name not in assets or not bounded_file(build_dir, name).stat().st_size:
            raise ValueError(f"missing or empty Chromium startup asset: {name}")
    total = len(image) + sum(bounded_file(build_dir, n).stat().st_size for n in assets)
    if total > 448 * MIB:
        raise ValueError("the Chromium test package exceeds 448 MiB")
    files = exfat_files() + [(GUEST_NAME, image)]
    files.extend((n, bounded_file(build_dir, n).read_bytes()) for n in assets)
    if len({n.casefold() for n, _ in files}) != len(files):
        raise ValueError("duplicate exFAT asset names")
    # A fresh disk with free space; never modify disk.vhd or VMware user data.
    payload = sum(len(data) for _, data in files)
    disk_size = max(EXFAT_DISK_SIZE, ((payload + MIB - 1) // MIB + 32) * MIB)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="chromium-package-", dir=output) as tmp:
        staging = Path(tmp)
        disk = staging / DATA_DISK
        gen_exfat(str(disk), files=files, disk_size=disk_size,
                  contiguous={GUEST_NAME, *assets})
        record = {
            "build_dir": str(build_dir), "args_sha256": hash_file(build_dir / "args.gn"),
            "source_executable": str(browser), "elf_sha256": hashlib.sha256(image).hexdigest(),
            "disk_sha256": hash_file(disk),
            "assets_sha256": {n: hashlib.sha256(data).hexdigest()
                              for n, data in files if n in assets},
        }
        report = staging / MANIFEST
        report.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
        disk.replace(output / DATA_DISK)
        report.replace(output / MANIFEST)
    print(f"[Chromium native] Verified native layout; packaged {output / DATA_DISK}", flush=True)


def verify_package(output):
    """Validate the generated disk without needing its original GN checkout."""
    record = json.loads((output / MANIFEST).read_text(encoding="utf-8"))
    disk = output / DATA_DISK
    if (not isinstance(record, dict) or record.get("disk_sha256") != hash_file(disk)):
        raise ValueError("Chromium package does not match its manifest; repackage it first")
    return record, disk


def run_qemu(build_dir, output, image, binary):
    record, disk = verify_package(output)
    if (record.get("build_dir") != str(build_dir) or
        record.get("args_sha256") != hash_file(build_dir / "args.gn") or
        record.get("elf_sha256") != hash_file(bounded_file(build_dir, binary)) or
        record.get("assets_sha256") != {n: hash_file(bounded_file(build_dir, n))
                                        for n in asset_names(build_dir)}):
        raise ValueError("Chromium package does not match the configured build; rebuild it first")
    return boot_package(disk, image)


def boot_package(disk, image):
    if not image.is_file():
        raise ValueError(f"system image not found: {image}")
    print("[Chromium native] Test disk is temporary in QEMU; sign in as root and open Chromium.", flush=True)
    return subprocess.call([
        ezos_env.qemu_exe(), "-m", "1024", "-cpu", "max", "-vga", "std",
        "-drive", f"format=raw,file={image},snapshot=on",
        "-drive", f"format=raw,file={disk},snapshot=on",
        "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
    ], cwd=ROOT)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--build-dir", type=Path, default=os.environ.get("EZOS_CHROMIUM_OUT") or None)
    p.add_argument("--out-dir", type=Path, default=DEFAULT_PACKAGE_DIR)
    p.add_argument("--binary", default=os.environ.get("EZOS_CHROMIUM_ELF") or "chrome")
    p.add_argument("--ninja", default=os.environ.get("EZOS_CHROMIUM_NINJA"))
    p.add_argument("--require", action="store_true")
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--package-only", action="store_true",
                      help="recreate the test disk from a completed native build without running Ninja")
    mode.add_argument("--run", action="store_true", help="boot the verified package in a disposable QEMU overlay")
    mode.add_argument("--run-package", action="store_true",
                      help="boot a disk packaged earlier, even if its GN output is on another host")
    mode.add_argument("--check-package", action="store_true",
                      help="verify a disk packaged earlier without starting QEMU")
    mode.add_argument("--dry-run", action="store_true", help="check the configured Ninja graph without compiling or packaging")
    p.add_argument("--image", type=Path, default=ROOT / "os-image.bin")
    args = p.parse_args()
    output = args.out_dir.resolve()
    if args.run_package or args.check_package:
        try:
            _, disk = verify_package(output)
            if args.run_package:
                return boot_package(disk, args.image.resolve())
            print(f"[Chromium native] Verified existing package: {disk}", flush=True)
            return 0
        except (OSError, ValueError) as exc:
            p.exit(1, f"[Chromium native] {exc}\n")
    if args.build_dir is None:
        message = "[Chromium native] No Cerulia GN build configured (EZOS_CHROMIUM_OUT); no browser built."
        if args.require or args.run or args.dry_run or args.package_only:
            p.exit(1, message + "\n")
        print(message, flush=True)
        return 0
    build_dir = args.build_dir.resolve()
    try:
        verify_config(build_dir)
        if args.run:
            return run_qemu(build_dir, output, args.image.resolve(), args.binary)
        if args.package_only:
            package(build_dir, output, args.binary)
            return 0
        ninja = args.ninja or (ROOT / "ninja.exe" if (ROOT / "ninja.exe").is_file() and os.name == "nt"
                               else shutil.which("ninja"))
        if not ninja:
            raise ValueError("native Chromium requires Ninja")
        build_command(build_dir, ninja, dry_run=args.dry_run)
        if args.dry_run:
            print("[Chromium native] Ninja dry-run passed; no browser built or packaged.", flush=True)
            return 0
        verify_config(build_dir)
        package(build_dir, output, args.binary)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"[Chromium native] {exc}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
