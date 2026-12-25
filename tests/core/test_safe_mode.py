#!/usr/bin/env python3
"""--safe compile policy: untrusted sources compile without host execution,
host tools, environment access, or reads outside the allowed roots."""
import ctypes
import os
import pathlib
import platform
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"
TMP = pathlib.Path(tempfile.mkdtemp(prefix="cf-safe-"))
SRC = TMP / "src"
OUT = TMP / "outside"
SRC.mkdir()
OUT.mkdir()
passed = 0


def run(args, env=None, inp=None, cwd=None):
    e = dict(os.environ)
    e.update(env or {})
    return subprocess.run([str(CF)] + [str(a) for a in args],
                          capture_output=True, text=True, env=e, input=inp, cwd=cwd)


def check(name, cond, extra=""):
    global passed
    assert cond, f"{name} FAILED {extra}"
    passed += 1
    print(f"  [PASS] {name}")


def w(name, text):
    p = SRC / name
    p.write_text(text)
    return p


assert CF.exists(), "cfabric binary missing; run make first"

# --- compile-only: the program itself never runs ---------------------------
canary_src = w("canary.c", '#include <stdio.h>\n'
                           'int main(void){ FILE *f=fopen("CANARY","w"); (void)f; puts("hi"); return 0; }\n')
r = run(["--safe", canary_src], cwd=SRC)
check("default run refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
check("canary not created", not (SRC / "CANARY").exists())

obj = TMP / "canary.o"
r = run(["--safe", "-c", "-o", obj, canary_src])
check("-c emits an object", r.returncode == 0 and obj.exists(), r.stderr)
r = run(["--safe", "--emit-only", canary_src])
check("--emit-only compiles", r.returncode == 0, r.stderr)
r = run(["--safe", "--emit-only", canary_src, "arg1"])
check("program arguments refused", r.returncode != 0, r.stderr)
arith_src = w("arith.c", "int add(int a, int b) { return a + b; }\n")
r = run(["--safe", "--verilog", "-o", TMP / "c.v", arith_src])
check("--verilog compiles", r.returncode == 0 and (TMP / "c.v").exists(), r.stderr)
r = run(["--safe", "--arch=wasm", "-o", TMP / "c.wasm", arith_src])
check("wasm compiles", r.returncode == 0 and (TMP / "c.wasm").exists(), r.stderr)

# stdin has no implicit root
r = run(["--safe", "--emit-only", "-"], inp='int main(void){return 0;}\n')
check("stdin without includes compiles", r.returncode == 0, r.stderr)
r = run(["--safe", "--emit-only", "-"], inp='#include "h.h"\nint main(void){return 0;}\n')
check("stdin include refused", r.returncode != 0, r.stderr)

# --- read confinement -------------------------------------------------------
w("h.h", "#define V 7\n")
w("sibling.c", '#include "h.h"\nint main(void){return V;}\n')
r = run(["--safe", "-c", "-o", TMP / "s.o", SRC / "sibling.c"])
check("sibling include allowed", r.returncode == 0, r.stderr)
r = run(["--safe", "-I", SRC, "-c", "-o", TMP / "s.o", SRC / "sibling.c"])
check("-I directory allowed", r.returncode == 0, r.stderr)

(OUT / "evil.h").write_text("#define V 9\n")
w("esc.c", '#include "../outside/evil.h"\nint main(void){return V;}\n')
r = run(["--safe", "-c", "-o", TMP / "e.o", SRC / "esc.c"])
check(".. escape refused", r.returncode != 0, r.stderr)
r = run(["--safe", f"--safe-root={OUT}", "-c", "-o", TMP / "e.o", SRC / "esc.c"])
check("--safe-root admits the escape explicitly", r.returncode == 0, r.stderr)
r = run(["--safe", "--safe-root", str(OUT), "-c", "-o", TMP / "e.o", SRC / "esc.c"])
check("--safe-root <dir> form works", r.returncode == 0, r.stderr)

w("abs.c", f'#include "{OUT}/evil.h"\nint main(void){{return V;}}\n')
r = run(["--safe", "-c", "-o", TMP / "a.o", SRC / "abs.c"])
check("absolute include refused", r.returncode != 0, r.stderr)

os.symlink(OUT / "evil.h", SRC / "link.h")
w("sym.c", '#include "link.h"\nint main(void){return V;}\n')
r = run(["--safe", "-c", "-o", TMP / "y.o", SRC / "sym.c"])
check("symlink escape refused", r.returncode != 0, r.stderr)

r = run(["--safe", "-c", "-o", SRC / "sibling.c", SRC / "sibling.c"])
check("output naming an input refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)

w("angle.c", '#include <stdio.h>\nint main(void){return 0;}\n')
r = run(["--safe", "-c", "-o", TMP / "ang.o", SRC / "angle.c"])
check("virtual <stdio.h> still works", r.returncode == 0, r.stderr)

# --- no compile-time execution ---------------------------------------------
w("exe.HC", '#exe { StreamPrint("return 0;"); }\nI64 Answer(){ return 1; }\n')
r = run(["--safe", "--emit-only", SRC / "exe.HC"])
check("HolyC #exe refused", r.returncode != 0 and "#exe" in r.stderr, r.stderr)
w("plain.HC", 'I64 Answer(){ return 42; }\n"%d\\n", Answer;\n')
r = run(["--safe", "--emit-only", SRC / "plain.HC"])
check("plain HolyC compiles", r.returncode == 0, r.stderr)

w("env.rs", 'fn main() { let _x = env!("HOME"); }\n')
r = run(["--safe", "--emit-only", SRC / "env.rs"])
check("Rust env! refused", r.returncode != 0 and "env!" in r.stderr, r.stderr)
w("plain.rs", 'fn main() { let _x = 1; }\n')
r = run(["--safe", "--emit-only", SRC / "plain.rs"])
check("plain Rust compiles", r.returncode == 0, r.stderr)

(OUT / "evil.py").write_text("X = 1\n")
os.symlink(OUT / "evil.py", SRC / "evil.py")
w("uses.py", "import evil\nprint(evil.X)\n")
r = run(["--safe", "--emit-only", SRC / "uses.py"])
check("Python symlink module refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
w("mod_ok.py", "X = 1\n")
w("uses_ok.py", "import mod_ok\nprint(1)\n")
r = run(["--safe", "--emit-only", SRC / "uses_ok.py"])
check("Python sibling module compiles", r.returncode == 0, r.stderr)

(OUT / "mod.ts").write_text("export const q = 1;\n")
w("esc.ts", 'import { q } from "../outside/mod.ts";\nconsole.log(q);\n')
r = run(["--safe", "--emit-only", "--lang=ts", SRC / "esc.ts"])
check("TypeScript escape refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
w("ok.ts", "export const q = 1;\nconsole.log(q);\n")
r = run(["--safe", "--emit-only", "--lang=ts", SRC / "ok.ts"])
check("TypeScript compiles", r.returncode == 0, r.stderr)

w("m.v", "fn main() { println('hi') }\n")
r = run(["--safe", "--emit-only", SRC / "m.v"])
check("V compiles", r.returncode == 0, r.stderr)
r = run(["--safe", SRC / "m.v"])
check("V default run refused", r.returncode != 0, r.stderr)

w("v.vala", "int main() { return 0; }\n")
r = run(["--safe", "--emit-only", SRC / "v.vala"])
check("Vala compiles", r.returncode == 0, r.stderr)

# --- rejection matrix --------------------------------------------------------
simple_c = SRC / "sibling.c"
rejects = [
    ("--pkg", ["--safe", "--pkg", "foo", "-c", "-o", TMP / "x.o", simple_c]),
    ("--linker=system", ["--safe", "--linker=system", "-c", "-o", TMP / "x.o", simple_c]),
    ("--build-py-ext", ["--safe", "--build-py-ext", "-o", TMP / "x.so", SRC / "uses_ok.py"]),
    ("--py-hybrid", ["--safe", "--py-hybrid", SRC / "uses_ok.py"]),
    ("--py-test", ["--safe", "--py-test", SRC / "uses_ok.py"]),
    ("--rust-test", ["--safe", "--rust-test", SRC / "env.rs"]),
    ("--gpu-run", ["--safe", "--gpu=cuda", "--gpu-run", simple_c]),
    ("--lean-check", ["--safe", "--lean", "--lean-check", "--emit-only", simple_c]),
    ("--grow-buffers", ["--safe", "--grow-buffers", "-c", "-o", TMP / "x.o", simple_c]),
    ("--tforth-unsafe", ["--safe", "--tforth-unsafe", "--emit-only", "-e", "1 2 +"]),
    ("--lang=wrenvm", ["--safe", "--lang=wrenvm", simple_c]),
    ("--link without output", ["--safe", "--link", simple_c]),
]
for name, args in rejects:
    r = run(args)
    check(f"{name} refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr.strip()[:150])

# --- host tools are never spawned -------------------------------------------
shim = TMP / "shim"
shim.mkdir()
for tool in ["cc", "clang", "v", "lean", "objcopy", "codesign", "ld"]:
    p = shim / tool
    p.write_text(f"#!/bin/sh\ntouch {TMP}/TOOL-{tool}\nexit 1\n")
    p.chmod(0o755)
env = {"PATH": f"{shim}:{os.environ['PATH']}"}
r = run(["--safe", "--exe", "-o", TMP / "hello", simple_c], env=env)
check("safe --exe needs no host cc", r.returncode == 0, r.stderr)
check("no shim tool ran", not list(TMP.glob("TOOL-*")),
      str([p.name for p in TMP.glob("TOOL-*")]))

# --- environment-driven outputs are ignored ---------------------------------
dump = TMP / "LINKDUMP"
r = run(["--safe", "--link", "--emit-only", simple_c], env={"CF_LINK_DUMP": str(dump)})
check("CF_LINK_DUMP ignored", r.returncode == 0 and not dump.exists(), r.stderr)
pp = TMP / "pp.txt"
r = run(["--safe", "--emit-only", simple_c], env={"CF_DUMP_PP": "1", "TMPDIR": str(TMP)})
check("CF_DUMP_PP ignored", r.returncode == 0 and not (TMP / "pp.txt").exists(), r.stderr)

# --- library API --------------------------------------------------------------
def lib_candidates():
    names = ["libcfabric.dylib", "libcfabric.so"]
    return [ROOT / n for n in names if (ROOT / n).exists()]


class SafePolicy(ctypes.Structure):
    _fields_ = [("enabled", ctypes.c_int),
                ("roots", ctypes.POINTER(ctypes.c_char_p)),
                ("n_roots", ctypes.c_int)]


if lib_candidates() and platform.machine().lower() in ("arm64", "aarch64", "x86_64", "amd64"):
    lib = ctypes.CDLL(str(lib_candidates()[0]))
    lib.cf_last_error.restype = ctypes.c_char_p
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_session_create.restype = ctypes.c_void_p
    lib.cf_session_destroy.argtypes = [ctypes.c_void_p]
    lib.cf_session_get_fn.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.cf_session_get_fn.restype = ctypes.c_void_p
    lib.cf_session_compile.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.cf_session_compile.restype = ctypes.c_int

    lib.cf_session_set_safe_policy.argtypes = [ctypes.c_void_p, ctypes.POINTER(SafePolicy)]
    lib.cf_session_set_safe_policy.restype = ctypes.c_int
    lib.cf_session_destroy.argtypes = [ctypes.c_void_p]

    get_int = ctypes.CFUNCTYPE(ctypes.c_int)
    # A string-pointer global is materialized by the initializer core, so
    # skipping it in safe mode is observable without dereferencing NULL.
    src_init = b'const char *msg = "hello"; int get(void) { return msg != 0; }'

    roots = (ctypes.c_char_p * 1)(str(SRC).encode())
    safe = SafePolicy(1, roots, 1)
    unsafe = SafePolicy(0, None, 0)

    s_safe = lib.cf_session_create()
    s_plain = lib.cf_session_create()
    assert s_safe and s_plain
    try:
        assert lib.cf_session_set_safe_policy(s_safe, ctypes.byref(safe)) == 0
        assert lib.cf_session_set_safe_policy(s_plain, ctypes.byref(unsafe)) == 0
        assert lib.cf_session_compile(s_safe, src_init) == 0, lib.cf_last_error().decode()
        assert lib.cf_session_compile(s_plain, src_init) == 0, lib.cf_last_error().decode()
        v_safe = get_int(lib.cf_session_get_fn(s_safe, b"get"))()
        v_plain = get_int(lib.cf_session_get_fn(s_plain, b"get"))()
        check("safe session skips the global initializer", v_safe == 0, f"got {v_safe}")
        check("plain session runs the global initializer", v_plain == 1, f"got {v_plain}")
    finally:
        lib.cf_session_destroy(s_safe)
        lib.cf_session_destroy(s_plain)

    lib.cf_link_files.argtypes = [ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                  ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                  ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
                                  ctypes.c_int]
    lib.cf_link_files.restype = ctypes.c_int
    lib.cf_set_safe_policy.argtypes = [ctypes.POINTER(SafePolicy)]
    lib.cf_set_safe_policy.restype = ctypes.c_int
    assert lib.cf_set_safe_policy(ctypes.byref(safe)) == 0
    paths = (ctypes.c_char_p * 1)(str(simple_c).encode())
    rc = lib.cf_link_files(paths, 1, None, 0, None, 0, 0)
    err = lib.cf_last_error().decode() or ""
    check("safe cf_link_files refuses initializers", rc != 0 and "--safe" in err, err)
    assert lib.cf_set_safe_policy(ctypes.byref(unsafe)) == 0
else:
    print("  [SKIP] libcfabric safe-policy tests (library/host unavailable)")

print(f"\nAll {passed} safe-mode checks passed")
