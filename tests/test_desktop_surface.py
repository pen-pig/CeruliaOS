"""Boot a Cerulia guest. Verify Ring-3 pixels, focus and input, not Chromium."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
from unittest.mock import patch

from test_accounts import (LOGIN, ROOT, ROOT_PROMPT, Qmp, SerialReader, alloc_port,
                           gen_diskimg, inputs, qemu_exe, sign_in, wait_for)
from test_desktop_accounts import click_at, key, screenshot, state
from ref_exfat import Exfat
from ezos_env import ovmf_x64_fd
from tools.build_native_cxx import build


def move(q, serial, x, y):
    _, _, mx, my = state(q, serial)
    while (mx, my) != (x, y):
        dx, dy = max(-24, min(24, x - mx)), max(-24, min(24, y - my))
        q.hmc(f"mouse_move {dx} {dy}")
        mx, my = mx + dx, my + dy
        time.sleep(.035)
    assert state(q, serial)[2:] == (x, y)


def exercise(q, serial, logs, baseline, uefi, resize):
    bootlog = wait_for(serial, 0, lambda s: LOGIN in s)
    if uefi:
        assert "EZEFI:x64 entering i686" in bootlog
    sign_in(q, serial, "root", None, ROOT_PROMPT)
    if uefi:
        inputs(q, serial, "setdrive 13", "FS drive set to 13 (exFAT)", "[root:/] > ")
        inputs(q, serial, "cd /home/root", ROOT_PROMPT)

    def used():
        s = inputs(q, serial, "pmmtest", "result: PASS", ROOT_PROMPT)
        return re.search(r"used after test: (\d+) / (\d+)", s).groups()

    initial = used()
    denied = 77 if baseline else 5
    inputs(q, serial, "exec /CHROMIUM.ELF", f"exited with code {denied}", ROOT_PROMPT)
    q.type_line("desktop")
    time.sleep(3)
    assert state(q, serial)[0] == 0
    w, h, _ = screenshot(q, logs / "desktop.ppm")
    icon = w * 40 // 640
    step = icon + 26 + w * 8 // 640
    taskbar = 32 if h >= 768 else 28 if h >= 400 else 18
    top = h * 10 // 480
    step_y = min(step, (h - taskbar - top) // 4)
    move(q, serial, w * 8 // 640 + step + (icon + 26) // 2,
         top + 3 * step_y + 2 + icon // 2)
    at = serial.size()
    for button in (1, 0, 1, 0):
        q.hmc(f"mouse_button {button}")
        time.sleep(.045)
    wait_for(serial, at, lambda s: "DESKTOP: Chromium native executable started" in s)
    if baseline:
        assert state(q, serial)[0] == 0
    else:
        def window(expected=None):
            for _ in range(8):
                at = serial.size()
                key(q, "f12")
                dump = wait_for(serial, at, lambda s: "[GW] end" in s)
                found = re.search(r"\[GW\] w .*? x=(\d+) y=(\d+) w=(\d+) h=(\d+)", dump)
                if found:
                    rect = tuple(map(int, found.groups()))
                    if expected is None or rect[2:] == expected:
                        return rect
            raise AssertionError((expected, dump))

        x, y, ww, hh = original = window()
        assert ww >= 258 and hh >= 141

        def color(label, wanted, extra=()):
            for _ in range(12):
                w, _, pixels = screenshot(q, logs / f"{label}.ppm")
                points = ((12, 12), (194, 18), (100, 50), (10, 90), (200, 100)) + extra
                rgb = []
                for dx, dy in points:
                    off = ((y + 13 + dy) * w + x + 1 + dx) * 3
                    rgb.append(tuple(pixels[off:off + 3]))
                if all(all(abs(a - b) <= 7 for a, b in zip(p, wanted)) for p in rgb):
                    return
                time.sleep(.2)
            raise AssertionError((label, rgb))

        color("first-frame", (255, 0, 0))
        key(q, "g")
        color("after-key", (0, 255, 0))
        click_at(q, serial, x + 1 + 40, y + 13 + 32)
        color("after-click", (0, 0, 255))
        if resize:
            key(q, "r")
            assert window() == original, "window changed before receiving the new frame"
            color("resize-staged-old-frame", (0, 0, 255))
            key(q, "t")
            # The compositor adds a 2px border and 13px vertical decoration
            # and may pad small windows to its resolution-scaled minimum.
            x, y, ww, hh = window((max(original[2], 352 + 2),
                                   max(original[3], 192 + 13)))
            color("resize-grown", (255, 255, 0), ((330, 176),))
            key(q, "s")
            x, y, ww, hh = window(original[2:])
            color("resize-shrunk", (255, 0, 0))
            key(q, "p")
            assert window()[2:] == original[2:]
        click_at(q, serial, x + ww - 8, y + 6)
        assert state(q, serial)[0] == 0
    at = serial.size()
    key(q, "q")
    wait_for(serial, at, lambda s: ROOT_PROMPT in s)
    if not baseline:
        inputs(q, serial, "cat SURFACE.OK", "focused keyboard and pointer", ROOT_PROMPT)
    assert used() == initial, "surface pages leaked"
    inputs(q, serial, "sync", "Storage sync complete.", ROOT_PROMPT)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--logs", type=Path, required=True)
    p.add_argument("--elf", type=Path)
    p.add_argument("--disk", type=Path, help="test a copy of an existing staged exFAT data disk")
    p.add_argument("--baseline", action="store_true")
    p.add_argument("--resize", action="store_true", help="drive resize keys of the Ozone frame probe")
    p.add_argument("--uefi", action="store_true", help="boot the hybrid USB image via OVMF/xHCI")
    a = p.parse_args()
    if a.disk and a.elf:
        p.error("--disk and --elf are mutually exclusive")
    if a.resize and (a.baseline or not (a.elf or a.disk)):
        p.error("--resize requires the Ozone frame probe and a current image")
    logs = a.logs.resolve()
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="cerulia-desktop-surface-") as tmp:
        work = Path(tmp)
        disk = work / "data.vhd"
        if a.disk:
            shutil.copyfile(a.disk, disk)
        else:
            elf = a.elf or build([ROOT / "tests/desktop_surface_probe.c"], work / "test.elf",
                                 work, clang="clang")
            with patch.object(gen_diskimg, "exfat_files", return_value=[("CHROMIUM.ELF", elf.read_bytes())]):
                gen_diskimg.gen_exfat(disk)
        qp, sp = alloc_port(2)
        cmd = [qemu_exe(), "-m", "128", "-display", "none", "-nic", "none",
               "-serial", f"tcp:127.0.0.1:{sp},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qp},server,nowait"]
        if a.uefi:
            cmd += ["-machine", "q35",
                    "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
                    "-device", "qemu-xhci,id=usb",
                    "-drive", f"if=none,id=boot,format=raw,readonly=on,file={a.image.resolve()}",
                    "-device", "usb-storage,bus=usb.0,port=1,drive=boot,bootindex=1",
                    "-drive", f"if=none,id=data,format=raw,cache=writethrough,file={disk}",
                    "-device", "usb-storage,bus=usb.0,port=2,drive=data"]
        else:
            cmd += ["-machine", "pc", "-drive", f"format=raw,index=0,file={a.image.resolve()},snapshot=on",
                    "-drive", f"format=raw,index=1,file={disk},cache=writethrough"]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        with subprocess.Popen(cmd, cwd=ROOT) as vm:
            serial = None
            try:
                serial, q = SerialReader(sp), Qmp(qp)
                exercise(q, serial, logs, a.baseline, a.uefi, a.resize)
                q.quit()
                assert vm.wait(timeout=20) == 0
            finally:
                if serial:
                    (logs / "desktop.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                    serial.close()
                if vm.poll() is None:
                    vm.kill()
                    vm.wait()
        fs = Exfat(disk)
        if a.baseline:
            assert fs.resolve("/home/root/SURFACE.OK") is None
        else:
            assert fs.read_path("/home/root/SURFACE.OK") == b"focused keyboard and pointer\n"
    print("PASS baseline without surface ABI" if a.baseline else
          "PASS desktop: Ring-3 pixels and keyboard/pointer, close, PMM, no shell authorization")
    if a.resize:
        print("PASS resize: old frame stays visible until commit, expand/shrink pixels, reclaim pending frames")


if __name__ == "__main__":
    main()
