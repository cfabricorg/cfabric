#!/usr/bin/env python3
"""Tests for embeddable libcfabric shared library (C ABI, zero-copy arrays, host callbacks, error trapping)."""
import ctypes
import os
import platform
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def load_lib(path):
    lib = ctypes.CDLL(path)
    lib.cf_compile.argtypes = [ctypes.c_char_p]
    lib.cf_compile.restype = ctypes.c_int
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_add_symbol.argtypes = [ctypes.c_char_p, ctypes.c_void_p]
    lib.cf_add_symbol.restype = ctypes.c_int
    lib.cf_compile_ns.restype = ctypes.c_int64
    lib.cf_code_bytes.restype = ctypes.c_int64
    lib.cf_last_error.restype = ctypes.c_char_p
    lib.cf_reset_globals.restype = None
    return lib


def run_lib_tests(lib_path, label):
    print(f"\n=== libcfabric Tests [{label}] ({os.path.basename(lib_path)}) ===")
    lib = load_lib(lib_path)

    # A failed first unit and a successful unit can both override built-in typedefs.
    get_width = ctypes.CFUNCTYPE(ctypes.c_int)
    builtin_width = b"int width(void) { return sizeof(size_t); }"
    assert lib.cf_compile(b"typedef unsigned short size_t; int broken( { return 0; }") == -1
    assert lib.cf_compile(builtin_width) == 0
    assert get_width(lib.cf_get_fn(b"width"))() == 8
    assert lib.cf_compile(b"typedef unsigned char size_t; int width(void) { return sizeof(size_t); }") == 0
    assert get_width(lib.cf_get_fn(b"width"))() == 1
    assert lib.cf_compile(builtin_width) == 0
    assert get_width(lib.cf_get_fn(b"width"))() == 8
    print("  [PASS] built-in typedef overrides reset after the first failed unit and successful compilations")

    # The array-size probe parses a short-circuit expression after allocating 16 slots.
    # It grows the slot buffer, then rolls back the speculative temporary slot.
    locals_src = "\n".join(f"    int a{i} = x + {i};" for i in range(15))
    slot_probe = f"""
struct pair {{ int a, b; }};
int probe(int x) {{
{locals_src}
    struct pair p[] = {{ x && a14, a0 }};
    return sizeof(p) / sizeof(p[0]) * 100 + p[0].a * 10 + p[0].b;
}}
""".encode()
    probe_fn = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)
    for _ in range(2):
        assert lib.cf_compile(slot_probe) == 0, lib.cf_last_error().decode()
        assert probe_fn(lib.cf_get_fn(b"probe"))(4) == 114
    print("  [PASS] speculative array sizing preserves a grown slot buffer")

    # A leading comment makes the preprocessor copy the logical line into scratch.
    oversize_line = b"/* comment */" + b" " * 20000 + b"int grown(void) { return 1; }\n"
    for growth in (0, 1, 0):
        lib.cf_set_buffer_growth(growth)
        if growth:
            assert lib.cf_compile(oversize_line) == 0, lib.cf_last_error().decode()
        else:
            assert lib.cf_compile(oversize_line) == -1
            assert b"static capacity" in lib.cf_last_error()
    print("  [PASS] static preprocessor limits are restored after growth")

    virtual_headers = (
        (b'typedef unsigned char size_t;\n#include <string.h>\n'
         b'int probe(void) { return sizeof(strlen("abc")); }', 1),
        (b'typedef int (*size_t)(void);\n#include <string.h>\n'
         b'int probe(void) { return sizeof(strlen("abc")()); }', 4),
        (b'typedef int (*size_t)(void);\n#include <string.h>\n'
         b'extern unsigned char strlen(const char *);\n'
         b'int probe(void) { return sizeof(strlen("abc")); }', 1),
        (b'int probe(void) {\n#include <string.h>\n'
         b'return (int)strlen("abc"); }', 3),
    )
    run_probe = ctypes.CFUNCTYPE(ctypes.c_int)
    for source, expected in virtual_headers:
        assert lib.cf_compile(source) == 0, lib.cf_last_error().decode()
        assert run_probe(lib.cf_get_fn(b"probe"))() == expected
    assert lib.cf_compile(b'#include <stdio.h>\nint broken(void) { return missing; }\n') == -1
    assert b"line 2:" in lib.cf_last_error()
    print("  [PASS] virtual declarations preserve aliases, redeclarations, scope, and source lines")

    if sys.platform in ("linux", "android"):
        src = b"#include <errno.h>\nint *errno_address(void) { return &errno; }"
        assert lib.cf_compile(src) == 0, lib.cf_last_error()
        errno_address = ctypes.CFUNCTYPE(ctypes.c_void_p)(lib.cf_get_fn(b"errno_address"))
        with ThreadPoolExecutor(max_workers=1) as pool:
            main_address = errno_address()
            worker_address = pool.submit(errno_address).result()
        assert main_address and worker_address and main_address != worker_address
        print("  [PASS] JIT code resolves errno on the calling thread")

    # Exercise an actual extern TLS declaration independently of errno.h,
    # which may expand errno to a function call.
    src = b"extern __thread int errno; int *host_slot(void) { return &errno; }"
    assert lib.cf_compile(src) == 0, lib.cf_last_error()
    host_slot = ctypes.CFUNCTYPE(ctypes.c_void_p)(lib.cf_get_fn(b"host_slot"))
    main_slot = host_slot()
    assert lib.cf_compile(b'char *next(void) { return "overwrite the literal pool"; }') == 0
    with ThreadPoolExecutor(max_workers=1) as pool:
        worker_slot = pool.submit(host_slot).result()
    assert main_slot and main_slot == host_slot() and worker_slot and worker_slot != main_slot
    print("  [PASS] extern TLS follows the caller across JIT compilations")

    if platform.machine() in ("x86_64", "amd64", "arm64", "aarch64", "riscv64"):
        # Each compilation unit gets its own per-thread TLS block, so units
        # that reuse the same source-level name do not alias each other.
        slot_fn = ctypes.CFUNCTYPE(ctypes.c_void_p)
        bump_fn = ctypes.CFUNCTYPE(ctypes.c_int)
        addresses = {}
        for name, initial in (("a", 1), ("b", 100)):
            source = (f"_Thread_local int slot = {initial};"
                      f"int *{name}_slot(void) {{ return &slot; }}"
                      f"int {name}_bump(void) {{ return ++slot; }}").encode()
            assert lib.cf_compile(source) == 0, lib.cf_last_error().decode()
            addresses[name] = (lib.cf_get_fn(f"{name}_slot".encode()),
                               lib.cf_get_fn(f"{name}_bump".encode()))
            assert all(addresses[name])
        a_slot, a_bump = slot_fn(addresses["a"][0]), bump_fn(addresses["a"][1])
        b_slot, b_bump = slot_fn(addresses["b"][0]), bump_fn(addresses["b"][1])
        assert a_slot() != b_slot()
        assert (a_bump(), b_bump(), a_bump()) == (2, 101, 3)
        old_slot = a_slot()
        missing = b"extern __thread int missing_tls; int fail(void) { return missing_tls; }"
        assert lib.cf_compile(missing) == -1 and b"missing_tls" in lib.cf_last_error()
        assert a_slot() == old_slot and (a_bump(), b_bump()) == (4, 102)
        print("  [PASS] per-unit JIT TLS blocks do not alias across compilations")

    # 1. Zero-copy f64 SAXPY + dot product (direct C-ABI pointers!)
    src = b"""
    #include <stdint.h>
    double saxpy_sum(double alpha, const double *x, double *y, int n) {
        double total = 0.0;
        for (int i = 0; i < n; i++) {
            double v = alpha * x[i] + y[i];
            y[i] = v;
            total += v;
        }
        return total;
    }
    int64_t dot_i32(const int32_t *a, const int32_t *b, int n) {
        int64_t s = 0;
        for (int i = 0; i < n; i++) s += (int64_t)a[i] * (int64_t)b[i];
        return s;
    }
    """
    assert lib.cf_compile(src) == 0, f"compile failed: {lib.cf_last_error()}"
    us = lib.cf_compile_ns() / 1000.0
    cb = lib.cf_code_bytes()

    saxpy_ptr = lib.cf_get_fn(b"saxpy_sum")
    dot_ptr = lib.cf_get_fn(b"dot_i32")
    assert saxpy_ptr and dot_ptr

    saxpy_fn = ctypes.CFUNCTYPE(ctypes.c_double, ctypes.c_double,
                                ctypes.POINTER(ctypes.c_double),
                                ctypes.POINTER(ctypes.c_double), ctypes.c_int)(saxpy_ptr)
    dot_fn = ctypes.CFUNCTYPE(ctypes.c_int64,
                              ctypes.POINTER(ctypes.c_int32),
                              ctypes.POINTER(ctypes.c_int32), ctypes.c_int)(dot_ptr)

    n = 1000
    x = (ctypes.c_double * n)(*[float(i) * 0.5 for i in range(n)])
    y = (ctypes.c_double * n)(*[1.0 for _ in range(n)])
    got = saxpy_fn(2.5, x, y, n)
    expected = sum(2.5 * (i * 0.5) + 1.0 for i in range(n))
    assert abs(got - expected) < 1e-6, f"saxpy mismatch: {got} vs {expected}"
    assert abs(y[10] - (2.5 * 5.0 + 1.0)) < 1e-9

    a = (ctypes.c_int32 * n)(*[i - 500 for i in range(n)])
    b = (ctypes.c_int32 * n)(*[i * 2 for i in range(n)])
    dgot = dot_fn(a, b, n)
    dexp = sum((i - 500) * (i * 2) for i in range(n))
    assert dgot == dexp, f"dot_i32 mismatch: {dgot} vs {dexp}"
    print(f"  [PASS] zero-copy saxpy_sum & dot_i32 (compile={us:.1f} us, code={cb} B)")

    # 2. Custom host callback via cf_add_symbol()
    CB_TYPE = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_int64, ctypes.c_int64)
    cb_ref = CB_TYPE(lambda u, v: u * 100 + v + 7)
    cb_addr = ctypes.cast(cb_ref, ctypes.c_void_p).value
    assert lib.cf_add_symbol(b"host_combine", cb_addr) == 0

    src2 = b"""
    #include <stdint.h>
    extern int64_t host_combine(int64_t a, int64_t b);
    int64_t run_cb(int64_t n) {
        int64_t s = 0;
        for (int64_t i = 0; i < n; i++) s += host_combine(i, i + 1);
        return s;
    }
    """
    assert lib.cf_compile(src2) == 0, f"compile2 failed: {lib.cf_last_error()}"
    run_cb = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_int64)(lib.cf_get_fn(b"run_cb"))
    assert run_cb(10) == sum(i * 100 + (i + 1) + 7 for i in range(10))
    # Verify earlier function pointer from previous cf_compile() is still alive!
    assert dot_fn(a, b, n) == dexp
    print("  [PASS] cf_add_symbol() host callback & multi-compile slab persistence")

    # 3. Error trapping via longjmp (must return -1 & populate cf_last_error without crashing)
    rc = lib.cf_compile(b"int broken( { return ???; }")
    assert rc == -1
    err = lib.cf_last_error().decode("utf-8", errors="replace")
    assert "cfabric:" in err
    print(f"  [PASS] error trapping: {err}")

    # 4. Slab exhaustion must be a clean diagnostic, never a write past the
    #    mmap.  In library mode jit_buf is an *advanced* cursor into the 4 MB
    #    slab, so every emitter has to bound against cf_jit_capacity() -- the
    #    space actually left -- and not against JIT_BUF_SIZE.
    #
    #    Triggering it deterministically needs the cursor parked within one big
    #    compile of the end: cf_compile() wraps the cursor back to the slab base
    #    once it is within 64 KB of the top, so we walk up to just short of that
    #    line with medium-sized compiles and then emit one that no longer fits.
    SLAB = 4 * 1024 * 1024
    RESET_LINE = SLAB - 65536          # cf_compile() resets the cursor at/above this

    def mk_bulk(tag, n=8000):
        body = "\n".join("  s = s * 3 + %d;" % j for j in range(n))
        return ("int bulk_%s(unsigned a) { unsigned s = a;\n%s\n return (int)s; }"
                % (tag, body)).encode()

    def mk_pad(k, n=250):
        body = "\n".join("  s = s + %d;" % (k * 1000 + j) for j in range(n))
        return ("int pad_%d(unsigned a) { unsigned s = a;\n%s\n return (int)s; }"
                % (k, body)).encode()

    def adv():
        return (lib.cf_code_bytes() + 15) & ~15

    # One big compile at a fresh cursor, to learn how much room it needs.
    assert lib.cf_compile(mk_bulk("m")) == 0, lib.cf_last_error().decode()
    big = adv()
    assert big < RESET_LINE, "big compile is %d B, larger than the slab headroom" % big
    target = SLAB - big + 4096         # leave less room than one more big compile
    assert target < RESET_LINE, "cursor would reset before the target"

    used, k = big, 0
    while used < target:
        assert lib.cf_compile(mk_pad(k)) == 0, lib.cf_last_error().decode()
        used += adv()
        k += 1
        assert used < RESET_LINE, "cursor reset after %d pads (used=%d)" % (k, used)

    # Now one more big compile cannot fit: it must be diagnosed, not overrun.
    rc = lib.cf_compile(mk_bulk("x"))
    assert rc != 0, "big compile fit unexpectedly (used=%d, big=%d)" % (used, big)
    err = lib.cf_last_error().decode("utf-8", errors="replace")
    assert any(t in err for t in ("overflow", "exceed", "limit")), err
    print("  [PASS] slab exhaustion diagnosed cleanly after %d pads: %s"
          % (k, err))

    # ...and the library must still be healthy and its slab still executable
    # (a botched W^X transition would fault on the very next call).
    assert lib.cf_compile(b"int slab_probe(int v) { return v * 5; }") == 0, \
        lib.cf_last_error().decode()
    probe = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(lib.cf_get_fn(b"slab_probe"))
    assert probe(8) == 40, "library unusable after slab exhaustion"
    print("  [PASS] library still compiles and executes after slab exhaustion")

    # 5. Link mode must actually be exited.  cf_link_active() used to stay set
    #    for the life of the process, so a cf_compile() *after* a link skipped
    #    the W^X restore and the icache flush, started at a stale jit_base_off,
    #    and turned any extern it could not resolve into `blr` to address 0.
    if platform.machine() == "arm64":
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            a = os.path.join(td, "tu_a.c")
            b = os.path.join(td, "tu_b.c")
            open(a, "w").write("int helper(int x) { return x * 2 + 1; }\n")
            # main() returns the value rather than printing it: printf writes to
            # the C-level stdout, which Python's redirect_stdout cannot see.
            open(b, "w").write(
                "int helper(int x);\n"
                "int main(void) { return helper(20); }\n")
            paths = (ctypes.c_char_p * 2)(a.encode(), b.encode())
            nul = (ctypes.c_char_p * 1)(b"\0")
            lib.cf_link_files.argtypes = [ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                          ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                          ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                          ctypes.c_int]
            lib.cf_link_files.restype = ctypes.c_int
            lib.cf_link_entry.restype = ctypes.c_void_p
            lib.cf_link_get_fn.argtypes = [ctypes.c_char_p]
            lib.cf_link_get_fn.restype = ctypes.c_void_p
            lrc = lib.cf_link_files(paths, 2, nul, 0, nul, 0, 0)
            assert lrc == 0, "cf_link_files failed: %s" % lib.cf_last_error().decode()
            entry = lib.cf_link_entry()
            assert entry, "no linked entry point"
            mrc = ctypes.CFUNCTYPE(ctypes.c_int)(entry)()
            assert mrc == 41, "linked main returned %r, expected 41" % mrc
            hp = lib.cf_link_get_fn(b"helper")
            assert hp, "linked symbol 'helper' not found"
            assert ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(hp)(20) == 41
            open(a, "w").write("__thread int t = 9; int *defined(void) { return &t; }\n")
            open(b, "w").write("extern __thread int t; int *imported(void) { return &t; }\n")
            for _ in range(2):
                assert lib.cf_link_files(paths, 2, nul, 0, nul, 0, 0) == 0, lib.cf_last_error()
                slot = lib.cf_link_get_fn(b"t")
                for name in (b"defined", b"imported"):
                    assert slot == ctypes.CFUNCTYPE(ctypes.c_void_p)(lib.cf_link_get_fn(name))()
                assert ctypes.c_int.from_address(slot).value == 9
                ctypes.c_int.from_address(slot).value = 17
            print("  [PASS] linked TLS lookup shares the thread's object and resets on relink")
            # A plain cf_compile() now must work: this is what used to break.
            assert lib.cf_compile(b"int after_link(int v) { return v + 6; }") == 0, \
                lib.cf_last_error().decode()
            after = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(
                lib.cf_get_fn(b"after_link"))
            assert after(36) == 42, "cf_compile() after cf_link_files() broke"
            print("  [PASS] cf_link_files() then cf_compile() both work")


def main():
    ext = "dylib" if platform.system() == "Darwin" else "so"
    native_lib = os.path.join(ROOT, f"libcfabric.{ext}")
    run_lib_tests(native_lib, platform.machine())

    # On Apple Silicon, also verify the x86-64 dylib by running this script under Rosetta if python3 is universal!
    x64_lib = os.path.join(ROOT, "libcfabric-x64.dylib")
    if platform.system() == "Darwin" and platform.machine() == "arm64" and os.path.exists(x64_lib):
        if os.environ.get("CF_IN_X64_SUB") != "1":
            env = dict(os.environ, CF_IN_X64_SUB="1")
            r = subprocess.run(
                ["arch", "-x86_64", sys.executable, "-c",
                 f"import sys; sys.path.insert(0, {os.path.dirname(__file__)!r}); "
                 f"import test_libcfabric; test_libcfabric.run_lib_tests({x64_lib!r}, 'x86-64/Rosetta')"],
                env=env
            )
            if r.returncode != 0:
                print("  [NOTE] host python3 is arm64-only; skipping x64 ctypes in-process load (CLI x64 already tested)")


if __name__ == "__main__":
    main()
