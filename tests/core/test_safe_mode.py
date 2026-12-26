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

for flag in ("--safe", "--safe-root=" + str(SRC)):
    r = run([canary_src, flag], cwd=SRC)
    check("trailing " + flag + " prevents execution",
          r.returncode != 0 and not (SRC / "CANARY").exists(), r.stderr)
r = run(["--safe", "--safe-root", TMP / "missing", "--emit-only", canary_src])
check("missing root refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)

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

for macro in ("env!", "option_env!"):
    w("env.rs", 'fn main() { let _x = ' + macro + '("HOME"); }\n')
    r = run(["--safe", "--emit-only", SRC / "env.rs"])
    check(f"Rust {macro} refused", r.returncode != 0 and macro in r.stderr
          and "--safe" in r.stderr, r.stderr)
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

r = run(["--safe", "--emit-only", "-e", '#include "h.h"\nint x=V;'], cwd=SRC)
check("inline code has no implicit read root", r.returncode != 0, r.stderr)
hard = TMP / "alias.v"
os.link(arith_src, hard)
(TMP / "same.mjs").symlink_to(arith_src)
original = arith_src.read_bytes()
for args in (["--verilog", arith_src, "-o", arith_src],
             ["--verilog", "-o", hard, arith_src],
             ["--arch=wasm", "--wasm-js", "-o", TMP / "same.wasm", arith_src]):
    r = run(["--safe", *args])
    check("output alias refused " + str(args[0]),
          r.returncode != 0 and "--safe" in r.stderr and arith_src.read_bytes() == original, r.stderr)

(OUT / "hidden.rs").write_text("pub fn f() -> i32 { 4 }\n")
(SRC / "hidden.rs").symlink_to(OUT / "hidden.rs")
w("root.rs", "mod hidden; fn main() { let _x = hidden::f(); }\n")
r = run(["--safe", "--emit-only", SRC / "root.rs"])
check("Rust module escape refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
for path in ("../outside/evil.h", str(OUT / "evil.h"), "hidden.rs", "h.h"):
    source = w("embed.v", "fn main() { println($embed_file('" + path + "').to_string()) }\n")
    r = run(["--safe", "--emit-only", source])
    check("V embed " + path, r.returncode == 0 if path == "h.h" else
          r.returncode != 0 and "--safe" in r.stderr, r.stderr)

graph = w("graph.txt", f"crate app {OUT / 'hidden.rs'}\n")
r = run(["--safe", "--emit-only", "--crate-graph", graph, SRC / "plain.rs"])
check("Rust crate graph respects source roots", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
(SRC / "app").mkdir()
(SRC / "helpers").mkdir()
java = w("app/Main.java", "package app; import helpers.Offset; public class Main {"
         "public static void main(String[] args){System.out.println(Offset.value());}}")
w("helpers/Offset.java", "package helpers; public class Offset {public static int value(){return 5;}}")
r = run(["--safe", "--emit-only", java])
check("Java package discovery respects input directory", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
r = run(["--safe", "--safe-root", SRC, "--emit-only", java])
check("Java package root admitted explicitly", r.returncode == 0, r.stderr)
(OUT / "extra.dyn").write_text("END\n")
deck = w("main.dyn", 'INCLUDE "../outside/extra.dyn"\n')
r = run(["--safe", "--emit-only", deck])
check("Dynamo INCLUDE respects roots", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
pkg = w("pkg.v", "#pkgconfig glib-2.0 --cflags\nfn main() {}\n")
r = run(["--safe", "--emit-only", pkg])
check("V package metadata blocked", r.returncode != 0 and "--safe" in r.stderr, r.stderr)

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
r = run(["--opt-bin", obj, "-o", TMP / "opt", "--safe"], env=env)
check("safe binary optimization refused", r.returncode != 0 and "--safe" in r.stderr, r.stderr)
check("no shim tool ran", not list(TMP.glob("TOOL-*")),
      str([p.name for p in TMP.glob("TOOL-*")]))

# --- environment-driven outputs are ignored ---------------------------------
dump = TMP / "LINKDUMP"
r = run(["--safe", "--link", "--emit-only", simple_c], env={"CF_LINK_DUMP": str(dump)})
check("CF_LINK_DUMP ignored", r.returncode == 0 and not dump.exists(), r.stderr)
matrix = {"CF_NO_OPT": "1", "CF_NO_UNROLL2": "1", "CF_NO_SIMD": "1",
          "CF_OPT_TRACE": "1", "CF_WIN_MSVCRT": "1", "CF_OBJECT_JOBS": "4",
          "MACOSX_DEPLOYMENT_TARGET": "13.3", "CF_SKIP_PASS": "inline"}
loop = w("loop.c", "int f(int *a){int s=0; for(int i=0;i<64;i++)s+=a[i];return s;}\n")
for target in ("aarch64-macos", "x86_64-windows"):
    args = ["--safe", "--target=" + target, "-c", "-o", obj, loop]
    first = run(args)
    assert first.returncode == 0, first.stderr
    baseline = obj.read_bytes()
    obj.unlink()
    second = run(args, env=matrix)
    check(target + " ignores compiler environment",
          second.returncode == 0 and first.stderr == second.stderr and obj.read_bytes() == baseline,
          second.stderr)

# Interpose at the process boundary. Verify injection in each child.
if sys.platform in ("darwin", "linux"):
    observer = TMP / "observer.so"
    hook = w("observer.c", r"""
#include <unistd.h>
#include <dlfcn.h>
__attribute__((constructor)) static void loaded(void) { write(2, "observer\n", 9); }
#ifdef __APPLE__
static pid_t no_fork(void) { _exit(91); }
static void *no_load(const char *p, int mode) { _exit(92); }
__attribute__((used,section("__DATA,__interpose")))
static const struct { const void *replacement, *original; } hooks[] = {
    {no_fork, fork}, {no_load, dlopen}
};
#else
pid_t fork(void) { _exit(91); }
void *dlopen(const char *p, int mode) { _exit(92); }
#endif
""")
    subprocess.run(["cc", "-shared", "-fPIC", hook, "-o", observer], check=True)
    key = "DYLD_INSERT_LIBRARIES" if sys.platform == "darwin" else "LD_PRELOAD"
    many = w("many.c", "".join(f"int f{i}(void){{return {i};}}\n" for i in range(1600)))
    for args in (["-c", "-o", obj, many],
                 ["--target=s390x-linux", "--link", simple_c, arith_src, "-o", TMP / "s390"],
                 ["--exe", "-o", TMP / "vexe", SRC / "m.v"]):
        r = run(["--safe", *args], env={key: str(observer), "CF_OBJECT_JOBS": "4"})
        refused = args[0] == "--exe" and r.returncode == 1 and "--safe" in r.stderr
        check("no fork or dlopen " + args[0], "observer" in r.stderr and
              (r.returncode == 0 or refused), (r.returncode, r.stderr))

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

    # Exercise GLib's warm-handle path with a counting regex implementation.
    # The fixture has no external GLib dependency. Allow installed VAPI files.
    fake = TMP / "glib.so"
    fixture = w("glib.c", """
static int calls;
int regex_calls(void) { return calls; }
void *g_regex_new(const char *s, int flags, int match, void **err) {
    calls++;
    return &calls;
}
void g_regex_unref(void *p) {}
void *g_regex_ref(void *p) { return p; }
int g_once_init_enter(void *p) { return 0; }
void g_once_init_leave(void *p, long value) {}
""")
    subprocess.run(["cc", "-shared", "-fPIC", fixture, "-o", fake], check=True)
    old = os.environ.get("CFABRIC_GLIB")
    os.environ["CFABRIC_GLIB"] = str(fake)
    regex = b"GLib.Regex url () { return /abc/; }"
    try:
        assert lib.cf_compile_vala(regex) == 0, lib.cf_last_error()
        counter = ctypes.CDLL(str(fake)).regex_calls
        assert counter() == 1
        with_vapi = SafePolicy(1, (ctypes.c_char_p * 1)(b"/"), 1)
        assert lib.cf_set_safe_policy(ctypes.byref(with_vapi)) == 0
        check("warm GLib blocked after policy change", lib.cf_compile_vala(regex) == -1
              and b"--safe" in lib.cf_last_error() and counter() == 1, lib.cf_last_error())
    finally:
        assert lib.cf_set_safe_policy(ctypes.byref(unsafe)) == 0
        if old is None:
            del os.environ["CFABRIC_GLIB"]
        else:
            os.environ["CFABRIC_GLIB"] = old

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
        lib.cf_session_run_global_initializers.argtypes = [ctypes.c_void_p]
        initialize = lib.cf_session_run_global_initializers
        invalid = SafePolicy(1, None, 1)
        check("bad policy preserves safety", lib.cf_session_set_safe_policy(
            s_safe, ctypes.byref(invalid)) == -1 and initialize(s_safe) == -1)
        assert lib.cf_session_compile(s_plain, b"int other(void){return 9;}") == 0
        assert lib.cf_session_set_safe_policy(s_safe, ctypes.byref(unsafe)) == 0
        check("trusted session initializes its own image", initialize(s_safe) == 0 and
              get_int(lib.cf_session_get_fn(s_safe, b"get"))() == 1)
        check("failed build clears initializer", lib.cf_session_compile(s_safe, None) == -1
              and initialize(s_safe) == -1)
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
    for n in (-1, 0, 1):
        check("invalid path list " + str(n), lib.cf_link_files(None, n, None, 0, None, 0, 1) == -1)
    core = w("core.c", "int main(void){return cfrt_mix32(1u, 2u);}")
    paths[0] = str(core).encode()
    check("safe in-memory CORE link", lib.cf_link_files(paths, 1, None, 0, None, 0, 1) == 0,
          lib.cf_last_error())
    assert lib.cf_set_safe_policy(ctypes.byref(unsafe)) == 0
else:
    print("  [SKIP] libcfabric safe-policy tests (library/host unavailable)")

print(f"\nAll {passed} safe-mode checks passed")
