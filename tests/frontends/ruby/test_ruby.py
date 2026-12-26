"""Ruby source, native output, diagnostics and embedding. MRI is an optional oracle."""
import ctypes
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
RUBY = shutil.which("ruby")
EXAMPLES = {
    "squares.rb": "Result: 55\n",
    "counter.rb": "Added 2, 4, 6, 8\nTotal: 30\n",
    "fib.rb": "0 1 1 2 3 5 8 13 21 34\n",
}

CASES = [
    ("puts 42", "42\n"),
    ("# comment\nputs 2 + 3 * 4, -2**2, 2**10, 1_234", "14\n-4\n1024\n1234\n"),
    ("puts (1 + 2) * 2", "6\n"),
    ("puts -7/3, -7%3, 7/-3, 7%-3", "-3\n2\n-3\n-2\n"),
    ("puts 10.0 / 4, (1.5 * 2).to_i, 3.to_f, (-2).abs", "2.5\n3\n3.0\n2\n"),
    ("puts 3 << 2, 20 >> 2, 5 & 3, 2 | 4, 5 ^ 3, ~0", "12\n5\n1\n6\n6\n-1\n"),
    ('print "a"; puts "b\\n", "", true, false, nil', "ab\n\ntrue\nfalse\n\n"),
    (r'''puts 'a\nb', "a\tb", "100% #{2+3} #{false} #{nil}!"''', "a\\nb\na\tb\n100% 5 false !\n"),
    ('puts ("ab" + "cd").length, "ab" < "bb", "ok" == "ok"', "4\ntrue\ntrue\n"),
    ('puts "yes" if 0; puts "ok" if ""; puts "no" if nil; puts "hi" unless false', "yes\nok\nhi\n"),
    ('puts false && puts("bad"); puts nil || 7; puts 0 || 9', "false\n7\n0\n"),
    ('def bad; puts "bad"; true; end; a = false; puts a && bad, !a || bad', "false\ntrue\n"),
    ('def id(x); x; end; puts id(3), id("hi"), id(2.5), id(false)', "3\nhi\n2.5\nfalse\n"),
    ('def greet name; "Hello, #{name}"; end; puts greet "Ruby"', "Hello, Ruby\n"),
    ("def fact(n); n <= 1 ? 1 : n * fact(n - 1); end; puts fact(6)", "720\n"),
    ("def sign(x); if x < 0; -1; elsif x > 0; 1; else; 0; end; end; puts sign(-5), sign(0), sign(2)", "-1\n0\n1\n"),
    ("i = 0; s = 0; while i < 10; i += 1; next if i.even?; break if i > 5; s += i; end; puts s", "9\n"),
    ("3.times { |i| break if i == 2; print i }; puts", "01\n"),
    ("x = 3; until x.zero?; print x; x -= 1; end; puts", "321\n"),
    ("i = 10; s = 0; 4.times do |i|; s += i; end; puts i, s", "10\n6\n"),
    ("s = 0; 3.times { |i| 2.times { |j| s += i + j } }; puts s", "9\n"),
    ("s = 0; (3..5).each { |n| s += n }; (5...5).each { s += 1 }; puts s", "12\n"),
    ("a = [1,2,3]; b = a; b[-1] += 5; puts a, a.size, a.sum, [].empty?", "1\n2\n8\n3\n11\ntrue\n"),
    ('puts (-2..2).map { |i| i**2 }.join(","); puts (3..1).map { 42 }.sum', "4,1,0,1,4\n0\n"),
    ('puts [].join("-"), ["a", "b"].join, [1.5, 2.5].sum', "\nab\n4.0\n"),
    ('def tags(xs); xs.map { |i| "id: #{i}" }; end; puts tags([1, 2]).join(" / ")', "id: 1 / id: 2\n"),
    ('h = {a: 1, "b" => "str"}; h[:a] += 1; puts h[:a], h["b"], h.size, :a == "a", :a.to_s', "2\nstr\n2\nfalse\na\n"),
    ('class Box; def initialize(x); @x = x; end; def bump; @x += 1; end; def get; @x; end; end; a = Box.new(5); b = a; b.bump; puts a.get', "6\n"),
    ('def first_even(a); a.each { |n| return n if n.even? }; -1; end; puts first_even([1,4,6]), first_even([1])', "4\n-1\n"),
]

INVALID = [
    ("def f(x)\n x + 1", "expected end"),
    ("puts \"unfinished", "unterminated string"),
    ('puts "bad #{2"', "interpolation"),
    ("puts missing", "unknown method"),
    ("def f(n); n; end; f()", "expects 1 argument"),
    ("break", "require a loop"),
    ("v = 3.times { break }", "iterator result"),
    ("v = (1..3).each { |n| n }", "range as a value"),
    ("x = 0; x = 'a'", "changes static type"),
    ("a = [1, 'x']", "one static type"),
    ("a = [1]; a[0] = false", "element type"),
    ("def f; 1; end; def f; 2; end", "duplicate declaration"),
    ("class A; def initialize; @n = 1 if false; end; end; A.new", "unconditionally"),
    ("class A; def initialize; @n = 1; end; end; A.new; A.new(1)", "expects 0 arguments"),
    ("h = {a: 1}; puts h[:missing]", "unknown field"),
    ("(" * 150 + "1" + ")" * 150, "nesting limit"),
]


def run(*args, expected=0, source=None):
    result = subprocess.run(args, text=True, input=source, capture_output=True, timeout=10)
    assert result.returncode == expected, (args, result)
    return result


def compare(expected, *args):
    out = run(*args).stdout
    assert out == expected, (args, out, expected)


def test_scripts():
    for source, expected in CASES:
        if RUBY:
            compare(expected, RUBY, "-e", source)
        for opts in ([], ["-O0"]):
            compare(expected, CF, *opts, "--lang=ruby", "-e", source)
    assert run(CF, "--lang=rb", "-", source="puts 42\n").stdout == "42\n"


def test_native(tmp):
    for name, expected in EXAMPLES.items():
        path = ROOT / "examples/ruby" / name
        if RUBY:
            compare(expected, RUBY, path)
        compare(expected, CF, path)
        exe = tmp / path.stem
        obj = exe.with_suffix(".o")
        run(CF, "-o", exe, path)
        compare(expected, exe)
        run(CF, "-c", "-o", obj, path)
        assert obj.stat().st_size
        if shutil.which("cc"):
            linked = tmp / (path.stem + "-linked")
            run("cc", obj, "-o", linked)
            compare(expected, linked)


def test_errors(tmp):
    for source, message in INVALID:
        result = run(CF, "--lang=ruby", "-e", source, expected=1)
        assert "Ruby:" in result.stderr and message in result.stderr, result
    bad = tmp / "bad.rb"
    bad.write_text("x = 1\nputs missing\n")
    error = run(CF, bad, expected=1).stderr
    assert "bad.rb:2" in error and "^" in error, error
    for source, message in [
        ("def f(x); 42 / x; end; puts f(0); puts 42", "divided by 0"),
        ("a = [2]; puts a[1]", "array index out of bounds"),
        ("a = [2]; a[-2] = 1", "array index out of bounds"),
    ]:
        result = run(CF, "--lang=ruby", "-e", source, expected=1)
        assert result.stdout == f"Ruby: {message}\n", result


def test_embedding():
    path = ROOT / ("libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so")
    if not path.exists():
        return
    lib = ctypes.CDLL(str(path))
    lib.cf_compile_ruby.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    assert lib.cf_compile_ruby(b"def f(") == -1
    assert lib.cf_compile_ruby(b"xs = [1,2].map { |i| i * i }; xs.sum") == 0
    main = ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"main"))
    assert main() == 0 and main() == 0
    assert lib.cf_compile_ruby(b"def inc(x); x+1; end; inc(3)") == 0
    assert ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"main"))() == 0


if __name__ == "__main__":
    test_scripts()
    with tempfile.TemporaryDirectory() as directory:
        test_native(Path(directory))
        test_errors(Path(directory))
    test_embedding()
    print(f"Ruby passed {len(CASES)} scripts, {len(EXAMPLES)} native examples, diagnostics and embedding"
          + (" (compared with ruby)" if RUBY else ""))
