"""Boot QEMU and verify Ring-3 VM, IPC, FPU, ELF TLS, threads and sync."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from ezos_env import qemu_exe, tool
from ezos_qemu import alloc_port, image_path
from test_foundation import wait_for
from test_nvme import Qmp, SerialReader
from tools import gen_diskimg
from tools.build_native_cxx import build as build_native_cxx

PROFILES = {"qemu32": 7, "pentium3": 3, "pentium2": 1}


def corrupt_tls(src):
    """Corrupt only program headers; all cases must be rejected before mapping."""
    offset = struct.unpack_from("<I", src, 28)[0]
    size, count = struct.unpack_from("<HH", src, 42)
    entries = [offset + n * size for n in range(count)]
    tls, = [p for p in entries if struct.unpack_from("<I", src, p)[0] == 7]
    if not struct.unpack_from("<I", src, tls + 16)[0]:
        raise AssertionError("expected a non-empty TLS file image")
    for name, target, value in (("TLSBAD.ELF", tls + 4, len(src)),
                                ("TLSALGN.ELF", tls + 28, 3),
                                ("TLSSIZE.ELF", tls + 20, 0x10001),
                                ("TLSDUP.ELF", entries[0], 7)):
        image = bytearray(src)
        if name == "TLSDUP.ELF":
            # Place a second *valid* PT_TLS before the real one; only
            # header validation matters for this invalid image.
            image[target:target + size] = src[tls:tls + size]
        else:
            struct.pack_into("<I", image, target, value)
        yield name, bytes(image)


def make_disk(work, cpu, caps, ipc=False, threads=False, elf_tls=False, sync=False,
              large_exec=False, wide_elf=False, cxx=False):
    files = list(gen_diskimg.exfat_files())

    def add(fixture, name, *defines):
        binary = work / name
        source = Path(__file__).with_name(fixture)
        cmd = [tool("nasm"), "-f", "bin", *defines, "-o", str(binary), str(source)]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        subprocess.run(cmd, check=True)
        files.append((name, binary.read_bytes()))

    def build_c(fixture, name, *extra, link=()):
        obj, elf = work / (name + ".o"), work / name
        commands = [
            [tool("cc"), "-m32", "-march=i686", "-ffreestanding", "-fno-pic", "-fno-pie",
             "-fno-stack-protector", "-Os", *extra, "-I", str(ROOT / "user"), "-c",
             str(Path(__file__).with_name(fixture)), "-o", str(obj)],
            [tool("ld"), "-m", "elf_i386", *link, "-T", str(ROOT / "user/user.ld"),
             "-o", str(elf), str(obj)],
        ]
        for cmd in commands:
            print("command:", subprocess.list2cmdline(cmd), flush=True)
            subprocess.run(cmd, check=True)
        binary = elf.read_bytes()
        files.append((name, binary))
        return binary

    if cxx:
        elf = build_native_cxx([Path(__file__).with_name("runtime_cxx_probe.cpp")],
                               work / "NATIVECX.ELF", work)
        files.append((elf.name, elf.read_bytes()))
    elif wide_elf:
        opt = ("-fno-exceptions", "-fno-rtti", "-ftls-model=local-exec")
        high = ("--defsym=__cerulia_image_base=0x10000000",)
        valid = build_c("runtime_wide_elf_probe.cpp", "WIDE.ELF", *opt, link=high)
        build_c("runtime_wide_elf_probe.cpp", "FRAG.ELF", *opt, "-DWIDE_FRAG_FORK", link=high)
        build_c("runtime_wide_elf_probe.cpp", "NORUN.ELF", *opt, "-DWIDE_FRAG_LOAD", link=high)
        build_c("runtime_wide_elf_probe.cpp", "WIDERO.ELF", *opt, "-DWIDE_WRITE_TEXT", link=high)
        phoff = struct.unpack_from("<I", valid, 28)[0]
        phbytes, count = struct.unpack_from("<HH", valid, 42)
        headers = [phoff + i * phbytes for i in range(count)]
        data, = [p for p in headers if struct.unpack_from("<I", valid, p)[0] == 1 and
                 struct.unpack_from("<I", valid, p + 20)[0] > 0x800000]
        tls, = [p for p in headers if struct.unpack_from("<I", valid, p)[0] == 7]
        bad = bytearray(valid)
        struct.pack_into("<I", bad, data + 8, 0x3ffff000)
        files.append(("WIDEEND.ELF", bytes(bad)))
        bad = bytearray(valid)
        struct.pack_into("<I", bad, 24, struct.unpack_from("<I", valid, data + 8)[0])
        files.append(("WIDEENT.ELF", bytes(bad)))
        bad = bytearray(valid)
        struct.pack_into("<I", bad, tls, 3)
        files.append(("WIDEDYN.ELF", bytes(bad)))
        bad = bytearray(valid)
        # Fits the virtual window but cannot be physically backed by the
        # 128 MiB guest after its first PT_LOAD has already been staged.
        struct.pack_into("<I", bad, data + 20, 0x08000000)
        files.append(("WIDEOUT.ELF", bytes(bad)))
    elif large_exec:
        add("runtime_exec_large.asm", "BIGELF.ELF")
        bad = bytearray(files[-1][1])
        assert len(bad) > 65536
        bad[0] = 0
        files.append(("BADBIG.ELF", bytes(bad)))
        add("runtime_exec_large.asm", "REUSE.ELF", "-DREUSE_FILE_PAGE")
        add("runtime_exec_large.asm", "BADOOM.ELF", "-DFAIL_AFTER_CODE")
        add("runtime_exec_large.asm", "NOCHAIN.ELF", "-DNO_FAT_CHAIN")
    elif sync:
        build_c("runtime_sync_probe.cpp", "SYNC.ELF", "-fno-exceptions", "-fno-rtti")
    elif elf_tls:
        program = build_c("runtime_elf_tls_probe.c", "ELFTLS.ELF", "-ftls-model=local-exec")
        build_c("runtime_elf_tls_probe.c", "TLSZERO.ELF", "-ftls-model=local-exec", "-DTLS_ZERO_ONLY")
        build_c("runtime_elf_tls_probe.c", "TLSCPP.ELF", "-x", "c++", "-fno-exceptions",
                "-fno-rtti", "-ftls-model=local-exec")
        files.extend(corrupt_tls(program))
    elif threads:
        add("runtime_thread_probe.asm", "THREAD.ELF")
        add("runtime_thread_probe.asm", "THDROP.ELF", "-DEND_GROUP=1")
        add("runtime_thread_probe.asm", "THFAULT.ELF", "-DEND_GROUP=2")
        build_c("runtime_thread_c_probe.c", "CWORK.ELF")
    elif ipc:
        add("runtime_ipc_probe.asm", "IPCTLS.ELF")
        add("runtime_ipc_probe.asm", "IPCFAULT.ELF", "-DCHILD_FAULT")
    else:
        add("runtime_fpu_probe.asm", "SIMD.ELF", f"-DEXPECT_CAPS={caps}")
        if caps & 2:
            add("runtime_fpu_probe.asm", "FPFAIL.ELF", f"-DEXPECT_CAPS={caps}", "-DSIMD_FAULT")
        if cpu == "qemu32":
            for case, name in enumerate(("VM.ELF", "VMRO.ELF", "VMUNMAP.ELF",
                                         "VMDROP.ELF", "VMLARGE.ELF")):
                add("runtime_vm_probe.asm", name, f"-DVM_CASE={case}")
    disk = work / "data.vhd"
    with patch.object(gen_diskimg, "exfat_files", return_value=files):
        if large_exec:
            gen_diskimg.gen_exfat(disk, contiguous={"NOCHAIN.ELF"},
                                  valid_lengths={"NOCHAIN.ELF": len(files[-1][1]) - 4})
        else:
            gen_diskimg.gen_exfat(disk)
    return disk


def run_cpu(cpu, caps, image, log_dir, ipc=False, threads=False, elf_tls=False,
            sync=False, large_exec=False, wide_elf=False, cxx=False):
    with tempfile.TemporaryDirectory(prefix="cerulia-fpu-") as tmp:
        disk = make_disk(Path(tmp), cpu, caps, ipc, threads, elf_tls, sync, large_exec, wide_elf, cxx)
        qmp_port, serial_port = alloc_port(2)
        # With 68 MiB the admitted pool is just under 10 MiB. A 5 MiB
        # executable fits once but not as two independent physical copies.
        ram = "68" if large_exec else "128"
        cmd = [qemu_exe(), "-machine", "pc", "-cpu", cpu, "-m", ram, "-display", "none",
               "-nic", "none", "-icount", "shift=3,align=off,sleep=off", "-no-reboot",
               "-drive", f"format=raw,index=0,file={image},snapshot=on",
               "-drive", f"format=raw,index=1,file={disk}",
               "-serial", f"tcp:127.0.0.1:{serial_port},server,wait",
               "-qmp", f"tcp:127.0.0.1:{qmp_port},server,nowait"]
        print("command:", subprocess.list2cmdline(cmd), flush=True)
        serial = None
        with subprocess.Popen(cmd, cwd=ROOT) as vm:
            try:
                serial = SerialReader(serial_port)
                q = Qmp(qmp_port)
                wait_for(serial, 0, lambda s: "Login: " in s)
                assert "SELFTEST: all subsystem checks passed" in serial.snapshot()
                # Data-disk test binaries live outside /home/user. The root
                # shell can open them, but exec still runs them in Ring 3.
                q.type_line("root")
                wait_for(serial, 0, lambda s: "[root:/home/root] > " in s)

                def exec_guest(name, args=""):
                    start = serial.size()
                    q.type_line("exec /" + name + args)
                    done = re.compile(rf"exec: /{re.escape(name)}(?: exited with code \d+|: [^\r\n]+)[\r\n]")
                    return wait_for(serial, start, done.search)

                def pmm_usage():
                    start = serial.size()
                    q.type_line("pmmtest")
                    output = wait_for(serial, start, lambda s: "result: PASS" in s)
                    match = re.search(r"used after test: (\d+) / (\d+)", output)
                    assert match, output
                    return tuple(map(int, match.groups()))

                if cxx:
                    before = pmm_usage()
                    for _ in range(2):
                        output = exec_guest("NATIVECX.ELF", " q")
                        assert output.count("NATIVE CXX PASS") == 1 and "exited with code 0" in output, output
                    assert pmm_usage() == before
                    print(f"PASS freestanding C++: startup and exit hooks, atomic local static, "
                          f"worker TLS destructors and VM-backed heap ({before[0]}/{before[1]} pages)", flush=True)
                elif wide_elf:
                    before = pmm_usage()
                    output = exec_guest("FRAG.ELF")
                    assert output.count("WIDE ELF PASS") == 2 and "exited with code 0" in output, output
                    output = exec_guest("NORUN.ELF")
                    assert output.count("WIDE ELF PASS") == 1 and "exited with code 0" in output, output
                    for _ in range(2):
                        output = exec_guest("WIDE.ELF")
                        assert output.count("WIDE ELF PASS") == 2 and "exited with code 0" in output, output
                    output = exec_guest("WIDERO.ELF")
                    assert ("WIDE TEXT READY" in output and "User process fault: #PF" in output and
                            "exited with code 142" in output), output
                    for name, reason in (("WIDEEND.ELF", "segment outside user image area"),
                                         ("WIDEENT.ELF", "entry not in an executable segment"),
                                         ("WIDEDYN.ELF", "dynamic ELF not supported"),
                                         ("WIDEOUT.ELF", "out of physical pages")):
                        output = exec_guest(name)
                        assert f"exec: /{name}: {reason}" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print(f"PASS wide ELF: link at 256 MiB, 64 MiB image, 32 MiB fragmented fork, TLS/worker, "
                          f"RO and invalid ELF cleanup ({before[0]}/{before[1]} pages)", flush=True)
                elif large_exec:
                    before = pmm_usage()
                    assert before[1] < 10 * 256, before
                    for _ in range(2):
                        bad = exec_guest("BADBIG.ELF")
                        assert "exec: /BADBIG.ELF: bad ELF magic" in bad, bad
                        output = exec_guest("BIGELF.ELF")
                        assert "LARGE EXEC PASS" in output and "exited with code 0" in output, output
                        output = exec_guest("REUSE.ELF")
                        assert "LARGE EXEC PASS" in output and "exited with code 0" in output, output
                        assert "out of physical pages" in exec_guest("BADOOM.ELF")
                        assert pmm_usage() == before
                    output = exec_guest("NOCHAIN.ELF")
                    assert "LARGE EXEC PASS" in output and "exited with code 0" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print(f"PASS disk exec: >96 KiB FAT-chained ELF, 5 MiB exFAT NoFatChain and zero VDL tail, rollback "
                          f"({before[0]}/{before[1]} pages)", flush=True)
                elif sync:
                    before = pmm_usage()
                    for _ in range(3):
                        output = exec_guest("SYNC.ELF")
                        assert "NATIVE SYNC PASS" in output and "exited with code 0" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print(f"PASS native sync: wake-one/count, key isolation, monotonic timeout, "
                          f"C++ mutex and condition-variable contention ({before[0]}/{before[1]} pages)",
                          flush=True)
                elif elf_tls:
                    before = pmm_usage()
                    for name in ("ELFTLS.ELF", "TLSZERO.ELF", "TLSCPP.ELF", "ELFTLS.ELF"):
                        output = exec_guest(name)
                        assert output.count("ELF TLS PASS") == 2, output
                        assert "exited with code 0" in output, output
                    for name, reason in (("TLSBAD.ELF", "PT_TLS file range outside file"),
                                         ("TLSALGN.ELF", "unsupported PT_TLS alignment"),
                                         ("TLSSIZE.ELF", "invalid PT_TLS size"),
                                         ("TLSDUP.ELF", "multiple PT_TLS headers")):
                        output = exec_guest(name)
                        assert f"exec: /{name}: {reason}" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print(f"PASS ELF TLS: .tdata/.tbss, aligned GS local-exec, worker stack reuse, "
                          f"fork snapshot, invalid headers and PMM cleanup ({before[0]}/{before[1]} pages)",
                          flush=True)
                elif threads:
                    before = pmm_usage()
                    for _ in range(9):  # more canceled waits than available task slots
                        output = exec_guest("THDROP.ELF")
                        assert "THREAD GROUP READY" in output and "exited with code 0" in output, output
                    output = exec_guest("THFAULT.ELF")
                    assert "THREAD GROUP READY" in output and "exited with code 134" in output, output
                    for _ in range(2):
                        output = exec_guest("THREAD.ELF")
                        assert "THREAD PASS" in output and "exited with code 0" in output, output
                        assert "User process fault: #UD" in output and "THREAD FORBIDDEN IO" not in output, output
                    output = exec_guest("CWORK.ELF")
                    assert "C THREAD PASS" in output and "exited with code 0" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print(f"PASS threads: same address space, stack/TID, TLS, private word wait, "
                          f"join/fault, group cancellation, C entry and PMM cleanup "
                          f"({before[0]}/{before[1]} pages)", flush=True)
                elif ipc:
                    before = pmm_usage()
                    for name in ("IPCTLS.ELF", "IPCFAULT.ELF"):
                        output = exec_guest(name)
                        assert "IPC CHILD PASS" in output and "IPC TLS PASS" in output, output
                        assert "exited with code 0" in output, output
                        if name == "IPCFAULT.ELF":
                            assert "User process fault: #UD" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print("PASS shared VM: wait/wake/timeout, permissions, GS TLS and fork/exit cleanup",
                          flush=True)
                else:
                    if caps & 2:
                        output = exec_guest("FPFAIL.ELF")
                        assert "User process fault: #UD" in output and "exited with code 134" in output, output
                    for _ in range(2):  # reuse slots after both a fault and normal exit
                        output = exec_guest("SIMD.ELF")
                        assert "FPU RUNTIME PASS" in output and "exited with code 0" in output, output
                        assert output.index("FPU CHILD RAN") < output.index("FPU PARENT RESUMED"), output
                if cpu == "qemu32" and not (ipc or threads or elf_tls or sync or large_exec or wide_elf or cxx):
                    before = pmm_usage()
                    assert before[1] >= 8192, before  # >=32 MiB admitted on BIOS 128 MiB
                    for name in ("VMRO.ELF", "VMUNMAP.ELF"):
                        output = exec_guest(name)
                        assert "VM FAULT READY" in output and "User process fault: #PF" in output, output
                        assert "exited with code 142" in output, output
                    for name in ["VM.ELF", "VMLARGE.ELF"] + ["VMDROP.ELF"] * 4:
                        output = exec_guest(name)
                        assert "VM RUNTIME PASS" in output and "exited with code 0" in output, output
                        if name == "VMLARGE.ELF":
                            assert "VM SCATTER PASS" in output, output
                    after = pmm_usage()
                    assert after == before, (before, after)
                    print("PASS anonymous VM: 12 MiB private fork, 64 MiB non-contiguous backing, "
                          "failed fork rollback, RO/unmap faults "
                          f"and no PMM leaks ({before[0]}/{before[1]} pages)", flush=True)
                q.quit()
                vm.wait(timeout=5)
            finally:
                if vm.poll() is None:
                    vm.kill()
                if serial is not None:
                    if log_dir:
                        log_dir.mkdir(parents=True, exist_ok=True)
                        mode = ("-cxx" if cxx else "-wide" if wide_elf else "-exec" if large_exec else "-sync" if sync else "-elf-tls" if elf_tls
                                else "-threads" if threads else "-ipc" if ipc else "")
                        (log_dir / f"{cpu}{mode}.serial.log").write_text(serial.snapshot(), encoding="utf-8")
                    serial.close()
    if not (ipc or threads or elf_tls or sync or large_exec or wide_elf or cxx):
        print(f"PASS {cpu}: capabilities={caps | 0x1FFF8}, fresh/slot reuse, fork, PIT preemption"
              + (", slot reuse after fault with dirty XMM" if caps & 2 else ""), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path)
    parser.add_argument("--log-dir", type=Path)
    parser.add_argument("--cpu", choices=PROFILES, action="append")
    suite = parser.add_mutually_exclusive_group()
    suite.add_argument("--ipc-only", action="store_true")
    suite.add_argument("--thread-only", action="store_true")
    suite.add_argument("--elf-tls-only", action="store_true")
    suite.add_argument("--sync-only", action="store_true")
    suite.add_argument("--exec-size-only", action="store_true")
    suite.add_argument("--wide-elf-only", action="store_true")
    suite.add_argument("--cxx-only", action="store_true")
    args = parser.parse_args()
    image = str(args.image.resolve()) if args.image else image_path()
    focused = (args.ipc_only or args.thread_only or args.elf_tls_only or args.sync_only
               or args.exec_size_only or args.wide_elf_only or args.cxx_only)
    full = not focused and "qemu32" in (args.cpu or PROFILES)
    if not focused:
        for cpu in args.cpu or PROFILES:
            run_cpu(cpu, PROFILES[cpu], image, args.log_dir)
    if args.ipc_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, ipc=True)
    if args.thread_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, threads=True)
    if args.elf_tls_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, elf_tls=True)
    if args.sync_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, sync=True)
    if args.exec_size_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, large_exec=True)
    if args.wide_elf_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, wide_elf=True)
    if args.cxx_only or full:
        run_cpu("qemu32", PROFILES["qemu32"], image, args.log_dir, cxx=True)
