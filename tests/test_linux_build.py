"""Exercise Linux build entry points without compiling or touching real images."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LinuxBuild(unittest.TestCase):
    def test_missing_tools_reported_together(self):
        env = dict(os.environ, EZOS_NASM="/missing/nasm", EZOS_CARGO="/missing/cargo",
                   EZOS_ZIG="/missing/zig")
        result = subprocess.run(["bash", "ci/build.sh"], cwd=ROOT, env=env,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 127)
        for tool in ("nasm", "cargo", "zig"):
            self.assertIn("/missing/" + tool, result.stderr)

    def test_clean_preserves_data_disk(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shutil.copy(ROOT / "build_and_test.sh", root)
            (root / "boot").mkdir()
            outputs = ["boot/mbr_usb.bin", "usb-image.bin", "os-image.bin", "kernel.bin"]
            for name in outputs + ["disk.vhd"]:
                (root / name).write_bytes(b"fixture")
            subprocess.run(["bash", "build_and_test.sh", "clean"], cwd=root, check=True)
            for name in outputs:
                self.assertFalse((root / name).exists(), name)
            self.assertEqual((root / "disk.vhd").read_bytes(), b"fixture")

    def test_full_chromium_dispatch_and_strict_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shutil.copy(ROOT / "build_and_test.sh", root)
            (root / "tools").mkdir()
            src = root / "source with spaces"
            src.mkdir()
            (root / "tools/build_chromium_wsl.sh").write_text('printf "%s|%s\\n" "$1" "$2"\n')
            (root / "tools/build_chromium_native.py").write_text(
                'import sys\nassert "--require" in sys.argv\nprint("native-target-required")\n')
            env = {k: v for k, v in os.environ.items()
                   if not k.startswith("EZOS_") and k != "CHROMIUM_SRC"}
            env["EZOS_PYTHON"] = shutil.which("python3")

            def run(**config):
                return subprocess.run(["bash", "build_and_test.sh", "chromium-build"],
                                      cwd=root, env=dict(env, **config),
                                      capture_output=True, text=True)

            cases = [({"CHROMIUM_SRC": str(src)}, "prepare-build"),
                     ({"CHROMIUM_SRC": str(src)}, "build"),
                     ({"CHROMIUM_SRC": str(src), "EZOS_PREPARE_CHROMIUM": "1"}, "prepare-build")]
            for index, (config, mode) in enumerate(cases):
                if index == 1:
                    graph = src / "out/Cerulia/build.ninja"
                    graph.parent.mkdir(parents=True)
                    graph.touch()
                r = run(**config)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.splitlines(), [f"{mode}|{src}"])
            self.assertIn("native-target-required", run().stdout)
            skipped = run(EZOS_SKIP_CHROMIUM="1")
            self.assertNotEqual(skipped.returncode, 0)
            self.assertIn("full Chromium was requested", skipped.stderr)


if __name__ == "__main__":
    unittest.main()
