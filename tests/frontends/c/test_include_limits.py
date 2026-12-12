#!/usr/bin/env python3
"""#include lookup and the two text-buffer policies.

Default mode uses static buffers and rejects oversized input with a diagnostic;
the oversized cases below opt in with --grow-buffers. The padding is made of
block comments: they consume buffer space, create no macros or IR, and a
truncated comment is still parseable, so the only thing a truncation can break
is the payload at the end of the header.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
GROW = ["--grow-buffers"]  # opt in to heap growth for the oversized cases


def write_padded_source(path, target_bytes, tail):
    lines = []
    size = 0
    i = 0
    while size < target_bytes:
        line = f"/* pad {i:06d} " + "x" * 40 + " */\n"
        lines.append(line)
        size += len(line)
        i += 1
    lines.append(tail + "\n")
    with open(path, "w") as f:
        f.write("".join(lines))
    return os.path.getsize(path)


def run(args, cwd=ROOT):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=120)


def main():
    print("\n=== Preprocessor include lookup and limits ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        inc = os.path.join(td, "inc")
        os.makedirs(inc)

        # 1. A header larger than the old 64 KB buffer must be read in full.
        big = os.path.join(inc, "big.h")
        size = write_padded_source(big, 70 * 1024, "#define TAIL_MAGIC 4242")
        src = os.path.join(td, "main.c")
        with open(src, "w") as f:
            f.write('#include "big.h"\n'
                    "#include <stdio.h>\n"
                    "int main(void) { printf(\"%d\\n\", TAIL_MAGIC); return 0; }\n")
        r = run([CF, *GROW, "-I", inc, src])
        ok = r.returncode == 0 and r.stdout.strip() == "4242"
        print(f"  [{'PASS' if ok else 'FAIL'}] {size}-byte include is read completely"
              f" (got {r.stdout.strip()!r})")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 2. Uncached headers reuse a buffer at the same nesting depth.
        huge = os.path.join(inc, "huge.h")
        hsize = write_padded_source(huge, 300 * 1024, "#define FIRST_MAGIC 40")
        write_padded_source(os.path.join(inc, "other.h"), 300 * 1024, "#define NEXT_MAGIC 2")
        src2 = os.path.join(td, "main2.c")
        with open(src2, "w") as f:
            f.write('#include "huge.h"\n#include "other.h"\n'
                    "#include <stdio.h>\n"
                    "int main(void) { printf(\"%d\\n\", FIRST_MAGIC + NEXT_MAGIC); return 0; }\n")
        r = run([CF, *GROW, "-I", inc, src2])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] {hsize}-byte include is read and its macro survives buffer reuse")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 3. An angled project header finds its quoted sibling on both passes.
        subpath = "/".join(["a" * 180, "b" * 180, "c" * 180])
        sub = os.path.join(inc, subpath)
        os.makedirs(sub)
        for directory, value in ((td, 1), (inc, 2), (sub, 41)):
            with open(os.path.join(directory, "b.h"), "w") as f:
                f.write(f"#define B_VAL {value}\n")
        with open(os.path.join(sub, "a.h"), "w") as f:
            f.write('#include "b.h"\n#define A_VAL (B_VAL + 1)\n')
        src3 = os.path.join(td, "main3.c")
        with open(src3, "w") as f:
            f.write(f"#include <{subpath}/a.h>\n#undef B_VAL\n#include <{subpath}/a.h>\n"
                    "#include <stdio.h>\n"
                    'int main(void) { printf("%d\\n", A_VAL); return 0; }\n')
        r = run([CF, "-I", inc, src3])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] include path over 512 bytes resolves its quoted sibling")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 4. The file loader must reach code past the first two buffer sizes.
        large_src = os.path.join(td, "large.c")
        size = write_padded_source(large_src, 2 * 1024 * 1024,
                                   '#include <stdio.h>\nint main(void) { puts("42"); return 0; }')
        r = run([CF, *GROW, large_src])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] {size}-byte source is read completely")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 4b. The same source is rejected in the default zero-malloc mode.
        r = run([CF, large_src])
        ok = r.returncode != 0 and "static buffer" in r.stderr
        print(f"  [{'PASS' if ok else 'FAIL'}] {size}-byte source is rejected without --grow-buffers")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 4c. An oversized header is rejected with a actionable diagnostic.
        r = run([CF, "-I", inc, src2])
        ok = r.returncode != 0 and "--grow-buffers" in r.stderr
        print(f"  [{'PASS' if ok else 'FAIL'}] oversized header names the opt-in flag")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 5. A small input can expand past 2 MiB without filling the token table.
        expansion = ('#include <stdio.h>\n#define PAD_END() ;' + ' ' * 5000 + ';\n'
                     '#define PAD() PAD_END()\nint answer(void) { return 42; }\n'
                     'int main(void) {\n' + 'PAD()\n' * 450
                     + 'printf("%d\\n", answer()); return 0; }\n')
        r = run([CF, *GROW, "-e", expansion])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] macro expansion grows past 2 MiB")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 6. Exercise both borrowed arguments and text rebuilt across slices.
        padding = " " * 5000
        text = ('#include <stdio.h>\n#include <string.h>\n'
                '#define FORWARD(x) x\n#define REPEAT(x) ' + 'x ' * 17 + '\n'
                '#define JOINED 40' + padding + '+ \\\n2\n'
                '#if defined(JOINED) && JOINED == 42 &&' + padding + '1\n'
                'int main(void) { printf("%d %d\\n", JOINED, (int)strlen(FORWARD(REPEAT("'
                + 'a' * 300 + '")))); return 0; }\n'
                '#endif\n')
        r = run([CF, *GROW, "-e", text])
        ok = r.returncode == 0 and r.stdout.strip() == "42 5100"
        print(f"  [{'PASS' if ok else 'FAIL'}] long spliced macro, #if and nested argument expansion")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # A condition with only literals and defined needs no expansion buffer.
        text = ('#define CONFIG 1\n#if defined(CONFIG)' + ' ' * (20 * 1024) + ' && 1\n'
                'int main(void) { return 0; }\n#endif\n')
        r = run([CF, "-e", text])
        ok = r.returncode == 0
        print(f"  [{'PASS' if ok else 'FAIL'}] long unexpanded condition works with static buffers")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        token_src = os.path.join(td, "many_tokens.c")
        with open(token_src, "w") as f:
            f.write('#include <stdio.h>\nint main(void) {\n' + ';' * 140000
                    + '\nputs("42"); return 0; }\n')
        r = run([CF, token_src])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] token table grows beyond 131072 entries")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1
    if fails:
        print(f"\n{fails} include-limit test(s) FAILED")
        return 1
    print("  all include-limit tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
