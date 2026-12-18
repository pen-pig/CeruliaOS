"""Boot Cerulia and exercise immutable file mappings, permissions and cleanup."""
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
from ref_exfat import ExfatRW
from test_boot_compat import wait_for
from test_foundation import make_fat16
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg
from tools.build_native_cxx import build


def exercise(image, log, baseline, work):
    elf = build([ROOT / "tests/runtime_filemap_probe.c"], work / "MAP.ELF", work, clang="clang").read_bytes()
    pack = bytes(((i >> 12) ^ i ^ 0x5a) & 255 for i in range(64 * 4096 + 333))
    disk, fat = work / "data.vhd", work / "fat.vhd"
    with patch.object(gen_diskimg, "exfat_files", return_value=[
            ("MAP.ELF", elf), ("PACK.BIN", pack), ("SHORT.BIN", bytes(4096)),
            ("TAIL.BIN", b"y" * 12288)]):
        gen_diskimg.gen_exfat(disk, contiguous={"TAIL.BIN"}, valid_lengths={"TAIL.BIN": 4119})
    fs = ExfatRW(disk)
    fs.set_fat(fs.resolve("/SHORT.BIN")["first_cluster"], 0xffffffff)
    fs.flush()
    make_fat16(fat, [(b"MAP     ELF", elf, None), (b"PACK    BIN", pack, None)])
    qmp, com = alloc_port(2)
    cmd = [qemu_exe(), "-machine", "pc", "-m", "128", "-display", "none", "-nic", "none",
           "-drive", f"format=raw,index=0,snapshot=on,file={image}",
           "-drive", f"format=raw,index=1,file={disk}", "-drive", f"format=raw,index=2,file={fat}",
           "-serial", f"tcp:127.0.0.1:{com},server,wait", "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
    print("command:", subprocess.list2cmdline(cmd), flush=True)
    with subprocess.Popen(cmd) as vm:
        serial = None
        try:
            serial, q = SerialReader(com), Qmp(qmp)
            wait_for(serial.snapshot, "Login: ", 45)

            def run(line, marker):
                start = serial.size()
                q.type_line(line)
                return wait_for(lambda: serial.tail_from(start), marker, 40)

            def probe(arg, marker, code=0, path="/MAP.ELF"):
                s = run(f"exec {path} {arg}".rstrip(), re.compile(r"exited with code \d+\r?\n").search)
                assert marker in s and f"exited with code {code}\n" in s.replace("\r", ""), s
                return s

            def used():
                s = run("pmmtest", "result: PASS")
                return re.search(r"used after test: (\d+) / (\d+)", s).groups()

            run("root", "[root:")
            if baseline:
                probe("", "FILEMAP unavailable", 77)
            else:
                before = used()
                probe("", "FILEMAP resource PASS")
                assert "User process fault: #PF" in probe("ro", "FILEMAP write check", 142)
                assert used() == before
                # First sign-in creates the default user's home directory.
                run("su user", "[user:")
                run("su root", "[root:")
                run("cp /MAP.ELF /home/user/MAP.ELF", "Copied.")
                run("su user", "[user:")
                probe("user", "FILEMAP confined PASS", path="/home/user/MAP.ELF")
                run("su root", "[root:")
                run("setdrive 2", "FS drive set to 2 (FAT16)")
                probe("fat", "FILEMAP resource PASS")
            q.quit()
            assert vm.wait(timeout=15) == 0
        finally:
            if serial:
                log.parent.mkdir(parents=True, exist_ok=True)
                log.write_text(serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait()
    print("PASS", "baseline: ABI unavailable" if baseline else "exFAT, FAT16, sysvol, confinement, RO fault and PMM cleanup")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--baseline", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="cerulia-filemap-") as tmp:
        exercise(args.image or image_path(), args.log, args.baseline, Path(tmp))
