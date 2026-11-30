"""Boot from read-only xHCI USB media and persist a file on a second xHCI disk."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import qemu_exe
from ezos_qemu import alloc_port
from ref_exfat import Exfat
from test_boot_compat import ovmf_x64_fd, wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg


def boot(image, disk, logs, case, *, disconnect=False):
    protect = case == "protected"
    fat16 = case == "fat16"
    qmp_port, serial_port = alloc_port(2)
    # QEMU 8.2 accepts the block-size options on usb-storage but may not
    # propagate them to its implicit SCSI disk. Set geometry on the actual LUN.
    data_device = (["-device", "usb-bot,id=datausb,bus=usb.0,port=2",
                    "-device", "scsi-hd,bus=datausb.0,drive=data,logical_block_size=4096,physical_block_size=4096"]
                   if protect else
                   ["-device", "usb-storage,id=datausb,bus=usb.0,port=2,drive=data"])
    cmd = [qemu_exe(), "-machine", "q35", "-m", "128", "-display", "none", "-nic", "none",
           "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
           "-serial", f"tcp:127.0.0.1:{serial_port},server,wait",
           "-qmp", f"tcp:127.0.0.1:{qmp_port},server,nowait",
           "-device", "qemu-xhci,id=usb",
           "-drive", f"if=none,format=raw,readonly={'off' if protect else 'on'},id=boot,file={image}",
           "-device", "usb-storage,id=bootusb,bus=usb.0,port=1,drive=boot,bootindex=1",
           "-drive", f"if=none,format=raw,cache=writethrough,id=data,file={disk}",
           *data_device,
           "-device", "usb-kbd,id=keyboard,bus=usb.0,port=3"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    with subprocess.Popen(cmd, cwd=ROOT) as vm:
        serial = None
        try:
            serial = SerialReader(serial_port)
            qmp = Qmp(qmp_port)
            initial = wait_for(serial.snapshot, "Login: ", 45)
            assert "EZEFI:x64 entering i686" in initial, initial[-5000:]
            assert "attr=02 mps=1024" in initial, initial[-5000:]
            if protect:
                assert "unit1 read capacity failed, skip" in initial, initial[-5000:]
                assert "1 drive(s) registered as drive 12..12" in initial, initial[-5000:]
                assert "FS: no accessible data volume" in initial, initial[-5000:]
            else:
                assert "2 drive(s) registered as drive 12..13" in initial, initial[-5000:]
                fs = "FAT16" if fat16 else "exFAT"
                assert f"FS: filesystem ready ({fs})" in initial, initial[-5000:]
            qmp.type_line("root")
            wait_for(serial.snapshot, re.compile(r"\[root:.*\] > ").search)

            def run(line, expected):
                start = serial.size()
                qmp.type_line(line)
                wait_for(lambda: serial.tail_from(start), expected)

            # An explicit request for the ESP must not be reported as a
            # successful switch; the boot disk isn't writable personal storage.
            run("setdrive 12", "Drive 12: no filesystem found")
            if protect:
                run("format exfat", "Format failed.")
                run("ver", "Cerulia Kernel version")
            else:
                run("setdrive 13", f"FS drive set to 13 ({fs})")
                run("cat /README.TXT", "Welcome to Cerulia!")
                if not fat16:
                    path = "/home/root/usbtest.txt"
                    if case == "write":
                        run(f"write {path} first", "File written successfully")
                        run(f"write {path} persisted-via-xhci", "File written successfully")
                    written = re.compile(r"(?m)^persisted-via-xhci\r?$")
                    run(f"cat {path}", written.search)
                    if disconnect:
                        start = serial.size()
                        assert "return" in qmp.cmd("device_del", id="datausb")
                        wait_for(lambda: serial.tail_from(start), "USB-MSC: storage detached")
                        run(f"cat {path}", "File not found or read error")
                        run("ver", "Cerulia Kernel version")
            qmp.quit()
            rc = vm.wait(timeout=5)
            print("qemu exit=", rc, flush=True)
            assert rc == 0
        finally:
            if serial:
                logs.mkdir(parents=True, exist_ok=True)
                (logs / f"{case}.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve()
    before = hashlib.sha256(image.read_bytes()).digest()
    with tempfile.TemporaryDirectory(prefix="cerulia-xhci-storage-") as scratch:
        disk = Path(scratch) / "data.img"
        gen_diskimg.gen_exfat(disk)
        # QEMU wants raw sector geometry here, not the generator's VHD footer.
        with disk.open("r+b") as f:
            f.truncate(disk.stat().st_size - 512)
        boot(image, disk, args.logs, "write")
        assert Exfat(disk).read_path("/home/root/usbtest.txt") == b"persisted-via-xhci"
        boot(image, disk, args.logs, "cold", disconnect=True)
        # Verify FAT16's four-sector cluster reads through the same rings.
        fat = Path(scratch) / "fat16.img"
        gen_diskimg.gen_fat(fat, 16)
        with fat.open("r+b") as f:
            f.truncate(fat.stat().st_size - 512)
        boot(image, fat, args.logs, "fat16")
        # Use a writable disposable copy so a broken FORMAT guard would
        # damage the image and fail, rather than get masked by QEMU.
        copy = Path(scratch) / "writable-boot.img"
        shutil.copyfile(image, copy)
        data_before = hashlib.sha256(disk.read_bytes()).digest()
        boot(copy, disk, args.logs, "protected")
        assert hashlib.sha256(copy.read_bytes()).digest() == before, "boot image was modified"
        assert hashlib.sha256(disk.read_bytes()).digest() == data_before, "unsupported 4Kn disk was modified"
    assert hashlib.sha256(image.read_bytes()).digest() == before
    print("PASS xHCI BOT: UEFI boot, write/replace, cold readback, removal, FAT16, protected ESP/4Kn")


if __name__ == "__main__":
    main()
