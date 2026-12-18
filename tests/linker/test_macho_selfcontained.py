#!/usr/bin/env python3
"""Self-contained native Mach-O arm64 executable writer.

CFabric must create an arm64 macOS executable without invoking a compiler
driver, linker or codesign: the test runs cfabric with PATH pointing at a
non-existent directory, checks the executable, its ad-hoc signature, and runs
it.  It also checks direct object output and --gc-functions symbol pruning.
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)


def main():
    if sys.platform != "darwin" or platform.machine() != "arm64":
        print("[SKIP] self-contained Mach-O arm64 tests require macOS arm64")
        return 0
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0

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

        # x86-64 executable (run natively or through Rosetta 2).
        def run_x64(cmd):
            if platform.machine() == "x86_64":
                return run(cmd)
            return run(["arch", "-x86_64", *cmd])

        if platform.machine() == "x86_64" or run(["arch", "-x86_64", "/usr/bin/true"]).returncode == 0:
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
        if platform.machine() == "x86_64" or run(["arch", "-x86_64", "/usr/bin/true"]).returncode == 0:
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
        raw = open(tls_exe, "rb").read()
        assert int.from_bytes(raw[24:28], "little") & 0x800000, "MH_HAS_TLV_DESCRIPTORS missing"
        ncmds = int.from_bytes(raw[16:20], "little")
        pos = 32
        sections = {}
        for _ in range(ncmds):
            cmd, sz = struct_unpack = int.from_bytes(raw[pos:pos+4], "little"), int.from_bytes(raw[pos+4:pos+8], "little")
            if cmd == 0x19:
                nsects = int.from_bytes(raw[pos+64:pos+68], "little")
                for si in range(nsects):
                    sec = pos + 72 + si * 80
                    name = raw[sec:sec+16].split(b"\0", 1)[0].decode()
                    sections[name] = (int.from_bytes(raw[sec+32:sec+36], "little"),
                                      int.from_bytes(raw[sec+40:sec+44], "little"),
                                      int.from_bytes(raw[sec+64:sec+68], "little"))
            pos += sz
        assert "__thread_vars" in sections and "__thread_data" in sections, sections
        assert sections["__thread_vars"][2] & 0xff == 0x13, sections
        assert sections["__thread_data"][2] & 0xff == 0x11, sections
        assert sections["__thread_vars"][0] > 0 and sections["__thread_data"][0] > 0, sections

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
            f.write("__thread int shared_tls = 10;\nint bump_shared(void) { return ++shared_tls; }\n")
        with open(tb, "w") as f:
            f.write("extern __thread int shared_tls;\nextern int bump_shared(void);\n"
                    "int main(void) { return bump_shared() == 11 && shared_tls == 11 ? 0 : 1; }\n")
        for inputs in ((ta, tb), (tb, ta)):
            r = run([CF, "--link", "-o", tmulti, *inputs], env=no_tools)
            assert r.returncode == 0, r
            r = run([tmulti])
            assert r.returncode == 0, r
    print("[PASS] self-contained Mach-O arm64 executable, TLS, signature and GC")
    return 0


if __name__ == "__main__":
    sys.exit(main())
