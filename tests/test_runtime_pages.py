"""Exercise sparse native virtual-memory reservations in the Cerulia guest."""
import argparse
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
from ref_exfat import Exfat
from test_boot_compat import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg
from tools.build_native_cxx import build


def exercise(image, disk, logs, baseline, v8, libbase=False):
    qmp, com = alloc_port(2)
    command = [qemu_exe(), "-machine", "pc", "-m", "128", "-display", "none", "-nic", "none",
               "-drive", f"format=raw,snapshot=on,index=0,file={image}",
               "-drive", f"format=raw,index=1,file={disk}",
               "-serial", f"tcp:127.0.0.1:{com},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
    print("command:", subprocess.list2cmdline(command), flush=True)
    with subprocess.Popen(command, cwd=ROOT) as vm:
        serial = None
        try:
            serial, monitor = SerialReader(com), Qmp(qmp)
            wait_for(serial.snapshot, "Login: ", 45)

            def run(line, pattern):
                print("guest:", line, flush=True)
                start = serial.size()
                monitor.type_line(line)
                return wait_for(lambda: serial.tail_from(start), pattern, 25)

            def pmm():
                s = run("pmmtest", "result: PASS")
                return re.search(r"used after test: (\d+) / (\d+)", s).groups()

            def app(args=""):
                return run("exec /PAGEVM.ELF" + (" " + args if args else ""),
                           re.compile(r"(?m)^exec: /PAGEVM\.ELF exited with code \d+\r?$").search)

            run("root", "[root:")
            if baseline:
                s = app()
                assert "PAGES unavailable" in s and "code 77" in s, s
                feature = ("V8 libbase suffix-release ABI" if libbase else
                           "V8 page allocator ABI" if v8 else "sparse reservation ABI")
                print(f"PASS baseline: old kernel has no {feature}", flush=True)
            else:
                initial = pmm()
                marker = ("V8 libbase PageAllocator PASS" if libbase else
                          "V8 PageAllocator adapter PASS" if v8 else "PAGES reservation PASS")
                for _ in range(2):
                    s = app()
                    assert marker in s and "code 0" in s, s
                for case, marker in (("hole", "PAGES hole ready"), ("ro", "PAGES read-only ready")):
                    s = app(case)
                    assert marker in s and "User process fault: #PF" in s and "code 142" in s, s
                assert pmm() == initial, "PMM usage changed after sparse exit/fault"
                if libbase:
                    print("PASS real V8 libbase PageAllocator: protection, suffix reuse, decommit, "
                          "worker boundary and PMM cleanup", flush=True)
                elif v8:
                    print("PASS actual V8 PageAllocator API: mixed ranges, preserved no-access backing, "
                          "decommit, trim, fork, worker rollback, page faults and PMM cleanup", flush=True)
                else:
                    print("PASS sparse VM: alignment, OOM, gaps, fork, workers, page faults and PMM cleanup",
                          flush=True)
            monitor.quit()
            assert vm.wait(timeout=20) == 0
        finally:
            if serial:
                logs.mkdir(parents=True, exist_ok=True)
                (logs / ("baseline.serial.log" if baseline else "pages.serial.log")).write_text(
                    serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=5)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path)
    p.add_argument("--log-dir", required=True, type=Path)
    p.add_argument("--elf", type=Path)
    p.add_argument("--clang")
    p.add_argument("--baseline", action="store_true")
    kind = p.add_mutually_exclusive_group()
    kind.add_argument("--v8", action="store_true", help="test the V8 API adapter ELF")
    kind.add_argument("--libbase", action="store_true", help="test the upstream V8 libbase allocator ELF")
    a = p.parse_args()
    if a.v8 and not a.elf:
        p.error("--v8 requires an ELF from tools/build_v8_page_probe.py")
    if a.libbase and not a.elf:
        p.error("--libbase requires an ELF from tools/build_v8_base_memory.py")
    with tempfile.TemporaryDirectory(prefix="cerulia-pages-") as work:
        path = Path(work)
        elf = a.elf or build([ROOT / "tests/runtime_pages_probe.c"], path / "PAGEVM.ELF",
                             path, clang=a.clang)
        data = elf.read_bytes()
        disk = path / "pages.vhd"
        with patch.object(gen_diskimg, "exfat_files",
                          return_value=[*gen_diskimg.exfat_files(), ("PAGEVM.ELF", data)]):
            gen_diskimg.gen_exfat(disk)
        assert Exfat(disk).read_path("/PAGEVM.ELF") == data
        exercise(a.image.resolve() if a.image else image_path(), disk, a.log_dir, a.baseline, a.v8, a.libbase)


if __name__ == "__main__":
    main()
