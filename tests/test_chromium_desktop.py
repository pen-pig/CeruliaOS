"""Double-click the real guest shortcut; test absent, invalid and native ELF targets."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import time
from unittest.mock import patch

from test_accounts import (LOGIN, ROOT, ROOT_PROMPT, USER_PROMPT, Qmp, SerialReader,
                           alloc_port, gen_diskimg, image_path, inputs, qemu_exe,
                           sign_in, tool, wait_for)
from test_desktop_accounts import key, screenshot, state
from ref_exfat import Exfat


MISSING = "DESKTOP: native Chromium not installed"
INVALID = "DESKTOP: could not start native Chromium"
STARTED = "DESKTOP: Chromium native executable started"
MARKER = b"Native shortcut executed a test ELF."


def run(q, serial, logs, *, baseline=False):
    def enter():
        q.type_line("desktop")
        time.sleep(3)
        assert state(q, serial)[0] == 0

    def leave(prompt, *, status=False):
        if status:
            key(q, "esc")
            assert state(q, serial)[0] == 0
        mark = serial.size()
        key(q, "q")
        wait_for(serial, mark, lambda s: prompt in s)

    def move_to_icon(w, h):
        # Default theme; index 13 is column 1, row 3 in the shared 4-column grid.
        icon = w * 40 // 640
        step = icon + 26 + w * 8 // 640
        taskbar = 32 if h >= 768 else 28 if h >= 400 else 18
        top = h * 10 // 480
        step_y = min(step, (h - taskbar - top) // 4)
        x = w * 8 // 640 + step + (icon + 26) // 2
        y = top + 3 * step_y + 2 + icon // 2
        _, _, mx, my = state(q, serial)
        while (mx, my) != (x, y):
            dx, dy = max(-24, min(24, x - mx)), max(-24, min(24, y - my))
            q.hmc(f"mouse_move {dx} {dy}")
            mx, my = mx + dx, my + dy
            time.sleep(.035)
        assert state(q, serial)[2:] == (x, y)

    def shortcut(label, expected, windows, *, single_check=False):
        w, h, _ = screenshot(q, logs / f"{label}-desktop.ppm")
        move_to_icon(w, h)
        if single_check:
            q.hmc("mouse_button 1")
            time.sleep(.04)
            q.hmc("mouse_button 0")
            time.sleep(.5)
            assert state(q, serial)[0] == 0, "single click launched Chromium"
        mark = serial.size()
        for b in (1, 0, 1, 0):
            q.hmc(f"mouse_button {b}")
            time.sleep(.045)
        if baseline:
            time.sleep(.65)
            assert state(q, serial)[0] == 0 and "Chromium" not in serial.tail_from(mark)
            return
        wait_for(serial, mark, lambda s: expected in s)
        assert state(q, serial)[0] == windows
        if windows:
            screenshot(q, logs / f"{label}-status.ppm")

    wait_for(serial, 0, lambda s: LOGIN in s)
    sign_in(q, serial, "root", None, ROOT_PROMPT)
    enter()
    shortcut("missing", MISSING, 1, single_check=True)
    leave(ROOT_PROMPT, status=not baseline)
    if baseline:
        return
    inputs(q, serial, "cp /BAD.ELF /CHROMIUM.ELF", "Copied.", ROOT_PROMPT)
    enter()
    shortcut("invalid", INVALID, 1)
    leave(ROOT_PROMPT, status=True)
    inputs(q, serial, "rm /CHROMIUM.ELF", ROOT_PROMPT)
    inputs(q, serial, "cp /PROBE.ELF /CHROMIUM.ELF", "Copied.", ROOT_PROMPT)
    enter()
    shortcut("root-start", STARTED, 0)
    leave(ROOT_PROMPT)
    reply = inputs(q, serial, "cat /home/root/CHROM.OK", MARKER.decode(), ROOT_PROMPT)
    assert "fault" not in reply.lower()

    sign_in(q, serial, "su user", None, USER_PROMPT)
    enter()
    shortcut("confined", MISSING, 1)
    leave(USER_PROMPT, status=True)
    # The default user's home is created on their first sign-in.
    sign_in(q, serial, "su root", None, ROOT_PROMPT)
    inputs(q, serial, "cp /PROBE.ELF /home/user/STAGED.ELF", "Copied.", ROOT_PROMPT)
    sign_in(q, serial, "su user", None, USER_PROMPT)
    inputs(q, serial, "cp STAGED.ELF CHROMIUM.ELF", "Copied.", USER_PROMPT)
    enter()
    shortcut("user-start", STARTED, 0)
    leave(USER_PROMPT)
    inputs(q, serial, "cat CHROM.OK", MARKER.decode(), USER_PROMPT)
    inputs(q, serial, "su root", ROOT_PROMPT)
    q.type_line("shutdown")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path)
    parser.add_argument("--logs", type=Path, required=True)
    parser.add_argument("--baseline", action="store_true", help="expect the old desktop without the shortcut")
    a = parser.parse_args()
    a.logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="cerulia-chromium-desktop-") as tmp:
        disk, elf = Path(tmp) / "data.vhd", Path(tmp) / "probe.elf"
        nasm = [tool("nasm"), "-f", "bin", "-o", str(elf),
                str(Path(__file__).resolve().with_name("chromium_desktop_probe.asm"))]
        print("command:", subprocess.list2cmdline(nasm), flush=True)
        subprocess.run(nasm, check=True)
        with patch.object(gen_diskimg, "exfat_files", return_value=[
                ("PROBE.ELF", elf.read_bytes()), ("BAD.ELF", b"not a Cerulia executable")]):
            gen_diskimg.gen_exfat(disk)
        image = a.image.resolve() if a.image else image_path()
        qp, sp = alloc_port(2)
        cmd = [qemu_exe(), "-machine", "pc", "-m", "128", "-display", "none", "-nic", "none",
               "-drive", f"format=raw,index=0,file={image},snapshot=on",
               "-drive", f"format=raw,index=1,file={disk},cache=writethrough",
               "-serial", f"tcp:127.0.0.1:{sp},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qp},server,nowait"]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        with subprocess.Popen(cmd, cwd=ROOT) as vm:
            serial = None
            try:
                serial = SerialReader(sp)
                q = Qmp(qp)
                run(q, serial, a.logs, baseline=a.baseline)
                if a.baseline:
                    q.type_line("shutdown")
                assert vm.wait(timeout=20) == 0
            finally:
                if serial:
                    (a.logs / "desktop.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                    serial.close()
                if vm.poll() is None:
                    vm.kill()
                    vm.wait(timeout=5)
        volume = Exfat(disk)
        for home in ("root", "user"):
            path = f"/home/{home}/CHROM.OK"
            if a.baseline:
                assert volume.resolve(path) is None
            else:
                assert volume.read_path(path) == MARKER
    print("PASS baseline: no shortcut" if a.baseline else
          "PASS Chromium desktop: missing/invalid targets and native ELF launch as root and user", flush=True)


if __name__ == "__main__":
    main()
