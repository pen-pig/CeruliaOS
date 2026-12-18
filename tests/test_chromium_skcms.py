"""Run actual Chromium-pinned skcms code in Ring 3 and verify guest output."""
import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import ovmf_x64_fd, qemu_exe
from ezos_qemu import alloc_port
from ref_exfat import Exfat
from test_boot_compat import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg


SIZE = 64
RGBA = bytes(v for y in range(SIZE) for x in range(SIZE) for v in
             (x * 255 // (SIZE - 1), y * 255 // (SIZE - 1), (x ^ y) * 4, (x + y) * 2))
HEADER = f"P6\n{SIZE} {SIZE}\n255\n".encode()


def gamma2_icc():
    """Generate an ICC v2 RGB profile: D50-adapted sRGB primaries, gamma 2."""
    def xyz(*v):
        return struct.pack(">4s4xiii", b"XYZ ", *(round(c * 65536) for c in v))

    curve = struct.pack(">4s4xIH2x", b"curv", 1, 512)
    tags = {
        b"rXYZ": xyz(.4360747, .2225045, .0139322),
        b"gXYZ": xyz(.3850649, .7168786, .0971045),
        b"bXYZ": xyz(.1430804, .0606169, .7141733),
        b"wtpt": xyz(.9642, 1, .8249),
        b"rTRC": curve, b"gTRC": curve, b"bTRC": curve,
    }
    hdr = bytearray(132)
    struct.pack_into(">4s4s4s4s", hdr, 8, b"\x02\x10\0\0", b"mntr", b"RGB ", b"XYZ ")
    hdr[36:40] = b"acsp"
    hdr[68:80] = xyz(.9642, 1, .8249)[8:]
    struct.pack_into(">I", hdr, 128, len(tags))
    # The conversion must consult real tags beyond the 64 KiB fd limit.
    table, data = bytearray(), bytearray(65536)
    for tag, val in tags.items():
        table += struct.pack(">4sII", tag, len(hdr) + 12 * len(tags) + len(data), len(val))
        data += val
    payload = hdr + table + data
    struct.pack_into(">I", payload, 0, len(payload))
    return payload


def make_disk(path, elf, *, include_app=True):
    files = [*gen_diskimg.exfat_files(),
        ("IN.RGBA", RGBA), ("P2.ICC", bytes(gamma2_icc())),
        ("BAD.ICC", b"not an ICC profile"), ("KEEP.PPM", b"keep-original"),
    ]
    if include_app:
        files.insert(0, ("SKCMS.ELF", elf.read_bytes()))
    with patch.object(gen_diskimg, "exfat_files", return_value=files):
        gen_diskimg.gen_exfat(path)


def check_pixels(disk, artifacts, label):
    ref = Exfat(disk)
    identity, linear, profile = (
        ref.read_path("/" + name) for name in ("SRGB.PPM", "LINEAR.PPM", "ICC.PPM"))
    rgb = bytes(v for i, v in enumerate(RGBA) if i % 4 != 3)
    assert identity == HEADER + rgb, "sRGB identity transform changed RGB channels"

    def encode(x):
        return round(255 * (12.92*x if x <= .0031308 else 1.055*x**(1/2.4)-.055))

    for ppm, gamma in ((linear, 1), (profile, 2)):
        assert ppm.startswith(HEADER) and len(ppm) == len(identity)
        expected = [encode((v/255)**gamma) for v in rgb]
        error = max(abs(a - b) for a, b in zip(ppm[len(HEADER):], expected))
        assert ppm != identity and error <= 1, (gamma, error)
        print(f"{label}: gamma={gamma}, max channel error {error}/255", flush=True)
    assert ref.read_path("/KEEP.PPM") == b"keep-original"
    for path in ("/BAD.PPM", "/SIZE.PPM"):
        assert ref.resolve(path) is None, path
    for name, data in (("srgb", identity), ("linear", linear), ("icc", profile)):
        (artifacts / f"{label}-{name}.ppm").write_bytes(data)


def exercise(image, elf, artifacts, label, *, uefi=False, baseline=False):
    with tempfile.TemporaryDirectory(prefix="cerulia-skcms-test-") as work:
        disk = Path(work) / "data.vhd"
        make_disk(disk, elf, include_app=not baseline)
        qmp, com = alloc_port(2)
        cmd = [qemu_exe(), "-m", "192", "-display", "none", "-nic", "none",
               "-serial", f"tcp:127.0.0.1:{com},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
        if uefi:
            cmd += ["-machine", "q35,i8042=off",
                    "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
                    "-device", "qemu-xhci,id=hc",
                    "-drive", f"if=none,id=boot,readonly=on,format=raw,file={image}",
                    "-device", "usb-storage,bus=hc.0,port=1,drive=boot,bootindex=1",
                    "-drive", f"if=none,id=data,format=raw,file={disk}",
                    "-device", "usb-storage,bus=hc.0,port=2,drive=data"]
        else:
            cmd += ["-machine", "pc", "-cpu", "pentium2",
                    "-drive", f"format=raw,snapshot=on,file={image},index=0",
                    "-drive", f"format=raw,file={disk},index=1"]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        with subprocess.Popen(cmd, cwd=ROOT) as vm:
            serial = None
            try:
                serial = SerialReader(com)
                q = Qmp(qmp)
                bootlog = wait_for(serial.snapshot, "Login: ", 45)
                if uefi:
                    assert "EZEFI: x64 loader" in bootlog and "COM1 rescue input active" in bootlog

                def send(line):
                    print("guest:", line, flush=True)
                    if uefi:
                        for ch in (line + "\r").encode("ascii"):
                            serial.sock.sendall(bytes([ch]))
                            time.sleep(0.013)
                    else:
                        q.type_line(line)

                def run(line, expected, code=None):
                    start = serial.size()
                    send(line)
                    result = wait_for(lambda: serial.tail_from(start), expected, 25)
                    if code is not None:
                        result = wait_for(lambda: serial.tail_from(start),
                                          f"exec: /SKCMS.ELF exited with code {code}", 20)
                        assert "User process fault" not in result
                    return result

                run("root", "[root:")
                if uefi:
                    run("setdrive 13", "FS drive set to 13 (exFAT)")
                if baseline:
                    run("exec /SKCMS.ELF /IN.RGBA /SRGB.PPM 64 64 srgb",
                        "exec: /SKCMS.ELF: file not found or empty")
                else:
                    for filename, mode in (("SRGB", "srgb"), ("LINEAR", "linear"), ("ICC", "/P2.ICC")):
                        run(f"exec /SKCMS.ELF /IN.RGBA /{filename}.PPM 64 64 {mode}",
                            "SKCMS: wrote sRGB PPM", 0)
                    run("exec /SKCMS.ELF /IN.RGBA /BAD.PPM 64 64 /BAD.ICC", "invalid RGB ICC profile", 3)
                    run("exec /SKCMS.ELF /IN.RGBA /SIZE.PPM 63 64 srgb", "input size does not match", 4)
                    run("exec /SKCMS.ELF /IN.RGBA /KEEP.PPM 64 64 srgb", "cannot create new output", 6)
                    run("sync", "Storage sync complete.")
                # ACPI shutdown is covered by test_storage_power; the pixel
                # test only needs the data volume flushed before QEMU exits.
                q.quit()
                assert vm.wait(timeout=18) == 0
            finally:
                if serial:
                    (artifacts / f"{label}.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                    serial.close()
                if vm.poll() is None:
                    vm.kill()
                    vm.wait(timeout=5)
        if not baseline:
            check_pixels(disk, artifacts, label)
            print(f"PASS {label}: Ring-3 Chromium skcms pixel conversion and ICC handling", flush=True)
        else:
            assert Exfat(disk).resolve("/SRGB.PPM") is None
            print("PASS baseline: no native app and no output", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--usb-image", type=Path)
    p.add_argument("--artifacts", type=Path, required=True)
    p.add_argument("--baseline", action="store_true")
    a = p.parse_args()
    a.artifacts.mkdir(parents=True, exist_ok=True)
    (a.artifacts / "IN.RGBA").write_bytes(RGBA)
    (a.artifacts / "P2.ICC").write_bytes(gamma2_icc())
    exercise(a.image.resolve(), a.elf.resolve(), a.artifacts,
             "baseline" if a.baseline else "bios-x87", baseline=a.baseline)
    if a.usb_image and not a.baseline:
        exercise(a.usb_image.resolve(), a.elf.resolve(), a.artifacts, "uefi-xhci", uefi=True)


if __name__ == "__main__":
    main()
