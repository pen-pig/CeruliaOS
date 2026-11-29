"""Run the cooperative V8 public Platform API probe on Cerulia, not on the host."""
import argparse
from datetime import datetime, timezone
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import qemu_exe
from ezos_qemu import alloc_port, image_path
from test_boot_compat import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg


def boot(image, disk, logs, kind):
    date = "1970-01-02T03:04:05" if kind == "no-rtc" else "2107-01-02T03:04:05"
    qmp, com = alloc_port(2)
    cmd = [qemu_exe(), "-machine", "pc", "-m", "128", "-nic", "none", "-display", "none",
           "-rtc", f"base={date},clock=vm", "-drive", f"format=raw,snapshot=on,index=0,file={image}",
           "-drive", f"format=raw,index=1,file={disk}",
           "-serial", f"tcp:127.0.0.1:{com},server,wait",
           "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    with subprocess.Popen(cmd, cwd=ROOT) as vm:
        serial = None
        try:
            serial, monitor = SerialReader(com), Qmp(qmp)
            wait_for(serial.snapshot, "Login: ", 45)

            def run(line, marker):
                print("guest:", line, flush=True)
                start = serial.size()
                monitor.type_line(line)
                return wait_for(lambda: serial.tail_from(start), marker, 25)

            def pmm():
                return re.search(r"used after test: (\d+) / (\d+)",
                                 run("pmmtest", "result: PASS")).groups()

            run("root", "[root:")
            before = pmm()
            out = run("exec /V8PLAT.ELF",
                      re.compile(r"(?m)^exec: /V8PLAT\.ELF exited with code \d+\r?$").search)
            if kind == "old":
                assert "V8 platform ABI unavailable" in out and "code 77" in out, out
            elif kind == "no-rtc":
                assert "V8 platform RTC unavailable" in out and "code 77" in out, out
            else:
                assert "V8 cooperative platform PASS" in out and "code 0" in out, out
                wall = int(re.search(r"(?m)^V8 UTC ms ([a-f0-9]{16})\r?$", out)[1], 16)
                expected = int(datetime.fromisoformat(date).replace(tzinfo=timezone.utc).timestamp()*1000)
                assert expected <= wall <= expected + 30_000, (wall, expected)
                print(f"RTC expected base {expected}, guest {wall}", flush=True)
            assert pmm() == before, "platform leaked physical pages"
            monitor.type_line("shutdown")
            assert vm.wait(timeout=20) == 0
            print(f"PASS {kind}: cooperative V8 API and UTC clock or explicit rejection", flush=True)
        finally:
            if serial:
                (logs / f"{kind}.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=5)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--log-dir", type=Path, required=True)
    p.add_argument("--baseline", action="store_true")
    a = p.parse_args()
    a.log_dir.mkdir(parents=True, exist_ok=True)
    image = a.image.resolve() if a.image else image_path()
    with tempfile.TemporaryDirectory(prefix="cerulia-v8-platform-") as tmp:
        for kind in (("old",) if a.baseline else ("native", "no-rtc")):
            disk = Path(tmp) / f"{kind}.vhd"
            with patch.object(gen_diskimg, "exfat_files",
                              return_value=[*gen_diskimg.exfat_files(),
                                            ("V8PLAT.ELF", a.elf.read_bytes())]):
                gen_diskimg.gen_exfat(disk)
            boot(image, disk, a.log_dir, kind)


if __name__ == "__main__":
    main()
