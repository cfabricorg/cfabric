"""Inspect native BPF output without requiring LLVM or a privileged loader."""
from pathlib import Path
import struct
import subprocess
import tempfile
import sys

ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"


def run(*args, fail=False):
    p = subprocess.run([CF, *args], capture_output=True, text=True, timeout=15)
    assert (p.returncode > 0 if fail else p.returncode == 0), (args, p.returncode, p.stderr)
    return p.stderr if fail else p.stdout


def elf(path, kind=1):
    data = path.read_bytes()
    assert data[:7] == b"\x7fELF\x02\x01\x01"
    assert struct.unpack_from("<HH", data, 16) == (kind, 247)
    offset, = struct.unpack_from("<Q", data, 40)
    size, count, names = struct.unpack_from("<HHH", data, 58)
    headers = [struct.unpack_from("<IIQQQQIIQQ", data, offset + i*size) for i in range(count)]
    def body(h):
        return data[h[4]:h[4]+h[5]]
    strings = body(headers[names])
    return {strings[h[0]:].split(b"\0", 1)[0].decode(): body(h) for h in headers}


def test_linux(out):
    assert run("--arch=ebpf", "--print-target").strip() == "target=bpfel-linux"
    run("--target=bpfel-linux", "-c", ROOT / "examples/bpf/pass.c", "-o", out)
    sections = elf(out)
    assert sections["xdp"] == bytes.fromhex("b700000002000000 9500000000000000")
    assert b"pass\0" in sections[".strtab"]
    run("--arch=bpf", "-e", "int f(unsigned *p){if (p[3] > 7) return 1; else return 2;}", "-o", out)
    code = list(struct.iter_unpack("<BBhi", elf(out)[".text"]))
    assert any(op == 0x61 and off == 12 for op, _, off, _ in code)
    assert sum(op == 0x95 for op, *_ in code) == 2
    for pc, (op, _, off, _) in enumerate(code):
        if op & 7 == 5 and op != 0x95:
            assert pc < pc+off+1 < len(code)
    run("--arch=bpf", ROOT / "examples/bpf/count.c", "-o", out)
    sections = elf(out)
    assert sections["license"] == b"MIT\0"
    assert sections[".maps"] == bytes(32)
    assert sections[".BTF"].startswith(b"\x9f\xeb\x01\0")
    assert b"packets\0" in sections[".BTF"]
    offset, info = struct.unpack("<QQ", sections[".relxdp"])
    assert info == (2 << 32) | 1 and sections["xdp"][offset] == 0x18
    assert (0x85, 0, 0, 1) in struct.iter_unpack("<BBhi", sections["xdp"])
    assert "unknown helper" in run("--arch=bpf", "-o", out, "-e",
                                   "extern int foo(void); int p(void){return foo();}", fail=True)
    for source in ["double f(void){return 1.0;}", "int f(int *p){int a[300]; a[*p]=2; return a[0];}",
                   "int a(void){return 1;} int b(void){return 2;}"]:
        assert "bpf:" in run("--arch=bpf", "-o", out, "-e", source, fail=True)


def test_solana(tmp):
    out = tmp / "entry.so"
    assert run("--arch=sbpf", "--print-target").strip() == "target=sbpf-solana"
    run("--target=sbpf-solana", ROOT / "examples/solana/entrypoint.c", "-o", out)
    sections = elf(out, 3)
    entry, phoff = struct.unpack_from("<QQ", out.read_bytes(), 24)
    assert struct.unpack_from("<IIQQ", out.read_bytes(), phoff) == (1, 5, entry, entry)
    assert out.read_bytes()[entry:entry+len(sections[".text"])] == sections[".text"]
    assert b"entrypoint\0" in sections[".strtab"]
    for source in ["int main(void){return 0;}", "int entrypoint(void *p){return 0;}",
                   "extern unsigned long bpf_ktime_get_ns(void);"
                   "unsigned long entrypoint(void *p){return bpf_ktime_get_ns();}"]:
        assert "sbpf:" in run("--arch=sbpf", "-o", out, "-e", source, fail=True)

    loop = tmp / "loop.so"
    run("--arch=sbpf", "-o", loop, "-e", """
        unsigned long entrypoint(unsigned long *p) {
            unsigned long n = *p, s = 0;
            for (unsigned long i = 0; i < n; i++) s += i;
            return s + 0x1122334455667788UL;
        }""")
    assert bytes.fromhex("88776655") in elf(loop, 3)[".text"]
    if "--vm" in sys.argv:
        (tmp / "src").mkdir()
        (tmp / "src/main.rs").write_bytes(Path(__file__).with_name("sbpf_vm.rs").read_bytes())
        (tmp / "Cargo.toml").write_text("""
[package]
name = "cfabric-sbpf-test"
version = "0.1.0"
edition = "2021"
[dependencies]
solana-sbpf = { version = "=0.32.0", features = ["dev-context-only-utils"] }
""")
        subprocess.run(["cargo", "run", "--quiet", "--", out, loop], cwd=tmp, check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test_linux(Path(tmp) / "prog.o")
        test_solana(Path(tmp))
    print("BPF tests passed")
