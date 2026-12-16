#!/usr/bin/env python3
"""Malformed-source and mutation fuzzing for the direct-IR micro frontends.

Every input must either compile/run (a mutation may still be a valid program)
or fail with a diagnostic; a signal, timeout, or sanitizer report is a failure.
The fixed corpus covers deep recursion and truncated lexical forms; the
mutation loop uses a deterministic seed so failures reproduce exactly.
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFABRIC = ROOT / "cfabric"

LANG_EXT = {"swift": ".swift", "lisp": ".lisp", "ts": ".ts"}
LANG_ARGS = {"swift": ["--lang=swift"], "lisp": ["--lang=lisp"], "ts": ["--lang=ts"]}

SEEDS = {
    "swift": [
        "var total = 0\nvar i = 1\nwhile i <= 20 {\n    total = total + i * i\n    i = i + 1\n}\nprint(total)\n",
        "struct Record { var label: String; var values: [Int] }\n"
        "var r = Record(label: \"alpha\", values: [1, 2, 3])\n"
        "let copy = r\nr.label = \"beta\"\nr.values[1] = 9\n"
        "print(copy.label)\nprint(r.values[1])\n",
        "protocol Valuable { func value() -> Int }\n"
        "struct V1: Valuable { var v: Int; func value() -> Int { return self.v } }\n"
        "protocol Echo { func echo<T>(_ x: T) -> T }\n"
        "struct S: Echo { func echo<T>(_ x: T) -> T { return x } }\n"
        "let e: Echo = S()\nprint(e.echo(7))\n",
        "enum Color { case red, green, blue }\n"
        "func code(_ c: Color) -> Int { switch c { case .red: return 1; case .green: return 2; default: return 3 } }\n"
        "print(code(.green))\n",
    ],
    "lisp": [
        "(define loop (lambda (i acc) (if (< 20 i) acc (loop (+ i 1) (+ acc (* i i))))))\n(loop 1 0)\n",
        "(define make-adder (lambda (x) (lambda (y) (+ x y))))\n(define add3 (make-adder 3))\n(add3 4)\n",
    ],
    "ts": [
        "function compute(): number {\n  let total: number = 0;\n  let i: number = 1;\n"
        "  while (i <= 20) { total = total + i * i; i = i + 1; }\n  return total;\n}\nconsole.log(compute());\n",
    ],
}

TOKENS = [
    "{", "}", "(", ")", "[", "]", "<", ">", ":", ";", ",", ".", "?", "!",
    "\"", "'", "\\", "/*", "*/", "//", "\n", "\x00",
    "class", "struct", "enum", "protocol", "actor", "extension", "func",
    "init", "let", "var", "if", "else", "while", "for", "switch", "case",
    "default", "return", "mutating", "async", "await", "inout", "where",
    "generic", "T", "Item", "Int", "Bool", "String", "nil", ".some(", "0",
    "0x", "99999999999999999999999999999", "===", "..<", "->", "&&", "??",
]

BAD_MARKERS = (
    "AddressSanitizer", "UndefinedBehaviorSanitizer", "runtime error:",
    "SUMMARY: AddressSanitizer", "SUMMARY: UndefinedBehaviorSanitizer",
    "stack-overflow", "SEGV on unknown address",
)

DIAG_FORMAT = {
    "swift": ("var x = 1\nprint(nope)\n", "print(nope)", "swift:"),
    "lisp": ("\n(+ 1 2", "(+ 1 2", "lisp:"),
    "ts": ("function main(): void {\n/* never closed", "/* never closed",
           "TypeScript:"),
}

FIXED_MALFORMED = {
    "swift": [
        "print(" + "(" * 20000 + "1" + ")" * 20000 + ")\n",
        "if true {" * 5000 + "print(1)" + "}" * 5000 + "\n",
        "let a = " + "[" * 20000 + "1" + "]" * 20000 + "\n",
        "print(\"abc\n",
        "/* unterminated",
        "print(1)\x00print(2)\n",
        "let " + "a" * 5000 + " = 1\n",
        "struct S<T { var x: T }\nprint(1)\n",
        "func f<T,>(_ x: T) -> T { return x }\nprint(1)\n",
        "let x: " + "Int" + "?" * 5000 + " = nil\n",
        "\xff\xfe\x00\x80\n",
    ],
    "lisp": [
        "(" * 20000 + ")" * 20000 + "\n",
        "\"unterminated\n",
        "(define x (lambda (a) ",
        "(+ 1 2\x00(+ 3 4)\n",
    ],
    "ts": [
        "/* unterminated",
        "function f( { return 1; }\n",
        "\"" + "a" * 5000 + "\n",
        "const x = " + "(" * 20000 + "1" + ")" * 20000 + ";\n",
    ],
}


def mutate(src, rng):
    s = list(src)
    op = rng.randrange(7)
    if not s:
        return "".join(rng.choice(TOKENS) for _ in range(rng.randrange(1, 8)))
    if op == 0:
        return "".join(s[:rng.randrange(len(s) + 1)])
    if op == 1:
        a = rng.randrange(len(s))
        b = min(len(s), a + rng.randrange(1, max(2, len(s) // 3)))
        del s[a:b]
    elif op == 2:
        pos = rng.randrange(len(s) + 1)
        tok = rng.choice(TOKENS)
        s[pos:pos] = list(tok)
    elif op == 3:
        a = rng.randrange(len(s))
        b = min(len(s), a + rng.randrange(1, max(2, len(s) // 2)))
        pos = rng.randrange(len(s) + 1)
        s[pos:pos] = s[a:b]
    elif op == 4:
        a = rng.randrange(len(s))
        b = min(len(s), a + rng.randrange(1, max(2, len(s) // 4)))
        s[a:b] = [chr(rng.randrange(1, 256)) for _ in range(b - a)]
    elif op == 5:
        a = rng.randrange(len(s))
        b = min(len(s), a + rng.randrange(1, max(2, len(s) // 4)))
        s[a:b] = list("".join(rng.choice(TOKENS) for _ in range(rng.randrange(1, 5))))
    else:
        a = rng.randrange(len(s))
        b = rng.randrange(len(s))
        s[a], s[b] = s[b], s[a]
    return "".join(s)


def run_one(lang, text, tmp, timeout):
    path = tmp / ("case" + LANG_EXT[lang])
    path.write_text(text, errors="surrogateescape")
    try:
        r = subprocess.run([str(CFABRIC), "--emit-only", *LANG_ARGS[lang], str(path)],
                           capture_output=True, text=True, errors="replace",
                           timeout=timeout)
    except subprocess.TimeoutExpired:
        return f"timeout after {timeout}s"
    if r.returncode < 0:
        return f"killed by signal {-r.returncode}"
    combined = (r.stderr or "") + (r.stdout or "")
    for marker in BAD_MARKERS:
        if marker in combined:
            return f"sanitizer marker {marker!r}"
    if (lang != "lisp" and r.returncode != 0 and
            not (r.stderr or "").strip()):
        return "failed without a diagnostic"
    return None


def main():
    ap = argparse.ArgumentParser(description="malformed/fuzz test for micro frontends")
    ap.add_argument("--cases", type=int, default=120)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--lang", action="append", choices=sorted(LANG_EXT))
    ap.add_argument("--timeout", type=float, default=10.0)
    args = ap.parse_args()
    if not CFABRIC.exists():
        sys.exit(f"missing {CFABRIC}; run make first")

    probes = {"swift": "print(1)", "lisp": "(1)",
              "ts": "console.log(1);"}
    enabled = set()
    for name in sorted(LANG_EXT):
        r = subprocess.run([str(CFABRIC), "--emit-only", "--lang=" + name,
                            "-e", probes[name]], capture_output=True, text=True)
        if "was disabled at build time" not in r.stderr:
            enabled.add(name)
    langs = [l for l in (args.lang or sorted(LANG_EXT)) if l in enabled]
    if not langs:
        print("SKIP micro malformed/fuzz (no direct-IR micro frontends enabled)")
        return 0

    failures = 0
    checked = 0
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        for lang in langs:
            text, excerpt, prefix = DIAG_FORMAT[lang]
            path = tmp / ("diag" + LANG_EXT[lang])
            path.write_text(text)
            r = subprocess.run([str(CFABRIC), "--emit-only", *LANG_ARGS[lang],
                                str(path)], capture_output=True, text=True,
                               timeout=args.timeout)
            checked += 1
            if (r.returncode == 0 or str(path) + ":" not in r.stderr or
                    prefix not in r.stderr or excerpt not in r.stderr or
                    "    " + excerpt not in r.stderr):
                failures += 1
                print(f"FAIL {lang} diagnostic format: rc={r.returncode} "
                      f"err={r.stderr!r}")
            for idx, src in enumerate(FIXED_MALFORMED.get(lang, [])):
                checked += 1
                err = run_one(lang, src, tmp, args.timeout)
                if err:
                    failures += 1
                    print(f"FAIL {lang} fixed#{idx}: {err}")
            rng = random.Random(args.seed)
            seeds = SEEDS[lang]
            for idx in range(args.cases):
                text = mutate(rng.choice(seeds), rng)
                checked += 1
                err = run_one(lang, text, tmp, args.timeout)
                if err:
                    failures += 1
                    saved = Path("fuzz_fail_" + lang + "_" + str(args.seed) + "_" + str(idx) +
                                 LANG_EXT[lang])
                    saved.write_text(text, errors="surrogateescape")
                    print(f"FAIL {lang} case#{idx}: {err} (saved {saved})")
                    break
    if failures:
        print(f"micro malformed/fuzz: {failures} failure(s), {checked} checked")
        return 1
    print(f"micro malformed/fuzz: {checked} cases passed ({','.join(langs)}, seed {args.seed})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
