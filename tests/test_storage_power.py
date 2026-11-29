"""QEMU cache counters and ACPI reboot/S5, not just read-back through cache."""
import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import ovmf_x64_fd, qemu_exe
from ezos_qemu import alloc_port
from ref_exfat import Exfat
from ref_fat import Fat
from test_boot_compat import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg


REJECT = ("nvme-4kn-invalid", "nvme-4kn-short-fat")
FOUR_KN = ("nvme-4kn", "nvme-4kn-fat", *REJECT)
DRIVES = {"pata": 1, "ahci": 5, "nvme": 16, "nvme-high": 16,
          **dict.fromkeys(FOUR_KN, 16),
          "usb": 13, "flush-error": 13}
# OVMF probes FAT volumes before the kernel starts and may write to them.
# Isolate the malformed-FAT no-write assertion on BIOS; successful 4Kn
# read/write, reboot and exFAT rejection are still exercised on x64 UEFI.
BIOS = ("pata", "nvme", "nvme-4kn-short-fat")
NVME = ("nvme", "nvme-high", *FOUR_KN)
INJECT = ("nvme", "nvme-high", "nvme-4kn", "flush-error")
REBOOT = ("usb", "nvme-4kn", "nvme-4kn-fat")


def block_graph(disk, inject):
    nodes = [
        {"driver": "file", "node-name": "data-file", "filename": str(disk),
         "cache": {"direct": False, "no-flush": False}},
        {"driver": "raw", "node-name": "data-raw" if inject else "data", "file": "data-file"},
    ]
    if inject:
        # Arm at graph creation, match only the next flush. The filter is
        # itself the backend root, so it receives no parent's flush event.
        nodes.append({"driver": "blkdebug", "node-name": "data", "image": "data-raw",
                      "inject-error": [{"event": "none", "iotype": "flush",
                                        "errno": 5, "once": True}]})
    return [arg for node in nodes for arg in ("-blockdev", json.dumps(node))]


def qemu_command(profile, bios, usb, disk, qmp, com):
    common = [qemu_exe(), "-m", "192", "-display", "none", "-nic", "none",
              "-serial", f"tcp:127.0.0.1:{com},server,wait",
              "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait",
              *block_graph(disk, profile in INJECT)]
    native = ["-device", "nvme,id=nvdata,serial=cerulia-4kn",
              "-device", "nvme-ns,bus=nvdata,drive=data,nsid=1,"
                         "logical_block_size=4096,physical_block_size=4096"]
    if profile in BIOS:
        extra = ("ide-hd,drive=data,bus=ide.0,unit=1,werror=report" if profile == "pata"
                 else "nvme,drive=data,id=nvdata,serial=cerulia-power")
        cpu = ["-cpu", "qemu32,-pae"] if profile == "nvme" else []
        return common + ["-machine", "pc", *cpu,
                         "-drive", f"format=raw,file={bios},index=0,snapshot=on"] + (
                            native if profile in FOUR_KN else ["-device", extra])
    common += ["-machine", "q35,i8042=off",
               "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
               "-device", "qemu-xhci,id=xhci",
               "-drive", f"if=none,format=raw,readonly=on,file={usb},id=boot",
               "-device", "usb-storage,bus=xhci.0,port=1,drive=boot,bootindex=1"]
    if profile in FOUR_KN:
        return common + native
    spec = {
        "ahci": "ide-hd,drive=data,bus=ide.1,werror=report",
        "nvme-high": "nvme,drive=data,id=nvdata,serial=cerulia-high",
        "usb": "usb-storage,bus=xhci.0,port=2,drive=data,werror=report",
        "flush-error": "usb-storage,bus=xhci.0,port=2,drive=data,werror=report",
    }
    return common + ["-device", spec[profile]]


def exercise(profile, bios, usb, disk, logs):
    qmp_port, serial_port = alloc_port(2)
    command = qemu_command(profile, bios, usb, disk, qmp_port, serial_port)
    print("command:", subprocess.list2cmdline(command), flush=True)
    untouched = disk.read_bytes() if profile in REJECT else None
    with subprocess.Popen(command, cwd=ROOT) as vm:
        serial = None
        try:
            serial = SerialReader(serial_port)
            q = Qmp(qmp_port)
            initial = wait_for(serial.snapshot, "Login: ", 45)

            def send(line):
                print("guest:", line, flush=True)
                if profile in BIOS:
                    q.type_line(line)
                else:
                    for byte in (line + "\r").encode("ascii"):
                        serial.sock.sendall(bytes([byte]))
                        time.sleep(0.013)

            def run(line, marker):
                start = serial.size()
                send(line)
                return wait_for(lambda: serial.tail_from(start), marker, 18)

            if profile not in BIOS:
                assert "EZEFI:ACPI RSDP copied" in initial, initial[-4200:]
                assert "ACPI: UEFI configuration table RSDP" in initial, initial[-4200:]
                assert "Keyboard: COM1 rescue input active" in initial
            if profile in NVME:
                bars = [r for bus in q.cmd("query-pci")["return"] for d in bus["devices"]
                        if d.get("qdev_id") == "nvdata" for r in d["regions"] if r["bar"] == 0]
                assert len(bars) == 1, bars
                address = bars[0]["address"]
                print(f"{profile}: PCI BAR0 from firmware at {address:#x}", flush=True)
                assert (address >= 1 << 32) == (profile not in BIOS) and address > 0, bars
                assert "NVME: ns0 " in initial, "\n".join(
                    line for line in initial.splitlines() if "NVME:" in line)
                if profile not in BIOS:
                    assert re.search(rf"(?im)^NVME: .*bar=0x{address:016x} .* via PAE\r?$",
                                     initial), initial[-4500:]
                if profile in FOUR_KN:
                    assert f"sectors={disk.stat().st_size // 4096} lbads=12 ready" in initial
            run("root", "[root:")
            if untouched is not None:
                run("setdrive 16", "Drive 16: no filesystem found")
                run("format exfat", "Format failed.")
                send("shutdown")
                assert vm.wait(timeout=18) == 0
                assert disk.read_bytes() == untouched, "unsafe writes to invalid 4Kn volume"
                print(f"PASS {profile}: invalid geometry and format rejected without writes")
                return
            fs = "FAT16" if profile == "nvme-4kn-fat" else "exFAT"
            selected = f"FS drive set to {DRIVES[profile]} ({fs})"
            run(f"setdrive {DRIVES[profile]}", selected)
            if profile in FOUR_KN:
                run("cat /README.TXT", f"This is the {fs} data disk.")

            def flush_stats():
                # Account at the guest device's BlockBackend; standalone
                # graph-node stats do not count device flush requests.
                result = q.cmd("query-blockstats")["return"]
                match, = [row["stats"] for row in result if row.get("node-name") == "data"]
                return match["flush_operations"], match.get("failed_flush_operations", 0)

            before = flush_stats()
            run("write /POWER.TXT power-durable", "File written successfully.")
            assert flush_stats() == before, "data writes should not masquerade as device flushes"
            if profile in INJECT:
                run("shutdown", "Power operation cancelled; retry sync")
                assert vm.poll() is None, "cache failure must not be followed by S5"
                run("ver", "Cerulia Kernel version")
                if profile not in NVME:
                    assert flush_stats()[1] > before[1], (before, flush_stats())
            run("sync", "Storage sync complete.")
            flushed = flush_stats()
            print(f"{profile}: flush counters (complete, failed) {before} -> {flushed}", flush=True)
            # QEMU does not consistently account NVMe flushes in the
            # generic counters. Its injected failure and successful retry
            # above require the NVMe command to reach the device backend.
            if profile not in NVME:
                assert flushed[0] > before[0], (before, flushed)
            run("sync", "Storage sync complete.")
            assert flush_stats() == flushed, "clean disk was flushed again"
            run("cat /POWER.TXT", re.compile(r"(?m)^power-durable\r?$").search)

            if profile in REBOOT:
                # Force another dirty epoch; reboot itself must flush it.
                run("write /POWER.TXT power-reboot", "File written successfully.")
                start = serial.size()
                send("reboot")
                reset = wait_for(lambda: serial.tail_from(start), "Login: ", 45)
                assert "ACPI: reboot via FADT RESET_REG" in reset
                assert "Kernel panic" not in reset
                if profile == "usb":
                    assert flush_stats()[0] > flushed[0]
                run("root", "[root:")
                run(f"setdrive {DRIVES[profile]}", selected)
                run("cat /POWER.TXT", re.compile(r"(?m)^power-reboot\r?$").search)

            send("shutdown")
            rc = vm.wait(timeout=18)
            wait_for(serial.snapshot, "ACPI: power off via PM1 S5")
            assert rc == 0, rc
        finally:
            if serial:
                logs.mkdir(parents=True, exist_ok=True)
                (logs / f"{profile}.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                serial.close()
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=5)
    if profile == "nvme-4kn-fat":
        with Fat(disk, part_off=4096) as ref:
            assert ref.bps == 4096
            assert ref.read_path("/POWER.TXT") == b"power-reboot"
            assert ref.read_path("/README.TXT") == b"Welcome to Cerulia!\nThis is the FAT16 data disk.\n"
    else:
        ref = Exfat(disk, device_bps=4096 if profile in FOUR_KN else 512)
        assert ref.read_path("/POWER.TXT") == (
            b"power-reboot" if profile in REBOOT else b"power-durable"
        )
        if profile == "nvme-4kn":
            assert ref.bps == 4096 and ref.part_off == 4096
            assert ref.read_path("/README.TXT") == gen_diskimg.exfat_files()[0][1]
            assert ref.read_path("/LONG FILE NAME TEST.TXT") == gen_diskimg.exfat_files()[1][1]
            assert ref.sector(ref.fat_off)[512:] == bytes([0xa5]) * (4096 - 512)
    print(f"PASS {profile}: device-backed sync, ACPI S5 and independent disk readback (QEMU exit={rc})",
          flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bios-image", required=True, type=Path)
    p.add_argument("--usb-image", required=True, type=Path)
    p.add_argument("--logs", required=True, type=Path)
    p.add_argument("--profile", action="append", choices=DRIVES)
    args = p.parse_args()
    for profile in args.profile or DRIVES:
        with tempfile.TemporaryDirectory(prefix="cerulia-power-") as work:
            disk = Path(work) / "power.img"
            bps = 4096 if profile in FOUR_KN else 512
            if profile in ("nvme-4kn-fat", "nvme-4kn-short-fat"):
                gen_diskimg.gen_fat(disk, 16, bps=bps)
            else:
                gen_diskimg.gen_exfat(disk, bps=bps)
            with disk.open("r+b") as f:
                f.truncate(disk.stat().st_size - 512)
                if profile == "nvme-4kn":
                    # Mark unused FAT space in the very same 4 KiB LBA that
                    # contains the 512-byte region modified by the kernel.
                    f.seek((gen_diskimg.PART_START + gen_diskimg.EXFAT_FAT_OFFSET) * bps + 512)
                    f.write(bytes([0xa5]) * (bps - 512))
                elif profile == "nvme-4kn-invalid":
                    f.seek(458)
                    f.write(struct.pack("<I", 32))  # VBR claims more than the MBR entry.
                elif profile == "nvme-4kn-short-fat":
                    f.seek(bps + 22)
                    f.write(struct.pack("<H", 1))  # Insufficient FAT entries for the BPB.
            exercise(profile, args.bios_image.resolve(), args.usb_image.resolve(), disk, args.logs)


if __name__ == "__main__":
    main()
