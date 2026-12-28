#!/usr/bin/env python3
"""Debug/tooling smoke tests: --netlist, --stats, --wasm-names, table export.

These are the interfaces used while debugging codegen (and by the Game Boy
harness); a silent regression there is expensive, so keep them pinned.
"""
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

SRC = """static int g = 7;                       /* forces a __cf_init_globals core */
int add(int a, int b) { return a + b; }
int muladd(int a, int b, int c) { return a * b + c; }
int main(void) { return add(muladd(2, 3, 4), g); }
"""


def run(args, timeout=120, cwd=ROOT):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def test_make_dependencies(td):
    project = os.path.join(td, "dependency input")
    headers = os.path.join(project, "headers")
    os.makedirs(headers)
    files = {
        "translation unit.c": """
            #ifdef ENABLE_HEADER
            #include "nested.h"
            #else
            #include "unused.h"
            #endif
            #include <stdio.h>
            int value(void) { return 7; }
        """,
        "nested.h": '#include <pic config.h>\n',
        "headers/pic config.h": """
            #if __PIC__ == 2
            #include "leaf.h"
            #endif
        """,
        "headers/leaf.h": "",
    }
    for name, body in files.items():
        with open(os.path.join(project, name), "w") as f:
            f.write(body)
    result = run([CF, "-M", "-MT", "v3cache", "-fPIC", "-DENABLE_HEADER",
                  "-I", "headers", "translation unit.c"], cwd=project)
    expected = r"v3cache: translation\ unit.c nested.h headers/pic\ config.h headers/leaf.h"
    if result.returncode or result.stdout.strip() != expected:
        print(f"  [FAIL] Make dependencies: {result.returncode} {result.stdout!r} {result.stderr!r}")
        return False
    result = run([CF, "-M", "translation unit.c"], cwd=project)
    if result.returncode == 0 or "unused.h" not in result.stderr:
        print(f"  [FAIL] Make dependencies accepted a missing quoted header: {result.stderr!r}")
        return False
    print("  [PASS] -M resolves conditional, nested and escaped dependencies")
    return True


def test_native_executable(td):
    if (sys.platform, os.uname().machine) not in (("linux", "aarch64"), ("darwin", "arm64")):
        print("  [SKIP] native executable emission requires Linux or macOS ARM64")
        return True

    src = os.path.join(td, "hosted.c")
    with open(src, "w") as f:
        f.write(
            '#include <stdio.h>\n#include <unistd.h>\n#include "errno.h"\n'
            'static unsigned char buffer[160000];\n'
            'static int bias = 7;\n'
            'static int add(int n) { return n + bias; }\n'
            'static int (*fn)(int) = add;\n'
            'int main(int argc, char **argv) {\n'
            '    if (buffer[argc] != 0) return 1;\n'
            '    buffer[argc] = 8;\n'
            '    errno = EACCES;\n'
            '    int *error = &errno;\n'
            '    fprintf(stdout, "%s:%d:%d\\n", argv[1], fn(argc), errno);\n'
            '    if (close(-1) != -1 || *error != EBADF || errno != EBADF) return 1;\n'
            '    return bias + buffer[argc] - 8;\n'
            '}\n'
        )

    existing = os.path.join(td, "hosted app")
    with open(existing, "w") as f:
        f.write("keep this file\n")
    for arg in ("-o", "--"):
        r = run([CF, src, arg, "hosted app"], cwd=td)
        if (r.returncode, r.stdout) != (7, f"{arg}:10:13\n"):
            print(f"  [FAIL] JIT argument forwarding: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    with open(existing, "rb") as f:
        if f.read() != b"keep this file\n":
            print("  [FAIL] JIT argument forwarding replaced an existing file")
            return False
    print("  [PASS] JIT receives trailing -o and -- arguments")

    for args, output in [(["-o", "leading", src], "leading"),
                         (["--exe", src, "-o", "hosted app"], "hosted app"),
                         (["--exe", src], "a.out")]:
        r = run([CF, *args], cwd=td)
        if r.returncode != 0 or r.stdout or not os.access(os.path.join(td, output), os.X_OK):
            print(f"  [FAIL] native executable build: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False

    for cmd in ([CF, "-c", src], [CF, "hosted.o", "-o", "from-object"]):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] native errno object build: {r.returncode} {r.stderr!r}")
            return False

    os.unlink(src)
    for output in ("leading", "hosted app", "a.out", "from-object"):
        r = run(["./" + output, "hello"], cwd=td)
        if (r.returncode, r.stdout) != (7, "hello:9:13\n"):
            print(f"  [FAIL] native executable run: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    print("  [PASS] native executables run with arguments after source removal")
    return True


def test_atexit(td):
    if (sys.platform, platform.machine()) not in (
            ("linux", "aarch64"), ("linux", "x86_64"), ("linux", "riscv64"), ("darwin", "arm64")):
        print("  [SKIP] native atexit test requires a supported host")
        return True
    src = os.path.join(td, "onexit.c")
    with open(src, "w") as f:
        f.write('#include <stdlib.h>\n#include <stdio.h>\n'
                'static void done(void) { puts("done"); }\n'
                'static void first(void) { puts("first"); }\n'
                'int main(int argc, char **argv) {\n'
                '    int (*reg)(void (*)(void)) = atexit;\n'
                '    if (reg(done) || atexit(first)) return 1;\n'
                '    if (argc > 1) exit(23);\n'
                '    return 17;\n'
                '}\n')
    builds = [[CF, "-o", "onexit", src]]
    if sys.platform == "linux":
        builds += [[CF, "-c", "-o", "onexit.o", src],
                   [CF, "--link", "-o", "onexit-linked", "onexit.o"]]
    for cmd in builds:
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] native atexit build {cmd}: {r.stderr}")
            return False
    for app in (["./onexit", "./onexit-linked"] if sys.platform == "linux" else ["./onexit"]):
        for args, status in (([], 17), (["exit"], 23)):
            r = run([app, *args], cwd=td)
            if (r.returncode, r.stdout) != (status, "first\ndone\n"):
                print(f"  [FAIL] {app} atexit callback: {r.returncode} {r.stdout!r} {r.stderr!r}")
                return False
    print("  [PASS] atexit callbacks run in reverse order on return and exit")
    return True


def test_native_object(td):
    if sys.platform != "linux" or os.uname().machine != "aarch64":
        print("  [SKIP] ELF object and linker tests require Linux ARM64")
        return True

    sources = {
        "library.c": """
            #ifndef __linux__
            #error native ELF object must identify its platform
            #endif
            #if __PIC__ == 2 && __pic__ == 2
            int exported = 9;
            #endif
            int exported;
            extern int external __attribute__((visibility("hidden")));
            int extra(void) __attribute__((visibility("protected")));
            static int hidden = 4;
            static int table[] = {6, 7};
            static int *cell = &table[1];
            int *remote = &external;
            int values[] = {[2] = 5, [0] = 4, [2] = 0};
            static int hidden_bias(void) { return hidden; }
            static int add_bias(int x) { return x + hidden_bias(); }
            static int (*bias_fn)(int) = add_bias;
            int public_fn(int x) { return bias_fn(x); }
            int (*callback)(int) = public_fn;
            typedef __attribute__((aligned(1))) unsigned short Unaligned;
            static struct { char tag; Unaligned words[4]; } record = {0, {1, 2, 3, 0x3456}};
            int drive(int n) {
                static int visits = 2;
                if (sizeof(record) != 9 || record.words[3] != 0x3456) return -1;
                return public_fn(n) + callback(n) + exported + *cell +
                       *remote + extra() + values[0] + values[2] + visits++;
            }
        """,
        "data.c": """
            __attribute__((visibility("hidden"))) int external = 5;
            int extra(void) __attribute__((visibility("protected")));
            static unsigned char large[65537] = {[0 ... 65536] = 4, [32768] = 5};
            static int the_register_set_with_an_identifier_longer_than_sixty_three_bytes_a = 3;
            static int the_register_set_with_an_identifier_longer_than_sixty_three_bytes_b = 4;
            enum { the_register_set_with_an_identifier_longer_than_sixty_three_bytes_c = 7 };
            int extra(void) {
                if (large[0] != 4 || large[32768] != 5 || large[65536] != 4) return -1;
                if (the_register_set_with_an_identifier_longer_than_sixty_three_bytes_a +
                    the_register_set_with_an_identifier_longer_than_sixty_three_bytes_b !=
                    the_register_set_with_an_identifier_longer_than_sixty_three_bytes_c) return -1;
                return external;
            }
        """,
        "host.c": """
            int drive(int);
            extern int exported;
            #ifdef OVERRIDE
            int public_fn(int x) { return x * 10; }
            int exported = 20;
            #endif
            int main(void) {
            #ifdef OVERRIDE
                return exported != 20 || drive(3) != 103;
            #else
                return exported != 9 || drive(3) != 46;
            #endif
            }
        """,
    }
    unused_body = "x = (x + 1) ^ 3;\n" * 24
    sources["library.c"] += "".join(
        f"static inline int unused_{i}(int x) {{ {unused_body} return x; }}\n"
        for i in range(1100))
    sources["batches.c"] = "".join(f"static int table_{i} = {i};\n" for i in range(1400))
    batch_names = ["first", "second", "third", "fourth"]
    batch_body = "    *value = increment(*value);\n" * 4800
    sources["batches.c"] += (
        "static int increment(int n) { return n + 1; }\n" +
        "".join(f"static int {name}(int *value);\n" for name in batch_names) +
        "".join(f"static int {name}(int *value) {{\n{batch_body}    return {following};\n}}\n"
                for name, following in zip(batch_names, ["second(value)", "third(value)",
                                                         "fourth(value)", "increment(*value)"])) +
        "static int (*entry)(int *) = first;\n"
        "int main(void) { int value = 5; return entry(&value) != 19206 || value != 19205 || table_1399 != 1399; }\n"
    )
    for path, source in sources.items():
        with open(os.path.join(td, path), "w") as f:
            f.write(source)

    shared = ["-L.", "-lcfobject", "-Wl,-rpath,$ORIGIN"]
    for cmd in (
        [CF, "-std=gnu99", "-Wall", "-Wwrite-strings", "-Wmissing-prototypes", "-g", "-O2", "-MMD",
         "library.c", "-fvisibility=hidden", "-fPIC", "-c", "-o", "library part.o"],
        [CF, "-c", "data.c"],
        [CF, "-c", "batches.c"],
        [CF, "batches.o", "-o", "large-hosted"],
        ["./large-hosted"],
        [CF, "-shared", "-Wl,-z,defs,-z,text", "-o", "libcfobject.so", "library part.o", "data.o"],
        ["cc", "-o", "shared-host", "host.c", *shared],
        ["./shared-host"],
        ["cc", "-DOVERRIDE", "-o", "override-host", "host.c", *shared],
        ["./override-host"],
        [CF, "-shared", "-fPIC", "library.c", "data.o", "-o", "libcfobject.so"],
        ["./shared-host"],
        ["ar", "rcs", "libcfobject.a", "library part.o", "data.o"],
        [CF, "-pie", "-o", "archive-host", "host.c", "libcfobject.a"],
        ["./archive-host"],
        [CF, "-pie", "-c", "host.c"],
        [CF, "-x", "none", "host.o", "libcfobject.a", "-o", "object-host"],
        ["./object-host"],
        [CF, "-o", "native-shared-host", "host.o", *shared],
        ["./native-shared-host"],
        [CF, "--jobs=2", "host.c", "library.c", "data.c", "-fPIC", "-o", "parallel-host"],
        ["./parallel-host"],
    ):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] object output {cmd}: {r.returncode} {r.stderr}")
            return False
    r = run([CF, "-shared", "-Wl,-z,defs", "library part.o", "-o", "libcfobject.so"], cwd=td)
    if r.returncode == 0 or run(["./shared-host"], cwd=td).returncode != 0:
        print("  [FAIL] failed -shared link did not preserve the published library")
        return False
    with open(os.path.join(td, "bad-link.c"), "w") as f:
        f.write("#error expected compiler diagnostic\n")
    r = run([CF, "--jobs", "2", "-o", "parallel-host", "host.c", "bad-link.c", "data.c"], cwd=td)
    if (r.returncode == 0 or "expected compiler diagnostic" not in r.stderr
            or any(name.startswith(".cfabric-") for name in os.listdir(td))
            or run(["./parallel-host"], cwd=td).returncode):
        print(f"  [FAIL] parallel link failure did not preserve output or clean up: {r.stderr}")
        return False
    r = run(["nm", "-D", "--defined-only", "libcfobject.so"], cwd=td)
    if r.returncode or not r.stdout.split() or "external" in r.stdout.split() or "extra" not in r.stdout.split():
        print(f"  [FAIL] shared symbol visibility: {r.stdout!r} {r.stderr!r}")
        return False
    print("  [PASS] native objects, archives, shared libraries and executable links work")
    return True


def test_native_pic_x64(td):
    """x86-64 ELF PIC: shared library with GOT/PLT and symbol interposition."""
    if sys.platform != "linux" or os.uname().machine != "x86_64":
        print("  [SKIP] x86-64 PIC shared-library test requires Linux x86-64")
        return True
    with open(os.path.join(td, "piclib.c"), "w") as f:
        f.write(
            "int exported = 9;\n"
            "static int hidden = 4;\n"
            "int public_fn(int x) { return x + hidden; }\n"
            "int drive(int n) { return public_fn(n) + exported; }\n")
    with open(os.path.join(td, "pichost.c"), "w") as f:
        # The object path interposes functions through the PLT; data
        # interposition (copy relocations) is not implemented, so `exported`
        # keeps the library's value of 9.
        f.write(
            "#include <stdio.h>\n"
            "int drive(int); int public_fn(int);\n"
            "int public_fn(int x) { return x * 10; }\n"
            "int main(void) { printf(\"%d\\n\", drive(3)); return 0; }\n")
    cmds = (
        [CF, "-fPIC", "-c", "piclib.c", "-o", "piclib.o"],
        [CF, "-shared", "-Wl,-z,text", "-o", "libpic.so", "piclib.o"],
        ["cc", "-o", "pichost", "pichost.c", "-L.", "-lpic", "-Wl,-rpath,$ORIGIN"],
        [CF, "-fPIC", "-pie", "-o", "pichost-pie", "pichost.c", "-L.", "-lpic",
         "-Wl,-rpath,$ORIGIN"],
    )
    for cmd in cmds:
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] x86-64 PIC {cmd}: {r.returncode} {r.stderr}")
            return False
    for binary in ("./pichost", "./pichost-pie"):
        r = run([binary], cwd=td)
        if r.returncode or r.stdout.strip() != "39":
            print(f"  [FAIL] x86-64 PIC interposition ({binary}): "
                  f"{r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    print("  [PASS] x86-64 PIC shared library, PIE link and symbol interposition")
    return True


def test_macho_object(td):
    if sys.platform != "darwin" or os.uname().machine != "arm64":
        return True

    sources = {
        "guest.c": r"""
            #include <errno.h>
            #include <stdio.h>
            #include <unistd.h>
            #if !defined(__APPLE__) || !defined(__MACH__) || __PIC__ != 2
            #error missing Darwin object macros
            #endif
            extern int bias __attribute__((visibility("hidden")));
            int calls;
            static int counts[2] = {2, 4};
            static int *count = &counts[1];
            static const char *label = "value";
            static double scale(double x) { return x * 1.25; }
            static double (*callback)(double) = scale;
            int add(int x) { return x + bias; }
            int guest(void) {
                errno = 0;
                if (close(-1) != -1 || errno != EBADF || !stdin || !stderr) return 1;
                fprintf(stdout, "%s:%d:%.2f\n", label, add((*count)++), callback(2.0));
                calls++;
                return 0;
            }
        """,
        "bias.c": 'int bias __attribute__((visibility("hidden"))) = 3;\n',
        "driver.c": """
            int guest(void);
            extern int calls;
            int main(void) { return guest() || guest() || calls != 2; }
        """,
    }
    for path, source in sources.items():
        with open(os.path.join(td, path), "w") as f:
            f.write(source)

    compile_object = [CF, "-x", "c", "-dynamic", "-c", "-std=gnu11", "-D_XOPEN_SOURCE=700",
                      "-D_POSIX_C_SOURCE=200809L", "-Wall", "-fPIC", "-fwrapv", "-w",
                      "-Wsign-compare", "-MMD", "-o", "guest part.o", "guest.c"]
    r = subprocess.run(compile_object, cwd=td, capture_output=True, text=True, timeout=120,
                       env={**os.environ, "PATH": ""})
    if r.returncode:
        print(f"  [FAIL] Mach-O object emission without an assembler: {r.returncode} {r.stderr}")
        return False
    for cmd in (
        [CF, "-c", "bias.c"],
        [CF, "-xc", "-c", "driver.c"],
        [CF, "-dynamic", "-dynamiclib", "-Wl,-dead_strip", "-install_name", "@rpath/libguest.dylib",
         "-o", "libguest.dylib", "guest part.o", "bias.o"],
        [CF, "-x", "none", "-dynamic", "-o", "macho-driver", "driver.o", "./libguest.dylib",
         "-Wl,-rpath,@loader_path"],
        [CF, "-shared", "-o", "./libdefault.dylib", "guest part.o", "bias.c"],
        [CF, "-o", "macho-default", "driver.o", "./libdefault.dylib"],
        [CF, "--jobs=2", "-shared", "-o", "libparallel.dylib", "guest.c", "bias.c"],
        [CF, "-o", "macho-parallel", "driver.o", "./libparallel.dylib"],
    ):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] Mach-O object build {cmd}: {r.returncode} {r.stderr}")
            return False
    for path in ("./macho-driver", "./macho-default", "./macho-parallel"):
        r = run([path], cwd=td)
        if (r.returncode, r.stdout) != (0, "value:7:2.50\nvalue:8:2.50\n"):
            print(f"  [FAIL] Mach-O run {path}: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    directory = "link, with spaces"
    os.mkdir(os.path.join(td, directory))
    output = f"{directory}/driver"
    build = [CF, "-Wl,-stack_size,0x4000000", "-o", output, "driver.c", "guest part.o", "bias.o"]
    r = run(build, cwd=td)
    if r.returncode or run([f"./{output}"], cwd=td).returncode:
        print(f"  [FAIL] single-source Mach-O link: {r.stderr}")
        return False
    r = run(build[:-1], cwd=td)
    if not r.returncode or "_bias" not in r.stderr or run([f"./{output}"], cwd=td).returncode:
        print(f"  [FAIL] failed Mach-O link diagnostics or output preservation: {r.stderr}")
        return False
    with open(os.path.join(td, "bad-link.c"), "w") as f:
        f.write("#error expected compiler diagnostic\n")
    r = run([CF, "-o", output, "bad-link.c", "-lcfabric_missing_library"], cwd=td)
    if (not r.returncode or "expected compiler diagnostic" not in r.stderr or
            "library not found" in r.stderr or os.listdir(os.path.join(td, directory)) != ["driver"]):
        print(f"  [FAIL] compilation failure during Mach-O link: {r.stderr}")
        return False
    wrapper = os.path.join(td, "cc")
    with open(wrapper, "w") as f:
        f.write('#!/bin/sh\ncase "$*" in *-filelist*) exit 7;; esac\ntouch wrapped-cc\nexec /usr/bin/cc "$@"\n')
    os.chmod(wrapper, 0o755)
    r = subprocess.run(build, cwd=td, capture_output=True, text=True, timeout=120,
                       env={**os.environ, "PATH": td + os.pathsep + os.environ.get("PATH", "")})
    if r.returncode or not os.path.isfile(os.path.join(td, "wrapped-cc")):
        print(f"  [FAIL] custom cc wrapper was bypassed: {r.stderr}")
        return False
    print("  [PASS] macOS -dynamic, -dynamiclib and -shared produce runnable Mach-O binaries")
    return True


def test_macho_sdk_aliases(td):
    if sys.platform != "darwin" or os.uname().machine != "arm64":
        return True

    env = {**os.environ, "PATH": "/usr/bin:/bin", "CF_LINK_TRACE": "1"}
    for key in ("LIBRARY_PATH", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "CCC_OVERRIDE_OPTIONS"):
        env.pop(key, None)
    directory = 'link with "quotes" \\ and spaces'
    os.mkdir(os.path.join(td, directory))
    output = os.path.join(directory, "sdk-aliases")
    source = os.path.join(td, "sdk-aliases.c")
    large = (" " * 2048 + ";\n") * 540

    def compile_source(tail, flags=()):
        with open(source, "w") as f:
            f.write(large + tail)
        return subprocess.run([CF, "--grow-buffers", "-o", output, source,
                               *flags, "-ldl", "-lm", "-lpthread"],
                              cwd=td, env=env, text=True, capture_output=True, timeout=120)

    result = compile_source("int main(void) { return 0; }\n")
    if result.returncode or run([f"./{output}"], cwd=td).returncode:
        print(f"  [FAIL] link with SDK aliases and a quoted output path: {result.stderr!r}")
        return False
    with open(os.path.join(td, output), "rb") as f:
        before = f.read()

    result = compile_source("int missing_link_probe(void);\n"
                            "int main(void) { return missing_link_probe(); }\n")
    with open(os.path.join(td, output), "rb") as f:
        intact = f.read() == before
    if not result.returncode or "missing_link_probe" not in result.stderr or not intact:
        print(f"  [FAIL] link alias error diagnostics or output preservation: {result.stderr!r}")
        return False

    custom = os.path.join(td, "local libraries")
    os.mkdir(custom)
    with open(os.path.join(td, "custom-math.c"), "w") as f:
        f.write("int custom_library_probe(void) { return 17; }\n")
    for cmd in (["cc", "-c", "custom-math.c", "-o", "custom-math.o"],
                ["ar", "rcs", os.path.join(custom, "libm.a"), "custom-math.o"]):
        result = run(cmd, cwd=td)
        if result.returncode:
            print(f"  [FAIL] create custom library fixture: {result.stderr!r}")
            return False
    result = compile_source("int custom_library_probe(void);\n"
                            "int main(void) { return custom_library_probe() != 17; }\n",
                            ("-L", custom))
    if (result.returncode or "[link] coalesced" in result.stderr or
            run([f"./{output}"], cwd=td).returncode):
        print(f"  [FAIL] custom -L changed by SDK alias optimization: {result.stderr!r}")
        return False
    print("  [PASS] macOS links preserve SDK aliases, custom libraries and errors")
    return True


def test_macho_generated_c(td):
    if sys.platform != "darwin" or os.uname().machine != "arm64":
        return True

    source = r"""
        #include <pthread.h>
        typedef unsigned long Word;
        typedef struct { int kind, value; } Entry;
        enum { KIND = 3 };
        _Thread_local int shared = 7;
        static _Thread_local int local;
        __attribute__((weak)) int fallback(void) { return 1; }
        int alias(int) __asm__("_actual");
        int alias(int);
        int (*volatile callback)(int) = alias;

        static void *change(void *arg) {
            (void)arg;
            if (shared != 7 || local != 0) return &shared;
            shared = 8;
            local = 9;
            return 0;
        }

        static int wide_multiply(Word a, Word b) {
            Word lo, hi;
            __asm__("mul %[lo], %[a], %[b]\n\t"
                    "umulh %[hi], %[a], %[b]"
                    : [lo] "=&r"(lo), [hi] "=&r"(hi)
                    : [a] "r"(a), [b] "r"(b) : "cc");
            return lo == (Word)-2 && hi == 1;
        }

        static void bump(int *n) { *n += 2; }
        int main(void) {
            pthread_t thread;
            void *result;
            shared = 20;
            local = 21;
            if (pthread_create(&thread, 0, change, 0) || pthread_join(thread, &result) ||
                result || shared != 20 || local != 21) return 1;
            unsigned char counter = 250;
            if (__atomic_add_fetch(&counter, 8, 5) != 2 || counter != 2) return 2;
            __atomic_thread_fence(3);
            if (!wide_multiply((Word)-1, 2)) return 3;
            if (alias(8) != 9 || callback(11) != 12 || fallback() != 13) return 4;
            Entry entries[160] = {ENTRY_LIST};
            if (entries[159].kind != KIND || entries[159].value != 159) return 5;
            LOCAL_BINDINGS
            return local_599 != 601;
        }
    """.replace(
        "ENTRY_LIST", ", ".join(f"(Entry){{.kind = KIND, .value = {i}}}" for i in range(160))
    ).replace(
        "LOCAL_BINDINGS", "\n".join(f"int local_{i} = {i}; bump(&local_{i});" for i in range(600))
    )
    for path, body in (
        ("generated.c", source),
        ("strong.c", "int actual(int n) { return n + 1; } int fallback(void) { return 13; }\n"),
    ):
        with open(os.path.join(td, path), "w") as f:
            f.write(body)
    for cmd in (
        [CF, "--grow-buffers", "-o", "generated", "generated.c", "strong.c", "-lpthread"],
        ["./generated"],
    ):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] generated C {cmd}: {r.returncode} {r.stderr}")
            return False
    print("  [PASS] native assembler labels, weak symbols, TLS and large generated C initializers")
    return True


def test_macho_tls_extern(td):
    if sys.platform != "darwin" or os.uname().machine != "arm64":
        return True

    sources = {
        "tls_definition.c": "thread_local int slot = 6;\n",
        "tls_access.c": "int step(void) { extern _Thread_local int slot; return ++slot; }\n",
        "tls_main.c": """
            #include <pthread.h>
            int step(void);
            static void *worker(void *unused) {
                (void)unused;
                return step() == 7 ? 0 : (void *)1;
            }
            int main(void) {
                pthread_t thread;
                void *result;
                return step() != 7 || pthread_create(&thread, 0, worker, 0) ||
                    pthread_join(thread, &result) || result || step() != 8;
            }
        """,
    }
    for path, body in sources.items():
        with open(os.path.join(td, path), "w") as f:
            f.write(body)
    for mode in ("-O0", "-O2"):
        for cmd in (
            [CF, "-std=c23", mode, "-c", "-o", "tls_definition.o", "tls_definition.c"],
            [CF, mode, "-c", "-o", "tls_access.o", "tls_access.c"],
            ["cc", "tls_main.c", "tls_definition.o", "tls_access.o", "-pthread", "-o", "tls_test"],
            ["./tls_test"],
        ):
            result = run(cmd, cwd=td)
            if result.returncode:
                print(f"  [FAIL] cross-object TLS {mode} {cmd}: {result.returncode} {result.stderr}")
                return False
    print("  [PASS] cross-object TLS is isolated per pthread at -O0 and -O2")

    import struct
    for source in ("tls_definition.c", "tls_access.c"):
        output = "tls_elf.o"
        path = os.path.join(td, output)
        if os.path.exists(path):
            os.unlink(path)
        result = run([CF, "--os=linux", "-std=c23", "-c", "-o", output, source], cwd=td)
        if result.returncode != 0 or not os.path.exists(path):
            print(f"  [FAIL] ELF TLS object for {source}: {result.returncode} {result.stderr}")
            return False
        data = open(path, "rb").read()
        assert data[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", data, 16)[0] == 1
        shoff = struct.unpack_from("<Q", data, 40)[0]
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 58)
        headers = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize)
                   for i in range(shnum)]
        shstr = headers[shstrndx]
        strtab = data[shstr[4]:shstr[4] + shstr[5]]
        names = {}
        for i, sh in enumerate(headers):
            end = strtab.index(b"\0", sh[0])
            names[strtab[sh[0]:end].decode()] = (i, sh)
        assert ".tdata" in names and ".tbss" in names, names
        if source == "tls_definition.c":
            tdsec = names[".tdata"][1]
            assert data[tdsec[4]:tdsec[4] + 4] == b"\x06\0\0\0"
        else:
            rela, sh = names[".rela.text"]
            assert sh[5] > 0 and sh[9] == 24
            # AArch64 ELF objects use initial-exec GOTTPREL relocations.
            relocs = [struct.unpack_from("<QQq", data, sh[4] + off)
                      for off in range(0, sh[5], 24)]
            types = {info & 0xffffffff for _, info, _ in relocs}
            assert types & {541, 542}, types
    print("  [PASS] ELF object output emits TLS sections, symbols and initial-exec relocations")
    return True


def test_pipelined_object(td):
    arm = (sys.platform in ("darwin", "linux") and
           os.uname().machine in ("arm64", "aarch64"))
    x64 = sys.platform == "linux" and os.uname().machine == "x86_64"
    if not (arm or x64):
        return True

    source = os.path.join(td, "object-batches.c")
    with open(source, "w") as f:
        f.write("""
            static int late(int);
            static int early_label(int mode) {
                static void *choices[] = { &&zero, &&one };
                goto *choices[mode != 0];
            zero: return 5;
            one: return 7;
            }
            int early(int n) { return late(n) + early_label(n); }
        """)
        # Give the calls on either side distinct IR batches.
        for i in range(800):
            f.write(f"unsigned filler_{i}(unsigned n) {{\n")
            for value in range(i + 1, i + 37):
                f.write(f"    n += {value}u; n ^= n >> 3;\n")
            f.write("    return n;\n}\n")
        f.write("""
            static int late_label(int mode) {
                static void *choices[] = { &&zero, &&one };
                goto *choices[mode != 0];
            zero: return 11;
            one: return 13;
            }
            static int late(int n) { return late_label(n) - early_label(n); }
            /* Keep the jump table in a later batch and leave a hole for default. */
            static int dispatch(int n) {
                switch (n) {
                case -2: return 19;
                case -1: return 7;
                case  0: return 11;
                case  2: return 23;
                case  3: return 13;
                case  4: return 17;
                default: return 5;
                }
            }
            static char worker_label(int mode) {
                const char *name = __func__;
                void *address = mode ? &&one : &&zero;
                goto *address;
            zero: return name[0];
            one: return name[1];
            }
            static int (*volatile entry)(int) = early;
            int main(void) {
                return entry(0) != 11 || entry(2) != 13 || late(1) != 6 ||
                       dispatch(-2) != 19 || dispatch(4) != 17 ||
                       dispatch(1) != 5 || dispatch(5) != 5 ||
                       worker_label(0) != 'w' || worker_label(1) != 'o';
            }
        """)

    for jobs in ("1", "3"):
        if x64 and jobs == "3":
            continue  # x86-64 batches serially; forked object workers are ARM64
        obj = os.path.join(td, f"object-batches-{jobs}.o")
        binary = os.path.join(td, f"object-batches-{jobs}")
        env = {**os.environ, "CF_OBJECT_JOBS": jobs, "CF_LINK_TRACE": "1"}
        compile_argv = [CF, "--grow-buffers", "-c", "-o", obj, source]
        r = subprocess.run(compile_argv, cwd=td, capture_output=True, text=True, timeout=120, env=env)
        pipeline = re.search(r"\[object\] pipelined (\d+) batches", r.stderr)
        if r.returncode or (arm and jobs == "3" and not (
                pipeline and int(pipeline[1]) >= 3 and "including body parsing" in r.stderr)):
            print(f"  [FAIL] object batches with jobs={jobs}: {r.returncode} {r.stderr!r}")
            return False
        for command in (["cc", obj, "-o", binary], [binary]):
            r = run(command, cwd=td)
            if r.returncode:
                print(f"  [FAIL] cross-batch calls and labels with jobs={jobs}: {r.returncode} {r.stderr!r}")
                return False

    with open(source, "a+") as f:
        end = f.tell()
        f.write("void diagnostic(void) { __attribute__((unknown_test_attr)) int local = 1; }\n")
    r = subprocess.run(compile_argv, cwd=td, capture_output=True, text=True, timeout=120, env=env)
    if (r.returncode or r.stderr.count("unknown_test_attr") != 1 or
            (arm and "serial fallback" not in r.stderr)):
        print(f"  [FAIL] warning from a parser worker: {r.returncode} {r.stderr!r}")
        return False
    with open(obj, "rb") as f:
        before = f.read()
    with open(source, "r+") as f:
        f.seek(end)
        f.truncate()
        f.write("int invalid_last_body(void) { return undeclared_name; }\n")
    r = subprocess.run(compile_argv, cwd=td, capture_output=True, text=True, timeout=120, env=env)
    with open(obj, "rb") as f:
        intact = f.read() == before
    if r.returncode == 0 or "undeclared_name" not in r.stderr or not intact:
        print(f"  [FAIL] an invalid late function replaced the output: {r.returncode} {r.stderr!r}")
        return False
    with open(source, "r+") as f:
        f.seek(end)
        f.truncate()
        f.write("int premature_use(void) { return late_prototype(); }\n"
                "int block_prototype(void) { static int local; int late_prototype(void); return local; }\n")
    r = subprocess.run(compile_argv, cwd=td, capture_output=True, text=True, timeout=120, env=env)
    if not r.returncode or "implicit declaration of function 'late_prototype'" not in r.stderr:
        print(f"  [FAIL] a block-scope prototype reached an earlier body: {r.returncode} {r.stderr!r}")
        return False

    print("  [PASS] native object batches preserve calls, computed gotos and output on error")
    return True


def test_native_long_double(td):
    machine = os.uname().machine if sys.platform == "linux" else ""
    if machine not in ("aarch64", "x86_64"):
        return True

    # x86-64 long double is x87 80-bit: 64-bit mantissa, explicit integer bit
    # and sign+exponent in the top two bytes.  ARM64 is IEEE binary128.
    x87 = machine == "x86_64"
    signature = ("long double a, long double b, long double c, long double d, "
                 "long double e, long double f, long double g, long double h, double i, long double j")
    exact = "1.0000000000000000002L" if x87 else "1.0000000000000000000000000000000002L"
    nan_bits = ("{ UINT64_C(0x8000000000000001), UINT64_C(0x7fff) }" if x87
                else "{ 1, UINT64_C(0x7fff000000000000) }")
    sources = {
        "quad.c": f"""
            #include <math.h>
            #include <stdint.h>
            static long double exact = {exact};
            extern long double native_pass(long double);
            extern long double native_many({signature});
            long double roundtrip(long double x) {{ long double copy = x; return native_pass(copy); }}
            long double through_pointer(long double (*cb)(long double), long double x) {{ return cb(x); }}
            long double receive_many({signature}) {{ return j; }}
            long double send_many(void) {{
                return native_many(1.0L, 2.0L, 3.0L, 4.0L, 5.0L, 6.0L, 7.0L, 8.0L, 9.0, exact);
            }}
            int arithmetic(void) {{
                long double epsilon = exact - 1.0;
                long double value = epsilon * 3 / 2.0f;
                long double zero = 0.0L;
                long double nan = zero / zero;
                long double count = 2.0L;
                return !(epsilon > 0) || -epsilon >= 0.0L || !(value > epsilon) ||
                       nan == nan || nan < exact || nan >= exact || !nan || -zero ||
                       (int)(-3.5L) != -3 || count++ != 2.0L || --count != 2.0L;
            }}
            int classify(void) {{
                union {{ long double value; uint64_t bits[2]; }} nonzero_low =
                    {{ .bits = {nan_bits} }};
                return !isnan(nonzero_low.value) || isinf(nonzero_low.value) ||
                       !isinf((long double)INFINITY) || isnan(exact) || isinf(exact) ||
                       !isfinite(exact) || isfinite(nonzero_low.value) || isfinite((long double)INFINITY) ||
                       !signbit(-0.0L) || signbit(0.0L);
            }}
        """,
        "quad_host.c": f"""
            extern long double roundtrip(long double);
            extern long double through_pointer(long double (*)(long double), long double);
            extern long double receive_many({signature});
            extern long double send_many(void);
            extern int arithmetic(void);
            extern int classify(void);
            long double native_pass(long double x) {{ return x; }}
            long double native_many({signature}) {{ return a+b+c+d+e+f+g+h+i == 45.0L ? j : -1.0L; }}
            int main(void) {{
                long double exact = {exact};
                return roundtrip(exact) != exact || through_pointer(native_pass, exact) != exact ||
                       receive_many(1,2,3,4,5,6,7,8,9,exact) != exact || send_many() != exact ||
                       arithmetic() || classify();
            }}
        """,
    }
    for name, source in sources.items():
        with open(os.path.join(td, name), "w") as f:
            f.write(source)
    for command in ([CF, "-c", "quad.c"], ["cc", "-o", "quad_host", "quad_host.c", "quad.o"],
                    ["./quad_host"]):
        result = run(command, cwd=td)
        if result.returncode:
            print(f"  [FAIL] native long double {command}: {result.returncode} {result.stderr}")
            return False
    print("  [PASS] native long double survives register and stack arguments and returns")
    return True


def test_native_wide_calls(td):
    if sys.platform != "linux" or os.uname().machine != "aarch64":
        return True
    cc = shutil.which(os.environ.get("CC", "cc"))
    if not cc:
        return True
    values = [f"{i}.25" if i % 2 else str(i) for i in range(127)]
    params = ", ".join(f"{'double' if i % 2 else 'long'} p{i}" for i in range(len(values)))
    args = ", ".join(values)
    check = " && ".join(f"p{i} == {v}" for i, v in enumerate(values))
    with open(os.path.join(td, "wide-guest.c"), "w") as f:
        f.write(f"int guest({params}) {{ return {check}; }}\nint host({params});\n"
                f"int call_wide(void) {{ int (*volatile fp)({params}) = guest;"
                f" return fp({args}) && host({args}); }}\n")
    with open(os.path.join(td, "wide-host.c"), "w") as f:
        f.write(f"int host({params}) {{ return {check}; }}\nint guest({params});\n"
                f"int call_wide(void);\nint main(void) {{ return !(guest({args}) && call_wide()); }}\n")
    for cmd in ([CF, "-c", "wide-guest.c"], [cc, "wide-host.c", "wide-guest.o", "-o", "wide-interop"],
                ["./wide-interop"]):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] native wide calls: {r.returncode} {r.stderr}")
            return False
    print("  [PASS] direct, indirect and external calls with 127 mixed arguments")
    return True


def test_inline_assembler(td):
    probes = [
        ("arm64", "nop; yield; dmb ish; isb", ["d503201f", "d503203f", "d5033bbf", "d5033fdf"]),
        ("x64", "nop; pause; lfence", ["90 f3 90 0f ae e8"]),
        ("rv64", "nop; fence", ["00000013", "0ff0000f"]),
    ]
    for machine, assembly, encodings in probes:
        result = run([CF, f"--arch={machine}", "--emit-only", "--disasm", "-e",
                      f'int main(void) {{ __asm__ volatile ("{assembly}" ::: "memory"); return 0; }}'])
        bitstream = " ".join(re.findall(r"^  [0-9a-f]+: (.+)$", result.stderr, re.MULTILINE))
        if result.returncode or any(bits not in bitstream for bits in encodings):
            print(f"  [FAIL] built-in assembler for {machine}: {result.stderr!r}")
            return False

    if os.uname().machine in ("aarch64", "arm64") and sys.platform in ("darwin", "linux"):
        source = os.path.join(td, "inline-assembler.c")
        object_file = os.path.join(td, "inline-assembler.o")
        executable = os.path.join(td, "inline-assembler")
        with open(source, "w") as f:
            f.write(r"""
                typedef unsigned long Word;
                static int calculate(Word a, Word b, Word zero) {
                    Word sum, value, quotient;
                    asm volatile ("nop; add %x[sum], %x3, %4\n\t"
                                  "eor %1, %x[sum], %3; udiv %2, %4, %5"
                                  : [sum] "=&r"(sum), "=&r"(value), "=&r"(quotient)
                                  : "r"(a), "r"(b), "r"(zero) : "cc");
                    return sum != 17 || value != 28 || quotient != 0;
                }
                int main(void) { return calculate(13, 4, 0); }
            """)
        result = subprocess.run([CF, "-c", "-o", object_file, source], cwd=td,
                                capture_output=True, text=True, timeout=120,
                                env={**os.environ, "PATH": ""})
        if result.returncode:
            print(f"  [FAIL] inline assembly object with empty PATH: {result.stderr}")
            return False
        magic = b"\xcf\xfa\xed\xfe" if sys.platform == "darwin" else b"\x7fELF"
        with open(object_file, "rb") as f:
            if f.read(4) != magic:
                print("  [FAIL] inline assembly object has the wrong native format")
                return False
        for command in ([CF, object_file, "-o", executable], [executable]):
            result = run(command, cwd=td)
            if result.returncode:
                print(f"  [FAIL] inline assembly object link or run: {result.returncode} {result.stderr}")
                return False
    print("  [PASS] built-in assembly encodes native instructions and writes objects with empty PATH")
    return True


def test_standalone_assembler(td):
    probes = [
        ("arm64", "mov w0, #42; add x0, x0, x1 // comment\nbrk #0xf0\ndmb ish; ret",
         ["52800540", "8b010000", "d4201e00", "d5033bbf", "d65f03c0"]),
        ("x64", "pause; lfence # comment\nint3; ret\n.byte '#'; .ascii \"#\" # comment",
         ["f3 90 0f ae e8 cc c3 23 23"]),
        ("rv64", "nop; fence; ebreak; ret", ["00000013", "0ff0000f", "00100073", "00008067"]),
    ]
    for arch, assembly, encodings in probes:
        source = os.path.join(td, arch + ".s")
        with open(source, "w") as f:
            f.write(".text\n.globl probe\nprobe: " + assembly)
        result = run([CF, f"--arch={arch}", "--emit-only", "--disasm", source])
        bitstream = " ".join(re.findall(r"^  [0-9a-f]+: (.+)$", result.stderr, re.MULTILINE))
        if result.returncode or any(bits not in bitstream for bits in encodings):
            print(f"  [FAIL] standalone assembler for {arch}: {result.stderr!r}")
            return False

    source = os.path.join(td, "x64.s")
    without_assembler = {**os.environ, "PATH": ""}
    result = subprocess.run([CF, "--target=x86_64-windows", "-c", source], cwd=td,
                            capture_output=True, text=True, timeout=120, env=without_assembler)
    if result.returncode:
        print(f"  [FAIL] standalone COFF output: {result.stderr}")
        return False
    with open(os.path.join(td, "x64.obj"), "rb") as f:
        if f.read(2) != b"\x64\x86":
            print("  [FAIL] standalone object has the wrong COFF machine type")
            return False

    invalid = os.path.join(td, "unsupported.s")
    with open(invalid, "w") as f:
        f.write(".text\nadd x0, sp, x1\n")
    result = run([CF, "--arch=arm64", "--emit-only", invalid])
    if result.returncode == 0 or f"{invalid}:2: unsupported assembly" not in result.stderr:
        print(f"  [FAIL] standalone assembler diagnostic: {result.stderr!r}")
        return False

    if os.uname().machine in ("aarch64", "arm64") and sys.platform in ("darwin", "linux"):
        asm = os.path.join(td, "sum.s")
        c = os.path.join(td, "call_sum.c")
        obj = os.path.join(td, "sum.o")
        exe = os.path.join(td, "call_sum")
        with open(c, "w") as f:
            f.write("extern long long sum_pair(long long, long long);\n"
                    "int main(void) { return sum_pair(17, 25) != 42; }\n")
        with open(asm, "w") as f:
            f.write(".global sum_pair\nsum_pair: add x0, x0, x1; ret\n")
        result = run([CF, "--link", c, asm])
        if result.returncode:
            print(f"  [FAIL] JIT linking C and assembly: {result.returncode} {result.stderr}")
            return False
        if sys.platform == "darwin":
            with open(asm, "w") as f:
                f.write(".global _sum_pair\n_sum_pair: add x0, x0, x1; ret\n")
        result = subprocess.run([CF, "-c", asm, "-o", obj], cwd=td, capture_output=True,
                                text=True, timeout=120, env=without_assembler)
        if result.returncode:
            print(f"  [FAIL] standalone ARM64 object with empty PATH: {result.stderr}")
            return False
        for command in ([CF, c, obj, "-o", exe], [exe], [CF, c, asm, "-o", exe], [exe]):
            result = run(command, cwd=td)
            if result.returncode:
                print(f"  [FAIL] native linking C and assembly: {result.returncode} {result.stderr}")
                return False

    print("  [PASS] standalone assembly encodes native instructions and links with C")
    return True


def test_pipelined_lexer(td):
    if sys.platform not in ("darwin", "linux") or os.uname().machine not in ("arm64", "aarch64"):
        return True

    source = os.path.join(td, "lexer-prefix.c")
    obj = os.path.join(td, "lexer-prefix.o")
    prefix = '#include <stdio.h>\nconst char *left = "first"\n " string";\n'
    filler = (" " * 2048 + ";\n") * 800
    with open(os.path.join(td, "lexer-tail.h"), "w") as f:
        f.write('#include <stdint.h>\n#define TAIL "second"\n')
    suffix = ('#include "lexer-tail.h"\nconst char *right = TAIL\n " string";\n'
              'LEX_DECLARATIONS\n'
              'int main(void) { return left[6] != \'s\' || right[7] != \'s\' || code != 19; }\n')
    command = [CF, "--grow-buffers", "-c", "--netlist",
               "-DLEX_DECLARATIONS=uint32_t code = 19;\nuint32_t code2 = 4;",
               "-o", obj, source]

    def invoke(text, jobs):
        with open(source, "w") as f:
            f.write(text)
        return subprocess.run(command, cwd=td, capture_output=True, text=True, timeout=120,
                              env={**os.environ, "CF_OBJECT_JOBS": jobs, "CF_LINK_TRACE": "1"})

    text = prefix + filler + suffix
    first = invoke(text, "1")
    if first.returncode:
        print(f"  [FAIL] serial lexer fixture: {first.stderr!r}")
        return False
    with open(obj, "rb") as f:
        expected = f.read()
    result = invoke(text, "2")
    with open(obj, "rb") as f:
        matches = f.read() == expected
    if result.returncode or "[lex] overlapped prefix" not in result.stderr or not matches:
        print(f"  [FAIL] parallel lexer changed the object: {result.stderr!r}")
        return False
    exe = os.path.join(td, "lexer-prefix")
    if run(["cc", obj, "-o", exe], cwd=td).returncode or run([exe], cwd=td).returncode:
        print("  [FAIL] parallel lexer fixture did not produce a working executable")
        return False

    for bad_text, marker in (("@\n" + text, "[lex] serial fallback"),
                             (text + "@\n", "[lex] overlapped prefix")):
        serial, parallel = invoke(bad_text, "1"), invoke(bad_text, "2")
        diagnostic = re.compile(r"^cfabric: line \d+: unexpected character '@'.*$", re.MULTILINE)
        errors = diagnostic.findall(serial.stderr)
        if (not errors or serial.returncode == 0 or parallel.returncode == 0 or
                diagnostic.findall(parallel.stderr) != errors or marker not in parallel.stderr):
            print(f"  [FAIL] parallel lexer diagnostic: {serial.stderr!r} {parallel.stderr!r}")
            return False
    print("  [PASS] parallel lexer preserves literals, includes and error locations")
    return True


def test_static_assert(td):
    ok_src = os.path.join(td, "static-assert-ok.c")
    with open(ok_src, "w") as f:
        f.write(
            "#include <assert.h>\n"
            "#include <float.h>\n"
            "#include <stdio.h>\n"
            "_Static_assert(sizeof(int) == 4, \"int size\");\n"
            "static_assert(sizeof(char) == 1, \"char size\");\n"
            "struct S { int x; _Static_assert(sizeof(int) == 4, \"field size\"); };\n"
            "int main(void) {\n"
            "    _Static_assert(FLT_RADIX == 2, \"radix\");\n"
            "    static_assert(sizeof(long) == 8, \"long size\");\n"
            "    printf(\"%d\\n\", (int)sizeof(struct S));\n"
            "    return 0;\n"
            "}\n")
    r = run([CF, ok_src])
    ok = r.returncode == 0 and r.stdout.strip() == "4"
    print(f"  [{'PASS' if ok else 'FAIL'}] _Static_assert at file, block and struct scope")
    if not ok:
        print(f"         rc={r.returncode} out={r.stdout!r} err={r.stderr.strip()[:200]}")
        return False

    cases = [
        ("_Static_assert(0, \"top-level failure\");\n"
         "int main(void) { return 0; }\n", "top-level failure"),
        ("int main(void) { _Static_assert(0, \"block failure\"); return 0; }\n",
         "block failure"),
        ("struct S { _Static_assert(0, \"member failure\"); int x; };\n"
         "int main(void) { return 0; }\n", "member failure"),
    ]
    for index, (body, needle) in enumerate(cases):
        path = os.path.join(td, f"static-assert-fail-{index}.c")
        with open(path, "w") as f:
            f.write(body)
        r = run([CF, path])
        ok = (r.returncode != 0 and "static assertion failed" in r.stderr and
              needle in r.stderr)
        print(f"  [{'PASS' if ok else 'FAIL'}] failing _Static_assert: {needle}")
        if not ok:
            print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
            return False

    vla = os.path.join(td, "vla.c")
    with open(vla, "w") as f:
        f.write("int main(void) { int n = 3; int a[n] = {1}; return 0; }\n")
    r = run([CF, vla])
    ok = r.returncode != 0 and "variable-length array cannot be initialized" in r.stderr
    print(f"  [{'PASS' if ok else 'FAIL'}] VLA initializer has a specific diagnostic")
    if not ok:
        print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
        return False
    return True


PGO_LOOP_SRC = """#include <stdio.h>
static int step(int v) { return v + 1; }
int main(void) {
    int s = 0;
    for (int i = 0; i < 200000; i++) s += step(i);
    printf("%d\\n", s);
    return 0;
}
"""


def test_heatmap_pgo(td):
    """The heat map must report real trip counts, not a cold-looking 10^depth.

    Two defects used to make a 200k-iteration loop look cold: the profile key was
    the ordinal among *all* labels (so heat-driven inlining remapped the counts
    onto non-loop labels) and propagation only credited measured headers.  Both
    are pinned here so the diagnostic that is supposed to find hot code cannot
    silently go back to painting hot kernels cold.
    """
    if "ARM64" not in run([CF, "--version"]).stdout:
        print("  [SKIP] --profile-gen is ARM64-only")
        return True
    src = os.path.join(td, "pgo_loop.c")
    prof = os.path.join(td, "pgo_loop.cfprof")
    with open(src, "w") as f:
        f.write(PGO_LOOP_SRC)

    r = run([CF, f"--profile-gen={prof}", src])
    ok = r.returncode == 0 and os.path.exists(prof)
    if ok:
        with open(prof) as f:
            body = f.read()
        counts = [int(v) for v in re.findall(r"^LBL \S+ \d+ (\d+)$", body, re.M)]
        ok = any(c >= 100000 for c in counts) and "CORE main" in body
    print(f"  [{'PASS' if ok else 'FAIL'}] --profile-gen records loop trip counts")
    if not ok:
        print(f"         rc={r.returncode} err={r.stderr.strip()[:200]}")
        return False

    r = run([CF, f"--profile-use={prof}", "--heatmap", "--emit-only", src])
    heat = r.stderr
    ok = (r.returncode == 0 and "Spills" in heat and "CritCost" in heat and
          "[PGO]" in heat and "loop headers bound" in heat)
    print(f"  [{'PASS' if ok else 'FAIL'}] --heatmap reports PGO coverage and spill columns")
    if not ok:
        print(f"         rc={r.returncode} err={heat.strip()[:300]}")
        return False

    bound = re.search(r"\[PGO\] (\d+)/(\d+) loop headers bound", heat)
    ok = bool(bound) and int(bound.group(1)) > 0
    print(f"  [{'PASS' if ok else 'FAIL'}] PGO counters bind to loop headers")
    if not ok:
        print(f"         {heat.strip()[:300]}")
        return False

    main_row = [ln for ln in heat.splitlines() if ln.startswith("main ") and "|" in ln]
    max_heat = 0
    if main_row:
        cells = [c.strip() for c in main_row[0].split("|")]
        max_heat = int(cells[2]) if len(cells) > 2 and cells[2].isdigit() else 0
    ok = max_heat >= 100000
    print(f"  [{'PASS' if ok else 'FAIL'}] 200k-trip loop reports MaxHeat={max_heat} "
          f"(expected >= 100000)")
    return ok


def test_vector_spill_path(td):
    """A spilled 128-bit value must survive the round trip.

    Vector slots and vector wires take a 16-byte spill slot, and `ldr q`/`str q`
    fault on a 16-byte-misaligned address.  CF_NO_VEC_PIN=1 forces every vector
    slot to spill, which is the only way a test can reach that path; before this
    existed, a core with an odd number of scalar spills left the spill base at
    8 mod 16 and segfaulted the first time a vector wire spilled (Sudoku DLX in
    the benchmark suite was the case that exposed it).
    """
    src = os.path.join(td, "vecspill.c")
    with open(src, "w") as f:
        f.write(
            "#include <stdio.h>\n"
            "static double a[64], b[64];\n"
            "int main(void) {\n"
            "    for (int i = 0; i < 64; i++) { a[i] = (double)i; b[i] = (double)(i * 2); }\n"
            "    double s = 0.0;\n"
            "    for (int i = 0; i < 64; i++) s += a[i] * b[i];\n"
            "    printf(\"%.6f\\n\", s);\n"
            "    return 0;\n"
            "}\n")
    norm_obj = os.path.join(td, "vecspill_norm.o")
    force_obj = os.path.join(td, "vecspill_force.o")

    env_norm = dict(os.environ)
    env_norm.pop("CF_NO_VEC_PIN", None)
    env_force = dict(os.environ)
    env_force["CF_NO_VEC_PIN"] = "1"

    r1 = subprocess.run([CF, "-c", "-o", norm_obj, src], capture_output=True, text=True, env=env_norm)
    r2 = subprocess.run([CF, "-c", "-o", force_obj, src], capture_output=True, text=True, env=env_force)
    if platform.machine().lower() not in ("arm64", "aarch64"):
        print("  [SKIP] vector spill path is ARM64-only")
        return True
    if r1.returncode != 0 or r2.returncode != 0:
        print(f"  [FAIL] vector spill path: compile failed ({(r1.stderr or r2.stderr).strip()[:160]})")
        return False

    with open(norm_obj, "rb") as f:
        norm_bytes = f.read()
    with open(force_obj, "rb") as f:
        force_bytes = f.read()
    if norm_bytes == force_bytes:
        # The point of the test is that this path runs at all; if the program
        # stopped vectorising, say so instead of passing vacuously.
        print("  [FAIL] vector spill path: CF_NO_VEC_PIN changed nothing, so this "
              "program no longer exercises vector spilling")
        return False

    outs = []
    for env in (env_norm, env_force):
        r = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        if r.returncode != 0:
            print(f"  [FAIL] vector spill path: run failed rc={r.returncode} "
                  f"{(r.stderr or r.stdout).strip()[:160]}")
            return False
        outs.append(r.stdout.strip())
    ok = outs[0] == outs[1] and outs[0] != ""
    print(f"  [{'PASS' if ok else 'FAIL'}] vector spill path: forced spill reproduces "
          f"{outs[0]!r}")
    return ok


def test_unroll2_latency_path(td):
    """The 2x latency unroll must not change results.

    CF_NO_UNROLL2=1 opts out of the long-running call-containing loop unroll.
    That path exists to overlap sqrt/div latency across iterations, so it is the
    only thing in the compiler whose whole purpose is to reorder work - and the
    one thing it must never do is change an answer.
    """
    src = os.path.join(td, "unroll2.c")
    with open(src, "w") as f:
        f.write(
            "#include <stdio.h>\n"
            "static double A[8];\n"
            "static double f(double x) { return x * 0.5 + 1.0; }\n"
            "int main(void) {\n"
            "    for (int i = 0; i < 8; i++) A[i] = 1.0 + (double)i;\n"
            "    double s = 0.0;\n"
            "    for (int k = 0; k < 50000; k++) {\n"
            "        for (int i = 0; i < 8; i++) A[i] = f(A[i]);\n"
            "        s += A[0] - A[7];\n"
            "    }\n"
            "    printf(\"%.6f\\n\", s);\n"
            "    return 0;\n"
            "}\n")
    on_o, off_o = os.path.join(td, "u2_on.o"), os.path.join(td, "u2_off.o")
    env_on = dict(os.environ)
    env_on.pop("CF_NO_UNROLL2", None)
    env_off = dict(os.environ)
    env_off["CF_NO_UNROLL2"] = "1"

    r1 = subprocess.run([CF, "-c", "-o", on_o, src], capture_output=True, text=True, env=env_on)
    r2 = subprocess.run([CF, "-c", "-o", off_o, src], capture_output=True, text=True, env=env_off)
    if platform.machine().lower() not in ("arm64", "aarch64"):
        print("  [SKIP] unroll2 path is ARM64-only")
        return True
    if r1.returncode != 0 or r2.returncode != 0:
        print(f"  [FAIL] unroll2 path: compile failed ({(r1.stderr or r2.stderr).strip()[:160]})")
        return False
    if open(on_o, "rb").read() == open(off_o, "rb").read():
        # Fail loudly rather than pass vacuously: if this program stops triggering
        # the unroll, the test has stopped covering anything.
        print("  [FAIL] unroll2 path: CF_NO_UNROLL2 changed nothing, so this program "
              "no longer exercises the 2x unroll")
        return False

    outs = []
    for env in (env_on, env_off):
        r = subprocess.run([CF, src], capture_output=True, text=True, env=env)
        if r.returncode != 0:
            print(f"  [FAIL] unroll2 path: run failed rc={r.returncode}")
            return False
        outs.append(r.stdout.strip())
    ok = outs[0] == outs[1] and outs[0] != ""
    print(f"  [{'PASS' if ok else 'FAIL'}] unroll2 path: unrolled and plain agree on {outs[0]!r}")
    return ok


def test_frame_layout_bounds(td):
    """No function may access memory outside the frame it allocated.

    A core's prologue reserves N bytes; an access at offset N (or a negative
    offset) writes into the caller's frame.  Under the JIT that corrupts
    CFabric's own stack, so the emitted program prints a *correct* answer and
    the driver then dies on a stack-canary mismatch - a failure that looks
    nothing like a codegen bug and never shows up in the object-file path.

    tools/frame_check.py scans for that invariant; this test runs it over every
    regression program, so the whole corpus is checked rather than one case.
    """
    progs = sorted(f for f in os.listdir(os.path.join(ROOT, "tests", "programs"))
                   if f.endswith(".c"))
    if len(progs) < 20:
        print(f"  [FAIL] frame bounds: only {len(progs)} programs found, "
              "the scan would be vacuous")
        return False
    tool = os.path.join(ROOT, "tools", "frame_check.py")
    paths = [os.path.join("tests", "programs", p) for p in progs]
    r = run([sys.executable, tool, "--quiet", "--cc", CF] + paths, timeout=600)
    ok = r.returncode == 0
    detail = (f"{len(progs)} programs clean" if ok
              else f"{(r.stdout.strip().splitlines() or [''])[-1]}")
    if platform.machine().lower() not in ("arm64", "aarch64"):
        print("  [SKIP] frame bounds is ARM64-only")
        return True
    print(f"  [{'PASS' if ok else 'FAIL'}] frame bounds: {detail}")
    if not ok:
        print(r.stdout.strip()[:600])
    return ok


def test_frame_padding_regression(td):
    """The program that first exposed the frame-size undercount still runs.

    Its `k()` needed a 368-byte frame but one local landed at offset 368, and
    the frame-size sum did not account for the 16-byte rounding of the spill and
    local bases.  The JIT path aborted on CFabric's own canary while `-c`
    produced a correct object, so only a JIT run catches it.
    """
    src = os.path.join(ROOT, "tests", "programs", "34_frame_spill_layout.c")
    if not os.path.exists(src):
        print("  [SKIP] frame padding regression: program missing")
        return True
    r = run([CF, src])
    ok = r.returncode == 0 and r.stdout.strip() != ""
    print(f"  [{'PASS' if ok else 'FAIL'}] frame padding regression: rc={r.returncode} "
          f"out={r.stdout.strip()!r}")
    return ok


def test_arm64_frame_restore(td):
    """Check both sides of the aligned post-index LDP limit."""
    if platform.machine().lower() not in ("arm64", "aarch64"):
        print("  [SKIP] frame restore boundary is ARM64-only")
        return True
    # Keeping fourteen arguments live across a call without optimization
    # yields one spilled slot and five spilled wires. Each area needs padding.
    src = os.path.join(td, "frame_restore.c")
    for size in (336, 352):
        with open(src, "w") as f:
            f.write(f"""
static int identity(int x) {{ return x; }}
static int frame(int a, int b, int c, int d, int e, int f, int g, int h,
                 int i, int j, int k, int l, int m, int n, int o) {{
    volatile unsigned char pad[{size}];
    pad[0] = 1;
    return identity(a + 1) + b + c + d + e + f + g + h + i + j + k + l + m + n + o + pad[0];
}}
int main(void) {{
    return frame(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14) != 107;
}}
""")
        r = subprocess.run([CF, src], capture_output=True, text=True, timeout=120,
                           env=dict(os.environ, CF_NO_OPT="1"))
        if r.returncode:
            print(f"  [FAIL] ARM64 frame restore with pad[{size}]: rc={r.returncode} {r.stderr[:160]}")
            return False
    print("  [PASS] ARM64 frame restore at 496 and 512 bytes")
    return True


def test_x64_tls(td):
    """x86-64 JIT TLS: a defined thread-local and extern errno."""
    if sys.platform != "linux" or os.uname().machine != "x86_64":
        print("  [SKIP] x86-64 TLS test requires Linux x86-64")
        return True
    src = os.path.join(td, "tls.c")
    with open(src, "w") as f:
        f.write(
            "#include <stdio.h>\n#include <errno.h>\n"
            "static _Thread_local int t = 5;\n"
            "int main(void) {\n"
            "    t += 3; errno = 7;\n"
            "    int *e = &errno; *e += 1;\n"
            "    printf(\"%d %d\\n\", t, errno);\n"
            "    return 0;\n"
            "}\n")
    r = run([CF, src], cwd=td)
    if r.returncode or r.stdout != "8 8\n":
        print(f"  [FAIL] x86-64 TLS: {r.returncode} {r.stdout!r} {r.stderr!r}")
        return False
    src = os.path.join(td, "tls_threads.c")
    with open(src, "w") as f:
        f.write(
            "#include <pthread.h>\n#include <stdio.h>\n"
            "static _Thread_local int t = 5;\n"
            "static void *worker(void *arg) {\n"
            "    long id = (long)arg;\n"
            "    if (t != 5) return (void *)1;\n"
            "    for (int i = 0; i < 10000; i++) t += (int)id;\n"
            "    return t == 5 + 10000 * (int)id ? 0 : (void *)1;\n"
            "}\n"
            "int main(void) {\n"
            "    pthread_t th[4];\n"
            "    int bad = 0;\n"
            "    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)(i + 1));\n"
            "    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); if (r) bad++; }\n"
            "    printf(\"%d %d\\n\", bad, t);\n"
            "    return bad != 0;\n"
            "}\n")
    r = run([CF, src], cwd=td)
    if r.returncode or r.stdout != "0 5\n":
        print(f"  [FAIL] x86-64 pthread TLS: {r.returncode} {r.stdout!r} {r.stderr!r}")
        return False
    print("  [PASS] x86-64 JIT TLS (defined thread-local, extern errno, per-thread isolation)")
    return True


def test_x64_object_tls(td):
    """x86-64 ELF objects: per-thread TLS across TUs and in a shared library."""
    if sys.platform != "linux" or os.uname().machine != "x86_64":
        print("  [SKIP] x86-64 object TLS test requires Linux x86-64")
        return True
    sources = {
        "tls_definition.c": """
            _Thread_local int slot = 6;
            static _Thread_local int local = 3;
            int get_local(void) { return local; }
            void set_local(int v) { local = v; }
        """,
        "tls_access.c": """
            extern _Thread_local int slot;
            int get_local(void);
            void set_local(int);
            int step(void) { return ++slot; }
            int local_roundtrip(void) {
                int old = get_local();
                set_local(old + 10);
                return get_local();
            }
        """,
        "tls_main.c": """
            #include <pthread.h>
            #include <stdio.h>
            int step(void);
            int local_roundtrip(void);
            static void *worker(void *unused) {
                (void)unused;
                return step() == 7 && local_roundtrip() == 13 ? 0 : (void *)1;
            }
            int main(void) {
                pthread_t thread;
                void *result;
                printf("%d %d\\n", step(), local_roundtrip());
                if (pthread_create(&thread, 0, worker, 0) ||
                    pthread_join(thread, &result) || result) return 1;
                printf("%d %d\\n", step(), local_roundtrip());
                return 0;
            }
        """,
        "tls_lib.c": """
            _Thread_local int lib_slot = 11;
            int bump(void) { return ++lib_slot; }
            int *slot_addr(void) { return &lib_slot; }
        """,
        "tls_host.c": """
            #include <pthread.h>
            #include <stdio.h>
            extern _Thread_local int lib_slot;
            int bump(void);
            int *slot_addr(void);
            static void *worker(void *unused) {
                (void)unused;
                return bump() == 12 ? 0 : (void *)1;
            }
            int main(void) {
                pthread_t thread;
                void *result;
                int first = bump();
                printf("%d %d\\n", first, *slot_addr());
                if (pthread_create(&thread, 0, worker, 0) ||
                    pthread_join(thread, &result) || result) return 1;
                printf("%d\\n", bump());
                return 0;
            }
        """,
    }
    for path, body in sources.items():
        with open(os.path.join(td, path), "w") as f:
            f.write(body)
    for mode in ("-O0", "-O2"):
        for cmd, expected in (
            ([CF, "-std=c23", mode, "-c", "-o", "tls_definition.o", "tls_definition.c"], None),
            ([CF, mode, "-c", "-o", "tls_access.o", "tls_access.c"], None),
            (["cc", "tls_main.c", "tls_definition.o", "tls_access.o", "-pthread",
              "-o", "tls_object_test"], None),
            (["./tls_object_test"], "7 13\n8 23\n"),
        ):
            r = run(cmd, cwd=td)
            if r.returncode or (expected is not None and r.stdout != expected):
                print(f"  [FAIL] x86-64 object TLS {mode} {cmd}: "
                      f"{r.returncode} {r.stdout!r} {r.stderr!r}")
                return False
    for cmd, expected in (
        ([CF, "-fPIC", "-c", "-o", "tls_lib.o", "tls_lib.c"], None),
        ([CF, "-shared", "-o", "libtls.so", "tls_lib.o"], None),
        (["cc", "tls_host.c", "-L.", "-ltls", "-Wl,-rpath,$ORIGIN", "-pthread",
          "-o", "tls_shared_test"], None),
        (["./tls_shared_test"], "12 12\n13\n"),
    ):
        r = run(cmd, cwd=td)
        if r.returncode or (expected is not None and r.stdout != expected):
            print(f"  [FAIL] x86-64 shared TLS {cmd}: "
                  f"{r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    print("  [PASS] x86-64 ELF object TLS across TUs and in a shared library")
    return True


def test_arm64_jit_tls(td):
    """Native AArch64/RV64-style hosted JIT: __thread, block-scope static TLS and pthreads."""
    machine = platform.machine().lower()
    if machine not in ("arm64", "aarch64"):
        print("  [SKIP] AArch64 JIT TLS test requires an AArch64 host")
        return True
    if platform.system() not in ("Darwin", "Linux"):
        print("  [SKIP] AArch64 JIT TLS test requires macOS or Linux")
        return True
    linux = platform.system() == "Linux"
    src = os.path.join(td, "jit_tls.c")
    with open(src, "w") as f:
        f.write(
            "#include <pthread.h>\n#include <stdio.h>\n" +
            ("#include <errno.h>\n" if linux else "") +
            "__thread int t = 5;\n"
            "static int block_bump(void) { static __thread int local = 30; return ++local; }\n"
            "static void *worker(void *arg) {\n"
            "    long id = (long)arg;\n"
            "    if (t != 5) return (void *)1;\n"
            "    for (int i = 0; i < 1000; i++) t += (int)id;\n"
            "    return t == 5 + 1000 * id ? 0 : (void *)1;\n"
            "}\n"
            "int main(void) {\n"
            "    pthread_t th[4];\n"
            "    int bad = 0;\n"
            "    t += 3;\n" +
            ("    errno = 7; int *ep = &errno; *ep += 1;\n" if linux else "") +
            "    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)(i + 1));\n"
            "    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); if (r) bad++; }\n" +
            ("    printf(\"%d %d %d %d %d\\n\", bad, t, block_bump(), block_bump(), errno);\n"
             if linux else
             "    printf(\"%d %d %d %d\\n\", bad, t, block_bump(), block_bump());\n") +
            "    return bad || t != 8;\n"
            "}\n")
    r = run([CF, src], cwd=td)
    want = "0 8 31 32 8\n" if linux else "0 8 31 32\n"
    if r.returncode or r.stdout != want:
        print(f"  [FAIL] AArch64 JIT TLS: {r.returncode} {r.stdout!r} {r.stderr!r}")
        return False
    print("  [PASS] AArch64 JIT TLS (__thread, block-scope static TLS, "
          + ("extern errno, " if linux else "") + "pthread isolation)")
    return True


def test_rv64_jit_tls(td):
    """Native RV64 hosted JIT TLS when a riscv64 host is available."""
    machine = platform.machine().lower()
    if platform.system() != "Linux" or machine not in ("riscv64", "riscv"):
        print("  [SKIP] RV64 JIT TLS test requires a Linux RV64 host")
        return True
    src = os.path.join(td, "jit_tls_rv64.c")
    with open(src, "w") as f:
        f.write(
            "#include <pthread.h>\n#include <stdio.h>\n#include <errno.h>\n"
            "__thread int t = 5;\n"
            "static int block_bump(void) { static __thread int local = 30; return ++local; }\n"
            "static void *worker(void *arg) {\n"
            "    long id = (long)arg;\n"
            "    if (t != 5) return (void *)1;\n"
            "    for (int i = 0; i < 1000; i++) t += (int)id;\n"
            "    return t == 5 + 1000 * id ? 0 : (void *)1;\n"
            "}\n"
            "int main(void) {\n"
            "    pthread_t th[4]; int bad = 0; t += 3;\n"
            "    errno = 7; int *ep = &errno; *ep += 1;\n"
            "    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)(i + 1));\n"
            "    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); if (r) bad++; }\n"
            "    printf(\"%d %d %d %d %d\\n\", bad, t, block_bump(), block_bump(), errno);\n"
            "    return bad || t != 8;\n"
            "}\n")
    r = run([CF, src], cwd=td)
    if r.returncode or r.stdout != "0 8 31 32 8\n":
        print(f"  [FAIL] RV64 JIT TLS: {r.returncode} {r.stdout!r} {r.stderr!r}")
        return False
    print("  [PASS] RV64 JIT TLS (__thread, block-scope static TLS, extern errno, pthread isolation)")
    return True


def test_jit_tls_storage(td):
    """Later TLS accesses must preserve existing addresses and initialized data."""
    if platform.machine().lower() not in ("arm64", "aarch64", "x86_64", "amd64", "riscv64"):
        print("  [SKIP] native TLS JIT backend unavailable")
        return True
    src = os.path.join(td, "jit_tls_storage.c")
    with open(src, "w") as f:
        f.write(r"""
#include <pthread.h>
#include <stdio.h>
int value = 5;
_Thread_local int first = 7;
_Thread_local char large[65536];
_Thread_local int *ptr = &value;
_Thread_local char *text = "abc";
struct Flags { unsigned a : 3; unsigned b : 5; };
_Thread_local struct Flags flags = { 5, 9 };
static void *check(void *arg) {
    unsigned long before = (unsigned long)&first;
    ++first;
    large[0] = 3;
    int stable = before == (unsigned long)&first && first == 8 && large[0] == 3;
    printf("%d %d %d %u %u\n", stable, ptr == &value, text && text[0] == 'a',
           (unsigned)flags.a, (unsigned)flags.b);
    return 0;
}
int main(void) {
    pthread_t t;
    check(0);
    if (pthread_create(&t, 0, check, 0)) return 1;
    return pthread_join(t, 0);
}
""")
    for mode in ("-O0", "-O2"):
        result = run([CF, mode, src], cwd=td)
        if result.returncode or result.stdout != "1 1 1 5 9\n" * 2:
            print(f"  [FAIL] JIT TLS storage {mode}: {result.stdout!r} {result.stderr!r}")
            return False
    print("  [PASS] JIT TLS preserves addresses, pointer initializers and bit-fields")
    return True


def test_thread_local_syntax(td):
    """GNU __thread and block-scope static thread-local declarations."""
    src = os.path.join(td, "tls_syntax.c")
    obj = os.path.join(td, "tls_syntax.o")
    with open(src, "w") as f:
        f.write("__thread int g = 3;\n"
                "int f(void) { static __thread int l = 4; extern __thread int e; return g + ++l + ++e; }\n")
    r = run([CF, "--target=x86_64-linux", "-c", "-o", obj, src], cwd=td)
    if r.returncode:
        print(f"  [FAIL] __thread syntax: {r.stderr!r}")
        return False
    bad = os.path.join(td, "tls_bad.c")
    with open(bad, "w") as f:
        f.write("int f(void) { _Thread_local int x = 1; return x; }\n")
    r = run([CF, "--target=x86_64-linux", "-c", "-o", obj, bad], cwd=td)
    if r.returncode == 0 or "static or extern" not in r.stderr:
        print(f"  [FAIL] non-static block _Thread_local accepted: {r.returncode} {r.stderr!r}")
        return False
    print("  [PASS] GNU __thread and block-scope static thread-local declarations")
    return True


def main():
    print("\n=== Debug tooling (netlist / stats / wasm names) ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        if not test_make_dependencies(td):
            fails += 1
        if not test_native_executable(td):
            fails += 1
        if not test_atexit(td):
            fails += 1
        if not test_native_object(td):
            fails += 1
        if not test_native_pic_x64(td):
            fails += 1
        if not test_x64_tls(td):
            fails += 1
        if not test_x64_object_tls(td):
            fails += 1
        if not test_arm64_jit_tls(td):
            fails += 1
        if not test_rv64_jit_tls(td):
            fails += 1
        if not test_jit_tls_storage(td):
            fails += 1
        if not test_thread_local_syntax(td):
            fails += 1
        if not test_macho_object(td):
            fails += 1
        if not test_macho_sdk_aliases(td):
            fails += 1
        if not test_macho_generated_c(td):
            fails += 1
        if not test_macho_tls_extern(td):
            fails += 1
        if not test_pipelined_object(td):
            fails += 1
        if not test_native_long_double(td):
            fails += 1
        if not test_native_wide_calls(td):
            fails += 1
        if not test_inline_assembler(td):
            fails += 1
        if not test_standalone_assembler(td):
            fails += 1
        if not test_pipelined_lexer(td):
            fails += 1
        if not test_static_assert(td):
            fails += 1
        if not test_heatmap_pgo(td):
            fails += 1
        if not test_vector_spill_path(td):
            fails += 1
        if not test_unroll2_latency_path(td):
            fails += 1
        if not test_frame_layout_bounds(td):
            fails += 1
        if not test_frame_padding_regression(td):
            fails += 1
        if not test_arm64_frame_restore(td):
            fails += 1

        src = os.path.join(td, "t.c")
        with open(src, "w") as f:
            f.write(SRC)

        # --netlist: one banner per core, and node lines with op + inputs.
        r = run([CF, "--netlist", src])
        out = r.stderr
        cores = re.findall(r"=== IP Core: (\S+) ", out)
        node_lines = re.findall(r"^\s+w\d+\s+(\S+)\s+in=\(", out, re.M)
        ok = (cores[:3] == ["add", "muladd", "main"] and len(node_lines) > 6 and
              "ADD" in node_lines and "RET" in node_lines)
        print(f"  [{'PASS' if ok else 'FAIL'}] --netlist: {len(cores)} cores, "
              f"{len(node_lines)} nodes ({','.join(cores[:3])})")
        if not ok:
            print(f"         stderr head: {out[:160]!r}")
            fails += 1

        # --stats: the telemetry line the benchmarks/README quote.
        r = run([CF, "--stats", src])
        m = re.search(r"\[CFabric (?:ARM64|x86-64)\] compile=([\d.]+) us .*?nodes=(\d+) "
                      r"live=(\d+) dead=(\d+) fold=(\d+)", r.stderr)
        ok = (m is not None and int(m.group(3)) == len(node_lines) and
              int(m.group(2)) == int(m.group(3)) + int(m.group(4)))
        print(f"  [{'PASS' if ok else 'FAIL'}] --stats: "
              f"{'nodes=' + m.group(2) + ' live=' + m.group(3) if m else r.stderr.strip()[:120]}")
        if not ok:
            fails += 1

        node = shutil.which("node")
        if not node:
            print("  [SKIP] --wasm-names: node not found")
        else:
            plain = os.path.join(td, "plain.wasm")
            named = os.path.join(td, "named.wasm")
            r1 = run([CF, "--wasm", "-o", plain, src])
            r2 = run([CF, "--wasm-names", "-o", named, src])
            validate = shutil.which("wasm-validate")
            invalid = ""
            if validate and r1.returncode == 0 and r2.returncode == 0:
                for path in (plain, named):
                    v = run([validate, path])
                    if v.returncode != 0:
                        invalid = v.stderr.strip()[:200]
            if r1.returncode != 0 or r2.returncode != 0:
                print(f"  [FAIL] --wasm-names: build failed: {r1.stderr or r2.stderr}")
                fails += 1
            elif invalid:
                print(f"  [FAIL] --wasm-names: wasm-validate: {invalid}")
                fails += 1
            else:
                script = (
                    "const fs=require('fs');(async()=>{"
                    "const b=fs.readFileSync(process.argv[1]);"
                    "const m=new WebAssembly.Module(b);"
                    "const i=await WebAssembly.instantiate(m,{});"
                    "console.log(JSON.stringify({"
                    "table: i.exports.table instanceof WebAssembly.Table,"
                    "len: i.exports.table ? i.exports.table.length : -1,"
                    "hasName: b.includes(Buffer.from('\\x04name'))}));"
                    "})()")
                rr = run([node, "-e", script, named])
                try:
                    info = json.loads(rr.stdout.strip().splitlines()[-1])
                except (ValueError, IndexError):
                    info = {}
                ok = (info.get("table") is True and info.get("len", 0) >= 3 and
                      info.get("hasName") is True and os.path.getsize(named) >
                      os.path.getsize(plain))
                print(f"  [{'PASS' if ok else 'FAIL'}] --wasm-names: table exported "
                      f"({info.get('len')} slots), name section "
                      f"{'present' if info.get('hasName') else 'missing'}")
                if not ok:
                    print(f"         plain={os.path.getsize(plain)}B "
                          f"named={os.path.getsize(named)}B err={rr.stderr[:120]!r}")
                    fails += 1

                # Without the flag there must be no name section.
                rr = run([node, "-e", script, plain])
                try:
                    info = json.loads(rr.stdout.strip().splitlines()[-1])
                except (ValueError, IndexError):
                    info = {}
                ok = info.get("hasName") is False
                print(f"  [{'PASS' if ok else 'FAIL'}] --wasm keeps release modules "
                      f"name-free")
                if not ok:
                    fails += 1

        # Implicit declarations are rejected (C99) instead of miscompiling: the
        # ABI needs the fixed/variadic split to place arguments correctly.
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write("int main(void){ return strlen(\"abc\") == 3 ? 0 : 1; }\n")
            imp = f.name
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write("#include <string.h>\n"
                    "int main(void){ return strlen(\"abc\") == 3 ? 0 : 1; }\n")
            decl = f.name
        try:
            a = run([CF, imp])
            ok = (a.returncode != 0 and "implicit declaration" in a.stderr)
            print(f"  [{'PASS' if ok else 'FAIL'}] implicit declaration rejected")
            if not ok:
                fails += 1
            b = run([CF, decl])
            ok = (b.returncode == 0)
            print(f"  [{'PASS' if ok else 'FAIL'}] declared function still compiles")
            if not ok:
                fails += 1
        finally:
            os.unlink(imp)
            os.unlink(decl)

        r = run([CF, "-e", """__attribute__((weak, future_attribute((1 + 2), 3), const, unused))
                              int probe(void) { return 7; }
                              int main(void) { return probe() != 7; }"""])
        ok = (r.returncode == 0 and
              all(f"warning: ignoring unsupported declaration attribute '{name}'" in r.stderr
                  for name in ("weak", "future_attribute", "const")) and "'unused'" not in r.stderr)
        print(f"  [{'PASS' if ok else 'FAIL'}] unsupported declaration attributes warn and are ignored")
        if not ok:
            print(f"         stderr: {r.stderr.strip()[:300]}")
            fails += 1

        # --disasm prints a hex bitstream.
        r = run([CF, "--disasm", src])
        ok = bool(re.search(r"^  [0-9a-f]{4}: ", r.stderr, re.M))
        print(f"  [{'PASS' if ok else 'FAIL'}] --disasm: hex bitstream present")
        if not ok:
            fails += 1

        # netlist_svg.py: the docs figure must be well-formed and describe the
        # exact dump it was given -- one mosaic cell per kind, counts summing
        # to the live-node total.
        svg = os.path.join(td, "n.svg")
        tool = os.path.join(ROOT, "tools", "netlist_svg.py")
        r = run([sys.executable, tool, src, "-o", svg, "--cfabric", CF])
        ok = r.returncode == 0 and os.path.exists(svg)
        if not ok:
            print(f"  [FAIL] netlist_svg: generator failed: {r.stderr[:160]}")
            fails += 1
        else:
            import xml.etree.ElementTree as ET
            NS = "{http://www.w3.org/2000/svg}"
            try:
                root = ET.parse(svg).getroot()
                meta = root.find(f"{NS}metadata")
                data = json.loads(meta.text)
                cells = root.findall(f".//{NS}g[@data-kind]")
                total = sum(int(c.get("data-n")) for c in cells)
                box = root.get("viewBox").split()
                ok = (len(cells) == len(data["kinds"]) and
                      total == data["live_nodes"] and
                      int(box[2]) > 0 and int(box[3]) > 0 and
                      not re.search(r"(nan|inf)", open(svg).read()))
                detail = (f"{len(cells)} cells, {total} nodes, "
                          f"viewBox {box[2]}x{box[3]}")
            except Exception as e:  # noqa: BLE001 - report, don't crash the suite
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] netlist_svg: {detail}")
            if not ok:
                fails += 1

        # netlist_graph.py: poster + viewer + single-core detail. The viewer's
        # embedded JSON must describe exactly the dump, both SVGs must parse,
        # and there must be real edges (the whole point of the graph).
        poster = os.path.join(td, "p.svg")
        viewer = os.path.join(td, "v.html")
        coresvg = os.path.join(td, "c.svg")
        tool = os.path.join(ROOT, "tools", "netlist_graph.py")
        r = run([sys.executable, tool, src, "--poster", poster,
                 "--viewer", viewer, "--core", "add", "--core-svg", coresvg,
                 "--cfabric", CF])
        if r.returncode != 0:
            print(f"  [FAIL] netlist_graph: generator failed: {r.stderr[:160]}")
            fails += 1
        else:
            import xml.etree.ElementTree as ET
            NS = "{http://www.w3.org/2000/svg}"
            try:
                dump = run([CF, "--netlist", src]).stderr
                n_dump = len(re.findall(r"^\s+w\d+\s+\S+\s+in=\(", dump, re.M))
                html = open(viewer).read()
                m = re.search(r'<script type="application/json" id="data">(.*?)'
                              r"</script>", html, re.S)
                data = json.loads(m.group(1))
                proot = ET.parse(poster).getroot()
                croot = ET.parse(coresvg).getroot()
                ok = (len(data["nodes"]) == n_dump and len(data["edges"]) > 0 and
                      proot.tag == NS + "svg" and croot.tag == NS + "svg" and
                      int(float(proot.get("viewBox").split()[2])) > 0 and
                      not re.search(r"(nan|inf)", open(poster).read()))
                detail = (f"{len(data['nodes'])} nodes, {len(data['edges'])} edges, "
                          f"poster {proot.get('width')}x{proot.get('height')}, "
                          f"core {croot.get('width')}x{croot.get('height')}")
            except Exception as e:  # noqa: BLE001 - report, don't crash the suite
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] netlist_graph: {detail}")
            if not ok:
                fails += 1

        # Multi-TU dumps: netlist wire ids restart at 0 in every TU, so the
        # graph must key nodes by (TU, wire).  The linker's hook writes one
        # dump per TU; check both appear and nothing is merged.
        a = os.path.join(td, "a.c")
        b = os.path.join(td, "b.c")
        late_include = os.path.join(td, "headers" * 20, "nested" * 20)
        os.makedirs(late_include)
        open(os.path.join(late_include, "factor.h"), "w").write("#define FACTOR 3\n")
        open(a, "w").write("#include <factor.h>\nint f(int x){return x*FACTOR;}\n")
        open(b, "w").write("int f(int);\nint g(void){return f(4);}\n")
        dump = os.path.join(td, "link.txt")
        env = dict(os.environ, CF_LINK_NETLIST=dump)
        if os.path.exists(dump):
            os.unlink(dump)
        includes = [f"-I{td}/missing{i}" for i in range(12)] + ["-I", late_include]
        lr = subprocess.run([CF, *includes, "--link", a, b, "--emit-only"], cwd=ROOT,
                            capture_output=True, text=True, env=env)
        if lr.returncode != 0 or not os.path.exists(dump):
            print(f"  [FAIL] CF_LINK_NETLIST: {lr.stderr[:160]}")
            fails += 1
        else:
            n_dump = len(re.findall(r"^\s+w\d+\s+\S+\s+in=\(",
                                    open(dump).read(), re.M))
            v2 = os.path.join(td, "v2.html")
            r = run([sys.executable, tool, "--dump", dump, "--label", "link",
                     "--poster", os.path.join(td, "p2.svg"), "--viewer", v2,
                     "--no-core-svg"])
            try:
                data = json.loads(re.search(r'id="data">(.*?)</script>',
                                            open(v2).read(), re.S).group(1))
                ok = (r.returncode == 0 and len(data["nodes"]) == n_dump and
                      len(data["cores"]) == 2 and len(data["edges"]) >= 2)
                detail = (f"{len(data['nodes'])} nodes, {len(data['cores'])} "
                          f"cores (dump {n_dump})")
            except Exception as e:  # noqa: BLE001
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] multi-TU netlist: {detail}")
            if not ok:
                fails += 1

    if fails:
        print(f"\n{fails} tooling test(s) FAILED")
        return 1
    print("  all tooling tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
