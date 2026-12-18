"""Regression checks for detecting mismatched or incomplete V8 code generation."""
import io
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_v8_codegen import FEATURE_BUILTIN, TORQUE_SPOT_CHECKS, check_generated


class V8CodegenTest(unittest.TestCase):
    def check_fixture(self, *, feature=True, continuation=True, omit=None, repeat=None):
        names = [*TORQUE_SPOT_CHECKS, "torque-generated/src/builtins/test-tq.cc",
                 "torque-generated/src/builtins/test-tq-csa.cc",
                 "torque-generated/src/builtins/test-tq-csa.h"]
        if repeat:
            names.append(repeat)
        with tempfile.TemporaryDirectory() as temp:
            archive = Path(temp) / "gen.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                for name in names:
                    if name == omit:
                        continue
                    body = (f"TFJ({FEATURE_BUILTIN}, 0, kReceiver)"
                            if name == TORQUE_SPOT_CHECKS[0] and feature else "// generated").encode()
                    member = tarfile.TarInfo("./" + name)
                    member.size = len(body)
                    tar.addfile(member, io.BytesIO(body))
            return check_generated(["src/builtins/test.tq"], archive, continuation=continuation)

    def test_matching_flags(self):
        self.assertEqual(self.check_fixture(), 7)
        self.assertEqual(self.check_fixture(feature=False, continuation=False), 7)

    def test_missing_builtin(self):
        with self.assertRaisesRegex(ValueError, r"differs between Torque and C\+\+"):
            self.check_fixture(feature=False)

    def test_missing_torque_source(self):
        with self.assertRaisesRegex(ValueError, "1 generated files missing"):
            self.check_fixture(omit="torque-generated/src/builtins/test-tq-csa.cc")

    def test_repeated_file(self):
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.check_fixture(repeat=TORQUE_SPOT_CHECKS[0])


if __name__ == "__main__":
    unittest.main()
