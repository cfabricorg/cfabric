"""Cross-target code generation checks for Chapel projections."""
import os
import platform
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
PROJECT = ROOT / "examples/chapel/project.chpl"


class ProjectionCodegen(unittest.TestCase):
    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64", "x86_64"), "native SIMD")
    def test_tails(self):
        with tempfile.TemporaryDirectory() as d:
            obj, exe = Path(d)/"p.o", Path(d)/"probe"
            for fmt in ("FP32", "FP16", "BF16"):
                if fmt == "FP16" and platform.machine() == "x86_64":
                    continue  # Portable x64 has no F16C guarantee.
                subprocess.run([CF, "-sweightFormat="+fmt, "-c", PROJECT, "-o", obj],
                               env=dict(os.environ, CF_SIMD_DOT_TAIL="1"), check=True)
                subprocess.run(["cc", "-O2", "-DPROJECT_TAILS", "-DPROJECT_"+fmt,
                                ROOT/"bench/chapel_project.c", obj, "-o", exe], check=True)
                subprocess.run([exe], check=True, stdout=subprocess.DEVNULL, timeout=30)

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64", "x86_64"), "native SIMD")
    def test_four_rows(self):
        with tempfile.TemporaryDirectory() as d:
            obj, exe = Path(d)/"p.o", Path(d)/"probe"
            result = subprocess.run([CF, "-c", PROJECT, "--netlist", "-o", obj],
                                    env=dict(os.environ, CF_SIMD_DOT_ROWS="4"),
                                    text=True, capture_output=True, check=True)
            self.assertGreaterEqual(result.stderr.count("VHSUM"), 5)
            probe = """
                void project(const float*, const float*, float*, int, int);
                int main(void) {
                    float data[1024], ref[1024];
                    for(int n=0;n<66;n++) for(int m=0;m<12;m++)
                    for(int alias=0;alias<3;alias++) {
                        int out=alias==0 ? 900 : alias==1 ? 1 : 80+n;
                        for(int i=0;i<1024;i++) data[i]=ref[i]=i%5-2;
                        project(data+1,data+80,data+out,m,n);
                        for(int r=0;r<m;r++) {
                            float sum=0;
                            for(int i=0;i<n;i++) sum+=ref[1+i]*ref[80+r*n+i];
                            ref[out+r]=sum;
                        }
                        for(int i=0;i<1024;i++) if(data[i]!=ref[i]) return 1;
                    }
                    return 0;
                }
            """
            subprocess.run(["cc", obj, "-x", "c", "-", "-o", exe], input=probe,
                           text=True, check=True)
            subprocess.run([exe], check=True, timeout=10)

    def test_predicated_dot(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith(("CF_X64_", "CF_ARM64_", "CF_SIMD_"))}
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d)/"dot.o"
            for arch, cpu, load in (("arm64", "sve", "014246a5"), ("arm64", "sve2", "014246a5"),
                                    ("x64", "v4", "62f17cc91008")):
                options = dict(env, **{"CF_"+arch.upper()+"_CPU": cpu})
                for flags in ([], ["--no-simd"], ["--overflow-checks"]):
                    result = subprocess.run([CF, "--arch="+arch, "--netlist", *flags,
                                             "-c", PROJECT, "-o", obj], env=options,
                                            text=True, capture_output=True, check=True)
                    self.assertEqual("DOT_F32" in result.stderr, not flags)
                    self.assertEqual(bytes.fromhex(load) in obj.read_bytes(), not flags)

    def test_v3_half(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CF_X64_")}
        with tempfile.TemporaryDirectory() as d:
            args = [CF, "--arch=x64", "-sweightFormat=FP16", "--netlist",
                    "-c", PROJECT, "-o", Path(d)/"half.o"]
            result = subprocess.run(args, env=dict(env, CF_X64_CPU="v3"),
                                    text=True, capture_output=True, check=True)
            self.assertIn("VF16_F32", result.stderr)
            disabled = subprocess.run(args, env=dict(env, CF_X64_CPU="v3", CF_X64_NO_AVX="1"),
                                      text=True, capture_output=True)
            self.assertNotEqual(disabled.returncode, 0)
            self.assertIn("FP16 conversion requires", disabled.stderr)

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
