"""Check the firmware's PMM handoff, including small-RAM and compatibility boots."""
import argparse
from pathlib import Path
import re

from test_boot_compat import boot, ovmf_fd, ovmf_x64_fd, wait_for


def check(label, hardware, markers, low, high, image=None):
    def verify(qmp, serial, _scratch):
        boot_log = serial.snapshot()
        found = re.search(r"PMM: admitted (\d+) KiB", boot_log)
        assert found, boot_log
        kib = int(found[1])
        assert low <= kib <= high, (label, kib, low, high, "\n".join(
            line for line in boot_log.splitlines() if any(
                part in line for part in ("mmap handoff", "Memory:", "PMM:"))))
        offset = serial.size()
        qmp.type_line("pmmtest")
        output = wait_for(lambda: serial.tail_from(offset), "result: PASS")
        assert f" / {kib // 4}" in output, output
        print(f"PASS {label}: {kib} KiB admitted and PMM self-test passes", flush=True)

    boot(label, hardware, markers, image=image, after=verify)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="candidate BIOS image")
    parser.add_argument("--usb-image", type=Path, help="optional hybrid image for IA32 and x64 EFI")
    parser.add_argument("--legacy-bios-image", type=Path, help="candidate kernel with pre-E820 stage2")
    parser.add_argument("--legacy-efi-image", type=Path, help="candidate kernel with pre-completeness EFI")
    args = parser.parse_args()
    bios = ["Memory: BIOS E820 handoff applied"]
    check("BIOS 64 MiB", ["-machine", "pc", "-m", "64"], bios, 4096, 6144, args.image)
    check("BIOS 384 MiB", ["-machine", "pc", "-m", "384"], bios,
          310 * 1024, 326 * 1024, args.image)
    check("BIOS 1 GiB", ["-machine", "pc", "-m", "1024"], bios,
          940 * 1024, 966 * 1024, args.image)
    if args.legacy_bios_image:
        check("legacy stage2 128 MiB", ["-machine", "pc", "-m", "128"],
              ["Memory: no complete BIOS E820 map"], 6144, 6144, args.legacy_bios_image)
    efi = ["EZEFI:ebs ok", "Memory: UEFI GetMemoryMap handoff applied"]
    if args.usb_image:
        for arch, machine, firmware in (("IA32", "pc", ovmf_fd()),
                                         ("x64", "q35", ovmf_x64_fd())):
            check(f"{arch} UEFI 256 MiB",
                  ["-machine", machine, "-m", "256",
                   "-drive", f"if=pflash,format=raw,readonly=on,file={firmware}"],
                  efi, 128 * 1024, 198 * 1024, args.usb_image)
        check("x64 UEFI 1 GiB",
              ["-machine", "q35", "-m", "1024", "-drive",
               f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}"],
              efi, 850 * 1024, 966 * 1024, args.usb_image)
    if args.legacy_efi_image:
        check("old x64 EFI 256 MiB",
              ["-machine", "q35", "-m", "256", "-drive",
               f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}"],
              efi, 2048, 6144, args.legacy_efi_image)
