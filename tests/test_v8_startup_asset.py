"""Validate an approved snapshot-shaped asset and reject invalid files in Cerulia."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import tempfile
from unittest.mock import patch

from test_accounts import (LOGIN, ROOT, ROOT_PROMPT, Qmp, SerialReader, alloc_port,
                           gen_diskimg, inputs, qemu_exe, sign_in, wait_for)
from ezos_env import ovmf_x64_fd
from tools.build_native_cxx import build
from tools.v8_startup_asset import checksum, describe, write_policy


def fixture():
    # Test envelope only. The synthetic payload is never sent to V8.
    data = bytearray(92 + 4 * 64)
    struct.pack_into("<2I", data, 0, 1, 1)
    version = b"16.0.138 (test)"
    data[16:16+len(version)] = version
    struct.pack_into("<3I", data, 80, 156, 220, 284)
    for i in range(92, len(data)):
        data[i] = (i * 19 + 7) & 255
    struct.pack_into("<I", data, 12, checksum(data[92:156]))
    struct.pack_into("<I", data, 8, checksum(data[12:]))
    return bytes(data)


def negatives(blob):
    forged = bytearray(blob)
    forged[-1] ^= 1
    # A different asset can carry valid upstream checksums, but it must
    # still fail the digest pinned in the Cerulia executable.
    struct.pack_into("<I", forged, 8, checksum(forged[12:]))
    assert describe(forged)["sha256"] != describe(blob)["sha256"]
    bad = bytearray(blob)
    bad[-2] ^= 1
    header = bytearray(blob)
    struct.pack_into("<I", header, 0, 0xffffffff)
    for candidate in (b"", blob[:91], blob[:-1], bad, header):
        try:
            describe(candidate)
        except ValueError:
            continue
        raise AssertionError("accepted an invalid snapshot envelope")
    return bytes(forged), bytes(bad)


def vectors(path):
    lengths = (0, 1, 55, 56, 63, 64, 65, 119, 120, 128, 129)
    patterns = bytes((i*19+7)&255 for i in range(max(lengths)))
    constants = [f"{{{n}, {{{', '.join(str(x) for x in hashlib.sha256(patterns[:n]).digest())}}}}}"
                 for n in lengths]
    path.write_text("static const struct { unsigned size; unsigned char digest[32]; } kVectors[] = {\n" +
                    ",\n".join(constants) + "\n};\n", encoding="ascii")


def boot(image, disk, logs, uefi):
    qmp, com = alloc_port(2)
    cmd = [qemu_exe(), "-m", "128", "-display", "none", "-nic", "none",
           "-serial", f"tcp:127.0.0.1:{com},server,wait",
           "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
    if uefi:
        cmd += ["-machine", "q35",
                "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
                "-device", "qemu-xhci,id=usb",
                "-drive", f"if=none,id=boot,format=raw,readonly=on,file={image}",
                "-device", "usb-storage,bus=usb.0,port=1,drive=boot,bootindex=1",
                "-drive", f"if=none,id=data,format=raw,file={disk}",
                "-device", "usb-storage,bus=usb.0,port=2,drive=data"]
    else:
        cmd += ["-machine", "pc", "-drive", f"format=raw,index=0,file={image},snapshot=on",
                "-drive", f"format=raw,index=1,file={disk}"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    with subprocess.Popen(cmd, cwd=ROOT) as vm:
        serial = None
        try:
            serial, q = SerialReader(com), Qmp(qmp)
            seen = wait_for(serial, 0, lambda s: LOGIN in s)
            if uefi:
                assert "EZEFI:x64 entering i686" in seen
            sign_in(q, serial, "root", None, ROOT_PROMPT)
            if uefi:
                inputs(q, serial, "setdrive 13", "FS drive set to 13 (exFAT)", "[root:/] > ")
                inputs(q, serial, "cd /home/root", ROOT_PROMPT)

            def pmm():
                message = inputs(q, serial, "pmmtest", "result: PASS", ROOT_PROMPT)
                return re.search(r"used after test: (\d+) / (\d+)", message).groups()

            before = pmm()
            marker = re.compile(r"(?m)^exec: /V8ASSET\.ELF exited with code (\d+)\r?$")
            for path, expected in (("", 0), ("GOOD.BIN", 0), ("FORGED.BIN", 6),
                                   ("BAD.BIN", 6), ("SHORT.BIN", 6), ("NONE.BIN", 5)):
                at = serial.size()
                line = "exec /V8ASSET.ELF" + (f" /{path}" if path else "")
                print("guest:", line, "expected:", expected, flush=True)
                q.type_line(line)
                result = wait_for(serial, at, lambda s: marker.search(s) and ROOT_PROMPT in s)
                assert int(marker.search(result)[1]) == expected, result
                if not path:
                    assert "NATIVE SHA256 VECTORS PASS" in result, result
                assert pmm() == before, "asset probe leaked physical pages"
            q.quit()
            assert vm.wait(timeout=20) == 0
        finally:
            if serial is not None:
                (logs / ("uefi.log" if uefi else "bios.log")).write_text(serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait()
    print("PASS native immutable asset, SHA vectors, checksum-valid forgery rejection and PMM", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", required=True, type=Path)
    p.add_argument("--usb-image", type=Path)
    p.add_argument("--blob", type=Path, help="known V8 blob; use synthetic envelope otherwise")
    p.add_argument("--logs", required=True, type=Path)
    a = p.parse_args()
    logs = a.logs.resolve()
    logs.mkdir(parents=True, exist_ok=True)
    blob = a.blob.read_bytes() if a.blob else fixture()
    print(("pinned candidate" if a.blob else "synthetic envelope") + ":", describe(blob), flush=True)
    forged, bad = negatives(blob)
    elf = logs / "V8ASSET.ELF"
    policy, sha = logs / "snapshot-policy.h", logs / "sha_vectors.h"
    write_policy(describe(blob), policy)
    vectors(sha)
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-asset-") as tmp:
        work = Path(tmp)
        sources = [ROOT / "user/v8_platform/startup_asset.c", ROOT / "tests/v8_startup_asset_probe.cpp"]
        build(sources, elf, work, clang="clang",
              cxx_flags=("-I", str(logs), "-include", str(policy)))
        disk = work / "data.vhd"
        with patch.object(gen_diskimg, "exfat_files", return_value=[
                ("V8ASSET.ELF", elf.read_bytes()), ("GOOD.BIN", blob),
                ("FORGED.BIN", forged), ("BAD.BIN", bad), ("SHORT.BIN", blob[:-1])]):
            gen_diskimg.gen_exfat(disk)
        boot(a.image.resolve(), disk, logs, False)
        if a.usb_image:
            boot(a.usb_image.resolve(), disk, logs, True)


if __name__ == "__main__":
    main()
