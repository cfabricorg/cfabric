"""The scalar conversion is a bit reinterpretation. Eight weights fit one SIMD load."""
from pathlib import Path
import platform
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[3] / "cfabric"
src = """
#if !__has_builtin(__builtin_cfabric_bf16)
#error missing builtin
#endif
float dot(const float *x, const unsigned short *w, int start, int n) {
    float sum=0;
    for (int i=start; i<n; i++) sum+=x[i]*__builtin_cfabric_bf16(w[i]);
    return sum;
}
"""
check = """
int main(void) {
    float x[66];
    unsigned short w[66];
    for (int i=0; i<66; i++) {
        x[i]=i%11-5;
        w[i]=0x3f80+128*(i%4)+(i%3 ? 0 : 32768);
    }
    for (int i=0; i<65536; i++) {
        union { unsigned bits; float f; } u;
        u.f=__builtin_cfabric_bf16((unsigned short)i);
        if (u.bits!=((unsigned)i<<16)) return 1;
    }
    for (int start=0; start<=7; start++) {
        for (int n=0; n<=65; n++) {
            float ref=0;
            for (int i=start; i<n; i++)
                ref+=x[i+1]*(1<<((i+1)%4))*((i+1)%3 ? 1 : -1);
            if (dot(x+1,w+1,start,n)!=ref) return 2;
        }
    }
    return 0;
}
"""

def test_bf16():
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / "dot.c"
        path.write_text(src + check)
        for args in ([], ["--no-simd"]):
            subprocess.run([CF, *args, path], check=True)
        for arch in ("arm64", "x64"):
            for typ, count in (("const", 2), ("volatile", 0)):
                path.write_text(src.replace("const unsigned", typ + " unsigned"))
                r = subprocess.run([CF, "--arch=" + arch, "--netlist", "-c", "-o",
                                    path.with_suffix(".o"), path], text=True,
                                   capture_output=True, check=True)
                assert r.stderr.count("VBF16_F32") == count, r.stderr
                assert r.stderr.count("VLOAD") == (3 if count else 0), r.stderr


def test_fp16():
    # Compare every half bit pattern to the system compiler, allowing NaN payload differences.
    if platform.machine() not in ("arm64", "aarch64"):
        return
    with tempfile.TemporaryDirectory() as d:
        obj = Path(d) / "half.o"
        src = """
            #if !__has_builtin(__builtin_cfabric_fp16)
            #error missing fp16
            #endif
            float widen(unsigned short bits) { return __builtin_cfabric_fp16(bits); }
        """
        subprocess.run([CF, "-c", "-o", obj, "-e", src], check=True)
        harness = obj.with_suffix(".c")
        harness.write_text("""
            extern float widen(unsigned short);
            int main(void) {
                for (int i=0; i<65536; i++) {
                    union { unsigned short bits; _Float16 f; } h = {i};
                    union { float f; unsigned bits; } got = {widen(i)}, ref = {(float)h.f};
                    if (got.bits != ref.bits && !(got.f != got.f && ref.f != ref.f)) return 1;
                }
                return 0;
            }
        """)
        exe = obj.with_suffix("")
        subprocess.run(["cc", harness, obj, "-o", exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    test_bf16()
    test_fp16()
