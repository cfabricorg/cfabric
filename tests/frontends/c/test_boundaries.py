#!/usr/bin/env python3
"""Capacity-boundary stress: shapes that sit exactly on the compiler's limits.

Every case is generated, compiled by clang as the oracle, run under both
compilers, and diffed.  Covers the boundaries that have historically bitten:
stack frames around the 4095-byte SP-immediate limit (and far past it),
register-spill pressure past the old 8-bit spill index, struct-by-value sizes
across the 16-byte ABI boundary, deep ternary chains, wide variadic calls
(MAX_CALL_ARGS), and recursion depth.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")


def cases():
    out = {}
    # Cross the old 16-bit length limit during lexing and again when
    # predefined string tokens are concatenated after lexing.
    out["long_literal"] = (
        '#include <stdio.h>\n'
        'static const char text[] = "' + 'a' * 65535 + '" "Z";\n'
        'int main(void) { printf("%zu %d %d\\n", sizeof(text), text[65535], text[65536]); return 0; }')
    out["long_concatenation"] = (
        '#include <stdio.h>\n'
        'int main(void) { printf("%zu\\n", sizeof("' + 'b' * 65534 + '" __TIME__)); return 0; }')
    out["long_wide_literal"] = (
        '#include <stdio.h>\n'
        'int main(void) { printf("%zu\\n", sizeof(L"' + 'c' * 65536 + '")); return 0; }')
    for n in (4088, 4095, 4096, 4097, 4104, 8192, 16384, 65536):
        out["frame_%d" % n] = (
            "#include <stdio.h>\n"
            "static unsigned long long mix(char *p, int n) {"
            "unsigned long long h = n;"
            "for (int i = 0; i < n; i++) { p[i] = (char)(i * 31 + n);"
            "h = h * 31 + (unsigned char)p[i]; }"
            "return h; }\n"
            "static unsigned long long f(int n) { char buf[%d]; return mix(buf, n); }\n" % n +
            "int main(void) { printf(\"%llu\\n\", f(3) ^ f(5) ^ f(9)); return 0; }")
    for k in (40, 80, 160, 300, 500):
        lines = ["#include <stdio.h>", "static int f(void) {", "    int v0 = 1;"]
        for i in range(1, k):
            lines.append("    int v%d = v%d * 3 + %d;" % (i, i - 1, i))
        lines.append("    return " + "+".join("v%d" % i for i in range(k)) + ";")
        lines += ["}", "int main(void) { printf(\"%d\\n\", f()); return 0; }"]
        out["spill_%d" % k] = "\n".join(lines)
    args24 = ", ".join(str(i) for i in range(1, 25))
    fmt24 = " ".join(["%d"] * 24)
    out["varargs_24"] = ("#include <stdio.h>\nint main(void) { printf(\"" + fmt24 +
                         "\\n\", " + args24 + "); return 0; }")
    for n in (4, 8, 12, 16, 20, 24, 32):
        nf = n // 4
        out["struct_%d" % n] = (
            "#include <stdio.h>\n"
            "typedef struct { " + "; ".join("int f%d" % i for i in range(nf)) + "; } S;\n"
            "static S mk(void) { S s = { " + ",".join(str(i + 1) for i in range(nf)) + " }; return s; }\n"
            "static int use(S s) { return " + "+".join("s.f%d" % i for i in range(nf)) + "; }\n"
            "int main(void) { S r = mk(); printf(\"%d %d\\n\", use(r), use(1 ? r : mk())); return 0; }")
    inner = "x"
    for i in range(99, -1, -1):
        inner = "(x ? %d : %s)" % (i, inner)
    out["ternary_chain_100"] = (
        "#include <stdio.h>\nint main(void){int x=5;printf(\"%d\\n\", " + inner + ");return 0;}")
    out["ternary_null_ptr_arms"] = (
        "#include <stdio.h>\n"
        "#include <stdint.h>\n"
        "typedef struct { int (*pred)(int); const char *(*get)(int, int *); } Hooks;\n"
        "static uint64_t g_val = 42;\n"
        "static uint64_t *get_p(int x) { g_val = (uint64_t)x; return &g_val; }\n"
        "static int pred_fn(int v) { return v != 0; }\n"
        "static const char *get_str(int v, int *out) { *out = v; return \"ok\"; }\n"
        "int main(void) {\n"
        "    Hooks h = { pred_fn, get_str };\n"
        "    uint64_t *p1 = 1 ? 0 : get_p(10);\n"
        "    uint64_t *p2 = 0 ? 0 : get_p(20);\n"
        "    uint64_t *p3 = 1 ? get_p(30) : 0;\n"
        "    uint64_t *p4 = 0 ? &g_val : 0;\n"
        "    uint64_t *p5 = 0 ? 0 : &g_val;\n"
        "    int n1 = 0, n2 = 0;\n"
        "    const char *s1 = h.pred(1) ? h.get(7, &n1) : 0;\n"
        "    const char *s2 = h.pred(0) ? 0 : h.get(9, &n2);\n"
        "    printf(\"%d %llu %llu %d %llu %s:%d %s:%d\\n\",\n"
        "           p1 == 0, (unsigned long long)*p2, (unsigned long long)*p3,\n"
        "           p4 == 0, (unsigned long long)*p5, s1, n1, s2, n2);\n"
        "    return 0;\n"
        "}")
    out["recursion_1000"] = (
        "#include <stdio.h>\n"
        "static long f(long n) { return n <= 0 ? 0 : n + f(n - 1); }\n"
        "int main(void) { printf(\"%ld\\n\", f(1000)); return 0; }")
    return out


def run(cmd, cwd=None):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=300)


def main():
    print("\n=== Capacity boundaries (generated, diffed against clang) ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric not built")
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        for name, src in cases().items():
            path = os.path.join(td, name + ".c")
            open(path, "w").write(src)
            ref = run(["clang", "-O1", "-std=c99", path, "-o", os.path.join(td, "ref")])
            if ref.returncode != 0:
                print("  [FAIL] %s: oracle rejected: %s" % (name, ref.stderr.strip()[:120]))
                fails += 1
                continue
            want = run([os.path.join(td, "ref")], td).stdout
            for label, argv, cwd in (("arm64", [CF, path], td), ("x64", [CF_X64, path], td)):
                if not os.path.exists(argv[0]):
                    continue
                got = run(argv, cwd=cwd)
                if got.returncode != 0 or got.stdout != want:
                    print("  [FAIL] %s [%s]: rc=%d got=%r want=%r err=%r"
                          % (name, label, got.returncode, got.stdout[:60],
                             want[:60], got.stderr.strip()[:120]))
                    fails += 1
    if fails:
        print("  %d boundary failure(s)" % fails)
        return 1
    print("  [PASS] all boundary shapes match clang on arm64 and x86-64")
    return 0


if __name__ == "__main__":
    sys.exit(main())
