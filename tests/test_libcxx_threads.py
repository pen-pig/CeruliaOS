"""Exercise native libc++/V8 support in BIOS/UEFI and check PMM reclamation."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
from unittest.mock import patch

from test_accounts import (LOGIN, ROOT, ROOT_PROMPT, Qmp, SerialReader, alloc_port,
                           gen_diskimg, inputs, qemu_exe, sign_in, wait_for)
from ezos_env import ovmf_x64_fd


def run(elf, image, logs, uefi, kind, baseline, snapshot=None, icu_data=None):
    program, success = {
        "libcxx": ("STDTHRD.ELF", "NATIVE LIBCXX THREADS PASS"),
        "poll": ("POLL.ELF", "CERULIA POLL PASS"),
        "events": ("EVENTS.ELF", "CERULIA PUMP EVENTS PASS"),
        "v8": ("V8SYNC.ELF", "NATIVE V8 LIBBASE SYNC PASS"),
        "v8-thread": ("V8THRD.ELF", "NATIVE V8 THREAD PLATFORM PASS"),
        "v8-startup": ("V8START.ELF", "NATIVE V8 STARTUP PLATFORM PASS"),
        "v8-shell": ("V8SHELL.ELF", '{"sum":15,"map":42}'),
    }[kind]
    with tempfile.TemporaryDirectory(prefix="cerulia-libcxx-") as location:
        disk = Path(location) / "native.vhd"
        contents = [(program, elf.read_bytes())]
        if kind == "events":
            data = icu_data.read_bytes() if icu_data else bytes(range(256)) * 512 + b"end"
            if len(data) <= 65536:
                raise ValueError("expected an asset larger than the kernel fd buffer")
            contents += [("icudtl.dat", data), ("EMPTY.BIN", b"")]
            checksum = 2166136261
            for byte in data:
                checksum = ((checksum ^ byte) * 16777619) & 0xffffffff
        if kind == "v8-startup":
            contents += [("locales/zh-CN.pak", bytes((i ^ (i >> 8) ^ 0x56) & 255 for i in range(8193))),
                         ("EMPTY.BIN", b"")]
        if snapshot:
            contents.append(("V8DATA.BIN", snapshot.read_bytes()))
        with patch.object(gen_diskimg, "exfat_files", return_value=contents):
            contiguous = {program, "V8DATA.BIN"} if kind == "v8-shell" else ()
            if kind == "events" and icu_data:
                contiguous = {program, "icudtl.dat"}
            gen_diskimg.gen_exfat(disk, contiguous=contiguous)
        qmp, com = alloc_port(2)
        cmd = [qemu_exe(), "-m", "1024" if icu_data else "128", "-nic", "none", "-display", "none",
               "-rtc", "base=2026-12-05T00:00:00,clock=vm",
               "-serial", f"tcp:127.0.0.1:{com},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qmp},server,nowait"]
        if kind == "events":
            # Limit only the host translator cache, not guest RAM. A second
            # 1 GiB allocation can fail on Windows during a Chromium build.
            cmd += ["-accel", "tcg,tb-size=64", "-cpu", "max"]  # expose RDRAND
        if uefi:
            cmd += ["-machine", "q35",
                    "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_x64_fd()}",
                    "-device", "qemu-xhci,id=usb",
                    "-drive", f"if=none,id=boot,format=raw,readonly=on,file={image}",
                    "-device", "usb-storage,bus=usb.0,port=1,drive=boot,bootindex=1",
                    "-drive", f"if=none,id=data,format=raw,file={disk}",
                    "-device", "usb-storage,bus=usb.0,port=2,drive=data"]
        else:
            cmd += ["-machine", "pc", "-drive", f"format=raw,index=0,file={image},snapshot=on",
                    "-drive", f"format=raw,index=1,file={disk}"]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        with subprocess.Popen(cmd, cwd=ROOT) as vm:
            serial = None
            try:
                serial, q = SerialReader(com), Qmp(qmp)
                boot = wait_for(serial, 0, lambda s: LOGIN in s)
                if uefi:
                    assert "EZEFI:x64 entering i686" in boot
                sign_in(q, serial, "root", None, ROOT_PROMPT)
                if uefi:
                    inputs(q, serial, "setdrive 13", "FS drive set to 13 (exFAT)", "[root:/] > ")
                    inputs(q, serial, "cd /home/root", ROOT_PROMPT)

                def pmm():
                    raw = inputs(q, serial, "pmmtest", "result: PASS", ROOT_PROMPT)
                    return re.search(r"used after test: (\d+) / (\d+)", raw).groups()

                before = pmm()
                if icu_data:
                    assert int(before[1]) >= 850 * 256, "extended PMM not active"
                marker = re.compile(rf"(?m)^exec: /{re.escape(program)} exited with code (\d+)\r?$")
                for _ in range(1 if baseline else 3):
                    at = serial.size()
                    q.type_line(f"exec /{program}" + (" /V8DATA.BIN" if kind == "v8-shell" else ""))
                    result = wait_for(serial, at, lambda s: marker.search(s))
                    if baseline:
                        assert marker.search(result)[1] == "77" and success not in result, result
                    else:
                        assert marker.search(result)[1] == "0" and success in result, result
                        if kind == "events":
                            assert f"ASSET HASH {checksum:08x}" in result, result
                        if snapshot and kind == "v8-startup":
                            assert "VERSION CHECK PASS" in result, result
                    wait_for(serial, at, lambda s: ROOT_PROMPT in s)
                    assert pmm() == before, "native test leaked physical pages"
                q.quit()
                assert vm.wait(timeout=20) == 0
            finally:
                if serial is not None:
                    (logs / ("uefi.log" if uefi else "bios.log")).write_text(
                        serial.snapshot(), encoding="utf-8")
                    serial.close()
                if vm.poll() is None:
                    vm.kill()
                    vm.wait()
    note = " rejects missing stack ABI" if baseline else " and PMM reclamation"
    print(f"PASS {kind}{note}", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--usb-image", type=Path)
    p.add_argument("--logs", type=Path, required=True)
    kind = p.add_mutually_exclusive_group()
    kind.add_argument("--poll", action="store_true", help="check poll on eventfd-backed epoll queues")
    kind.add_argument("--events", action="store_true", help="check Chromium pump wakeups in the guest")
    kind.add_argument("--v8", action="store_true", help="run the pinned V8 libbase synchronization ELF")
    kind.add_argument("--v8-thread", action="store_true", help="run V8's native Thread/Semaphore/stack probe")
    kind.add_argument("--v8-startup", action="store_true", help="run V8's native clock/asset startup probe")
    kind.add_argument("--v8-shell", action="store_true", help="require an actual modern V8 script result")
    p.add_argument("--baseline", action="store_true", help="expect graceful rejection on the older kernel")
    p.add_argument("--snapshot", type=Path, help="require the V8 API check with this pinned startup asset")
    p.add_argument("--icu-data", type=Path, help="read the GN icudtl.dat from the guest data disk")
    a = p.parse_args()
    if a.icu_data and not a.events:
        p.error("--icu-data requires --events")
    a.logs.mkdir(parents=True, exist_ok=True)
    target = "v8-startup" if a.v8_startup else "v8-thread" if a.v8_thread else "v8" if a.v8 else "libcxx"
    if a.poll:
        target = "poll"
    if a.events:
        target = "events"
    if a.v8_shell:
        target = "v8-shell"
        if not a.snapshot:
            p.error("--v8-shell requires its matching trusted --snapshot")
    if a.baseline and not a.v8_thread:
        p.error("--baseline requires --v8-thread")
    if a.snapshot and not (a.v8_startup or a.v8_shell):
        p.error("--snapshot requires --v8-startup or --v8-shell")
    run(a.elf.resolve(), a.image.resolve(), a.logs.resolve(), False, target, a.baseline, a.snapshot, a.icu_data)
    if a.usb_image:
        run(a.elf.resolve(), a.usb_image.resolve(), a.logs.resolve(), True, target, a.baseline, a.snapshot, a.icu_data)


if __name__ == "__main__":
    main()
