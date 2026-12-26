#!/usr/bin/env python3
"""Self-contained native Mach-O arm64 executable writer.

CFabric must create an arm64 macOS executable without invoking a compiler
driver, linker or codesign: the test runs cfabric with PATH pointing at a
non-existent directory, checks the executable, its ad-hoc signature, and runs
it.  It also checks direct object output and --gc-functions symbol pruning.
"""
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)


def check_tlv(raw):
    assert struct.unpack_from("<I", raw, 24)[0] & 0x800000, "MH_HAS_TLV_DESCRIPTORS missing"
    sections = {}
    pos = 32
    for _ in range(struct.unpack_from("<I", raw, 16)[0]):
        cmd, size = struct.unpack_from("<II", raw, pos)
        if cmd == 0x19:  # LC_SEGMENT_64
            for i in range(struct.unpack_from("<I", raw, pos + 64)[0]):
                sec = pos + 72 + i * 80
                name = raw[sec:sec+16].split(b"\0", 1)[0].decode()
                length, offset = struct.unpack_from("<QI", raw, sec + 40)
                sections[name] = (raw[sec + 64], raw[offset:offset+length])
        pos += size
    assert sections["__thread_vars"][0] == 0x13 and sections["__thread_vars"][1]
    assert sections["__thread_data"][0] == 0x11 and sections["__thread_data"][1]
    return sections["__thread_vars"][1], sections["__thread_data"][1]


def check_dylib_segments(td):
    src = os.path.join(td, "lib.c")
    lib = os.path.join(td, "lib.dylib")
    for data, code in [(False, "int answer(void){return 42;}"),
                       (True, "int n=3; int answer(void){return n;}")]:
        with open(src, "w") as f:
            f.write(code)
        r = run([CF, "--target=arm64-macos", "-shared", "-o", lib, src],
                env=dict(os.environ, PATH="/nonexistent"))
        assert r.returncode == 0, r
        raw = open(lib, "rb").read()
        kind, count, size = struct.unpack_from("<III", raw, 12)
        assert kind == 6  # MH_DYLIB
        pos, segments = 32, []
        for _ in range(count):
            cmd, length = struct.unpack_from("<II", raw, pos)
            assert length >= 8 and length % 8 == 0
            if cmd == 0x19:
                segments.append(raw[pos+8:pos+24].rstrip(b"\0"))
            pos += length
        assert pos == 32 + size
        assert (b"__DATA" in segments) == data


def check_x64_gc(td):
    src = os.path.join(td, "gc.c")
    exe = os.path.join(td, "gc")
    with open(src, "w") as f:
        f.write("int unused(void){return 99;} int (*dead)(void)=unused;"
                "int kept(void){return 7;} int main(void){return 42;}")
    env = dict(os.environ, PATH="/nonexistent")
    args = [CF, "--target=x64-macos", "--gc-functions", "-o", exe]
    r = run(args + ["--exe", "--keep-function=kept", src], env=env)
    assert r.returncode == 0, r
    raw = open(exe, "rb").read()
    assert struct.unpack_from("<II", raw) == (0xfeedfacf, 0x01000007)
    assert b"_kept\0" in raw and b"_unused\0" not in raw and b"_dead\0" not in raw
    r = run(args + ["--link", src], env=env)
    assert r.returncode != 0 and "--link does not support --gc-functions" in r.stderr, r


def check_imports(td):
    root = Path(td)
    renamed = root / "rename.c"
    renamed.write_text('extern int f(int) __asm__("real_fn"); int use(int x){return f(x);}')
    obj = root / "rename.o"
    p = run([CF, "--target=x64-macos", "-c", "-o", obj, renamed])
    assert p.returncode == 0, p.stderr
    assert b"\0real_fn\0" in obj.read_bytes() and b"\0_real_fn\0" not in obj.read_bytes()
    exe = root / "imports"
    src = root / "imports.c"
    src.write_text("""
extern int optind;
int *volatile saved = &optind + 1;
extern int missing(void) __attribute__((weak));
int (*volatile ptr)(void) = missing;
int main(void) { return saved != &optind + 1 || ptr != 0; }
""")
    p = run([CF, "--target=x64-macos", "--exe", "-o", exe, src])
    assert p.returncode == 0 and "ignoring unsupported" not in p.stderr, p.stderr
    image = exe.read_bytes()
    assert struct.unpack_from("<I", image, 24)[0] & 0x10000
    assert b"\x41_missing\0" in image and b"\x40_optind\0" in image
    p = run([CF, "--target=aarch64-macos", "--exe", "-o", exe, src])
    assert p.returncode == 0, p.stderr
    assert struct.unpack_from("<I", exe.read_bytes(), 24)[0] & 0x10000
    assert run([exe]).returncode == 0
    a, b = root / "a.c", root / "b.c"
    a.write_text("int __attribute__((weak)) f(void){return 1;}")
    b.write_text("int f(void){return 2;}")
    src.write_text("int f(void); int main(void){return f()-2;}")
    for inputs in ((a, b), (b, a)):
        p = run([CF, "--target=aarch64-macos", "--link", *inputs, src, "-o", exe])
        assert p.returncode == 0 and run([exe]).returncode == 0, p.stderr
    assert run([CF, "--target=aarch64-freebsd", "--link", a, src]).returncode == 1
    print("[PASS] Mach-O imported pointer addends, weak imports and strong definitions")


def main():
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    with tempfile.TemporaryDirectory() as td:
        check_dylib_segments(td)
        check_x64_gc(td)
    print("[PASS] arm64 Mach-O dylib load commands and x64 function GC")
    if sys.platform != "darwin" or platform.machine() != "arm64":
        print("[SKIP] self-contained Mach-O arm64 tests require macOS arm64")
        return 0

    with tempfile.TemporaryDirectory() as td:
        check_imports(td)

    source = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct { char name[8]; int priority; const int *link; } entry_t;
static const int values[4] = {10, 20, 30, 40};
entry_t table[] = {
    {"none", 0, 0},
    {"pistol", 64, &values[1]},
    {"shotgun", 32, &values[3]},
};
static entry_t *first = &table[1];
int g = 7;
static int twice(int x) { return x * 2; }
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

int main(int argc, char **argv) {
    int d[5] = {5, 1, 4, 2, 3};
    qsort(d, 5, sizeof(int), cmp);
    char *p = malloc(32);
    strcpy(p, "heap");
    printf("%s %s %d %d %d %.1f %d %d\n", table[0].name, first->name, *first->link,
           d[0] * 100 + d[4], twice(21), sqrt(16.0), argc, p[0] == 'h');
    free(p);
    return 3;
}
'''
    gcsrc = r'''
#include <string.h>
static int double_value(int n) { return 2 * n; }
int (*callback)(int) = double_value;
int unused_leaf(void) { return 99; }
int unused_path(void) { return unused_leaf(); }
int unused_callback(int n) { return n + 3; }
int (*unused_pointer)(int) = unused_callback;
int keep_me(void) { char b[8]; memset(b, 0, sizeof b); return 42; }
int main(void) { char b[8]; memset(b, 1, sizeof b); return callback(21) != 42; }
'''
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "main.c")
        exe = os.path.join(td, "app")
        obj = os.path.join(td, "main.o")
        with open(src, "w") as f:
            f.write(source)
        no_tools = dict(os.environ, PATH="/nonexistent")

        r = run([CF, "--exe", "-o", exe, src], env=no_tools)
        assert r.returncode == 0, r
        data = open(exe, "rb").read()
        assert data[:4] == b"\xcf\xfa\xed\xfe", "not a Mach-O 64-bit image"
        r = run([exe, "a", "b"])
        assert r.returncode == 3, r
        assert r.stdout.strip() == "none pistol 20 105 42 4.0 3 1", r.stdout
        if shutil.which("codesign"):
            r = run(["codesign", "-v", exe])
            assert r.returncode == 0, r

        r = run([CF, "-c", "-o", obj, src], env=no_tools)
        assert r.returncode == 0, r
        assert open(obj, "rb").read()[:4] == b"\xcf\xfa\xed\xfe"

        # Check both directions of the x86-64 C ABI even without Rosetta.
        bridge = os.path.join(td, "bridge.c")
        provider = os.path.join(td, "provider.c")
        with open(bridge, "w") as f:
            f.write("extern int __bridge(void); int _caller(void) { return __bridge(); }\n")
        with open(provider, "w") as f:
            f.write("int __bridge(void) { return 42; } int _caller(void); "
                    "int main(void) { return _caller() != 42; }\n")
        xbridge = os.path.join(td, "bridge.o")
        r = run([CF, "--arch=x64", "-c", "-o", xbridge, bridge], env=no_tools)
        assert r.returncode == 0, r
        r = run(["cc", "-arch", "x86_64", "-o", os.path.join(td, "provider"), provider, xbridge])
        assert r.returncode == 0, r

        # A local SIGNED relocation is relative to the end of the displacement.
        # An UNSIGNED data pointer uses the absolute address in the same object.
        with open(bridge, "w") as f:
            f.write('const char *get(void) { return "marker"; }\nconst char *ptr = "other";\n')
        r = run([CF, "--arch=x64", "-c", "-o", xbridge, bridge], env=no_tools)
        assert r.returncode == 0, r
        raw = open(xbridge, "rb").read()
        sections = {}
        for i in range(4):
            pos = 32 + 72 + i * 80
            name = raw[pos:pos + 16].split(b"\0", 1)[0]
            sections[name] = struct.unpack_from("<QQIIII", raw, pos + 32)
        text_addr, _, text_off, _, rel_off, count = sections[b"__text"]
        const_addr, size, const_off, *_ = sections[b"__const"]
        pool = raw[const_off:const_off + size]
        assert count == 1
        site, = struct.unpack_from("<I", raw, rel_off)
        disp, = struct.unpack_from("<i", raw, text_off + site)
        assert text_addr + site + 4 + disp == const_addr + pool.index(b"marker\0")
        ptr, = struct.unpack_from("<Q", raw, sections[b"__data"][2])
        assert ptr == const_addr + pool.index(b"other\0")

        # x86-64 executable (run natively or through Rosetta 2).
        def run_x64(cmd):
            if platform.machine() == "x86_64":
                return run(cmd)
            return run(["arch", "-x86_64", *cmd])

        can_run_x64 = platform.machine() == "x86_64" or run(["arch", "-x86_64", "/usr/bin/true"]).returncode == 0
        if can_run_x64:
            x64exe = os.path.join(td, "app-x64")
            r = run([CF, "--arch=x64", "--exe", "-o", x64exe, src], env=no_tools)
            assert r.returncode == 0, r
            xhdr = open(x64exe, "rb").read(32)
            assert xhdr[:4] == b"\xcf\xfa\xed\xfe"
            assert int.from_bytes(xhdr[4:8], "little") == 0x01000007, "not x86-64"
            if shutil.which("codesign"):
                r = run(["codesign", "-v", x64exe])
                assert r.returncode == 0, r
            r = run_x64([x64exe, "a", "b"])
            assert r.returncode == 3, r
            assert r.stdout.strip() == "none pistol 20 105 42 4.0 3 1", r.stdout
            # x86-64 Mach-O dylib, multi-TU executable and multi-TU dylib.
            xlib = os.path.join(td, "libx64.dylib")
            xlibsrc = os.path.join(td, "libx64.c")
            with open(xlibsrc, "w") as f:
                f.write('#include <string.h>\n#include <stdlib.h>\n'
                        'int g = 4;\nint add(int a, int b) { return a + b + g; }\n'
                        'int (*fp)(int, int) = add;\nint apply(int a, int b) { return fp(a, b); }\n'
                        'int heap_len(const char *s) { char *p = malloc(strlen(s)+1); '
                        'strcpy(p, s); int n = (int)strlen(p); free(p); return n; }\n')
            r = run([CF, "--arch=x64", "-dynamiclib", "-o", xlib, xlibsrc], env=no_tools)
            assert r.returncode == 0, r
            xhdr = open(xlib, "rb").read(32)
            assert int.from_bytes(xhdr[12:16], "little") == 6
            if shutil.which("codesign"):
                assert run(["codesign", "-v", xlib]).returncode == 0
            xma = os.path.join(td, "xma.c")
            xmb = os.path.join(td, "xmb.c")
            xmulti = os.path.join(td, "xmulti")
            with open(xma, "w") as f:
                f.write("int shared_g = 10;\nint add_shared(int a, int b) { return a + b + shared_g; }\n")
            with open(xmb, "w") as f:
                f.write('#include <stdio.h>\nextern int shared_g;\n'
                        'int add_shared(int, int);\nint main(void) {\n'
                        '    printf("%d %d\\n", shared_g, add_shared(1, 2));\n    return 0;\n}\n')
            r = run([CF, "--arch=x64", "--link", "-o", xmulti, xma, xmb], env=no_tools)
            assert r.returncode == 0, r
            if shutil.which("codesign"):
                assert run(["codesign", "-v", xmulti]).returncode == 0
            r = run_x64([xmulti])
            assert r.returncode == 0 and r.stdout.strip() == "10 13", (r, r.stdout)
            xmso = os.path.join(td, "libxmulti.dylib")
            r = run([CF, "--arch=x64", "--link", "-shared", "-o", xmso, xma, xlibsrc], env=no_tools)
            assert r.returncode == 0, r
            if shutil.which("codesign"):
                assert run(["codesign", "-v", xmso]).returncode == 0
            # Load both x86-64 dylibs under Rosetta when available.
            py = "/usr/bin/python3"
            if os.path.exists(py):
                code = (f"import ctypes; a=ctypes.CDLL({xlib!r}); "
                        f"b=ctypes.CDLL({xmso!r}); "
                        f"assert a.add(2,3)==9 and a.apply(5,6)==15 and a.heap_len(b'abcdef')==6; "
                        f"assert b.add_shared(1,2)==13 and b.add(2,3)==9")
                cmd = [py, "-c", code] if platform.machine() == "x86_64" else ["arch", "-x86_64", py, "-c", code]
                r = run(cmd)
                assert r.returncode == 0, r
            # x86-64 Mach-O relocatable object.
            xobj = os.path.join(td, "objx64.o")
            r = run([CF, "--arch=x64", "-c", "-o", xobj, xlibsrc], env=no_tools)
            assert r.returncode == 0, r
            assert open(xobj, "rb").read()[:4] == b"\xcf\xfa\xed\xfe"
            ro = shutil.which("llvm-readobj") or ("/opt/homebrew/opt/llvm/bin/llvm-readobj" if os.path.exists("/opt/homebrew/opt/llvm/bin/llvm-readobj") else None)
            if ro:
                r = run([ro, "--relocations", xobj])
                assert r.returncode == 0 and "X86_64_RELOC_GOT_LOAD" in r.stdout, r.stdout

        gcs = os.path.join(td, "gc.c")
        gcexe = os.path.join(td, "gc")
        with open(gcs, "w") as f:
            f.write(gcsrc)
        r = run([CF, "--gc-functions", "-o", gcexe, gcs], env=no_tools)
        assert r.returncode == 0, r
        r = run([gcexe], env=no_tools)
        assert r.returncode == 0, r
        nm = shutil.which("nm")
        libsrc = os.path.join(td, "lib.c")
        lib = os.path.join(td, "libtest.dylib")
        with open(libsrc, "w") as f:
            f.write(r'''
#include <string.h>
#include <stdlib.h>
int g = 4;
int add(int a, int b) { return a + b + g; }
int (*fp)(int, int) = add;
int apply(int a, int b) { return fp(a, b); }
int heap_len(const char *s) {
    char *p = malloc(strlen(s) + 1);
    strcpy(p, s);
    int n = (int)strlen(p);
    free(p);
    return n;
}
''')
        r = run([CF, "-dynamiclib", "-o", lib, libsrc], env=no_tools)
        assert r.returncode == 0, r
        hdr = open(lib, "rb").read(32)
        assert hdr[:4] == b"\xcf\xfa\xed\xfe", "not a Mach-O 64-bit image"
        assert int.from_bytes(hdr[12:16], "little") == 6, "not MH_DYLIB"
        if shutil.which("codesign"):
            r = run(["codesign", "-v", lib])
            assert r.returncode == 0, r
        import ctypes
        dll = ctypes.CDLL(lib)
        assert dll.add(2, 3) == 9
        assert dll.apply(5, 6) == 15
        assert dll.heap_len(b"abcdef") == 6
        assert ctypes.c_int.in_dll(dll, "g").value == 4

        # Multi-TU executable and dylib, still with no external tools.
        ma = os.path.join(td, "ma.c")
        mb = os.path.join(td, "mb.c")
        mex = os.path.join(td, "multi")
        with open(ma, "w") as f:
            f.write(r'''
int shared_g = 10;
static int helper(int x) { return x + 1; }
const char *shared_msg = "lib";
int add_shared(int a, int b) { return helper(a) + b + shared_g; }
''')
        with open(mb, "w") as f:
            f.write(r'''
#include <stdio.h>
extern int shared_g;
extern const char *shared_msg;
int add_shared(int, int);
static int helper(int x) { return x * 3; }
int main(void) {
    printf("%s %d %d\n", shared_msg, add_shared(1, 2), helper(4));
    return 0;
}
''')
        r = run([CF, "--link", "-o", mex, ma, mb], env=no_tools)
        assert r.returncode == 0, r
        r = run([mex])
        assert r.returncode == 0 and r.stdout.strip() == "lib 14 12", (r, r.stdout)
        if shutil.which("codesign"):
            assert run(["codesign", "-v", mex]).returncode == 0

        ml = os.path.join(td, "multi.dylib")
        mc = os.path.join(td, "mc.c")
        with open(mc, "w") as f:
            f.write("int triple(int x) { return x * 3; }\n")
        r = run([CF, "--link", "-shared", "-o", ml, ma, mc], env=no_tools)
        assert r.returncode == 0, r
        if shutil.which("codesign"):
            assert run(["codesign", "-v", ml]).returncode == 0
        mdll = ctypes.CDLL(ml)
        assert mdll.add_shared(1, 2) == 14 and mdll.triple(4) == 12

        if nm:
            r = run([nm, gcexe])
            assert r.returncode == 0, r
            syms = {line.split()[-1] for line in r.stdout.splitlines() if line}
            for gone in ("_unused_leaf", "_unused_path", "_unused_callback",
                         "_unused_pointer", "_keep_me"):
                assert gone not in syms, (gone, syms)
            assert "_main" in syms and "_callback" in syms, syms
            r = run([CF, "--gc-functions", "--keep-function=keep_me",
                     "-o", gcexe, gcs], env=no_tools)
            assert r.returncode == 0, r
            r = run([nm, gcexe])
            syms = {line.split()[-1] for line in r.stdout.splitlines() if line}
            assert "_keep_me" in syms and "_unused_path" not in syms, syms
        # Self-contained DWARF with -g and split --debug-file companions.
        dwarf = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
        if dwarf:
            dbg_src = os.path.join(td, "dbg.c")
            dbg_out = os.path.join(td, "dbgapp")
            dbg_cmp = os.path.join(td, "dbgapp.dbg")
            with open(dbg_src, "w") as f:
                f.write("int add(int n) {\n    return n + 4;\n}\n"
                        "int main(void) {\n    int v = add(1);\n    return v - 5;\n}\n")
            r = run([CF, "--exe", "-g", "-o", dbg_out, dbg_src], env=no_tools)
            assert r.returncode == 0, r
            r = run([dwarf, "--verify", dbg_out])
            assert r.returncode == 0, r
            r = run([dwarf, "--debug-line", dbg_out])
            assert r.returncode == 0 and "dbg.c" in r.stdout, r
            r = run([CF, "--exe", "-g", f"--debug-file={dbg_cmp}", "-o", dbg_out, dbg_src],
                    env=no_tools)
            assert r.returncode == 0, r
            raw = open(dbg_out, "rb").read()
            assert b".debug_line" not in raw and b"__debug_line" not in raw
            assert run([dwarf, "--verify", dbg_cmp]).returncode == 0
            u1 = run([dwarf, "--uuid", dbg_out]).stdout.split()[1]
            u2 = run([dwarf, "--uuid", dbg_cmp]).stdout.split()[1]
            assert u1 == u2, (u1, u2)
            if shutil.which("codesign"):
                assert run(["codesign", "-v", dbg_out]).returncode == 0
            # x86-64 with DWARF.
            x64dbg = os.path.join(td, "dbg-x64")
            r = run([CF, "--arch=x64", "--exe", "-g", "-o", x64dbg, dbg_src], env=no_tools)
            assert r.returncode == 0, r
            assert run([dwarf, "--verify", x64dbg]).returncode == 0
            assert "dbg.c" in run([dwarf, "--debug-line", x64dbg]).stdout
            # Multi-TU --link with DWARF.
            ma_dbg = os.path.join(td, "ma_dbg.c")
            mb_dbg = os.path.join(td, "mb_dbg.c")
            with open(ma_dbg, "w") as f:
                f.write("int helper(int n) {\n    return n + 2;\n}\n")
            with open(mb_dbg, "w") as f:
                f.write("int helper(int);\nint main(void) {\n    return helper(1) - 3;\n}\n")
            mdbg = os.path.join(td, "multi-dbg")
            r = run([CF, "--link", "-g", "-o", mdbg, ma_dbg, mb_dbg], env=no_tools)
            assert r.returncode == 0, r
            assert run([mdbg]).returncode == 0
            out = run([dwarf, "--debug-line", mdbg]).stdout
            assert "ma_dbg.c" in out and "mb_dbg.c" in out, out
            assert run([dwarf, "--verify", mdbg]).returncode == 0

        # x86-64 self-contained Mach-O TLS/TLV under Rosetta when available.
        if can_run_x64:
            xm_tls_src = os.path.join(td, "mtls_x64.c")
            xm_tls_exe = os.path.join(td, "mtls_x64")
            with open(xm_tls_src, "w") as f:
                f.write(r'''
#include <stdio.h>
__thread int t = 5;
static _Thread_local int z;
static int bump(void) { static __thread int l = 30; return ++l; }
int main(void) {
    t += 3; z = 4; int a = bump(), b = bump();
    printf("xtls %d %d %d %d\n", t, z, a, b);
    return t != 8 || z != 4 || a != 31 || b != 32;
}
''')
            r = run([CF, "--arch=x64", "--exe", "-o", xm_tls_exe, xm_tls_src], env=no_tools)
            assert r.returncode == 0, r
            r = run_x64([xm_tls_exe])
            assert r.returncode == 0 and r.stdout.strip() == "xtls 8 4 31 32", (r, r.stdout)
            if shutil.which("codesign"):
                assert run(["codesign", "-v", xm_tls_exe]).returncode == 0

        # Self-contained Mach-O TLS/TLV: executable, dylib and multi-TU link.
        tls_src = os.path.join(td, "tls.c")
        tls_exe = os.path.join(td, "tlsapp")
        with open(tls_src, "w") as f:
            f.write(r'''
#include <pthread.h>
#include <stdio.h>
__thread int t = 5;
static _Thread_local int z;
static int bump(void) { static __thread int local = 30; return ++local; }
static void *worker(void *arg) {
    long id = (long)arg;
    if (t != 5 || z != 0) return (void *)2;
    for (int i = 0; i < 10; i++) t += (int)id;
    return t == 5 + 10 * id ? 0 : (void *)3;
}
int main(void) {
    pthread_t th; void *r; int bad = 0;
    t += 3; z = 4; int a = bump(); int b = bump();
    if (pthread_create(&th, 0, worker, (void *)2) || pthread_join(th, &r) || r) bad = 1;
    printf("tls %d %d %d %d %d\n", bad, t, z, a, b);
    return bad || t != 8 || z != 4 || a != 31 || b != 32;
}
''')
        r = run([CF, "--exe", "-o", tls_exe, tls_src], env=no_tools)
        assert r.returncode == 0, r
        r = run([tls_exe])
        assert r.returncode == 0 and r.stdout.strip() == "tls 0 8 4 31 32", (r, r.stdout)
        if shutil.which("codesign"):
            assert run(["codesign", "-v", tls_exe]).returncode == 0
        check_tlv(open(tls_exe, "rb").read())

        tls_lib_src = os.path.join(td, "tlslib.c")
        tls_lib = os.path.join(td, "libtls.dylib")
        with open(tls_lib_src, "w") as f:
            f.write("__thread int lt = 6;\nstatic __thread int lz = 2;\n"
                    "int bump(void) { lt += 2; lz += 1; return lt + lz; }\n")
        r = run([CF, "-dynamiclib", "-o", tls_lib, tls_lib_src], env=no_tools)
        assert r.returncode == 0, r
        if shutil.which("codesign"):
            assert run(["codesign", "-v", tls_lib]).returncode == 0
        import ctypes as _ct
        tdll = _ct.CDLL(tls_lib)
        tdll.bump.restype = _ct.c_int
        assert tdll.bump() == 11 and tdll.bump() == 14

        ta = os.path.join(td, "tls_a.c")
        tb = os.path.join(td, "tls_b.c")
        tmulti = os.path.join(td, "tls_multi")
        with open(ta, "w") as f:
            f.write(r'''
__thread int named = 7;
__thread int zero;
int *defined_address(void) { return &named; }
int *zero_address(void) { return &zero; }
''')
        with open(tb, "w") as f:
            f.write(r'''
#include <pthread.h>
extern __thread int named;
extern __thread int zero;
int *defined_address(void);
int *zero_address(void);
static void *worker(void *unused) {
    if (&named != defined_address() || named != 7 || ++zero != 1) return (void *)1;
    return ++named == 8 ? 0 : (void *)2;
}
int main(void) {
    pthread_t t;
    void *result;
    if (&named != defined_address() || &zero != zero_address() || ++named != 8) return 1;
    zero = 23;
    if (pthread_create(&t, 0, worker, 0) || pthread_join(t, &result)) return 2;
    return result || named != 8 || zero != 23;
}
''')
        xmulti = os.path.join(td, "tls_multi_x64")
        for inputs in ((ta, tb), (tb, ta)):
            r = run([CF, "--link", "-o", tmulti, *inputs], env=no_tools)
            assert r.returncode == 0, r
            r = run([tmulti])
            assert r.returncode == 0, r

            # Inspect both x64 orders even on machines without Rosetta.
            r = run([CF, "--arch=x64", "--link", "-o", xmulti, *inputs], env=no_tools)
            assert r.returncode == 0, r
            raw = open(xmulti, "rb").read()
            descriptors, template = check_tlv(raw)
            assert b"__tlv_bootstrap" in raw and len(descriptors) == 48
            offsets = [struct.unpack_from("<Q", descriptors, i)[0] for i in (16, 40)]
            assert [struct.unpack_from("<i", template, off)[0] for off in offsets] == [7, 0]
            if can_run_x64:
                r = run_x64([xmulti])
                assert r.returncode == 0, r
        for args in (["-c", ta], ["-c", tb], ["-dynamiclib", ta], ["--link", "-shared", ta, tb]):
            r = run([CF, "--arch=x64", "-o", obj, *args], env=no_tools)
            assert r.returncode != 0 and "TLS is unsupported" in r.stderr, r
        r = run([CF, "--arch=x64", "--link", "-o", xmulti, tb], env=no_tools)
        assert r.returncode != 0 and "no x86-64 Mach-O TLS definition" in r.stderr, r
        xlink = [CF, "--arch=x64", "--link", "-o", xmulti]
        tc = os.path.join(td, "tls_c.c")
        for use in ("int main(void) { return named; }",
                    "int *saved = &named; int main(void) { return *saved; }"):
            with open(tc, "w") as f:
                f.write("extern int named; " + use + "\n")
            r = run([*xlink, tc, ta], env=no_tools)
            assert r.returncode != 0 and "non-TLS reference" in r.stderr and "'named'" in r.stderr, r
        with open(tc, "w") as f:
            f.write("__thread int named = 9;\n")
        r = run([*xlink, ta, tb, tc], env=no_tools)
        assert r.returncode != 0 and "duplicate definition" in r.stderr and "'named'" in r.stderr, r
        with open(tc, "w") as f:
            f.write("static __thread int named = 9; int local_value(void) { return named; }\n")
        r = run([*xlink, tc, ta, tb], env=no_tools)
        assert r.returncode == 0, r
        assert len(check_tlv(open(xmulti, "rb").read())[0]) == 3 * 24
    print("[PASS] self-contained Mach-O arm64 executable, TLS, signature and GC")
    return 0


if __name__ == "__main__":
    sys.exit(main())
