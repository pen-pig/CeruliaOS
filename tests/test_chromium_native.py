"""Exercise the real build contract and disk packaging without shipping a fake Chromium."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from ref_exfat import Exfat

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build_chromium_native as native
import configure_chromium_native as configure


CONFIG = 'target_os = "cerulia"\ntarget_cpu = "x86"\nis_component_build = false\n'


def make_elf(note=True, interpreter=False):
    # Header-only unit fixture; never launched. The QEMU integration test
    # uses instead a real Cerulia window probe compiled with the test note.
    data = bytearray(512)
    base, pos = 0x10000000, 256
    data[:7] = b"\x7fELF\x01\x01\x01"
    struct.pack_into("<HHIIIIIHHHHHH", data, 16, 2, 3, 1, base + 172, 52, 0, 0,
                     52, 32, 2, 0, 0, 0)
    struct.pack_into("<8I", data, 52, 1, 0, base, base, 512, 512, 5, 4096)
    struct.pack_into("<8I", data, 84, 3 if interpreter else 4, pos, base + pos, 0,
                     40, 40, 4, 4)
    struct.pack_into("<III", data, pos, len(native.NOTE_NAME), len(native.NOTE_DESC),
                     native.NOTE_TYPE if note else 0)
    data[pos + 12:pos + 20] = native.NOTE_NAME
    data[pos + 20:pos + 37] = native.NOTE_DESC
    return bytes(data)


class ChromiumBuildTests(unittest.TestCase):
    def test_chrome_parallelism_is_opt_in(self):
        with patch.dict(native.os.environ), patch.object(native.subprocess, "run") as run:
            native.os.environ.pop("EZOS_CHROMIUM_JOBS", None)
            native.build_command("out/Cerulia", "ninja")
            self.assertEqual(run.call_args.args[0][-2:], ["-j1", "chrome"])
            native.os.environ["EZOS_CHROMIUM_JOBS"] = "8"
            native.build_command("out/Cerulia", "ninja")
            self.assertEqual(run.call_args.args[0][-2:], ["-j8", "chrome"])
            for bad in ("0", "-1", "8 chrome", ""):
                native.os.environ["EZOS_CHROMIUM_JOBS"] = bad
                with self.assertRaisesRegex(ValueError, "positive integer"):
                    native.build_command("out/Cerulia", "ninja")
            self.assertEqual(run.call_count, 2)

    def test_dry_run_checks_graph_without_packaging(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "args.gn").write_text(CONFIG, encoding="ascii")
            (d / "build.ninja").touch()
            argv = ["build_chromium_native", "--build-dir", str(d), "--ninja", "ninja",
                    "--dry-run", "--out-dir", str(d / "package")]
            with patch.object(sys, "argv", argv), patch.object(native.subprocess, "run") as run:
                self.assertEqual(native.main(), 0)
                self.assertEqual(run.call_args.args[0][-2:], ["-n", "chrome"])
                self.assertFalse((d / "package").exists())

    def test_checkout_check_never_applies_or_generates(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)
            cases = [(False, False), (True, True)]
            for prepared, reverse in cases:
                marker = src / "out/Cerulia/cerulia-ozone.patch"
                if prepared:
                    marker.parent.mkdir(parents=True)
                    marker.write_bytes(b"saved patch")
                with patch.object(configure, "check_revision"), patch.object(configure, "inputs"), \
                     patch.object(configure.ozone, "read_inputs"), \
                     patch.object(configure.ozone, "make_changes"), \
                     patch.object(configure.ozone, "make_diff", return_value="fixture patch"), \
                     patch.object(configure, "git_apply") as apply, \
                     patch.object(configure, "generate") as generate:
                    configure.prepare(src, "check")
                    self.assertTrue(apply.call_args_list)
                    self.assertTrue(all(c.args[2] == reverse and c.kwargs == {"check": True}
                                        for c in apply.call_args_list))
                    generate.assert_not_called()
                self.assertEqual(marker.exists(), prepared)

    @unittest.skipUnless(sys.platform.startswith("linux"), "WSL graph uses absolute Linux paths")
    def test_resume_sdk_after_temp_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp, patch.dict(configure.os.environ, CERULIA_SDK=""):
            src = Path(tmp)
            llvm = src / "third_party/llvm-build/Release+Asserts/bin"
            llvm.mkdir(parents=True)
            out = src / "out/Cerulia"
            out.mkdir(parents=True)
            sdk = src / "persistent sdk"
            for name in ("include/runtime_abi.h", "include/__external_threading", "lib/start.o", "lib/c.a",
                         "lib/crt.a", "lib/compiler_rt.a", "lib/user.ld"):
                (sdk / name).parent.mkdir(parents=True, exist_ok=True)
                (sdk / name).touch()
            (sdk / "bin").mkdir()
            for path in [sdk / "bin" / n for n in ("cc", "c++", "link")] + [
                llvm / n for n in ("clang", "clang++", "ld.lld")
            ]:
                path.touch(mode=0o755)
            for name in ("x86-linux-musl", "generic-musl", "x86-linux-any", "any-linux-any"):
                (sdk / "headers" / name).mkdir(parents=True)
            (sdk / "bin/header-path").write_text(str(sdk / "headers") + "\n")
            (sdk / "bin/llvm-path").write_text(str(llvm) + "\n")
            graph = out / "toolchain.ninja"
            graph.write_text(f'  command = "{sdk}/bin/cc" -c input.c\n'
                             f'  command =  "{sdk}/bin/c++" -c input.cc\n'
                             f'  command = "python3" "wrapper.py" -- "{sdk}/bin/link" -o app\n')
            self.assertEqual(configure.graph_sdk(src), sdk)
            with patch.dict(configure.os.environ, CERULIA_SDK=str(src / "temp/stale")):
                with self.assertRaisesRegex(ValueError, "Graph uses"):
                    configure.graph_sdk(src)
            (sdk / "headers/generic-musl").rmdir()
            with self.assertRaisesRegex(ValueError, "Missing Zig SDK headers"):
                configure.graph_sdk(src)
            (sdk / "headers/generic-musl").mkdir()
            good = graph.read_text()
            graph.write_text(good.replace(f"{sdk}/bin/link", "/other/bin/link"))
            with self.assertRaisesRegex(ValueError, "one Cerulia SDK"):
                configure.graph_sdk(src)
            graph.write_text(good)
            (sdk / "lib/start.o").unlink()
            with self.assertRaisesRegex(ValueError, "start.o"):
                configure.graph_sdk(src)
            graph.write_text(f'  command = "{sdk}/bin/cc" -c a\n'
                             '  command = "/other/bin/c++" -c b\n')
            with self.assertRaisesRegex(ValueError, "one Cerulia SDK"):
                configure.graph_sdk(src)

    def test_elf_fails_closed(self):
        native.verify_chromium(make_elf())
        for blob in (b"MZ", make_elf(note=False), make_elf(interpreter=True), make_elf()[:200]):
            with self.assertRaises(ValueError):
                native.verify_chromium(blob)
        blob = bytearray(make_elf())
        struct.pack_into("<I", blob, 24, 0x00001000)
        with self.assertRaises(ValueError):
            native.verify_chromium(blob)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("clang")
                         and shutil.which("ld"), "requires Linux Clang and GNU ld")
    def test_production_linker_keeps_opt_in_note(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            src, start, note = d / "start.S", d / "start.o", d / "note.o"
            src.write_text(".global _start\n.text\n_start: ret\n"
                           '.section .note.GNU-stack,"",@progbits\n', encoding="ascii")
            for source, obj in ((src, start), (ROOT / "user/chromium_abi_note.S", note)):
                subprocess.run(["clang", "--target=i686-unknown-none-elf", "-c", source,
                                "-o", obj], check=True)
            for extra in ([], [note]):
                app = d / "app.elf"
                subprocess.run(["ld", "-m", "elf_i386", "--gc-sections", "--strip-all",
                                "-T", ROOT / "user/user.ld", "-o", app, start, *extra],
                               check=True)
                if extra:
                    native.verify_chromium(app.read_bytes())
                else:
                    with self.assertRaisesRegex(ValueError, "missing Cerulia Chromium ABI note"):
                        native.verify_chromium(app.read_bytes())

    def test_native_config_cannot_select_host_target(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "build.ninja").touch()
            args = d / "args.gn"
            args.write_text(CONFIG, encoding="ascii")
            native.verify_config(d)
            for content in (CONFIG.replace('"cerulia"', '"linux"'),
                            CONFIG.replace('"x86"', '"x64"'),
                            CONFIG.replace("false", "true"),
                            CONFIG + 'target_os = "win"\n'):
                args.write_text(content, encoding="ascii")
                with self.assertRaises(ValueError):
                    native.verify_config(d)

    def test_package_separate_disk_and_verify_inputs_before_qemu(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source, output = root / "out", root / "packaged"
            source.mkdir()
            (source / "args.gn").write_text(CONFIG, encoding="ascii")
            browser = source / "chrome"
            browser.write_bytes(make_elf())
            (source / "build.ninja").touch()
            for name in ("chrome_100_percent.pak", "icudtl.dat", "snapshot_blob.bin"):
                (source / name).write_bytes(b"fixture")
            (source / "resources.pak").write_bytes(b"test-asset")
            (source / "locales").mkdir()
            locales = source / "locales"
            for lang in ("en-US", "zh-CN", "zh-TW", "fr", "de", "ja", "es"):
                (locales / (lang + ".pak")).write_bytes(lang.encode("ascii"))
            original_disk = root / "disk.vhd"
            original_disk.write_bytes(b"user data unchanged")
            native.package(source, output, "chrome")
            disk = output / native.DATA_DISK
            shutil.rmtree(output)  # Simulate cleanup of the test package, not the GN build.
            argv = ["build_chromium_native", "--build-dir", str(source), "--package-only",
                    "--out-dir", str(output), "--binary", "chrome"]
            with patch.object(sys, "argv", argv), patch.object(native.subprocess, "run") as run:
                (source / "icudtl.dat").write_bytes(b"")
                with self.assertRaisesRegex(ValueError, "icudtl.dat"):
                    native.package(source, output, "chrome")
                self.assertFalse(disk.exists())
                (source / "icudtl.dat").write_bytes(b"fixture")
                self.assertEqual(native.main(), 0)
                run.assert_not_called()
            fs = Exfat(disk)
            self.assertEqual(fs.read_path("/CHROMIUM.ELF"), make_elf())
            self.assertEqual(fs.read_path("/resources.pak"), b"test-asset")
            self.assertEqual(fs.read_path("/locales/zh-CN.pak"), b"zh-CN")
            self.assertEqual(original_disk.read_bytes(), b"user data unchanged")
            kernel = root / "os-image.bin"
            kernel.touch()
            with patch.object(native.ezos_env, "qemu_exe", return_value="qemu"), \
                    patch.object(native.subprocess, "call", return_value=0) as launch:
                self.assertEqual(native.run_qemu(source, output, kernel, "chrome"), 0)
                self.assertIn(f"format=raw,file={disk},snapshot=on", launch.call_args.args[0])
                self.assertNotIn(str(original_disk), launch.call_args.args[0])
                (locales / "zh-CN.pak").write_bytes(b"stale")
                with self.assertRaises(ValueError):
                    native.run_qemu(source, output, kernel, "chrome")
                (locales / "zh-CN.pak").write_bytes(b"zh-CN")
                good_manifest = (output / native.MANIFEST).read_bytes()
                (output / native.MANIFEST).write_text("[]", encoding="utf-8")
                with self.assertRaises(ValueError):
                    native.run_qemu(source, output, kernel, "chrome")
                (output / native.MANIFEST).write_bytes(good_manifest)
                browser.write_bytes(b"MZ")
                with self.assertRaises(ValueError):
                    native.run_qemu(source, output, kernel, "chrome")
                self.assertEqual(launch.call_count, 1)

    def test_reject_ambiguous_directory_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            disk = Path(tmp) / "disk.vhd"
            for paths in (["a/b", "A/c"], ["a", "a/b"], ["a/b", "a"],
                          ["../b"], ["/root"], ["a//b"], ["a\\b"]):
                with self.assertRaises(ValueError):
                    native.gen_exfat(str(disk), files=[(n, b"x") for n in paths])
            self.assertFalse(disk.exists())

    def test_reuse_wsl_package_without_original_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp)
            disk = output / native.DATA_DISK
            disk.write_bytes(b"fixture")
            (output / native.MANIFEST).write_text(json.dumps({
                "build_dir": "/nonexistent/wsl/build",
                "disk_sha256": native.hash_file(disk),
            }), encoding="utf-8")
            image = output / "os-image.bin"
            image.touch()
            argv = ["build_chromium_native", "--run-package", "--out-dir",
                    str(output), "--image", str(image)]
            with patch.object(sys, "argv", argv), \
                    patch.object(native.ezos_env, "qemu_exe", return_value="qemu"), \
                    patch.object(native.subprocess, "call", return_value=0) as launch:
                self.assertEqual(native.main(), 0)
                self.assertIn(f"format=raw,file={disk},snapshot=on",
                              launch.call_args.args[0])
                disk.write_bytes(b"corruption")
                with self.assertRaises(SystemExit):
                    native.main()
                launch.assert_called_once()


if __name__ == "__main__":
    unittest.main()
