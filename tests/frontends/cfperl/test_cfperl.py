#!/usr/bin/env python3
"""End-to-end tests for the CFPerl frontend.

Covers the bootstrap subset: scalars, arithmetic, comparisons, strings,
if/elsif/else, while, for over arrays, subroutines with parameters,
recursion, print, length, and exit codes. Programs outside the subset must
fail with a diagnostic rather than silently misbehave.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
from math import comb
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"

sys.path.insert(0, str(ROOT / "bench"))
import cfgrep_complex


def compiler(*args, no_opt=False, timeout=180):
    env = os.environ.copy()
    if no_opt:
        env["CF_NO_OPT"] = "1"
    return subprocess.run([str(CFABRIC), *args], env=env, capture_output=True,
                          text=True, timeout=timeout)


def write(directory, name, text):
    path = Path(directory) / name
    path.write_text(text)
    return str(path)


def check_complex_search(corpus, binaries):
    # Keep every benchmark regex in the regular test suite. A failing
    # search must be reproducible without installing the competing tools.
    count = 0
    source = [b"if (ok && ready) {", b"while (x || y) {", b"memcpy(dst, src, sizeof(obj));",
              b"#if defined(__linux__)", b"#ifdef __APPLE__", b"return -42;", b"return NULL;",
              b"return not_a_constant();", b"nothing"] * 128
    for kind, patterns in cfgrep_complex.CASES.items():
        rows = source if kind == "source" else [
            line[:-1] for line in cfgrep_complex.records(kind, 128 * 1024)]
        if kind == "events":
            rows += [b'{"level":"INFOx","level":"FATAL"}', b'{"level":"DEBUG"}']
        if kind == "access":
            rows += [b"HTTP/1.1 50x HTTP/1.1 501 3", b"HTTP/1.1", b" 403 25", b"HTTP/1.1 404"]
        (corpus / kind).write_bytes(b"\n".join(rows))
        for pattern in patterns:
            regex = re.compile(pattern.encode())
            hits = [(i, s) for i, s in enumerate(rows, 1) if regex.search(s)]
            assert 0 < len(hits) < len(rows), (kind, pattern)
            numbered = b"".join(f"{kind}:{i}:".encode() + s + b"\n" for i, s in hits)
            for binary in binaries:
                for flag, expected in (("-c", f"{kind}:{len(hits)}\n".encode()), ("-n", numbered)):
                    args = [binary, flag, "--", pattern, kind]
                    got = subprocess.check_output(args, cwd=corpus, timeout=15)
                    assert got == expected, args
                    count += 1
    # A loop back to an earlier atom is not a mandatory continuation.
    rows = [b"abc1", b"abc2x", b"1abc", b"abc1abc2", b"abc1xx", b"abc2xy", b""] * 500
    rows += [b"abc1"]
    (corpus / "loops").write_bytes(b"\n".join(rows))
    for pat in ("(abc[12])+", "([12]abc)+", "(abc[12]x)+", "abc[12]xy", "abc[12](xy)?"):
        n = sum(bool(re.search(pat.encode(), row)) for row in rows)
        for binary in binaries:
            got = subprocess.check_output([binary, "-c", pat, "loops"], cwd=corpus, timeout=10)
            assert got == f"loops:{n}\n".encode(), (binary, pat)
            count += 1
    return count


def check_modules(tmp):
    root = Path(tmp) / "project"
    lib = root / "lib"
    other = root / "other"
    (lib / "Test").mkdir(parents=True)
    (other / "Test").mkdir(parents=True)
    entry = root / "bin"
    entry.mkdir()
    count = 0

    def script(source, expected=None, error=None):
        nonlocal count
        path = write(entry, "main.pl", source)
        r = subprocess.run([CFABRIC, path], cwd=root, capture_output=True, text=True, timeout=10)
        if error is not None:
            assert r.returncode != 0 and error in r.stderr, (source, r)
        else:
            assert (r.returncode, r.stdout, r.stderr) == (0, expected, ""), (source, r)
        count += 1

    write(lib / "Test", "Pick.pm", 'package Test::Pick; print "lib "; sub id { return 7; } 1;')
    write(other / "Test", "Pick.pm", 'package Test::Pick; print "other "; sub id { return 8; } 1;')
    write(lib / "Test", "Nested.pm", 'package Test::Nested; require Test::Pick; 1;')
    script('use lib qw(missing lib other); require Test::Nested; '
           'require "../lib/Test/Pick.pm"; print Test::Pick::id();', "lib 7")
    script('use lib "lib"; use lib ("other", "lib"); require Test::Pick; '
           'print Test::Pick::id();', "other 8")
    script(f"use lib '{lib}'; require Test::Pick;", "lib ")
    script('require Test::Pick;', error="cannot load module")
    script('use lib $path;', error="literal string")
    script('use lib "$base/lib";', error="literal string")
    script('use lib "";', error="invalid library path")

    write(lib / "Test", "Order.pm", 'package Test::Order; print "order "; use Test::Pick (); '
          'sub number { return Test::Pick::id(); } 1;')
    write(lib / "Test", "Late.pm", 'package Test::Late; print "late "; 1;')
    write(lib / "Test", "Custom.pm", 'package Test::Custom; sub import { print "imported"; } 1;')
    write(lib / "Test", "Cycle.pm", 'package Test::Cycle; use Test::Cycle; 1;')
    script('use lib "lib"; print "main "; require Test::Late; use Test::Order; '
           'use Test::Pick; print Test::Order::number();', "lib order main late 7")
    script('use lib "lib"; print "main "; require Test::Pick; use Test::Pick ();', "lib main ")
    script('use lib "lib"; use Test::Pick; use lib "other"; use Test::Pick;', "lib ")
    script('use lib "lib"; use Test::Custom (); print "loaded";', "loaded")
    script('use lib "lib"; use Test::Custom;', error="custom import")
    script('use lib "lib"; use Test::Cycle;', error="circular require")
    script('use $name;', error="use expects a module name")

    write(lib / "Test", "Math.pm", """
        package Test::Math;
        use Exporter 'import';
        our @EXPORT = qw(add);
        our @EXPORT_OK = ("mul", "twice");
        sub add { return $_[0] + $_[1]; }
        sub mul { return $_[0] * $_[1]; }
        sub twice { return mul($_[0], 2); }
        sub private_fn { return 0; }
        1;
    """)
    write(lib / "Test", "Legacy.pm", """
        package Test::Legacy;
        require Exporter;
        our @ISA = qw(Exporter);
        our @EXPORT = ('add');
        sub add { return 99; }
        1;
    """)
    write(lib / "Test", "Client.pm", """
        package Test::Client;
        use Exporter qw(import);
        use Test::Math qw(mul);
        our @EXPORT_OK = qw(product);
        sub product { return mul(6, 7); }
        1;
    """)
    write(lib / "Test", "Missing.pm", """
        package Test::Missing;
        use Exporter 'import';
        our @EXPORT = qw(not_defined);
        1;
    """)
    script('use lib "lib"; use Test::Math; print add(12, 30);', "42")
    script('use lib "lib"; use Test::Math (); print Test::Math::add(20, 22);', "42")
    script('use lib "lib"; use Test::Math qw(add mul); print add(2, mul(5, 8));', "42")
    script('use lib "lib"; use Test::Math "mul"; use Test::Math qw(mul); print mul(6, 7);', "42")
    script('use lib "lib"; use Test::Math ("mul", "twice"); print twice(mul(7, 3));', "42")
    script('use lib "lib"; package One; use Test::Math; package Two; use Test::Legacy; '
           'print One::add(1, 2), " ", add();', "3 99")
    script('use lib "lib"; use threads; use Test::Math qw(mul); '
           'my $worker = threads->create("mul", 6, 7); print $worker->join();', "42")
    for source in ('use Test::Math (); print add(1,2);', 'use Test::Math; print mul(1,2);',
                   'use Test::Math qw(mul); print add(1,2);', 'require Test::Math; print add(1,2);',
                   'package One; use Test::Math; package Two; print add(1,2);'):
        script('use lib "lib"; ' + source, error="unknown function")
    script('use lib "lib"; use Test::Math qw(private_fn);', error="is not exported")
    script('use lib "lib"; use Test::Math qw(:all);', error="simple subroutine exports")
    script('use lib "lib"; use Test::Math $name;', error="literal string")
    script('use lib "lib"; use Test::Missing;', error="undefined export")
    script('use lib "lib"; use Test::Math; use Test::Legacy;', error="conflicting import")
    script('use lib "lib"; sub add { return 1; } use Test::Math;', error="conflicting import")
    script('use lib "lib"; use Test::Math; sub add { return 1; }', error="conflicts with import")

    write(lib / "Test", "Native.pm", """
        package Test::Native;
        use strict;
        use warnings;
        extern sub strcmp($a: str, $b: str) -> i32;
        extern sub strchr($s: str, $c: i32) -> str;
        sub before { strcmp(shift, shift) < 0 }
        sub tail { strchr($_[0], $_[1]) }
        1;
    """)
    script('use lib "lib"; use Test::Native; sub strcmp { 7 } '
           'print Test::Native::before("abc","xyz"), strcmp(), Test::Native::tail("abc",98), '
           'defined(Test::Native::tail("abc",120));', "17bc0")
    script('use lib "lib"; use Test::Native; print strchr("x",120);', error="unknown function")
    script('use lib "lib"; use Test::Native; extern sub strcmp() -> i32;', error="duplicate extern")
    script('package Foo; extern sub f() -> ptr;', error="dynamic externs")
    script('package Foo; extern sub f($x: i32) -> i32; f();', error="takes 1")

    path = write(entry, "native.pl", 'use lib "lib"; use Test::Order; use Test::Client qw(product); '
                 'print Test::Order::number(), " ", product();')
    exe = root / "native"
    subprocess.run([CFABRIC, "--exe", "-o", exe, path], cwd=root, check=True, timeout=10)
    lib.rename(root / "removed")
    assert subprocess.check_output([exe], cwd=root, text=True, timeout=10) == "lib order 7 42"
    count += 1
    return count


def check_socket(tmp):
    examples = ROOT / "examples/cfperl"
    obj = Path(tmp) / "client.o"
    exe = Path(tmp) / "client"
    r = compiler("-c", "-o", obj, examples / "client.pl")
    assert r.returncode == 0, r.stderr
    subprocess.run([os.environ.get("CC", "cc"), examples / "inet.c", obj, "-o", exe], check=True)
    # Sandboxed builds can still check compilation and linkage.
    try:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            probe.listen(1)
    except PermissionError:
        print("cfperl: skipping loopback execution (permission denied)")
        return 1
    assert subprocess.check_output([exe], timeout=10) == b"echo: hello\n"
    return 2


def check(tmp):
    count = 0

    def run(name, source, want_out, want_code=0, no_opt=False):
        nonlocal count
        path = write(tmp, name + ".pl", source)
        r = compiler(path, no_opt=no_opt)
        mode = " (no-opt)" if no_opt else ""
        assert r.returncode == want_code, \
            f"{name}{mode}: exit {r.returncode}, want {want_code}\n{r.stderr}"
        assert r.stdout == want_out, \
            f"{name}{mode}: stdout {r.stdout!r}, want {want_out!r}"
        count += 1

    # Arithmetic and a variable.
    run("arith", "my $x = 6 * 7;\nprint $x;\nprint \"\\n\";\n", "42\n")
    run("arith", "my $x = 6 * 7;\nprint $x;\nprint \"\\n\";\n", "42\n",
        no_opt=True)

    # Operator precedence and comparison.
    run("prec", "print 2 + 3 * 4; print \"\\n\";\n", "14\n")
    run("cmp", "print (3 < 5); print \" \"; print (5 < 3); print \"\\n\";\n",
        "1 0\n")

    # String literal, concatenation, length.
    run("str", 'my $s = "hello";\nprint $s;\nprint "\\n";\n', "hello\n")
    run("concat", 'my $a = "foo";\nmy $b = "bar";\nprint $a . $b;\nprint "\\n";\n',
        "foobar\n")
    run("length", 'print length("hello");\nprint "\\n";\n', "5\n")
    run("words", 'my @a = qw(one  two\n  $three @four); print join("|", @a);'
        'print join(":", qw{a b(c) d}); print qw/last/;', "one|two|$three|@foura:b(c):dlast")
    run("word_delimiters", r'print join("-", qw[a[b] c\]d]); print join(",", qw());', "a[b]-c]d")
    r = compiler("--lang=cfperl", "-e", "my @a = qw(one two;")
    assert r.returncode != 0 and "unterminated qw list" in r.stderr, r
    count += 1

    run("numeric_concat", 'my $count=78498; print $count. "\\n";'
        'my $s = "n=" . -42; $s .= 7; print $s; print 3 . 4;', "78498\nn=-42734")

    # Adjacent tokens and names sharing a prefix must use the exact slice.
    run("slices", 'sub add($n){return $n+1;}sub add2($nn){return add($nn)+2;}'
        'my $a=0b101;my $aa=0x1f;print add2($aa%$a);print "\\t\\\"ok\\\"\\n";#end',
        '4\t"ok"\n')
    run("long_literal", 'print "' + "a" * 8192 + '\\n";', "a" * 8192 + "\n")
    run("growth", "my $i=0;" + "$i++;" * 300 + "print $i", "300")

    # Conditionals, including elsif/else and unless.
    run("if",
        'my $x = 5;\n'
        'if ($x > 3) { print "big\\n"; } else { print "small\\n"; }\n'
        'if ($x == 5) { print "five\\n"; }\n'
        'unless ($x < 0) { print "nonneg\\n"; }\n',
        "big\nfive\nnonneg\n")
    run("elsif",
        'my $x = 2;\n'
        'if ($x > 3) { print "big\\n"; }\n'
        'elsif ($x == 2) { print "two\\n"; }\n'
        'else { print "other\\n"; }\n',
        "two\n")
    run("ternary",
        'my $x = 5;\nmy $y = $x > 3 ? 100 : 200;\nprint $y; print "\\n";\n',
        "100\n")

    # while, next, last.
    run("while",
        'my $i = 0;\n'
        'while (1) {\n'
        '    $i++;\n'
        '    if ($i == 3) { next; }\n'
        '    if ($i == 6) { last; }\n'
        '    print $i;\n'
        '}\n'
        'print "\\n";\n',
        "1245\n")

    # Arrays: push, pop, foreach.
    run("array",
        'my @a;\n'
        'push @a, 5;\n'
        'push @a, 10;\n'
        'my $s = 0;\n'
        'for my $x (@a) { $s += $x; }\n'
        'my $p = pop @a;\n'
        'print $s; print " "; print $p; print "\\n";\n',
        "15 10\n")

    # Mixed widths and independent literal arrays, including zero bytes.
    run("packed", 'my @a; my @b; my @c; push @a, 0; push @b, 65535;'
        'push @c, 4294967296; push @a, 255; my $s = 0;'
        'for my $x (@a) { $s += $x; } for my $x (@b) { $s += $x; }'
        'for my $x (@c) { $s += $x; } print $s;', "4295033086")
    run("shared", 'my @a; push @a, 1; my $total = 7;'
        'sub change { push @a, 3; $total += 2; } change();'
        'for my $n (@a) { $total += $n; } print $total;', "13")

    # Exercise mutable array relocations even on hosts with a different ISA.
    examples = ROOT / "examples/cfperl"
    obj = Path(tmp) / "array.o"
    r = compiler("--arch=arm64", "--os=linux", "-c", "-o", obj, Path(tmp) / "array.pl")
    assert r.returncode == 0 and obj.stat().st_size > 0, r.stderr
    count += 1

    math_output = "factorials sum to 870\ncommon period = 21\ntwo periods in binary = 101010\n"
    for name, want in [
        ("hello", "Hello, world!\n"),
        ("math", math_output),
        ("primes", "Primes: 78498\nSum of squares: 333333833333500000\n"),
    ]:
        example = examples / (name + ".pl")
        r = compiler(example)
        assert r.returncode == 0 and r.stdout == want, (name, r.stdout, r.stderr)
        exe = Path(tmp) / name
        r = compiler("--exe", "-o", exe, example)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([exe], capture_output=True, text=True, timeout=10)
        assert r.returncode == 0 and r.stdout == want, (name, r.stdout, r.stderr)
        count += 2

    # Subroutine with parameters and recursion.
    run("fact",
        'sub fact {\n'
        '    my ($n) = @_;\n'
        '    if ($n < 2) { return 1; }\n'
        '    return $n * fact($n - 1);\n'
        '}\n'
        'print fact(5);\nprint "\\n";\n',
        "120\n")
    run("fib",
        'sub fib {\n'
        '    my ($n) = @_;\n'
        '    if ($n < 2) { return $n; }\n'
        '    return fib($n - 1) + fib($n - 2);\n'
        '}\n'
        'print fib(10);\nprint "\\n";\n',
        "55\n")

    # Two parameters from the argument list.
    run("two_params",
        'sub add { my ($a, $b) = @_; return $a + $b; }\n'
        'print add(3, 4);\nprint "\\n";\n',
        "7\n")

    # Explicit signature form.
    run("signature",
        'sub f($a) { return $a * 2; }\nprint f(21);\nprint "\\n";\n',
        "42\n")

    # exit sets the status; the value is the program's exit code.
    run("exit", "print 1;\nexit(3);\n", "1", want_code=3)

    # Inline source.
    r = compiler("--lang=cfperl", "-e",
                 'my $a = 2; my $b = 3; print $a * $b; print "\\n";')
    assert r.returncode == 0 and r.stdout == "6\n", (r.stdout, r.stderr)
    count += 1

    # Language detection by extension and by alias.
    source = 'print 7; print "\\n";\n'
    for ext in (".pl", ".pm"):
        r = compiler(write(tmp, "detect" + ext, source))
        assert r.returncode == 0 and r.stdout == "7\n", (ext, r)
        count += 1
    for alias in ("perl", "perl5", "miniperl"):
        r = compiler("--lang=" + alias, "-e", source)
        assert r.returncode == 0 and r.stdout == "7\n", (alias, r)
        count += 1

    # Verify both streams and EOF in the JIT and a separately linked program.
    def streams(source, data, out, err, status=0, args=()):
        nonlocal count
        exe = Path(tmp) / "streams"
        built = compiler("--exe", "-o", exe, source)
        assert built.returncode == 0, built.stderr
        for cmd in ([CFABRIC, source, *args], [exe, *args]):
            r = subprocess.run(cmd, input=data, capture_output=True, text=True, cwd=ROOT, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (status, out, err), (cmd, r)
            count += 1

    streams(examples / "counts.pl", "", "", "Lines read: 0\n")
    streams(examples / "counts.pl", "first\n\nlast", " 1\nfirst 1\nlast 1\n", "Lines read: 3\n")
    streams(examples / "counts.pl", "pear\napple\npear\nplum\napple\npear\n",
            "apple 2\npear 3\nplum 1\n", "Lines read: 6\n")

    # Compare each row to Pascal's triangle computed with integer binomials.
    rows = []
    for row in range(15):
        radius = min(row, 14 - row)
        diamond = ("#." * (radius + 1))[:-1].center(15)
        triangle = "".join("**" if comb(row, k) % 2 else "  " for k in range(row + 1))
        rows.append(diamond + "   " + triangle + "\n")
    streams(examples / "art.pl", "", "".join(rows), "")

    modules = Path(tmp) / "Local"
    modules.mkdir()
    helper = write(modules, "Value.pm", """
        package Local::Value;
        my $n = 40;
        sub next_value { return ++$n; }
        1;
    """)
    log = write(modules, "Log.pm", r"""
        package Local::Log;
        require "Value.pm";
        print "init ";
        sub valid { my ($s) = @_; return $s =~ /^(ok|yes)$/i; }
        sub number { return Local::Value::next_value(); }
        sub name { return __PACKAGE__; }
        1;
    """)
    script = write(tmp, "modules.pl", r"""
        my $n = 7;
        print "start ";
        require Local::Log;
        require "./Local/Log.pm";
        require Local::Value;
        print Local::Log::name(), " ", Local::Log::number(), " ", Local::Value::next_value(), " ", $n;
        print " yes" if Local::Log::valid("OK");
    """)
    expected = "start init Local::Log 41 42 7 yes"
    r = compiler(script)
    assert r.returncode == 0 and r.stdout == expected, r
    exe = Path(tmp) / "modules"
    r = compiler("--exe", "-o", exe, script)
    assert r.returncode == 0, r
    Path(helper).unlink()
    Path(log).unlink()
    assert subprocess.check_output([exe], text=True, timeout=10) == expected
    count += 2
    write(modules, "Bad.pm", "package Local::Bad; 0;")
    write(modules, "Loop.pm", 'require "./Loop.pm"; 1;')
    for target, diagnostic in [("Local::Bad", "must end with 1"), ("Local::Loop", "circular require"),
                               ("Local::Absent", "cannot load module"), ("$name", "constant file path")]:
        r = compiler(write(tmp, "bad_require.pl", f"require {target};"))
        assert r.returncode != 0 and diagnostic in r.stderr, r
        count += 1

    # Search a Git working tree with tracked, ignored, untracked and hidden files.
    tree = Path(tmp) / "tree"
    tree.mkdir()
    subprocess.run(["git", "init", "-q"], cwd=tree, check=True)
    (tree / "lib").mkdir()
    write(tree, ".gitignore", "skip.txt\n")
    write(tree, "lib/source.c", "first\nError: read\nerror: write")
    subprocess.run(["git", "add", "lib/source.c"], cwd=tree, check=True)
    write(tree, "new file", "error: other\n")
    write(tree, "skip.txt", "error: ignored\n")
    write(tree, ".hidden", "error: hidden\n")
    (tree / "link").symlink_to("lib/source.c")
    (tree / "blob").write_bytes(b"error: binary\0")
    search = Path(tmp) / "grep"
    r = compiler("--exe", "-o", search, examples / "grep.pl")
    assert r.returncode == 0, r
    r = compiler("--size-report", "--emit-only", examples / "grep.pl", no_opt=True)  # Helpers can be inlined.
    for helper in ("entry_link", "read_block", "count_literal", "count_shift", "format_line", "count_lf",
                   "job_pattern", "print_queued", "flush_lines", "scan_ranges"):
        assert r.returncode == 0 and helper in r.stderr + r.stdout, (helper, r)
    count += 1
    for args, lines, status in [
        (["-c", "-j", "1", "error:"], ["lib/source.c:1", "new file:1"], 0),
        (["-c", "-j", "4", "error:"], ["lib/source.c:1", "new file:1"], 0),
        (["-c", "-j", "0", "error:"], ["lib/source.c:1", "new file:1"], 0),
        (["-c", "-j", "33", "error:"], [], 2),
        (["-c", "absent"], [], 1),
        (["absent"], [], 1),
        (["-i", "-c", "^error:"], ["lib/source.c:2", "new file:1"], 0),
        (["-n", "--tracked", "(read|write)$"], ["lib/source.c:2:Error: read", "lib/source.c:3:error: write"], 0),
        (["--hidden", "-l", "-F", "error:"], [".hidden", "lib/source.c", "new file"], 0),
        (["--no-ignore", "-l", "ignored"], ["skip.txt"], 0),
        (["--files", "--path-regex", r"\.c$"], ["lib/source.c"], 0),
        (["-q", "unmatched"], [], 1),
        (["-q", "read", "lib"], [], 0),
        (["-v", "-i", "error", "lib"], ["lib/source.c:first"], 0),
    ]:
        r = subprocess.run([search, *args], cwd=tree, text=True, capture_output=True, timeout=10)
        assert r.returncode == status and sorted(r.stdout.splitlines()) == lines, (args, r)
        count += 1

    # Typical code searches need the same records from the block scanner
    # and the numbered loop, including an unsuccessful post-rename check.
    code = Path(tmp) / "code"
    code.mkdir()
    snippet = [
        "static inline bool cf_validate(Buffer *b) {",
        "    if (!b) return false;",
        "    memcpy(dst, b->items, sizeof(Item));",
        "    return cf_re_compile(d, p, n, false);",
        "}",
        "#if defined(__APPLE__) || defined(__linux__)",
        "    // TODO: handle the fallback",
        "    cf_re_compile_plan(d, p, n, false, options, shift);",
    ]
    write(code, "scan.c", "\n".join(snippet))
    for pattern, selected in [
        ("^(static +)?(inline +)?[A-Za-z_][A-Za-z0-9_ *]+ +cf_[a-z0-9_]+[(]", [1]),
        ("(if|while) *[(](!|[^)]*== *NULL).*([Rr]eturn|goto|exit)", [2]),
        ("(memcpy|memmove|memset) *[(][^;]*sizeof *[(]", [3]),
        ("cf_re_(compile|compile_ex|compile_plan|literal_bytes) *[(]", [4, 8]),
        ("^ *# *(if|ifdef|ifndef|elif) +.*(__linux__|__APPLE__|_WIN32)", [6]),
        ("(TODO|FIXME|HACK|XXX)[: (]", [7]),
        ("cf_re_(compile_legacy|compile_v1) *[(]", []),
    ]:
        for flags, expected in [
            (["-c"], f"scan.c:{len(selected)}\n" if selected else ""),
            ([], "".join(f"scan.c:{snippet[n-1]}\n" for n in selected)),
            (["-n"], "".join(f"scan.c:{n}:{snippet[n-1]}\n" for n in selected)),
        ]:
            r = subprocess.run([search, "--no-ignore", *flags, pattern, "scan.c"], cwd=code,
                               text=True, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (0 if selected else 1, expected, ""), (pattern, flags, r)
            count += 1

    # A wildcard loop can make the last byte decisive. Trailing spaces,
    # different alternatives and a consumed LF can still need the full DFA.
    records = ["\n", "a\n", "a;\n", "a  \n", "a;  \n", "b;\n", "a?\n",
               "b?\n", "b!\n", "x;\n", "a" + "x" * 70000 + "}\n", "a!"]
    write(code, "records", "".join(records))
    for pattern in (r"^a.*[;}!] *$", r"^a.+[;}!]$", r"^(a.*[;!]|b.*[?!])$",
                    r"^a.*;\n$", r"^.*$", r"^a[^x]*[;!]$"):
        expected = "".join(f"records:{i}:" + line.rstrip("\n") + "\n"
                           for i, line in enumerate(records, 1) if re.search(pattern, line))
        r = subprocess.run([search, "--no-ignore", "-n", pattern, "records"], cwd=code,
                           text=True, capture_output=True, timeout=10)
        assert (r.returncode, r.stdout, r.stderr) == (0, expected, ""), (pattern, r)
        count += 1

    # Use the walker's actual order. A worker can have no hits, and a final
    # unterminated record must not run into the following file's prefix.
    ordered = Path(tmp) / "ordered"
    ordered.mkdir()
    for i in range(137):
        write(ordered, f"file{i}", "miss\n" if i % 3 == 0 else f"hit hit\nmiss\nhit {i}")
    (ordered / "binary").write_bytes(b"hit\0\n")
    paths = subprocess.check_output([search, "--no-ignore", "--files"], cwd=ordered, text=True).splitlines()
    for flags in ([], ["-n"]):
        expected = "".join(f"{p}:" + (f"{i}:" if flags else "") + line + "\n"
                           for p in paths if p != "binary"
                           for i, line in enumerate((ordered / p).read_text().splitlines(), 1) if "hit" in line)
        for jobs in ("1", "3", "0"):
            r = subprocess.run([search, "--no-ignore", "-j", jobs, *flags, "hit"], cwd=ordered,
                               text=True, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (0, expected, ""), (jobs, flags, r)
            count += 1

    # Cross multiple output buffer sizes in one worker. Include both a
    # record larger than the read block and a final line without an LF.
    dense = ["hit" + "x" * n for n in (65526, 4000, 100, 66000)] + ["hit" + "z" * 1000] * 1100
    write(code, "dense", "\n".join(dense))
    for flags in ([], ["-n"]):
        expected = "".join("dense:" + (f"{i}:" if flags else "") + s + "\n"
                           for i, s in enumerate(dense, 1))
        r = subprocess.run([search, *flags, "hit", "dense"], cwd=code,
                           text=True, capture_output=True, timeout=10)
        assert (r.returncode, r.stdout == expected, r.stderr) == (0, True, ""), flags
        count += 1

    # Fill more than one queue, wrap the window, and cross the limit
    # with a single record. Check ordering, embedded NULs and the last LF.
    for name in ("large-a", "large-b"):
        write(ordered, name, "\n".join(dense * 2) + "\0end")
    for flags in ([], ["-n"]):
        baseline = subprocess.check_output([search, "--no-ignore", "-j", "1", *flags, "hit"],
                                           cwd=ordered, timeout=10)
        r = subprocess.run([search, "--no-ignore", "-j", "4", *flags, "hit"], cwd=ordered,
                           capture_output=True, timeout=10)
        assert (r.returncode, r.stdout == baseline, r.stderr) == (0, True, b""), flags
        count += 1
    r = subprocess.run([search, "--no-ignore", "-j", "2", "["], cwd=ordered,
                       capture_output=True, timeout=10)
    assert r.returncode != 0 and b"invalid regex" in r.stderr, r.stderr
    count += 1

    # Retained worker arenas must still deliver each joined string to the caller.
    retained = Path(tmp) / "grep-retained"
    r = compiler("--exe", "--syscalls", "--no-free", "-o", retained, examples / "grep.pl")
    assert r.returncode == 0, r
    r = subprocess.run([retained, "-c", "-j", "4", "error:"], cwd=tree,
                       text=True, capture_output=True, timeout=10)
    assert r.returncode == 0 and sorted(r.stdout.splitlines()) == ["lib/source.c:1", "new file:1"], r
    count += 1

    # The binary probe covers exactly the first 8192 bytes. Later NULs
    # are ordinary input bytes, including in printed records. Do not lose the
    # prefix when a long record crosses multiple read blocks.
    corpus = Path(tmp) / "probe"
    corpus.mkdir()
    (corpus / "binary").write_bytes(b"abc" + b"x" * 8188 + b"\0\nabc\n")
    (corpus / "text").write_bytes(b"abc" + b"x" * 8189 + b"\0abc\n\0abc\nabc\n")
    (corpus / "long").write_bytes(b"x" * 65535 + b"abc" + b"x" * 150000 + b"\ndef")
    (corpus / "empty").touch()
    (corpus / "link").symlink_to("text")
    (corpus / "self").symlink_to(".")
    for cmd in (search, retained):
        r = subprocess.run([cmd, "--no-ignore", "-c", "(abc|def)", "."], cwd=corpus,
                           text=True, capture_output=True, timeout=10)
        assert r.returncode == 0 and sorted(r.stdout.splitlines()) == ["long:2", "text:3"], r
        count += 1
        r = subprocess.run([cmd, "--no-ignore", "(abc|def)", "."], cwd=corpus,
                           text=True, capture_output=True, timeout=10)
        expected = ["long:" + "x" * 65535 + "abc" + "x" * 150000, "long:def",
                    "text:abc" + "x" * 8189 + "\0abc", "text:\0abc", "text:abc"]
        assert r.returncode == 0 and sorted(r.stdout.splitlines()) == sorted(expected), r
        count += 1
    records = [b"abc", b"", b"abcabc", b"xabc", b"abc\r", b"a", b"x" * 65536 + b"abc",
               b"abc" + b"x" * 70000, b"abc", b"abc"]
    (corpus / "anchors").write_bytes(b"\n".join(records))
    for pat in ("^abc", "abc$", "^abc$", "^a", "c$", "^x" + "x" * 80):
        selected = [(i, s) for i, s in enumerate(records, 1) if re.search(pat.encode(), s)]
        for flag in ("-c", "-n"):
            expected = (f"anchors:{len(selected)}\n".encode() if flag == "-c" else
                        b"".join(f"anchors:{i}:".encode() + s + b"\n" for i, s in selected))
            r = subprocess.run([search, flag, pat, "anchors"], cwd=corpus, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout == expected, r.stderr) == (0, True, b""), (flag, pat)
            count += 1
    # Interior probes can collide or span a line break. Only complete
    # literals and complete alternatives count, even on a vector boundary.
    needles = ("eXZe", "iQQi", "s99s", "a55a")
    records = [b"eXZx" * 2048, b"eX", b"Ze", b"xQQy", b"eXZe eXZe",
               b"eXZe" + b"!" * 60000 + b"iQQia", b"eXZe" + b"a" * 80000, b"s99s!s99s"]
    records.extend(b"." * i + needles[i % 4].encode() for i in range(128))
    (corpus / "probes").write_bytes(b"\n".join(records))
    for pat in ("eXZe", "(eXZe|iQQi)$", "eXZe|iQQi|s99s", "(eXZe|iQQi|s99s|a55a)$",
                "(eXZe|iQQi|s99s)[abc]+$", "(eXZe|iQQi|s99s).*a$", "[ae]XZe"):
        expected = b"".join(f"probes:{i}:".encode() + s + b"\n"
                            for i, s in enumerate(records, 1) if re.search(pat.encode(), s))
        r = subprocess.run([search, "-n", pat, "probes"], cwd=corpus, capture_output=True, timeout=10)
        assert (r.returncode, r.stdout == expected, r.stderr) == (0, True, b""), pat
        count += 1
    scalar_search = Path(tmp) / "grep-scalar"
    r = compiler("--exe", "--no-simd", "-o", scalar_search, examples / "grep.pl")
    assert r.returncode == 0, r
    count += check_complex_search(corpus, (search, scalar_search))
    # Failed flanks must preserve overlapping keys and later matches.
    # Include edge repetitions, inner loops, LF, and an unterminated tail.
    rows = [b"->a", b"a->", b"x->1 a->b", b"x->y->z", b"aaaaab", b"xaaa7",
            b"z--->q", b"1abc9", b"b->", b"y", b"xx->yy"]
    rows += [b"!" * i + b"x->1 a->b" for i in range(128)]
    rows = [b"a_b c_d" * 200] + [b"!" * i + b"a_b c_d" for i in range(64)] + rows
    # Exercise separators at both edges of each 62-center window, and
    # false positives where only one neighbor is a member of the class.
    rows += [b"!" * i + b"0.9" for i in range(129)]
    rows += [b"a_{" * 100, b"\xff_a" * 100, b"a_\xff" * 100, b"aaa" * 64]
    rows += [b"!" * i + b"0." for i in range(129)]
    rows += [b"!" * i + b".9" for i in range(129)]
    rows += [b"aaa1", b"1aaa", b"aaab", b"aaa", b"aa0", b"0aa", b"a_", b"_b", b"a_a", b"a_z",
             b"a_{", b"a_\xe1", b"\xe1_a", b"x_1", b"0.9", b"a_b"]
    (corpus / "flanks").write_bytes(b"\n".join(rows))
    for pat in ("[0-9]+[.]", "[.][0-9]+", "aa[0-9]", "[0-9]aa", "a[ab]", "[ab]a",
                "(aa)+[0-9]", "[0-9](aa)+", "[0-9]aa$", "^aa[0-9]", "[a-z]a[a-z]",
                "[a-z]+_[a-z]+", "[ab]_[ab]", "[a-z]_[0-9]", "[a-z]_[ab]", "[0-9]+[.][0-9]+",
                "[a-z]+->[a-z]+", "[a-z]aa[0-9]", "[0-9]abc[0-9]", "[a-z]-+>[a-z]",
                "^[a-z]+->[a-z]+", "[a-z]->[a-z]$", r"[a-z]->[a-z\n]"):
        expected = b"".join(f"flanks:{i}:".encode() + s + b"\n"
                            for i, s in enumerate(rows, 1)
                            if re.search(pat.encode(), s + (b"\n" if i < len(rows) else b"")))
        for binary in (search, scalar_search):
            r = subprocess.run([binary, "-n", pat, "flanks"], cwd=corpus, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (0, expected, b""), pat
            count += 1
    # Multiple hits in a window must carry to the first LF only. Vary
    # every alignment, including LF in the context lanes of the next
    # window, adjacent empty lines, long records and an unterminated hit.
    rows = [b"a_a 1.2", b"123", b"", b"", b"Z", b""] * 300
    for i in range(128):
        rows += [b"!" * i + b"0.9 a_a", b"a_a" + b"!" * i, b"", b"0.0"]
    rows += [b"1" + b"!" * 70000, b"!" * 65536 + b"a_a", b"\xff\0", b"0.9 a_a"]
    (corpus / "windows").write_bytes(b"\n".join(rows))
    for pat in ("^[a-z]", "^[A-Z]+", "^[A-Za-z_]", "[a-z]$", "[a2]$", "^.$", "^.+$", "^$",
                "^a", "a$", "^Z$", "^[a-zA-Z]+$", "^[A-Z]*$", "^[A-Z]?$",
                ".", ".+", "[0-9]+", "[A-Z]", "[a-z]+", "a", "1", "[a-z]_[a-z]",
                "[0-9][.]", "[.][0-9]", "[0-9][.][0-9]", "[a-z_]", "[0-9]*", r"[0-9\n]"):
        selected = [(i, s) for i, s in enumerate(rows, 1)
                    if re.search(pat.encode(), s + (b"\n" if i < len(rows) else b""))]
        numbered = b"".join(f"windows:{i}:".encode() + s + b"\n" for i, s in selected)
        for binary in (search, scalar_search):
            for flag, expected in (("-c", f"windows:{len(selected)}\n".encode()), ("-n", numbered)):
                got = subprocess.check_output([binary, flag, pat, "windows"], cwd=corpus, timeout=10)
                assert got == expected, (binary, flag, pat)
                count += 1
    # Exercise all 256 byte values beyond the binary probe, including
    # eight distinct nonempty rows and a ninth that requires the DFA.
    rows = [b"!" * 8192] + [bytes([v]) * n for n in (1, 63, 64, 65)
                            for v in range(256) if v != 10] + [b"", b"Z"]
    (corpus / "classes").write_bytes(b"\n".join(rows))
    for pat in (b"^[a-z]*$", b"^[a-z]?$", b"^[A-Za-z_]+$", b"[A-Za-z_]$", b"^$",
                rb"\w+", rb"\S+", b"[a-fA-F0-9]+", b"[A-Za-z_]", b"[\x80-\xaf\xc0-\xf9]",
                b"[\x81\x92\xa3\xb4\xc5\xd6\xe7\xf8]", b"[\x7f\x81\x92\xa3\xb4\xc5\xd6\xe7\xf8]"):
        for inv in (False, True):
            hits = [(i, s) for i, s in enumerate(rows, 1) if bool(re.search(pat, s)) != inv]
            expected = b"".join(f"classes:{i}:".encode() + s + b"\n" for i, s in hits)
            for binary in (search, scalar_search):
                args = [binary, "-n", *(["-v"] if inv else []), pat, "classes"]
                assert subprocess.check_output(args, cwd=corpus, timeout=10) == expected, args
                count += 1
    # Run masks overlap by the full width of the match. Vary both
    # sides of a class change, the final LF and the DFA fallback.
    rows = [b"!" * 8192, b"", b"AA", b"09"]
    for i in range(129):
        rows += [b"!" * i + b"ab12", b"A" * i + b"az", b"", b"1" * i, b"az" + b"!" * i]
    rows += [b"ab12" * 17500 + b"01", b"\xff\x00", b"1234567890abcdef", b"az"]
    (corpus / "runs").write_bytes(b"\n".join(rows))
    for pat in (b"[0-9]" * 2, b"[0-9]" * 5, b"[0-9]" * 16, b"[0-9]" * 17,
                b"[0-9]" * 10 + b"[a-f]" * 6, b"^[a-z][a-z]", b"[a-z][a-z]$",
                b"^[a-z][a-z]$", b"[A-Z][a-z]+", b"[a-z]+[0-9]+", b"[a-z][a-z][0-9][0-9]",
                b"[a-z][0-9]+$", b"^[A-Z]+[a-z]", b"[A-Za-z_][A-Za-z0-9_]+",
                b"[a-z][a-z]?", b"[a-z][0-9][a-z]", b"^..$", rb"[a\n][a-z]"):
        regex = re.compile(pat)
        mask = [bool(regex.search(s + (b"\n" if i < len(rows) else b"")))
                for i, s in enumerate(rows, 1)]
        for inv in (False, True):
            hits = [(i, s) for i, s in enumerate(rows, 1) if mask[i-1] != inv]
            numbered = b"".join(f"runs:{i}:".encode() + s + b"\n" for i, s in hits)
            for binary in (search, scalar_search):
                for flag, expected in (("-c", f"runs:{len(hits)}\n".encode() if hits else b""),
                                       ("-n", numbered)):
                    args = [binary, flag, *(["-v"] if inv else []), pat, "runs"]
                    got = subprocess.run(args, cwd=corpus, capture_output=True, timeout=10)
                    assert (got.returncode, got.stdout == expected, got.stderr) == (int(not hits), True, b""), args
                    count += 1
    # Short alternatives can select a branch by a distinguishing byte.
    # Check shared prefixes, per-branch suffix classes, overlapping
    # candidates, end anchors, LF and all alignments of the scalar tail.
    rows = [b"!" * i + word for i in range(65) for word in
            (b"axif while", b"iffor", b"for;", b"while.", b"foobar", b"foox",
             b"far7", b"fair", b"abc", b"ab", b"cd", b"continue;", b"break ")]
    rows += [b"fo", b"obar", b"while", b"continue;"]
    (corpus / "choices").write_bytes(b"\n".join(rows))
    for pat in ("(if|while|for)", "(if|while|for)[ .]", "(foo|far|fair)", "(foo[bx]|far[0-9])",
                "(foo|far)$", "(ab|cd)+", "(ab|abc|cd)", "(return|break|continue)[ ;]",
                "(if|while|for|continue)", r"(foo|far)[x\n]", "(ab|cd)[xy]?"):
        expected = b"".join(f"choices:{i}:".encode() + s + b"\n" for i, s in enumerate(rows, 1)
                            if re.search(pat.encode(), s + (b"\n" if i < len(rows) else b"")))
        for binary in (search, scalar_search):
            got = subprocess.run([binary, "-n", pat, "choices"], cwd=corpus, capture_output=True, timeout=10)
            assert (got.returncode, got.stdout, got.stderr) == (int(not expected), expected, b""), pat
            count += 1
    # Exact pairs need no unique selector. Check overlapping hits, an
    # ambiguous column, a required suffix and a partial final window.
    rows += [item for i in range(128) for item in
             (b"!" * i + b"ababa", b"", b"cab", b"if" * 100, b"abc", b"ac")]
    rows += [b"if", b"", b"aba"]
    (corpus / "pairs").write_bytes(b"\n".join(rows))
    for pat in ("(ab|ba)", "(ab|ac|ca)", "(ab|ba|if|ac)", "(ab|ba)[ac]", "(ab|ba)$", "(ab|abc)"):
        total = sum(bool(re.search(pat.encode(), s)) for s in rows)
        for binary in (search, scalar_search):
            for flags, n in (([], total), (["-v"], len(rows)-total)):
                args = [binary, "-c", *flags, pat, "pairs"]
                got = subprocess.check_output(args, cwd=corpus, timeout=10)
                assert got == f"pairs:{n}\n".encode(), args
                count += 1
    # All fields are common in the sample, but their values change.
    # A probe inside an optional group must never exclude the bypass.
    rows = [b"tag=ok code=200 msg=ok"] * 400
    for i in range(129):
        rows += [b"!" * i + tail for tail in
                 (b"tag=err code=401 msg=bad", b"tag=err code=403 msg=down",
                  b"tag=ok code=429 msg=slow", b"tag=err code=500 msg=ok",
                  b"tag=ok code=200 msg=bad", b"tag=warn msg=slow")]
    rows += [b"tag=err code=429 msg=down", b"tag=ok msg=bad"]
    (corpus / "fields").write_bytes(b"\n".join(rows))
    for pat in (rb"tag=(err|warn).*msg=(bad|down|slow)", rb"code=(401|403|429) msg=[a-z]+",
                rb"tag=(ok|warn) (code=[0-9]+ )?msg=(bad|slow)$", rb"tag=err.*code=5[0-9][0-9]",
                rb"^tag=(err|ok).*msg=(bad|down)$", rb"(tag=ok|tag=err)( code=[0-9]+)* msg=bad",
                rb"tag=ok.*(msg=bad|msg=down|msg=slow|msg=ok)", rb"tag=ok.*(msg=bad|msg=ok|x)"):
        hits = [(i, s) for i, s in enumerate(rows, 1) if re.search(pat, s)]
        numbered = b"".join(f"fields:{i}:".encode() + s + b"\n" for i, s in hits)
        for binary in (search, scalar_search):
            for flag, expected in (("-c", f"fields:{len(hits)}\n".encode()), ("-n", numbered)):
                got = subprocess.check_output([binary, flag, pat, "fields"], cwd=corpus, timeout=10)
                assert got == expected, (binary, flag, pat)
                count += 1
    # Anchored probes must include the first record, adjacent starts,
    # false positives, a dense block and a final line without LF.
    anchored = [b"static a", b"extern b", b"", b"xstatic c", b"error d"]
    anchored += [b"x" * i for i in range(128)] + [b"static f"] * 16 + [b"extern z"]
    (corpus / "anchored").write_bytes(b"\n".join(anchored))
    for pat in ("^static [a-z]", "^(static|extern) [a-z]$", "^[es].+ z$", "^(static|extern)?$"):
        expected = b"".join(f"anchored:{i}:".encode() + s + b"\n"
                            for i, s in enumerate(anchored, 1) if re.search(pat.encode(), s))
        for binary in (search, scalar_search):
            r = subprocess.run([binary, "-n", pat, "anchored"], cwd=corpus, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (0, expected, b""), pat
            count += 1
    # Short anchored literals overlap windows by the length of the
    # literal. A partial record in the tail may still match a suffix.
    for pat in ("^st", " f$", "static f$", "^static f$", "^extern", "extern z$", "^extern z$"):
        matches = sum(bool(re.search(pat.encode(), s)) for s in anchored)
        for binary in (search, scalar_search):
            for flags, n in (([], matches), (["-v"], len(anchored)-matches)):
                args = [binary, "-c", *flags, pat, "anchored"]
                got = subprocess.check_output(args, cwd=corpus, timeout=10)
                assert got == f"anchored:{n}\n".encode(), args
                count += 1
    # Put LF on both sides of and exactly at range boundaries. Also cover
    # empty ranges inside one very long line and a final record without LF.
    block = 262144
    ranges = Path(tmp) / "ranges"
    ranges.mkdir()
    data = b"".join(b"x" * (block - 4 + delta) + b"hit\n" for delta in (0, 1, -1))
    data += b"hit\nhit\0hit\n\n" + b"x" * (block * 3) + b"hit\n"
    data += (b"other\n" * 3000 + b"hit\n") * 180 + b"hit"
    (ranges / "parts").write_bytes(data)
    (ranges / "binary").write_bytes(b"\0" + data)
    (ranges / "unbroken").write_bytes(b"x" * (block * 10) + b"hit")
    # Uneven work with a distinct hit count per range and a partial tail.
    skew = b"".join(b"hit\n" * i + b"---\n" * (131072-i) for i in range(19))
    (ranges / "skew").write_bytes(skew + b"hit")
    for binary in (search, scalar_search, retained):
        for args, expected in [
            (["-j", "5", "hi[t]", "skew"], b"skew:172\n"),
            (["-j", "1", "hit", "parts"], b"parts:187\n"),
            (["-j", "3", "hit", "parts"], b"parts:187\n"),
            (["^hit$", "parts"], b"parts:182\n"),
            (["-j", "32", "hit$", "unbroken"], b"unbroken:1\n"),
            (["-j", "4", "[", "binary"], b""),
            (["-j", "4", "missing", "parts"], b""),
        ]:
            r = subprocess.run([binary, "-c", *args], cwd=ranges, capture_output=True, timeout=10)
            assert (r.returncode, r.stdout, r.stderr) == (0 if expected else 1, expected, b""), (args, r)
            count += 1
    for flags in ([], ["-n"]):
        baseline = subprocess.check_output([search, "-j", "1", *flags, "hit", "parts"],
                                           cwd=ranges, timeout=10)
        for binary in (search, scalar_search, retained):
            for jobs in ("0", "2", "3", "32"):
                r = subprocess.run([binary, "-j", jobs, *flags, "hit", "parts"], cwd=ranges,
                                   capture_output=True, timeout=10)
                assert (r.returncode, r.stdout == baseline, r.stderr) == (0, True, b""), (flags, jobs)
                count += 1
    # Fixed strings bypass regex parsing. Inversion must select empty
    # lines and handle both the first and the unterminated last record.
    rows = [b"", b"AbC", b"aBc", b"AbC[", b"abc.", b"[", b"\xff", b"123"]
    rows += [b"!" * i + b"aBC" for i in range(129)]
    rows += [b"X", b"abc{", b"aBc[", b"abC" * 30, b"AbC_" + b"!" * 70, b"abc\x7f",
             b"x" * 2200000, b"", b"[", b"abc"]
    (ranges / "modes").write_bytes(b"\n".join(rows))
    for options, pat in [(["-F"], "["), (["-F"], "ab"), (["-F"], "AbC["),
                         (["-F"], "xxxxxxxx"), (["-F"], "abc."), (["-F"], "C\n"),
                         (["-F"], ""), (["-i"], "aB"), (["-i"], r"c\["), (["-i"], "xXxXxXxX"),
                         (["-i"], "AbC"), (["-i"], "^abc$"),
                         (["-i"], "x"), (["-i"], r"abc\["), (["-i"], "ABC_"), (["-i"], "abc" * 30),
                         (["-i"], "a[bB]c"), ([], "[0-9]+"), ([], "x"), ([], ".")]:
        regex = re.compile(re.escape(pat.encode()) if "-F" in options else pat.encode(),
                           re.I if "-i" in options else 0)
        for invert in (False, True):
            hits = [(i, s) for i, s in enumerate(rows, 1)
                    if bool(regex.search(s + (b"\n" if i < len(rows) else b""))) != invert]
            numbered = b"".join(f"modes:{i}:".encode() + s + b"\n" for i, s in hits)
            for binary in (search, scalar_search):
                for flag, expected in (("-c", f"modes:{len(hits)}\n".encode() if hits else b""),
                                       ("-n", numbered)):
                    args = [binary, "-j", "2", *options, *(["-v"] if invert else []), flag, pat, "modes"]
                    r = subprocess.run(args, cwd=ranges, capture_output=True, timeout=10)
                    assert (r.returncode, r.stdout == expected, r.stderr) == (int(not hits), True, b""), args
                    count += 1
    # A pending match suppresses verification until LF. A candidate
    # after that LF still belongs to the next record in the same window.
    rows = [b"a" * (130+i) + b"!" for i in range(64)]
    rows = [s for left in rows for s in (left, b"aa!", b"aaaa", b"", b"aa!aaa")]
    rows += [b"!" * 70000, b"aaa"]
    (ranges / "repeats").write_bytes(b"\n".join(rows))
    for pat in ("aaa", "aaaa", "aaaaaaaa", "aa!", "!aaa"):
        selected = sum(pat.encode() in s for s in rows)
        for flags, n in (([], selected), (["-v"], len(rows)-selected)):
            got = subprocess.check_output([search, "-c", *flags, pat, "repeats"], cwd=ranges)
            assert got == f"repeats:{n}\n".encode(), (pat, flags)
            count += 1
    # Exercise both range readers on each host, including a long record
    # spanning multiple ranges and an unterminated final record.
    for mode in ("0", "1"):
        for flags in (["-c"], ["-n"]):
            expected = subprocess.check_output([search, "-j", "1", *flags, "hit", "parts"], cwd=ranges)
            got = subprocess.check_output([search, "-j", "3", *flags, "hit", "parts"], cwd=ranges,
                                          env=dict(os.environ, CFPERL_MMAP=mode), timeout=10)
            assert got == expected, (mode, flags)
            count += 1
    # A range can flush several times. No later range may interleave its
    # bytes, even while the next block already knows its first line number.
    (ranges / "dense").write_bytes((b"x\ny\n" * 100 + b"\n") * 5400 + b"x")
    for pattern in ("^x$", "^$", "missing"):
        expected = subprocess.run([search, "-j", "1", "-n", pattern, "dense"], cwd=ranges,
                                  capture_output=True, timeout=10)
        r = subprocess.run([search, "-j", "2", "-n", pattern, "dense"], cwd=ranges,
                           capture_output=True, timeout=10)
        assert (r.returncode, r.stdout == expected.stdout, r.stderr) == (expected.returncode, True, b""), pattern
        count += 1
    # Short matching records shrink the ranges. An oversized line holds
    # the print turn while other workers can post several empty ranges,
    # then wait for their own later hit. Drain the final partial range.
    (ranges / "bursts").write_bytes(b"x\n" * 5000 + b"x" * 2200000 + b"\n" +
                                  (b"miss\n" * 400000 + b"x\n") * 3 + b"x")
    for flags in ([], ["-n"]):
        expected = subprocess.check_output([search, "-j", "1", *flags, "x", "bursts"], cwd=ranges)
        for mode in ("0", "1"):
            for jobs in ("2", "3", "8"):
                got = subprocess.check_output([search, "-j", jobs, *flags, "x", "bursts"], cwd=ranges,
                                              env=dict(os.environ, CFPERL_MMAP=mode), timeout=10)
                assert got == expected, (mode, flags, jobs)
                count += 1
    # Find the rightmost LF in each byte position. A VT immediately
    # after an LF must survive even if several newlines share the word.
    lanes = [b"h", b"", b""] + [b"\v" + b"x" * i + b"h" for i in range(32)]
    lanes += [b"x" * 65000 + b"h", b"\vh", b"\v" + b"x" * 70000 + b"h"]
    (corpus / "lanes").write_bytes(b"\n".join(lanes))
    expected = b"".join(f"lanes:{i}:".encode() + s + b"\n"
                        for i, s in enumerate(lanes, 1) if b"h" in s)
    for binary in (search, scalar_search):
        for pat in ("h", "h$", "h|zz"):
            result = subprocess.check_output([binary, "-n", pat, "lanes"], cwd=corpus, timeout=10)
            assert result == expected, (binary, pat)
            count += 1
    # Exercise overlapping head/tail copies of both the prefix and
    # decimal field, including the transitions to the normal copy.
    prefixes = Path(tmp) / "prefixes"
    prefixes.mkdir()
    offsets = (1, 10, 99, 100, 999, 1000, 10000, 100000, 1000000)
    sample = b"".join(b"\n" * (i-prev-1) + b"m\n" for prev, i in zip((0, *offsets), offsets))
    for width in (15, 16, 17, 23, 31, 32, 33):
        path = "p" * (width-1)
        (prefixes / path).write_bytes(sample)
        expected = "".join(f"{path}:{i}:m\n" for i in offsets)
        result = subprocess.check_output([search, "-n", "m", path], cwd=prefixes, text=True, timeout=10)
        assert result == expected, (width, result)
        count += 1
    for pat in ("eXZe", "^eXZe", "(eXZe|iQQi|s99s|a55a)$"):
        def numbered(binary):
            return subprocess.check_output([binary, "-n", pat, "probes"], cwd=corpus, timeout=10)
        assert numbered(scalar_search) == numbered(search), pat
        count += 1
    # Count LF across full blocks with no matches, including consecutive
    # separators, nearby vertical tabs and a long unterminated record.
    skipped = b"\n\v\n\n\xff\n" * 25000
    payload = b"abc\n" + skipped + b"abc\0def\n" + b"x" * 70000 + b"abc"
    (corpus / "numbered").write_bytes(payload)
    expected = b"numbered:1:abc\nnumbered:100002:abc\0def\nnumbered:100003:" + b"x" * 70000 + b"abc\n"
    for pattern in ("abc", "(abc|zzz)", "ab[c]+", "^.*abc"):
        r = subprocess.run([search, "-n", pattern, "numbered"], cwd=corpus, capture_output=True, timeout=10)
        assert (r.returncode, r.stdout, r.stderr) == (0, expected, b""), (pattern, r.stdout[:80], r.stderr)
        count += 1
    for path in ("empty", "binary"):
        r = subprocess.run([search, "-c", "(", path], cwd=corpus, text=True, capture_output=True, timeout=10)
        assert (r.returncode, r.stdout, r.stderr) == (1, "", ""), r
        count += 1

    # A clean v2 subtree and --tracked must work even without a Git executable.
    subprocess.run(["git", "update-index", "--index-version=2"], cwd=tree, check=True)
    env = dict(os.environ, PATH=str(tree))
    for arg in ("lib", "--tracked"):
        r = subprocess.run([search, "--files", arg], cwd=tree, env=env, text=True,
                           capture_output=True, timeout=10)
        assert r.returncode == 0 and r.stdout == "lib/source.c\n", r
        count += 1
    # Index slots can be absent from the walk. Preserve Git order even
    # across a deleted file, a hidden file and an untracked neighbor.
    for path in ("z.c", "deleted.c", "a.c"):
        write(tree, path, "ok\n")
    subprocess.run(["git", "add", "z.c", "deleted.c", "a.c", ".hidden"], cwd=tree, check=True)
    (tree / "deleted.c").unlink()
    r = subprocess.run([search, "--files", "--tracked"], cwd=tree, env=env, text=True,
                       capture_output=True, timeout=10)
    assert (r.returncode, r.stdout) == (0, "a.c\nlib/source.c\nz.c\n"), r
    count += 1
    # Other index encodings use Git and retain its ignore semantics.
    subprocess.run(["git", "update-index", "--index-version=4"], cwd=tree, check=True)
    r = subprocess.run([search, "-c", "error:"], cwd=tree, text=True, capture_output=True, timeout=10)
    assert r.returncode == 0 and sorted(r.stdout.splitlines()) == ["lib/source.c:1", "new file:1"], r
    count += 1
    raw = Path(tmp) / "raw"
    raw.write_bytes(bytes.fromhex("00010203ff00"))
    run("binary_read", f'''
        open my $fh, "<", "{raw}" or die "open";
        my $buf;
        my $n = read($fh, $buf, 8);
        print $n, " ", length($buf), " ", unpack("N",$buf), " ", unpack("x4n",$buf);
        print " short" unless defined(unpack("x5n",$buf));
        close $fh;
    ''', "6 6 66051 65280 short")

    # Dynamic values compare, sort, hash and print the whole byte span.
    spans = write(tmp, "spans.pl", r"""
        my $a;
        my $b;
        read(STDIN, $a, 3);
        read(STDIN, $b, 3);
        my %h;
        $h{$a} = 11;
        $h{$b} = 22;
        my @parts = ($a, $b);
        print length($a), index($a, "b"), $h{$a}, $h{$b};
        print "!" if $a ne $b && $a =~ /^a.b$/ && $a =~ /$a/ && $b !~ /$a/;
        print join(":", sort @parts), $a . $b;
    """)
    streams(spans, "a\0ba\0a", "321122!a\0a:a\0ba\0ba\0a", "")
    # Appending may extend unused capacity, but a saved prefix must
    # keep its own length and must be able to grow in another direction.
    append = write(tmp, "append.pl", r"""
        my $part = <STDIN>;
        my $s;
        my @saved;
        my $i = 0;
        while ($i < 3000) {
            $s .= $part;
            if ($i == 9 || $i == 101) { push @saved, $s; }
            $i++;
        }
        my $old = $s;
        $s .= $saved[0];
        $saved[0] .= "other";
        $saved[1] .= $saved[1];
        chomp($s);
        $s .= 7;
        print $old, "|", $s, "|", join("|", @saved);
    """)
    part = "a\0b\n"
    streams(append, part, part * 3000 + "|" + (part * 3010)[:-1] + "7|" +
            part * 10 + "other|" + part * 204, "")
    # Check every byte lane, including adjacent equal endpoints and
    # embedded NULs. Repeated false hits must leave the tail searchable.
    offsets = write(tmp, "offsets.pl", r"""
        my $needle = <STDIN>;
        chomp($needle);
        while (my $s = <STDIN>) { print index($s, $needle), "\n"; }
    """)
    for needle in ("ab", "a\0a", "needle"):
        collision = needle[0] + "x" * (len(needle) - 2) + needle[-1]
        rows = ["x" * i + needle + "y" * 16 for i in range(16)]
        rows += [collision * 10 + needle, "x" * 17 + needle, "missing", ""]
        streams(offsets, "\n".join([needle, *rows, ""]), "".join(f"{r.find(needle)}\n" for r in rows), "")
    # Decode a literal too long for the DFA scratch space. An embedded NUL
    # must also work in a nonliteral scalar pattern and a Shift-And mask.
    binary_pattern = write(tmp, "binary_pattern.pl", r"""
        my $pattern = <STDIN>;
        chomp($pattern);
        my @hits;
        while (my $s = <STDIN>) { if ($s =~ /$pattern/) { push @hits, $s; } }
        print join("", @hits);
    """)
    prefix = "x" * 33000 + "\0"
    streams(binary_pattern, prefix + "\\.\n" + prefix + "!\n" + prefix + ".", prefix + ".", "")
    for pat in ("a\0[bc]", "(a\0b|a\0c)"):
        streams(binary_pattern, pat + "\na\0b\na\0d\nabc\na\0c", "a\0b\na\0c", "")
    # A single scalar match site can alternate between borrowed literal
    # bytes, decoded literals and a compiled DFA in the same worker.
    reuse = write(tmp, "reuse_pattern.pl", r"""
        my $text = "a.b";
        while (my $pattern = <STDIN>) {
            chomp($pattern);
            print ($text =~ /$pattern/);
        }
    """)
    streams(reuse, "a\n[xy]\n\\.\n[ab]\n\\?\nb\n", "101101", "")

    # A chomped view can share backing storage without changing an alias.
    # Passing it to an OS API must terminate at its new length.
    paths = write(tmp, "view_path.pl", r"""
        my $name = <STDIN>;
        my $copy = $name;
        chomp($name);
        open INPUT, "<", $name or die "open";
        my $line = <INPUT>;
        close INPUT;
        print $copy, $line;
    """)
    filename = write(tmp, "path with spaces", "a\0b\n")
    streams(paths, filename + "\n", filename + "\na\0b\n", "")

    # The line buffer may be borrowed only until another read or a store.
    saved = write(tmp, "saved_lines.pl", r"""
        my @keep;
        while (my $line = <STDIN>) {
            push @keep, $line;
            my $next = <STDIN>;
            print $line;
        }
        print join("|", @keep);
    """)
    streams(saved, "foo\n" + "z" * 80000 + "\nbar\nend", "foo\nbar\nfoo\n|bar\n", "")
    borrowed = write(tmp, "borrowed.pl", r"""
        use threads;
        while (my $s = <STDIN>) {
            if ($s =~ /b$/) { print length($s), $s; }
        }
    """)
    streams(borrowed, "a\0b\nno\nb", "4a\0b\n1b", "")

    # Native threads run ordinary named subs, including non-search work.
    run("thread_values", r"""
        use threads;
        sub combine { my ($prefix, @parts) = @_; return $prefix . join("-", @parts); }
        sub square { my ($n) = @_; return $n * $n; }
        my @words = ("a", "b");
        my $a = threads->create("combine", "test:", @words);
        my $b = threads->create("square", 9);
        $words[0] = "changed";
        print $b->join(), " ", $a->join();
    """, "81 test:a-b")
    # Batch operations keep the index and its value together. The
    # parent's reads happen after both producer arenas are released.
    run("thread_queue", r"""
        use threads;
        use Thread::Queue;
        sub consume {
            my ($work, $done) = @_;
            while (1) {
                my ($i, $v) = $work->dequeue_nb(2);
                if (!defined($i)) { last; }
                $done->enqueue($i, $v . "!");
            }
            return 1;
        }
        my $work = Thread::Queue->new(0, "a", 1, "b");
        my $done = Thread::Queue->new();
        my $n = 2;
        while ($n < 80) {
            $work->enqueue($n, $n);
            $n++;
        }
        my $a = threads->create("consume", $work, $done);
        my $b = threads->create("consume", $work, $done);
        print $a->join(), $b->join();
        my @values;
        while (1) {
            my ($i, $v) = $done->dequeue_nb(2);
            if (!defined($i)) { last; }
            $values[$i] = $v;
        }
        print @values;
        $done->enqueue("last", "unread");
        print $done->dequeue_nb();
        print defined($work->dequeue_nb()) ? "extra" : "empty";
    """, "11a!b!" + "".join(f"{i}!" for i in range(2, 80)) + "lastempty")
    # The producer hands off a reply queue and sends batches larger than
    # its limit. A saved scalar must survive later destructive reads.
    run("thread_bounded", r"""
        use threads;
        use Thread::Queue;
        sub produce {
            my ($work) = @_;
            my $reply = $work->dequeue();
            $reply->enqueue("saved");
            my $n = 1;
            while ($n < 51) {
                $reply->enqueue($n, ".");
                $n++;
            }
            $reply->enqueue(undef);
            return 1;
        }
        my $reply = Thread::Queue->new();
        $reply->limit() = 1;
        my $work = Thread::Queue->new($reply);
        my $w = threads->create("produce", $work);
        my $saved = $reply->dequeue();
        my $seen = 0;
        while (my $part = $reply->dequeue()) { print $part; $seen = 1; }
        print $saved, $seen, $reply->limit(), $w->join();
    """, "".join(f"{i}." for i in range(1, 51)) + "saved111")
    run("thread_dequeue_alias", r"""
        use threads;
        use Thread::Queue;
        my $q = Thread::Queue->new("a", "b", "0", "last");
        my @saved;
        while (my $x = $q->dequeue()) { push @saved, $x; }
        print @saved, $q->dequeue();
    """, "ablast")
    run("thread_dequeue_limit", r"""
        use threads;
        use Thread::Queue;
        my $q = Thread::Queue->new("x");
        $q->limit() = 1;
        my ($a, $b) = $q->dequeue(2);
    """, "", want_code=2)
    run("thread_queue_end", r"""
        use threads;
        use Thread::Queue;
        sub send {
            my ($q) = @_;
            $q->enqueue("foo", "bar");
            $q->end();
            return 1;
        }
        my $q = Thread::Queue->new();
        my $producer = threads->create("send", $q);
        my ($a, $b, $c) = $q->dequeue(3);
        print $a, $b, defined($c), defined($q->dequeue()), $producer->join();
        my $out = Thread::Queue->new("x", "y");
        $out->end();
        while (my $s = $out->dequeue()) { print $s; }
    """, "foobar001xy")
    run("thread_queue_closed", r"""
        use threads;
        use Thread::Queue;
        my $q = Thread::Queue->new();
        $q->end();
        $q->enqueue(1);
    """, "", want_code=2)
    run("thread_empty", 'use threads; sub zero { return 0; } my $t=threads->create("zero"); print $t->join();', "0")
    run("thread_append", r"""
        use threads;
        sub suffix { my ($s) = @_; $s .= "child"; return $s; }
        my $s = "initial";
        $s .= ":";
        $s .= "x";
        my $worker = threads->create("suffix", $s);
        $s .= "parent";
        print $worker->join(), " ", $s;
    """, "initial:xchild initial:xparent")
    returned = write(tmp, "returned.pl", r"""
        use threads;
        sub combine { my ($s) = @_; return $s . $s; }
        sub shorten { my ($s) = @_; chomp($s); return $s; }
        my $line = <STDIN>;
        my $worker = threads->create("combine", $line);
        my $value = $worker->join();
        my $second = threads->create("shorten", $value);
        my $short = $second->join();
        print length($value), " ", length($short), " ", $short;
    """)
    data = "x" * 8192 + "\0y\n"
    streams(returned, data, f"{len(data)*2} {len(data)*2-1} " + data + data[:-1], "")
    big = write(tmp, "big.txt", "a" * 140000 + "x\nx\n")
    small = write(tmp, "small.txt", "x")
    run("thread_lines", f'''
        use threads;
        sub count_lines {{
            my ($p, @paths) = @_;
            my $n = 0;
            for my $path (@paths) {{
                open my $fh, "<", $path or die "open";
                while (my $line = <$fh>) {{ if ($line =~ /$p/) {{ $n++; }} }}
                close $fh;
            }}
            return $n;
        }}
        my $a = threads->create("count_lines", "x$", "{big}", "{small}");
        my $b = threads->create("count_lines", "^a+", "{small}", "{big}");
        print $a->join(), " ", $b->join();
    ''', "3 1")
    # Share immutable patterns across a batch, but keep the original
    # case flags and honor parameter reassignment inside a worker.
    run("thread_patterns", f'''
        use threads;
        sub scan {{
            my ($path, $p, $change) = @_;
            if ($change) {{ $p = "^a+"; }}
            open INPUT, "<", $path or die "open";
            my $n = 0;
            while (my $line = <INPUT>) {{ if ($line =~ /$p/) {{ $n++; }} }}
            close INPUT;
            return $n;
        }}
        sub fold {{
            my ($path, $p) = @_;
            open INPUT, "<", $path or die "open";
            my $n = 0;
            while (my $line = <INPUT>) {{ if ($line =~ /$p/i) {{ $n++; }} }}
            close INPUT;
            return $n;
        }}
        my $pattern = "X$";
        my $a = threads->create("scan", "{big}", $pattern, 0);
        my $b = threads->create("fold", "{big}", $pattern);
        my $c = threads->create("scan", "{big}", $pattern, 1);
        my $d = threads->create("scan", "{small}", $pattern, 0);
        print $b->join(), $d->join(), $a->join(), $c->join();
        my $e = threads->create("fold", "{small}", $pattern);
        print $e->join();
        my $f = threads->create("scan", "{big}", "x$", 0);
        print $f->join();
    ''', "200112")

    generated = Path(tmp) / "mpl_dfa.inc"
    subprocess.run([sys.executable, ROOT / "tools/gen_core_unit.py", generated,
                    ROOT / "src/frontend/re_dfa.h"], check=True)
    assert generated.read_bytes() == (ROOT / "src/frontend/cfperl/mpl_dfa.inc").read_bytes()
    count += 1
    generated = Path(tmp) / "mpl_record_ranges.inc"
    subprocess.run([sys.executable, ROOT / "tools/gen_core_unit.py", generated,
                    ROOT / "src/frontend/record_ranges.h"], check=True)
    assert generated.read_bytes() == (ROOT / "src/frontend/cfperl/mpl_record_ranges.inc").read_bytes()
    count += 1
    run("scalar_regex", r"""
        my @patterns = ("foo", "^foo", "a[0-9]+$", "(x|foo)", "foo");
        for my $p (@patterns) {
            print "x" if "Foo" =~ /$p/i;
            print "y" if "ba12" !~ /$p/;
        }
        print index("abc", "bc"), index("abc", "d");
    """, "xyxyxyxy1-1")
    run("command_lines", r"""
        my @lines = `printf 'one\\ntwo\\nlast'`;
        print join(":", @lines), " ", $?;
    """, "one\n:two\n:last 0")
    binary = Path(tmp) / "binary"
    binary.write_bytes(b"hello\0world")
    link = Path(tmp) / "symlink"
    link.symlink_to(binary)
    run("file_tests", f'''
        print "d" if -d "{tmp}";
        print "f" if -f "{binary}";
        print "b" if -B "{binary}";
        print "l" if -l "{link}";
    ''', "dfbl")

    run("binary_handle", f'''
        open DATAFILE, "<", "{binary}" or die "open";
        print "b" if -B DATAFILE;
        my $buf;
        my $n = read(DATAFILE, $buf, 5);
        print $buf;
        close DATAFILE;
    ''', "bhello")
    literal_scan = write(tmp, "literal_scan.pl", r"""
        my $pat = "needle";
        my $hits = 0;
        while (my $s = <STDIN>) { if ($s =~ /$pat/) { $hits++; } }
        print $hits;
    """)
    streams(literal_scan, "needle needle\n" + "x" * 65520 + "needle\nno\nneedle", "3", "")
    streams(literal_scan, "nee\ndle\n", "0", "")
    # Cover all sixteen start offsets, endpoint collisions, and the final
    # partial word. Each record counts only once even with two matches.
    words = "".join("x" * i + "needle needle\n" for i in range(16))
    streams(literal_scan, words + "naaaae" * 100 + "\nneedle", "17", "")

    # Retain exactly one full record per hit, even across block boundaries.
    collect = write(tmp, "collect.pl", r"""
        my $pat = shift @ARGV;
        my @hits = ("first", "second");
        while (my $s = <STDIN>) { if ($s =~ /$pat/) { push @hits, $s; } }
        print join("|", @hits);
    """)
    data = words + "no\n" + "x" * 65535 + "needle\n" + "z" * 130000 + "\nend needle"
    for pattern in ("needle", "(needle|end)", "^(x+|end )needle", "absent"):
        hits = [line for line in data.splitlines(True) if re.search(pattern, line)]
        streams(collect, data, "|".join(["first", "second", *hits]), "", args=[pattern])
    streams(collect, "", "first|second", "", args=["("])
    # A required literal can occur after an alternative or on either
    # side of a repetition. A candidate still needs a full regex match.
    records = "abxcd\nabxxcd\nabcd\nabd\ncd\nno\0abxd\nab\ncdabc\nabcd abcd"
    for pattern in ("ab(x)?cd", "abx+cd", "(ab|xy)cd", "(ab|xx)*cd", "ab(cd|d)$",
                    "ab.*d", "ab(cd)?", "ab|cd", r"ab\n", "a(bc)+d"):
        hits = [line for line in records.splitlines(True) if re.search(pattern, line)]
        streams(collect, records, "|".join(["first", "second", *hits]), "", args=[pattern])
    branches = "malloc (\ncalloc(\nrealloc(\nfree(\nloc\nfr\nma\nab\nac\nx\nxy\nx\0ab\ny\n"
    for pattern in ("(malloc|calloc|realloc|free) *[(]", "(ab|xy)", "(ab|x)y?", "(ab|ac|xy)",
                    "(ab|xy)+$", "(a(b|c)|xy)", "(ab?|xy)q?", "(ab|xy)?", "(ab|xy|zz|cd|ac)"):
        hits = [line for line in branches.splitlines(True) if re.search(pattern, line)]
        streams(collect, branches, "|".join(["first", "second", *hits]), "", args=[pattern])
    # The scanner switches to ordinary records when almost every line
    # has the key. Keep the match on either side of the switch.
    dense = " #if\n" * 10 + "miss\n #skip\n #if\n" * 50 + "#else"
    for pattern in ("^ *#(if|else)", " *#(if|else)", "(if|else)$"):
        hits = [line for line in dense.splitlines(True) if re.search(pattern, line)]
        streams(collect, dense, "|".join(["first", "second", *hits]), "", args=[pattern])
    # A mismatch may restart, preserve a partial prefix or land in
    # an accepting state that still needs a final LF or EOF.
    retry = "abaXabab\nababa\nabaaaaab\nabaa\0aba\nabax\nabaa\nxaaba"
    for pattern in ("ab[ax]b", "a[ab]a$", "a(ba|ab)$", "a+b[ab]", "a[ab]+a$"):
        hits = [line for line in retry.splitlines(True) if re.search(pattern, line)]
        streams(collect, retry, "|".join(["first", "second", *hits]), "", args=[pattern])
    fields = "id=8\nms=80\nabcdefghijk ms=98\nms=1\nms=\nms=90\nabcdefghijk ms=80"
    for pattern in ("ms=[89][0-9]", "abcdefghijk.*ms=[89]", "ms=[89]?", r"ms=[8\n]", "ms=[189]"):
        hits = [line for line in fields.splitlines(True) if re.search(pattern, line)]
        streams(collect, fields, "|".join(["first", "second", *hits]), "", args=[pattern])
    # Prefix pairs can straddle records or match the wrong middle bytes.
    # Verify complete records, including the skipped prefix on output.
    notes = "T\nDO: miss\nTxDO: TODO: kept\n" + "x" * 66000 + "FIXME: kept\n"
    notes += "y" * 100 + "HACK: kept\n" + "z" * 32 + "XXX: kept"
    for pattern in ("(TODO|FIXME)[: ]", "(TODO|FIXME).*kept$",
                    "(TODO|FIXME|HACK)[: ]", "(TODO|FIXME|HACK|XXX)[: ]", "(TODO|FIXME|HACK|XXX).*kept$"):
        hits = [line for line in notes.splitlines(True) if re.search(pattern, line)]
        streams(collect, notes, "|".join(["first", "second", *hits]), "", args=[pattern])
    collect_constant = write(tmp, "collect_constant.pl", r"""
        my @hits;
        while (<STDIN>) { if (/ok/) { push @hits, $_; } }
        print join("|", @hits), defined($_);
    """)
    streams(collect_constant, "ok ok\nno\nok", "ok ok\n|ok0", "")
    collect_inverse = write(tmp, "collect_inverse.pl", r"""
        my @hits;
        while (my $s = <STDIN>) { if ($s !~ /^skip$/i) { push @hits, $s; } }
        print join("|", @hits);
    """)
    streams(collect_inverse, "SKIP\n\nkept\nskip\n0", "\n|kept\n|0", "")
    collect_other = write(tmp, "collect_other.pl", r"""
        my @hits;
        my $other = "other";
        while (my $s = <STDIN>) { if ($s =~ /x/) { push @hits, $other; } }
        print join("|", @hits);
    """)
    streams(collect_other, "x\nx", "other|other", "")
    # Private arrays can be built directly in the return string. Inspecting
    # an element or keeping a second use of the array requires ordinary push.
    for extra, before in (("", ""), ("print $out[1];", "hit"), ('push @out, "!";', "")):
        formatted = write(tmp, "formatted.pl", r"""
            sub lines {
                my $prefix = ">";
                my @out;
                while (my $s = <STDIN>) {
                    if ($s =~ /hit/) { chomp($s); push @out, $prefix, $s, "\n"; }
                }
                EXTRA
                return join("", @out);
            }
            print lines();
        """.replace("EXTRA", extra))
        after = "!" if extra.startswith("push") else ""
        streams(formatted, "hit\nmiss\nhit\0again", before + ">hit\n>hit\0again\n" + after, "")

    # Streaming print preserves the hit counter and final line number.
    # A changing prefix cannot be hoisted out of the scan.
    printed = write(tmp, "printed.pl", r"""
        my $file = shift @ARGV;
        my $prefix = ">";
        my $count = 7;
        open INPUT, "<", $file or die "open";
        my $line = 0;
        while (my $s = <INPUT>) {
            $line++;
            if ($s =~ /hit/) { chomp($s); print $prefix, $line, ":", $s, "\n"; $count++; }
        }
        close INPUT;
        print $line, "/", $count, "\n";
        open INPUT, "<", $file or die "open";
        while (my $s = <INPUT>) {
            if ($s =~ /hit/) { chomp($s); print $count, $s, "\n"; $count++; }
        }
        close INPUT;
    """)
    data = write(tmp, "printed.txt", "hit\nmiss\nhit\0again\nmiss")
    streams(printed, "", ">1:hit\n>3:hit\0again\n4/9\n9hit\n10hit\0again\n", "", args=[data])

    # The threshold belongs to the Perl program. Exact fills, crossings
    # and the last partial chunk must be distinct observable messages.
    chunked = write(tmp, "chunked.pl", r"""
        use threads;
        use Thread::Queue;
        my $sink = Thread::Queue->new();
        my $prefix = ":";
        for my $file (@ARGV) {
            my $buf = "";
            open INPUT, "<", $file or die "open";
            while (my $s = <INPUT>) {
                if ($s =~ /x/) {
                    chomp($s);
                    $buf .= $prefix . $s . "\n";
                    if (length($buf) >= 6) { $sink->enqueue($buf); $buf = ""; }
                }
            }
            close INPUT;
            if (length($buf)) { $sink->enqueue($buf); }
        }
        while (my $item = $sink->dequeue_nb()) { print "|", $item; }
    """)
    data = write(tmp, "chunked.txt", "x\nx\nmiss\nx\nxx\nxxxxxxx\nx")
    streams(chunked, "", "|:x\n:x\n|:x\n:xx\n|:xxxxxxx\n|:x\n", "", args=[data])

    # Reuse a single scalar-pattern site across fast paths and fallbacks.
    # The 32nd mask bit is usable, while the 33rd requires the DFA.
    alternatives = write(tmp, "alternatives.pl", r"""
        my $file = shift @ARGV;
        for my $pat (@ARGV) {
            open my $fh, "<", $file or die "open";
            my $n = 2;
            while (my $s = <$fh>) { if ($s =~ /$pat/i) { $n++; } }
            close $fh;
            print $n, " ";
        }
    """)
    records = "ABc abc\nabc\nDEF\nabcDEF\na\nb\n" + "z" * 32 + "\nfoo;\n\nbar "
    patterns = ["(abc|def)", "^abc", "(foo|bar)[ ;]", "(ab|de)f?", "abc|", r"(a\nb|def)",
                "z" * 31 + "|x", "z" * 32 + "|x", "(a|b)+", "(abc|def)"]
    expected = "".join(str(2 + sum(bool(re.search(pat, line, re.I))
                                  for line in records.splitlines(True))) + " " for pat in patterns)
    streams(alternatives, "", expected, "", args=[write(tmp, "records", records), *patterns])

    # A partial read makes the file position observable and must keep stdio.
    partial = write(tmp, "partial.pl", r"""
        my $file = shift @ARGV;
        open INPUT, "<", $file or die "open";
        my $buf;
        read(INPUT, $buf, 3);
        my $n = 0;
        while (my $s = <INPUT>) { if ($s =~ /abc/) { $n++; } }
        close INPUT;
        print $buf, " ", $n;
    """)
    streams(partial, "", "abc 1", "", args=[write(tmp, "partial", "abc\nabc")])
    r = compiler("--size-report", "--emit-only", partial)
    assert r.returncode == 0 and "read_block" not in r.stderr + r.stdout, r
    count += 1

    # Constant expressions use the block reader without a runtime regex compiler.
    literal_count = write(tmp, "literal_count.pl", r"""
        my $n = 0;
        while (my $s = <STDIN>) { if ($s =~ /a\.b/) { $n++; } }
        print $n;
    """)
    streams(literal_count, "a.ba.b\nx\0a.b\na.b\0x\na.\nb\na.b", "4", "")
    streams(literal_count, "a.ba.b\n" + "x" * 65528 + "a.b\na.b", "3", "")
    constant_count = write(tmp, "constant_count.pl", r"""
        my $n = 1;
        while (my $s = <STDIN>) { if ($s !~ /^(foo|bar)$/i) { ++$n; } }
        print $n;
    """)
    streams(constant_count, "Foo\nbar\n\n" + "z" * 180000 + "\nfoo", "3", "")
    topic_count = write(tmp, "topic_count.pl", r"""
        my $n = 0;
        $_ = "old";
        while (<STDIN>) { if (/ok\n$/) { $n++; } }
        print $n, " ", defined($_);
    """)
    streams(topic_count, "", "0 0", "")
    streams(topic_count, "ok\nno\nok\nok", "2 0", "")
    for source in (literal_count, constant_count, topic_count):
        result = compiler("--size-report", "--emit-only", source)
        report = result.stderr + result.stdout
        assert result.returncode == 0 and "count_lines" in report and "cf_re_compile" not in report, report
        count += 1
    topic_alias = write(tmp, "topic_alias.pl", r"""
        my $n = 0;
        while (<STDIN>) { if (/$n/) { $n++; } }
        print $n;
    """)
    streams(topic_alias, "0\n1\n2\n0", "3", "")

    run("cached_file_tests", f'''
        print "d" if !-l "{tmp}" && -d _;
        print "f" if !-l "{binary}" && -f _;
        print "l" if -l "{link}" && !-f _;
        print "m" if !-l "{tmp}/absent" && !-f _ && !-d _;
    ''', "dflm")
    # A same-named entry under a different parent needs its own lstat.
    other = Path(tmp) / "other-parent"
    other.mkdir()
    (other / "text").symlink_to(corpus / "text")
    run("different_parent", f'''
        opendir my $dh, "{corpus}" or die "opendir";
        while (my $name = readdir($dh)) {{
            if ($name ne "text") {{ next; }}
            my $path = "{other}/" . $name;
            if (-l $path) {{ print "link"; }}
            if (-f _) {{ print "file"; }}
        }}
        closedir $dh;
    ''', "link")

    scan = write(tmp, "scan.pl", r"""
        my $n = 10;
        my $pat = "end$";
        while (my $s = <STDIN>) { if ($s =~ /$pat/) { $n++; } }
        print $n;
    """)
    streams(scan, "", "10", "")
    streams(scan, "x" * 65532 + "end\n" + "x" * 65534 + "end\n" +
            "x" * 180000 + "end\nmiss\nend", "14", "")
    inverse = write(tmp, "inverse.pl", r"""
        my $n = 0;
        my $pat = "^(foo|bar)$";
        while (my $s = <STDIN>) { if ($s !~ /$pat/i) { ++$n; } }
        print $n;
    """)
    streams(inverse, "FOO\nbar\n\nx\nfoo", "2", "")
    alias = write(tmp, "alias.pl", r"""
        my $n = 0;
        while (my $s = <STDIN>) { if ($s =~ /$n/) { $n++; } }
        print $n;
    """)
    streams(alias, "0\n1\n2\n0", "3", "")

    regex = write(tmp, "regex.pl", r"""
        while (<STDIN>) {
            print $_ if /^(err(or)?|warn):\s+[a-z_]+\/\d+$/i && $_ !~ /ignore/;
        }
    """)
    streams(regex, "ERR: a/2\nwarn: ignore/3\nxerr: a/2\nerror: Ab_/42", "ERR: a/2\nerror: Ab_/42", "")
    run("regex_anchors", r"""
        print "a" if "abc" =~ /^ab/ && "abc" !~ /^bc/;
        print "b" if "abc\n" =~ /bc$/ && "a" !~ /bc$/ && "abc\n\n" !~ /bc$/;
        print "c" if "abc" =~ /^abc$/ && "abc\n" =~ /^abc$/ && "abcd" !~ /^abc$/;
        print "d" if "" =~ /^$/ && "\n" =~ /^$/ && "abc" !~ /^$/;
        print "e" if "a.b" =~ /^a\.b$/ && "abc" !~ /^a\.b$/;
    """, "abcde")
    run("regex_ops", r"""
        my $x = "aababc";
        print "a" if $x =~ /(ab)+c$/;
        print "b" if $x !~ /^b/ && $x =~ /[^0-9]+/;
        print "c" if "" =~ /^a*$/ && "a\n" =~ /^.$/;
        print "d" if "ababc" =~ /^(?:ab)*c$/ && "ab" !~ /^(?:ab)*c$/;
        print "e" if "x.y" =~ /\w\.\D/ && "abc" =~ /b/;
        print "f" if "42" =~ /^\d+$/ && "42\n\n" !~ /^\d+$/;
        print "g" if 12 / 3 == 4;
    """, "abcdefg")
    run("regex_escaped_literals", r"""
        print "a" if "a/b" =~ /a\/b/ && "abc" !~ /a\.c/;
        print "b" if "src/.git" =~ /\/\./ && ".git" =~ /^\./;
        print "c" if "foo.c\n" =~ /\.c$/ && ".c\n\n" !~ /\.c$/;
        print "d" if "1\$" =~ /\$$/ && "\$2" =~ /^\$/;
        my $pat = '\.c$';
        print "e" if "foo.c\n" =~ /$pat/ && "fooac" !~ /$pat/;
        print "f" if "x\n" =~ /x\n$/ && "x" !~ /x\n$/;
    """, "abcdef")
    run("regex_first_byte", r"""
        print "a" if "xxaaab" =~ /aa[b]/ && "xxaab" =~ /(aaa|aa)b/;
        print "b" if "xB" =~ /a?b/i && "b" =~ /(ab)*b/;
        print "c" if "xa" !~ /^a+/ && "x\n" =~ /\n$/;
        print "d" if "" =~ /a*$/ && "x" =~ /(a|)$/;
        my $pat = "a(bc|b)+";
        print "e" if "xxaab" =~ /$pat/ && "aaa" !~ /$pat/;
    """, "abcde")
    first = write(tmp, "regex_first_span.pl", r"""
        my $pat = "a(bc|b)+";
        my $n = 0;
        while (my $s = <STDIN>) { if ($s =~ /$pat/) { $n++; } }
        print $n;
    """)
    streams(first, "\na\n" + "x" * 80000 + "aab\nxab", "2", "")
    run("regex_offsets", r"""
        print "a" if "xxabcdefghijklmnopZ" =~ /abcdefghijklmnop[A-Z]+/;
        print "b" if "xxabcdefghijklmnoZ" !~ /abcdefghijklmnop[A-Z]+/;
        print "c" if "aabbbc123" =~ /(ab+c|xyz)\d+/ && "xxy" !~ /(ab+c|xyz)\d+/;
        print "d" if "" =~ /(a|b)*/ && "x" =~ /b?/;
    """, "abcd")
    run("regex_alternatives", r"""
        print "a" if "rebreak;" =~ /(return|break|continue)[ ;]/;
        print "b" if "atereturn" !~ /(return|break|continue)[ ;]/;
        print "c" if "aAaB2" =~ /(aab|xyz)\d/i && "aab" !~ /(aab|xyz)\d/i;
        print "d" if "xhello" =~ /(hello|world)/ && "aa" !~ /(ab|bc)/;
        print "e" if "1234567890123456" =~ /(abcdefghijklmnop|1234567890123456)/;
        print "f" if "12345678901234567" =~ /(abcdefghijklmnop|12345678901234567)/;
    """, "abcdef")
    run("regex_accept", r"""
        my $pat = "([ab]|a[ab][ab][ab][ab][ab][ab][ab][ab])";
        print "a" if "ab" =~ /([ab]|a[ab][ab][ab][ab][ab][ab][ab][ab])/;
        print "b" if "xxb" =~ /$pat/ && "xx" !~ /$pat/;
        print "c" if "" =~ /(a[ab][ab][ab][ab][ab][ab][ab][ab])?/;
        print "d" if "ab" =~ /^(a|ab)$/ && "ax" !~ /^(a|ab)$/;
    """, "abcd")
    for pattern in ("[z-a]", "[abc", "a**", "(abc", r"\1", "a" * 64 + "+", "(a|b)*a" + "." * 9):
        r = compiler("--lang=cfperl", "-e", f'print "x" if "abc" =~ /{pattern}/;')
        assert r.returncode != 0 and "invalid regex" in r.stderr, (pattern, r)
        count += 1

    echo = write(tmp, "echo.pl", 'while (<STDIN>) { print "hit " if (/win/); print "echo " . $_; }')
    long_line = "a" * 8192
    streams(echo, "win\n" + long_line, "hit echo win\necho " + long_line, "")
    scripts = sorted(examples.glob("*.pl"))
    listing = "".join(f"{p.name} {len(p.read_bytes().splitlines())} {p.stat().st_size}\n"
                      for p in scripts)
    streams(examples / "files.pl", "", listing,
            f"Bytes read: {sum(p.stat().st_size for p in scripts)}\n", args=(examples,))
    samples = Path(tmp) / "scripts"
    samples.mkdir()
    (samples / "dir.pl").mkdir()
    write(samples, "ignored.txt", "skip\n")
    write(samples, "empty.pl", "")
    write(samples, "two words.pl", "first\nlast")
    streams(examples / "files.pl", "", "empty.pl 0 0\ntwo words.pl 2 10\n",
            "Bytes read: 10\n", args=(samples,))
    path = Path(tmp) / "data.txt"
    copy = write(tmp, "files.pl", f'my $path = "{path}";'
                 'open my $out, ">", $path; print {$out} "one\\n"; close $out;'
                 'open my $more, ">>", $path; print $more "two"; close $more;'
                 'open my $in, "<", $path; while (<$in>) { print $_; } close $in;')
    streams(copy, "", "one\ntwo", "")
    missing = write(tmp, "missing.pl", f'open my $in, "<", "{path}.missing" or die "missing\\n";')
    streams(missing, "", "", "missing\n", 1)

    entries = Path(tmp) / "entries"
    entries.mkdir()
    for name in ("0", ".hidden", "two words", "99%"):
        (entries / name).touch()
    listing = write(tmp, "directory.pl", r"""
        opendir my $dir, "." or die "open failed\n";
        while (my $name = readdir($dir)) { print $name, "\n"; }
        closedir $dir;
    """)
    exe = Path(tmp) / "directory"
    r = compiler("--exe", "-o", exe, listing)
    assert r.returncode == 0, r.stderr
    for cmd in ([CFABRIC, listing], [exe]):
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=entries, timeout=10)
        assert r.returncode == 0 and not r.stderr, r
        assert sorted(r.stdout.splitlines()) == sorted([".", "..", *os.listdir(entries)]), r
        count += 1
    bad_dir = write(tmp, "bad_dir.pl", f'opendir my $d, "{path}" or die "not a directory\\n";')
    streams(bad_dir, "", "", "not a directory\n", 1)

    # Reuse the backend suites' DOS boot sector, CP/M and CPU runners.
    backend = ROOT / "tests/backends"
    sys.path.insert(0, str(backend / "dos32"))
    from test_console_images import emulators
    verify = emulators(Path(tmp))
    runners = {}
    for arch, name in (("6502", "m6502"), ("pdp11", "pdp11")):
        runner = Path(tmp) / (name + "_run")
        subprocess.run([os.environ.get("CC", "cc"), "-O2", backend / arch / (name + "_run.c"),
                        "-o", runner], check=True)
        runners[arch] = runner
    for arch, ext in (("i386-dos", "exe"), ("8086", "com"), ("z80", "com"),
                      ("pdp11", "bin"), ("6502", "bin")):
        image = Path(tmp) / ("program." + ext)
        target = "--target=i386-dos" if arch == "i386-dos" else "--arch=" + arch
        ending = b"\r" if arch == "6502" else b"\r\n"
        for name, text in (("hello", "Hello, world!\n"), ("math", math_output)):
            output = text.encode().replace(b"\n", ending)
            r = compiler(target, "-o", image, examples / (name + ".pl"))
            assert r.returncode == 0, (arch, name, r.stderr)
            if arch in runners:
                r = subprocess.run([runners[arch], image], capture_output=True, timeout=10)
                assert r.returncode == 0 and r.stdout == output, (arch, name, r)
            else:
                data = image.read_bytes()
                if arch == "i386-dos":
                    assert data.startswith(b"MZ")
                    if name == "hello":
                        assert len(data) == 512 and data.rstrip(b"\0").endswith(output + b"$")
                verify(arch, data, output, 0)
            count += 1

    streams(examples / "shell.pl", "", "direct\nCaptured: captured\n", "")
    lengths = write(tmp, "lengths.pl", r"""
        my @a = (0, 10, -123, "a\0b", undef);
        for my $v (@a) { print length($v), length("[" . $v . "]"), " "; }
        my $n = 9;
        if (length("" . $n++)) { print $n; }
        print length(undef . "");
    """)
    streams(lengths, "", "13 24 46 35 02 100", "")
    flags = write(tmp, "flags.pl", r"""
        my $enabled = "yes";
        my $changed = 0;
        while (my $line = <STDIN>) {
            my $local = $enabled ? $line =~ /^a/ : 0;
            if ($enabled && $local) { print "a"; }
            if ($changed) { print "b"; }
            if (!$changed) { $changed = 1; }
        }
    """)
    streams(flags, "a\nb\na\n", "abab", "")
    line_types = write(tmp, "line_types.pl", r"""
        my $pat = "a";
        while (my $line = <STDIN>) {
            if (defined($line) && length($line) && $line =~ /$pat/) {
                print index($line, "a"), $line eq "a", $line =~ /^a/;
            }
        }
        if (defined($line)) { print "leaked"; }
    """)
    streams(line_types, "ba\na", "100011", "")
    changed_line = write(tmp, "changed_line.pl", r"""
        while (my $line = <STDIN>) {
            $line = 42;
            print length($line), index($line, "2"), $line =~ /^4/;
        }
    """)
    streams(changed_line, "a\n", "211", "")
    counters = write(tmp, "counters.pl", r"""
        my @a = ("a", "b", "c");
        my $i = 0;
        while ($i < scalar @a) {
            print $a[$i];
            $i++;
            if ($i == 2) { last; }
        }
        print $i;
        my $j = 2;
        while ($j >= 0) { print $j; $j--; }
        print $j;
        my $k = 0;
        while ($k < 3) { $k++; $k++; }
        print $k;
        my $x = 0;
        while ($x < 4) { $x++; if ($x == 2) { $x = "3.5"; } }
        print $x;
        my $limit = 1073741823;
        while ($limit <= 1073741823) { $limit++; }
        print " ", $limit;
    """)
    streams(counters, "", "ab2210-144.5 1073741824", "")
    predicates = write(tmp, "predicates.pl", r"""
        my @a = ("0", "abc");
        my $pattern = "^a";
        my $n = 0;
        if (scalar @a && !$a[0] && $a[1] =~ /$pattern/ && ++$n) { print "yes"; }
        if (!defined($a[2]) || ++$n) { print $n; }
        print $a[1] !~ /$pattern/, $a[1] =~ /$pattern/;
        my $v = $a[0] || $a[1];
        print $v, length($v) ? "!" : "?";
    """)
    streams(predicates, "", "yes101abc!", "")
    resizing = write(tmp, "resizing.pl", r"""
        my @items = (1, 2, 3, 4);
        for my $item (@items) {
            print $item;
            if ($item == 1) { push @items, 5, 6; }
            if ($item == 5) { pop @items; }
        }
        print ":", @items;
    """)
    streams(resizing, "", "12345:12345", "")
    numbers = write(tmp, "dynamic_numbers.pl", r"""
        my %h = (n => 0);
        my @a = ("abc", "def");
        print index($a[0], "z") < 0, length($a[1]) == 3, (scalar @a) >= 2, "\n";
        print unpack("N", "") == 0, defined(unpack("N", "")), "\n";
        print $h{n}++ == 0, $h{n}, "\n";
        my $n = 1073741823;
        print ++$n, " ", --$n, "\n";
        $n = -1073741824;
        print --$n, " ", ++$n, "\n";
        $n = "2.5";
        print $n++, " ", $n, " ", $n > 3, "\n";
    """)
    streams(numbers, "", "111\n10\n11\n1073741824 1073741823\n-1073741825 -1073741824\n2.5 3.5 1\n", "")
    mixed = write(tmp, "mixed.pl", r"""
        my %h = (a => 1, b => "hello");
        my @a = (1, "two", 3);
        push @a, "four", 5;
        unshift @a, 0;
        print join(" ", @a), "\n";
        my $v = $h{b};
        print $v, "\n";
        $v = $h{a} + 1.5;
        print $v, "\n";
        $h{a} += 3;
        $a[7] = "last";
        print $a[-1], " ", $h{a}, " ", scalar @a, "\n";
        print delete($h{b}), " ";
        print "gone\n" unless exists $h{b};
        my $i = 0;
        while ($i < 300) {
            $h{$i} = $i + 1;
            $i++;
        }
        print scalar(keys %h), " ", $h{127}, "\n";
    """)
    streams(mixed, "", "0 1 two 3 four 5\nhello\n2.5\nlast 4 8\nhello gone\n301 128\n", "")
    unique = write(tmp, "unique.pl", r"""
        my %seen;
        while (<STDIN>) { chomp; print $_, "\n" unless $seen{$_}++; }
    """)
    streams(unique, "hi\nhi\n" + long_line + "\n0", "hi\n" + long_line + "\n0\n", "")
    run("coerce", 'my $x="7"; if (0) { $x=42; } print $x, " ", $x+3; $x=9; print $x;', "7 109")
    run("list_sub", 'sub twice { my ($x)=@_; return $x . $x; }'
        'my @a=("hi",2); for (@a) { print twice($_); }', "hihi22")
    run("list_ops", 'my @a=(1,2,"three"); print shift @a, " ", pop @a, " ", @a;', "1 three 2")
    lines = write(tmp, "lines.pl", 'my @lines = <STDIN>; print join("|", @lines);')
    streams(lines, "a\nb\n0", "a\n|b\n|0", "")
    names = write(tmp, "names.pl", f'opendir my $dir, "{entries}";'
                  'my @names = readdir($dir); closedir $dir; print join("|", sort @names);')
    streams(names, "", "|".join(sorted([".", "..", *os.listdir(entries)])), "")
    by_name = write(tmp, "byname.pl", f'opendir my $dir, "{entries}"; my %seen;'
                    'while (my $name = readdir($dir)) { $seen{$name}++; }'
                    'closedir $dir; print join("|", sort keys %seen);')
    streams(by_name, "", "|".join(sorted([".", "..", *os.listdir(entries)])), "")
    # The chosen arm writes both x and the expression result from one increment.
    guards = write(tmp, "guards.pl", 'my $x=0; my $a=0 && ++$x; my $b=7 || ++$x;'
                   'my $c=$b ? ++$x : ++$x; print $a, $b, $c, $x;')
    streams(guards, "", "0711", "")
    streams(examples / "objects.pl", "", "Counter 13\nDoubleCounter 16\n", "")
    objects = write(tmp, "alias.pl", r"""
        package Geometry::Point;
        sub new { my $class = shift; bless { x => shift, y => shift }, $class }
        sub x { $_[0]->{x} }
        sub y { $_[0]->{y} }
        package Pixel;
        our @ISA = ('Geometry::Point');
        package main;
        my $a = Pixel->new(3, 4);
        my $b = $a;
        my $c = Pixel->new(10, 11);
        $b->{x}++;
        print $a->x, " ", $a->y, " ", $c->x(), " ", $b->isa('Geometry::Point'), "\n";
    """)
    streams(objects, "", "4 4 10 1\n", "")
    named = write(tmp, "named.pl", r"""
        package Thing;
        sub new { my ($class, %args) = @_; bless {name => $args{name}}, $class }
        sub name { $_[0]->{name} }
        package main;
        my $a = Thing->new(name => "Hello");
        print $a->name, " ", ref($a), "\n";
        print exists($a->{name}), " ", delete($a->{name}), "\n";
    """)
    streams(named, "", "Hello Thing\n1 Hello\n", "")
    missing_method = write(tmp, "missing_method.pl",
                           'package Foo; sub new {bless {}, shift} package main; Foo->new()->missing();')
    streams(missing_method, "", "", "Unknown method missing for Foo\n", 255)
    interp = write(tmp, "interp.pl", r"""
        package Point;
        sub new { my ($class,$x,$y)=@_; bless { x => $x, y => $y }, $class }
        sub name { my ($self) = @_; return "($self->{x},$self->{y})"; }
        package main;
        my $a = Point->new(5,6);
        my $s = $a->name;
        print "\$s = ${s}!\n", '$s', "\n";
    """)
    streams(interp, "", "$s = (5,6)!\n$s\n", "")
    run("interpolate", 'my $a=123; print "hi $a\\n";', "hi 123\n")
    run("number_length", 'my $a=-420; print length($a), length(0), length(17);', "412")
    streams(write(tmp, "eof.pl", 'my $s=<STDIN>; print length($s);'), "", "0", "")
    grow = write(tmp, "grow.pl", r"""
        my @a;
        my @b;
        my $empty = pop @a;
        my $i = 0;
        while ($i < 5000) { push @a, $i; push @b, $i + 1; $i++; }
        print scalar @a, " ", pop @a, " ", pop @b;
    """)
    streams(grow, "", "5000 4999 5000", "")
    run("pod", "=head1 Hidden\n\nillegal code!\n\n=cut\nprint 7;\n__DATA__\n!?", "7")
    run("native_pod", "=begin cfabric\n\nprint 8;\n\n=end cfabric\n\n=cut\nprint 9;", "89")
    streams(examples / "extern.pl", "", "directory opened\nLength: 16\nDecimal point: .\n", "")
    streams(examples / "pipe.pl", "", "direct\ncaptured\nBytes: 8\n", "")
    # Link a real C shim, including small signed and unsigned return values.
    shim = write(tmp, "shim.c", """
        signed char small(signed char x) { return x; }
        unsigned short medium(unsigned short x) { return x; }
        long long pair(long long a, long long b) { return a + b; }
        char *echo_string(char *s) { return s; }
        void touch(void) {}
        struct Record { signed char flag; int count; const char *name; char code[5]; };
        static struct Record row = {-5, 37, "test", "ABCD"};
        struct Record *record(void) { return &row; }
        struct Record *missing_record(void) { return 0; }
        int total(struct Record *p) { return p->flag + p->count; }
    """)
    caller = write(tmp, "shim.pl", """
        extern sub small($x: i8) -> i8;
        extern sub medium($x: u16) -> u16;
        extern sub pair($a: i64, $b: i64) -> i64;
        extern sub echo_string($s: str) -> str;
        extern sub touch() -> void;
        extern struct Record { flag: i8; count: i32; name: str; code: str[5]; }
        extern sub record() -> ptr<Record>;
        extern sub missing_record() -> ptr<Record>;
        my $nil = missing_record();
        if ($nil && $nil->count) { die "bad guard"; }
        extern sub total($p: ptr<Record>) -> i32;
        touch();
        my $row = record();
        print $row->flag, " ", $row->{count}, " ", $row->name, " ", $row->code, " ", total($row), " ";
        print small(255), " ", medium(-1), " ", pair(20,22), " ", echo_string("ok");
    """)
    obj = Path(tmp) / "shim.o"
    exe = Path(tmp) / "shim"
    r = compiler("-c", "-o", obj, caller)
    assert r.returncode == 0, r.stderr
    subprocess.run([os.environ.get("CC", "cc"), shim, obj, "-o", exe], check=True)
    assert subprocess.check_output([exe], timeout=10) == b"-5 37 test ABCD 32 -1 65535 42 ok"
    count += 1
    write(tmp, "Native.pm", """
        package Native;
        extern sub small($x: i8) -> i8;
        extern sub medium($x: u16) -> u16;
        extern sub echo_string($s: str) -> str;
        extern sub touch() -> void;
        sub new { bless { text => $_[1] }, $_[0] }
        sub show {
            my $self = shift;
            touch();
            print small(255), " ", medium(-1), " ", echo_string($self->{text});
        }
        1;
    """)
    native = write(tmp, "native.pl", 'require "Native.pm"; Native->new("ok")->show();')
    r = compiler("-c", "-o", obj, native)
    assert r.returncode == 0, r.stderr
    subprocess.run([os.environ.get("CC", "cc"), shim, obj, "-o", exe], check=True)
    assert subprocess.check_output([exe], timeout=10) == b"-1 65535 ok"
    count += 1
    for source, needle in [
        ("extern sub f() -> ptr<Absent>;", "unknown extern struct"),
        ("extern struct A { n: i32; } extern sub f() -> ptr<A>; print f()->bad;", "no field"),
        ("extern sub f() -> ptr; print f()->bad;", "requires ptr<Struct>"),
        ("extern sub puts($s: str) -> i32; puts(1);", "expects str"),
        ("extern sub f($x: i32) -> void; f();", "takes 1"),
        ("extern sub f($x: void) -> void;", "invalid extern type"),
        ("extern sub f() -> i32; sub f {return 1;}", "conflicts"),
    ]:
        r = compiler("--lang=cfperl", "-e", source)
        assert r.returncode != 0 and needle in r.stderr, r.stderr
        count += 1

    # Outside the subset: a diagnostic, not a silent wrong answer.
    for name, source, needle in [
        ("bad_hash", 'my %h=("unpaired");', "pairs"),
        ("unknown_fn", "print nosuch(1);\n", "unknown function"),
        ("bad_string", 'print "unterminated;\n', "unterminated"),
    ]:
        path = write(tmp, name + ".pl", source)
        r = compiler(path)
        assert r.returncode != 0, f"{name}: expected failure, got {r.stdout!r}"
        assert needle in r.stderr, f"{name}: {r.stderr!r} missing {needle!r}"
        count += 1

    return count


def main():
    with tempfile.TemporaryDirectory() as tmp:
        n = check_modules(tmp) + check_socket(tmp) + check(tmp)
    print(f"cfperl: {n} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
