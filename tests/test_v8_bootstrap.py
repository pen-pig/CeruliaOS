"""Verify actual JavaScript results in the isolated, offline legacy V8 guest."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import ovmf_x64_fd, qemu_exe
from ezos_qemu import alloc_port
from ref_exfat import Exfat
from test_boot_compat import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg


def boot(image, disk, logs, mode):
    monitor, console = alloc_port(2)
    cmd = [qemu_exe(), "-m", "128", "-display", "none", "-nic", "none",
           "-serial", f"tcp:127.0.0.1:{console},server,wait",
           "-qmp", f"tcp:127.0.0.1:{monitor},server,nowait"]
    if mode == "uefi":
        cmd += ["-machine", "q35",
                "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
                "-device", "qemu-xhci,id=usb",
                "-drive", f"if=none,id=boot,readonly=on,format=raw,file={image}",
                "-device", "usb-storage,bus=usb.0,port=1,drive=boot,bootindex=1",
                "-drive", f"if=none,id=data,snapshot=on,format=raw,file={disk}",
                "-device", "usb-storage,bus=usb.0,port=2,drive=data",
                "-device", "usb-kbd,bus=usb.0,port=3"]
    else:
        cmd += ["-machine", "pc", "-cpu", "pentium3" if mode == "no-sse2" else "qemu32",
                "-drive", f"format=raw,index=0,snapshot=on,file={image}",
                "-drive", f"format=raw,index=1,snapshot=on,file={disk}"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    with subprocess.Popen(cmd) as vm:
        serial = None
        try:
            serial, q = SerialReader(console), Qmp(monitor)
            initial = wait_for(serial.snapshot, "Login: ", 60)

            def run(line, marker):
                at = serial.size()
                print("guest:", line, flush=True)
                q.type_line(line)
                return wait_for(lambda: serial.tail_from(at), marker, 60)

            def used():
                s = run("pmmtest", "result: PASS")
                return re.search(r"used after test: (\d+) / (\d+)", s).groups()

            def execute(arg, code):
                pattern = re.compile(r"exec: /V8BOOT\.ELF exited with code (\d+)\r?\n")
                reply = run("exec /V8BOOT.ELF " + str(arg), pattern.search)
                assert int(pattern.search(reply)[1]) == code and "User process fault" not in reply, reply
                return reply.splitlines()

            run("root", "[root:")
            if mode == "uefi":
                assert "EZEFI:x64 entering i686" in initial
                run("setdrive 13", "FS drive set to 13 (exFAT)")
            before = used()
            if mode == "no-sse2":
                execute(8, 77)
            else:
                execute("invalid", 1)
                for n in (8, 137, 9999):
                    lines = execute(n, 0)
                    assert "3.28.71.20" in lines, lines
                    result, = [json.loads(s) for s in lines if s.startswith("{")]
                    assert result == {"sum": n * (n + 1) // 2, "square": n * n, "match": True}, result
                    print(mode, n, result, flush=True)
            assert used() == before
            q.quit()
            assert vm.wait(timeout=15) == 0
            print("PASS", mode, "PMM", before)
        finally:
            if serial:
                (logs / (mode + ".serial.log")).write_text(serial.snapshot(), encoding="utf8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", required=True, type=Path)
    p.add_argument("--image", required=True, type=Path)
    p.add_argument("--usb-image", type=Path)
    p.add_argument("--log-dir", required=True, type=Path)
    p.add_argument("--demo-disk", type=Path, help="save the tested data disk to a new file")
    a = p.parse_args()
    a.log_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="v8-boot-") as work:
        disk = Path(work) / "data.vhd"
        data = a.elf.read_bytes()
        with patch.object(gen_diskimg, "exfat_files", return_value=[("V8BOOT.ELF", data)]):
            gen_diskimg.gen_exfat(disk, contiguous={"V8BOOT.ELF"})
        assert Exfat(disk).read_path("/V8BOOT.ELF") == data
        for mode in ("bios", "no-sse2"):
            boot(a.image, disk, a.log_dir, mode)
        if a.usb_image:
            boot(a.usb_image, disk, a.log_dir, "uefi")
        if a.demo_disk:
            with a.demo_disk.open("xb") as out:
                out.write(disk.read_bytes())


if __name__ == "__main__":
    main()
