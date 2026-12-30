"""Cross-target code generation checks for Chapel projections."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
PROJECT = ROOT / "examples/chapel/project.chpl"


class ProjectionCodegen(unittest.TestCase):
    def test_explicit_v3(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CF_X64_")}
        with tempfile.TemporaryDirectory() as d:
            for cpu, disable, features in (("baseline", False, "0x0"),
                                           ("v3", False, "0xf"), ("v3", True, "0x6")):
                options = dict(env, CF_X64_CPU=cpu, CF_X64_VEC8="1", CF_X64_DEBUG="1")
                if disable:
                    options.update(CF_X64_NO_AVX="1", CF_X64_NO_FMA="1")
                result = subprocess.run([CF, "--arch=x64", "-c", PROJECT, "-o", Path(d)/"p.o"],
                                        env=options, text=True, capture_output=True, check=True)
                self.assertIn("features=" + features + " ", result.stderr)


if __name__ == "__main__":
    unittest.main()
