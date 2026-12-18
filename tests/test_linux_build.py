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


if __name__ == "__main__":
    unittest.main()
