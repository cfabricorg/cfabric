#!/usr/bin/env python3
"""Windows x64 cross-target tests.

The compiler runs on the POSIX host and emits PE32+ executables and COFF
objects.  Structural checks always run; execution checks use Wine when it is
installed, and are reported as skipped otherwise.

    python3 tests/linker/test_windows_target.py
    make test-windows
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def find_tool(name, *fallbacks):
    found = shutil.which(name)
    if found:
        return found
    for path in fallbacks:
        if os.path.exists(path) and os.access(path, os.X_OK):
            return path
    return None


LLVM_READOBJ = find_tool("llvm-readobj", "/opt/homebrew/opt/llvm/bin/llvm-readobj")
WINE = os.environ.get("CF_WINE") or shutil.which("wine") or shutil.which("wine64")

# Wine's built-in UCRT exports the printf family as stubs.  msvcrt.dll is
# present on every supported Windows release and is fully implemented by Wine,
# so use it for the local execution checks.
COMPILE_ENV = dict(os.environ, CF_WIN_MSVCRT="1")


def run(cmd, **kw):
    kw.setdefault("cwd", ROOT)
    kw.setdefault("timeout", 60)
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def compile_exe(td, name, source, extra=None):
    src = os.path.join(td, name + ".c")
    with open(src, "w") as f:
        f.write(source)
    exe = os.path.join(td, name + ".exe")
    cmd = [CFABRIC, "--target=x86_64-windows", "--exe", "-o", exe]
    cmd += extra or []
    cmd.append(src)
    p = run(cmd, env=COMPILE_ENV)
    if p.returncode != 0:
        raise AssertionError(f"compile {name} failed:\n{p.stderr}")
    return exe


def check_pe(path, expect_imports):
    data = open(path, "rb").read()
    if data[:2] != b"MZ":
        raise AssertionError("missing DOS header")
    if b"PE\0\0" not in data[:0x100]:
        raise AssertionError("missing PE signature")
    if LLVM_READOBJ:
        p = run([LLVM_READOBJ, "--file-headers", "--coff-imports", path])
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        if "IMAGE_FILE_MACHINE_AMD64" not in p.stdout:
            raise AssertionError("not an x86-64 PE image")
        for imp in expect_imports:
            if imp not in p.stdout:
                raise AssertionError(f"missing import {imp}")


def run_wine(exe, expected, cwd=None):
    if not WINE:
        return None
    p = run([WINE, exe], cwd=cwd or ROOT, env=dict(os.environ, WINEDEBUG="-all"))
    out = p.stdout.replace("\r\n", "\n")
    if out != expected:
        raise AssertionError(f"output mismatch\nexpected={expected!r}\ngot={out!r}\nstderr={p.stderr[-500:]!r}")
    return True


def check_gc(td):
    a = os.path.join(td, "gc_a.c")
    b = os.path.join(td, "gc_b.c")
    with open(a, "w") as f:
        f.write("""
            #include <stdio.h>
            int answer(int x);
            int main(void) { printf("%d\\n", answer(41)); return 0; }
        """)
    with open(b, "w") as f:
        f.write("""
            #include <math.h>
            double unused_callback(double x) { return cos(x); }
            double (*unused_pointer)(double) = unused_callback;
            static __attribute__((noinline)) int add_one(int x) { return x + 1; }
            static int (*callback)(int) = add_one;
            static __attribute__((noinline)) int forward(int x) { return callback(x); }
            int answer(int x) { return forward(x); }
        """)
    target = [CFABRIC, "--target=x86_64-windows", "--gc-functions"]
    obj = os.path.join(td, "gc.obj")
    result = run([*target, "-c", "-o", obj, b], env=COMPILE_ENV)
    assert result.returncode == 0, result.stderr
    result = run([LLVM_READOBJ, "--symbols", "--relocations", obj])
    assert result.returncode == 0, result.stderr
    assert result.stdout.count("Selection: NoDuplicates") >= 5, result.stdout
    assert "IMAGE_REL_AMD64_REL32" in result.stdout, result.stdout

    exe = os.path.join(td, "gc.exe")
    for inputs in ((a, b), (b, a)):
        result = run([*target, "--exe", "-o", exe, *inputs], env=COMPILE_ENV)
        assert result.returncode == 0, result.stderr
        result = run([LLVM_READOBJ, "--coff-imports", exe])
        assert result.returncode == 0 and "cos" not in result.stdout, result.stdout
        ran = run_wine(exe, "42\n")
    return ran


def main():
    if not os.path.exists(CFABRIC):
        print("SKIP: cfabric is not built")
        return 0
    if not LLVM_READOBJ:
        print("SKIP: llvm-readobj is not available")
        return 0

    td = tempfile.mkdtemp(prefix="cf-windows-")
    failures = 0
    executed = 0

    def case(name, source, expected, imports=("msvcrt.dll", "ExitProcess")):
        nonlocal failures, executed
        try:
            exe = compile_exe(td, name, source)
            check_pe(exe, imports)
            ran = run_wine(exe, expected)
            executed += 1 if ran else 0
            print(f"  [PASS] {name}" + ("" if ran else " (structure only)"))
        except Exception as e:
            failures += 1
            print(f"  [FAIL] {name}: {e}")

    print("=== Windows x64 target ===")
    case("hello",
         '#include <stdio.h>\n'
         'int main(void){ printf("hi %d %.2f %lld\\n", 42, 3.5, 1234567890123LL); return 0; }\n',
         "hi 42 3.50 1234567890123\n")

    case("globals",
         '#include <stdio.h>\n'
         'static int counter = 7;\n'
         'static const char *msg = "globals";\n'
         'static double scale = 2.5;\n'
         'int main(void){ printf("%s %d %.2f\\n", msg, counter + 1, scale * 2); return 0; }\n',
         "globals 8 5.00\n")

    case("tls",
         '#include <stdio.h>\n'
         '__thread int t = 5;\n'
         'static _Thread_local int z;\n'
         'static int bump(void) { static __thread int local = 30; return ++local; }\n'
         'int main(void) {\n'
         '    t += 3; z = 4; int a = bump(), b = bump();\n'
         '    printf("tls %d %d %d %d\\n", t, z, a, b);\n'
         '    return t != 8 || z != 4 || a != 31 || b != 32;\n'
         '}\n',
         "tls 8 4 31 32\n")

    case("mixed_abi",
         '#include <stdio.h>\n'
         'static long mix(int a, double b, int c, double d, int e, double f) {\n'
         '    return a + (long)b + c + (long)d + e + (long)f;\n'
         '}\n'
         'int main(void){ printf("%ld\\n", mix(1, 2.0, 3, 4.0, 5, 6.0)); return 0; }\n',
         "21\n")

    case("callback_heap",
         '#include <stdio.h>\n'
         '#include <stdlib.h>\n'
         '#include <string.h>\n'
         'static int cmp(const void *a, const void *b) {\n'
         '    int x = *(const int *)a, y = *(const int *)b;\n'
         '    return (x > y) - (x < y);\n'
         '}\n'
         'int main(void) {\n'
         '    int v[8] = {5,1,7,3,2,8,0,6};\n'
         '    char *p = malloc(32);\n'
         '    qsort(v, 8, sizeof(int), cmp);\n'
         '    strcpy(p, "heap");\n'
         '    printf("%s %d %d %d\\n", p, v[0], v[1], v[7]);\n'
         '    free(p);\n'
         '    return 0;\n'
         '}\n',
         "heap 0 1 8\n")

    case("large_frame",
         '#include <stdio.h>\n'
         'static int big(int n){ volatile int a[4096]; int i; for (i = 0; i < 4096; i++) a[i] = i; return a[n & 4095] + a[0]; }\n'
         'int main(void){ printf("%d\\n", big(123)); return 0; }\n',
         "123\n")

    # PE TLS directory and section structure.
    try:
        exe = os.path.join(td, "tls.exe")
        assert os.path.exists(exe)
        data = open(exe, "rb").read()
        coff = int.from_bytes(data[0x3C:0x40], "little") + 4
        nsec = int.from_bytes(data[coff + 2:coff + 4], "little")
        optsz = int.from_bytes(data[coff + 16:coff + 18], "little")
        opt = coff + 20
        tls_rva = int.from_bytes(data[opt + 112 + 9 * 8:opt + 112 + 9 * 8 + 4], "little")
        tls_size = int.from_bytes(data[opt + 112 + 9 * 8 + 4:opt + 112 + 9 * 8 + 8], "little")
        assert tls_rva != 0 and tls_size == 40, (hex(tls_rva), tls_size)
        secs = {}
        sec = opt + optsz
        for i in range(nsec):
            off = sec + i * 40
            name = data[off:off + 8].split(b"\0", 1)[0].decode()
            vsize, rva, rawsize, rawoff = [int.from_bytes(data[off + 8 + k * 4:off + 12 + k * 4], "little")
                                           for k in range(4)]
            secs[name] = (rva, vsize, rawoff)
        assert ".tls" in secs and secs[".tls"][0] <= tls_rva < secs[".tls"][0] + secs[".tls"][1], secs
        print("  [PASS] pe_tls_directory")
    except Exception as e:
        failures += 1
        print(f"  [FAIL] pe_tls_directory: {e}")

    # Data-model checks: these are compile-time assertions, so only the
    # object/executable generation path is exercised.
    try:
        src = os.path.join(td, "model.c")
        with open(src, "w") as f:
            f.write(
                '#include <stddef.h>\n'
                '#include <stdint.h>\n'
                '_Static_assert(sizeof(long) == 4, "long");\n'
                '_Static_assert(sizeof(void *) == 8, "ptr");\n'
                '_Static_assert(sizeof(size_t) == 8, "size_t");\n'
                '_Static_assert(sizeof(wchar_t) == 2, "wchar_t");\n'
                '_Static_assert(sizeof(long long) == 8, "long long");\n'
                'int main(void){ return 0; }\n')
        obj = os.path.join(td, "model.exe")
        p = run([CFABRIC, "--target=x86_64-windows", "--exe", "-o", obj, src], env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        check_pe(obj, ("ExitProcess",))
        print("  [PASS] data_model")
    except Exception as e:
        failures += 1
        print(f"  [FAIL] data_model: {e}")

    # COFF object and a two-TU in-process link.
    try:
        src = os.path.join(td, "obj.c")
        with open(src, "w") as f:
            f.write('#include <stdio.h>\nint main(void){ puts("obj"); return 0; }\n')
        obj = os.path.join(td, "obj.obj")
        p = run([CFABRIC, "--target=x86_64-windows", "-c", "-o", obj, src], env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        info = run([LLVM_READOBJ, "--file-headers", "--relocations", obj])
        if "IMAGE_FILE_MACHINE_AMD64" not in info.stdout:
            raise AssertionError("not an x86-64 COFF object")
        if "IMAGE_REL_AMD64_ADDR64" not in info.stdout:
            raise AssertionError("missing absolute relocation")
        print("  [PASS] coff_object")
    except Exception as e:
        failures += 1
        print(f"  [FAIL] coff_object: {e}")

    try:
        a = os.path.join(td, "link_a.c")
        b = os.path.join(td, "link_b.c")
        with open(a, "w") as f:
            f.write('#include <stdio.h>\nint add(int, int);\nint main(void){ printf("%d\\n", add(20, 22)); return 0; }\n')
        with open(b, "w") as f:
            f.write('int add(int a, int b){ return a + b; }\n')
        exe = os.path.join(td, "link.exe")
        p = run([CFABRIC, "--target=x86_64-windows", "--link", "-o", exe, a, b], env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        check_pe(exe, ("msvcrt.dll", "ExitProcess"))
        ran = run_wine(exe, "42\n")
        executed += 1 if ran else 0
        print("  [PASS] multi_tu_link" + ("" if ran else " (structure only)"))
    except Exception as e:
        failures += 1
        print(f"  [FAIL] multi_tu_link: {e}")

    try:
        ran = check_gc(td)
        executed += 1 if ran else 0
        print("  [PASS] function collection" + ("" if ran else " (structure only)"))
    except Exception as e:
        failures += 1
        print(f"  [FAIL] function collection: {e}")

    try:
        dllsrc = os.path.join(td, "dll.c")
        dll = os.path.join(td, "cfwin_test.dll")
        hostsrc = os.path.join(td, "dllhost.c")
        hostexe = os.path.join(td, "dllhost.exe")
        with open(dllsrc, "w") as f:
            f.write("int g = 4;\nint add(int a, int b) { return a + b + g; }\n")
        p = run([CFABRIC, "--target=x86_64-windows", "-shared", "-o", dll, dllsrc])
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        check_pe(dll, ())
        if LLVM_READOBJ:
            info = run([LLVM_READOBJ, "--file-headers", "--coff-exports", dll])
            if "IMAGE_FILE_DLL" not in info.stdout:
                raise AssertionError("DLL characteristic missing")
            if "Name: add" not in info.stdout:
                raise AssertionError("add export missing\n" + info.stdout)
        with open(hostsrc, "w") as f:
            f.write(
                'extern void *LoadLibraryA(const char *);\n'
                'extern void *GetProcAddress(void *, const char *);\n'
                'extern int printf(const char *, ...);\n'
                'int main(void) {\n'
                '    void *h = LoadLibraryA("cfwin_test.dll");\n'
                '    if (!h) return 1;\n'
                '    int (*fn)(int, int) = (int (*)(int, int))GetProcAddress(h, "add");\n'
                '    if (!fn) return 2;\n'
                '    int r = fn(2, 3);\n'
                '    printf("dll=%d\\n", r);\n'
                '    return r != 9;\n'
                '}\n')
        p = run([CFABRIC, "--target=x86_64-windows", "--exe", "-o", hostexe, hostsrc],
                env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        ran = run_wine(hostexe, "dll=9\n", cwd=td)
        executed += 1 if ran else 0
        print("  [PASS] dll_exports" + ("" if ran else " (structure only)"))
    except Exception as e:
        failures += 1
        print(f"  [FAIL] dll_exports: {e}")

    try:
        dllsrc = os.path.join(td, "tlsdll.c")
        dll = os.path.join(td, "cfwin_tls.dll")
        hostsrc = os.path.join(td, "tlshost.c")
        hostexe = os.path.join(td, "tlshost.exe")
        with open(dllsrc, "w") as f:
            f.write("__thread int lt = 5;\nint bump(void) { return ++lt; }\n")
        p = run([CFABRIC, "--target=x86_64-windows", "-shared", "-o", dll, dllsrc])
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        with open(hostsrc, "w") as f:
            f.write(
                'extern void *LoadLibraryA(const char *);\n'
                'extern void *GetProcAddress(void *, const char *);\n'
                'extern int printf(const char *, ...);\n'
                'int main(void) {\n'
                '    void *h = LoadLibraryA("cfwin_tls.dll");\n'
                '    if (!h) return 1;\n'
                '    int (*fn)(void) = (int (*)(void))GetProcAddress(h, "bump");\n'
                '    if (!fn) return 2;\n'
                '    printf("dlltls=%d %d\\n", fn(), fn());\n'
                '    return 0;\n'
                '}\n')
        p = run([CFABRIC, "--target=x86_64-windows", "--exe", "-o", hostexe, hostsrc],
                env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        ran = run_wine(hostexe, "dlltls=6 7\n", cwd=td)
        executed += 1 if ran else 0
        print("  [PASS] dll_tls" + ("" if ran else " (structure only)"))
    except Exception as e:
        failures += 1
        print(f"  [FAIL] dll_tls: {e}")

    try:
        a = os.path.join(td, "md_a.c")
        b = os.path.join(td, "md_b.c")
        dll = os.path.join(td, "cfwin_multi.dll")
        hostsrc = os.path.join(td, "md_host.c")
        hostexe = os.path.join(td, "md_host.exe")
        with open(a, "w") as f:
            f.write("int g = 4;\nint add(int a, int b) { return a + b + g; }\n")
        with open(b, "w") as f:
            f.write("int twice(int x) { return 2 * x; }\n")
        p = run([CFABRIC, "--target=x86_64-windows", "--link", "-shared",
                 "-o", dll, a, b])
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        check_pe(dll, ())
        if LLVM_READOBJ:
            info = run([LLVM_READOBJ, "--file-headers", "--coff-exports", dll])
            if "IMAGE_FILE_DLL" not in info.stdout or "Name: add" not in info.stdout \
                    or "Name: twice" not in info.stdout:
                raise AssertionError("multi-TU DLL exports missing\n" + info.stdout)
            if "__cf_init_globals" in info.stdout:
                raise AssertionError("internal initializer exported")
        with open(hostsrc, "w") as f:
            f.write(
                'extern void *LoadLibraryA(const char *);\n'
                'extern void *GetProcAddress(void *, const char *);\n'
                'extern int printf(const char *, ...);\n'
                'int main(void) {\n'
                '    void *h = LoadLibraryA("cfwin_multi.dll");\n'
                '    if (!h) return 1;\n'
                '    int (*f)(int, int) = (int (*)(int, int))GetProcAddress(h, "add");\n'
                '    int (*t)(int) = (int (*)(int))GetProcAddress(h, "twice");\n'
                '    if (!f || !t) return 2;\n'
                '    int r = f(2, 3), s = t(21);\n'
                '    printf("multi=%d,%d\\n", r, s);\n'
                '    return r != 9 || s != 42;\n'
                '}\n')
        p = run([CFABRIC, "--target=x86_64-windows", "--exe", "-o", hostexe, hostsrc],
                env=COMPILE_ENV)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        ran = run_wine(hostexe, "multi=9,42\n", cwd=td)
        executed += 1 if ran else 0
        print("  [PASS] dll_multi_tu" + ("" if ran else " (structure only)"))
    except Exception as e:
        failures += 1
        print(f"  [FAIL] dll_multi_tu: {e}")

    print(f"\nWindows x64 target: {executed} program(s) executed under Wine")
    if failures:
        print(f"{failures} failure(s)")
    shutil.rmtree(td, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
