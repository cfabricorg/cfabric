"""Scaled FP32 rows with BF16/FP16 weights from C and Chapel."""
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest

CF = Path(__file__).resolve().parents[3] / "cfabric"

CHPL = """use CTypes;
extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
export proc packed(x: c_ptrConst(real(32)), w: c_ptrConst(uint(16)),
                   y: c_ptr(real(32)), n: int(32), scale: real(32)) {
    forall i in 0..<n {
        const z = x[i] * scale;
        y[i] = z + z * __builtin_cfabric_bf16(w[i]);
    }
}
"""
C = """
void packed(const float *x,const unsigned short *w,float *y,int n,float scale) {
    for(int i=0;i<n;i++) {
        float z=x[i]*scale;
        y[i]=z+z*__builtin_cfabric_bf16(w[i]);
    }
}
"""
CHECK = """
void packed(const float *,const unsigned short *,float *,int,float);
int main(void) {
    float x[70],y[70];
    unsigned short w[70];
    for(int n=0;n<68;n++) {
        for(int i=0;i<70;i++) {
            x[i]=(float)(i-32);
            w[i]=(i%3 ? 0x3f80 : 0xbf00);
            y[i]=-777;
        }
        packed(x+1,w+1,y+1,n,0.5f);
        if(y[0]!=-777 || y[n+1]!=-777)return 1;
        for(int i=1;i<=n;i++) if(y[i]!=x[i]*(i%3 ? 1.0f : 0.25f))return 2;
        packed(x,w,x+1,n,0.5f);
        float a=-32;
        for(int i=0;i<n;i++) {
            a*=i%3 ? 1.0f : 0.25f;
            if(x[i+1]!=a)return 3;
        }
    }
    return 0;
}
"""


class PackedRows(unittest.TestCase):
    def test_scaled(self):
        arm = platform.machine() in ("arm64", "aarch64")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "check.c"
            obj = src.with_suffix(".o")
            for kind in ("bf16", "fp16"):
                if kind == "fp16" and not arm:
                    continue
                code = CHECK if kind == "bf16" else CHECK.replace("0x3f80", "0x3c00").replace("0xbf00", "0xb800")
                for residual in (True, False):
                    source_check = code if residual else code.replace("1.0f : 0.25f", "0.5f : -0.25f")
                    src.write_text(source_check)
                    for lang, source in (("chapel", CHPL), ("c", C)):
                        if not residual:
                            source = source.replace("z + z *", "z *").replace("z+z*", "z*")
                        for flags in ([], ["--no-simd"]):
                            with self.subTest(kind=kind, lang=lang, flags=flags, residual=residual):
                                res = subprocess.run([CF, *flags, "--lang="+lang, "--netlist", "-c",
                                                      "-o", obj, "-e", source.replace("bf16", kind)],
                                                     capture_output=True, text=True, check=True)
                                if arm or platform.machine() in ("x86_64", "AMD64"):
                                    self.assertEqual("VMUL" in res.stderr, not flags)
                                    self.assertEqual("VFMA" in res.stderr, residual and not flags)
                                if platform.system() == "Linux":
                                    exe = src.with_suffix("")
                                    subprocess.run([CF, "--link", "-o", exe, src, obj], check=True)
                                    subprocess.run([exe], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
