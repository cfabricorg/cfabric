"""Run formatter checks only on temporary files and in-memory input."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CFPKG = Path(os.environ.get("CFPKG_TEST_BIN_DIR", ROOT)).resolve() / "cfpkg"


def run(*args, src=None, status=0):
    p = subprocess.run([CFPKG, "fmt", *args], input=src, text=True, capture_output=True, timeout=10)
    assert p.returncode == status, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout


def test_c():
    src = r'''#define CALL(x) foo(x)?1:0
#define JOIN(a,b) a ## b
#define LONG(x) \
    call(x)
R_API int foo(RAnal*a,int x){int *p=&x;switch(x){case 0:{foo(a,x);break;}default:break;}if(!a){goto done;}done:return a?x:-1;}
'''
    expected = r'''#define CALL(x) foo (x)? 1: 0
#define JOIN(a,b) a ## b
#define LONG(x) \
    call(x)
R_API int foo(RAnal *a, int x) {
	int *p = &x;
	switch (x) {
	case 0:
		{
			foo (a, x);
			break;
		}
	default:
		break;
	}
	if (!a) {
		goto done;
	}
done:
	return a? x: -1;
}
'''
    opts = ["--lang", "c", "--style", "radare2", "-"]
    assert run(*opts, src=src) == expected
    assert run(*opts, src=expected) == expected
    unchanged = r'''typedef int(*callback_t)(int a);
struct Ops {
	void (*init) (void *ctx);
	ut32 flags : 4;
};
void call(int a);
static int f(int x) {
	// untouched ?a:b
	puts ("a,b?c:d"); /* foo(x) */
	int values[] = { 1, 2 };
	return x? g (x): (x < 0? -1: 0);
}
'''
    assert run(*opts, src=unchanged) == unchanged
    code = '#define DOUBLE(x) ((x)*2)\nint f(int *p,int n){return DOUBLE(*p)+ +n - -n;}\n'
    result = run(*opts, src=code)
    subprocess.run(["cc", "-std=c99", "-x", "c", "-fsyntax-only", "-"], text=True,
                   input=result, check=True)
    assert "+ +n" in result and "- -n" in result


def test_c_control_flow():
    opts = ["--no-config", "--lang", "c", "-"]
    src = ("void f(int x){switch(x){case 0:switch(x){case 1:break;default:break;}"
           "break;default:return;}if(x){a();}while(x){b();}do{c();}while(x);}")
    expected = """void f(int x) {
    switch (x) {
        case 0:
            switch (x) {
                case 1:
                    break;
                default:
                    break;
            }
            break;
        default:
            return;
    }
    if (x) {
        a();
    }
    while (x) {
        b();
    }
    do {
        c();
    } while (x);
}
"""
    assert run(*opts, src=src) == expected
    assert run(*opts, src=expected) == expected


def test_styles():
    presets = {"default", "tabs", "spaces2", "spaces4", "compact", "readable", "idiomatic",
               "knr", "allman", "linux", "llvm", "google", "radare2"}
    assert presets <= {line.split()[0] for line in run("--list-styles").splitlines() if line}
    c = ["--no-config", "--lang", "c", "-"]
    src = "void f(){int *p=foo();}"
    results = {}
    for preset in sorted(presets):
        result = run("--style", preset, *c, src=src)
        assert run("--style=" + preset, *c, src=result) == result, preset
        results[preset] = result
    assert results["radare2"] == run("--style", "r2", *c, src=src)
    assert "f()\n{\n    int *p" in results["allman"]
    assert "\n\tint *p" in results["linux"]
    assert "\n  int *p" in results["llvm"]
    assert "\n  int* p" in results["google"]
    run("--style", "unknown", *c, src=src, status=1)

    ts = ["--no-config", "--lang", "ts", "-"]
    run("--style", "linux", *ts, src=src, status=1)
    src = "function f(){\nx=foo(1,2);\n}"
    for preset, pad in (("tabs", "\t"), ("spaces2", "  "), ("spaces4", "    "),
                        ("idiomatic", "  "), ("readable", "    ")):
        result = run("--style", preset, *ts, src=src)
        assert result.splitlines()[1] == pad + "x = foo(1, 2);", preset
        assert run("--style", preset, *ts, src=result) == result, preset
    assert run("--style", "compact", *ts, src=src).splitlines()[1] == "  x=foo(1,2);"
    for lang, text, line in (("go", "func f(){\nx()\n}", "\tx()"),
                             ("py", "if ok:\n  x()", "    x()"),
                             ("fortran", "PROGRAM main\n      END", "      END")):
        result = run("--no-config", "--style", "idiomatic", "--lang", lang, "-", src=text)
        assert result.splitlines()[1] == line, lang


def test_style_config():
    config = Path("cfpkg-fmt.toml")
    config.write_text('[fmt]\nstyle = "tabs"\n[fmt.typescript]\nstyle = "spaces2"\n')
    src = "function f(){\nx();\n}"
    assert run("--lang", "js", "-", src=src).splitlines()[1] == "\tx();"
    assert run("--lang", "ts", "-", src=src).splitlines()[1] == "  x();"
    assert run("--lang", "ts", "--style", "spaces4", "-", src=src).splitlines()[1] == "    x();"
    config.write_text('[fmt]\nstyle = "tabs"\nindent = 3\n[fmt.ts]\nstyle = "spaces2"\nindent = 5\n')
    assert run("--lang", "js", "-", src=src).splitlines()[1] == "   x();"
    assert run("--lang", "ts", "--style", "tabs", "-", src=src).splitlines()[1] == "     x();"
    assert run("--lang", "ts", "--indent", "1", "-", src=src).splitlines()[1] == " x();"
    config.write_text('[fmt]\nstyle = "radare2"\n')
    assert run("--lang", "ts", "-", src=src) == run("--no-config", "--lang", "ts", "-", src=src)
    mixed = Path("mixed")
    mixed.mkdir()
    (mixed / "test.c").write_text("int f(){return g();}")
    (mixed / "test.ts").write_text(src)
    config.write_text('[fmt.typescript]\nstyle = "spaces2"\n')
    run("--style", "radare2", mixed)
    assert (mixed / "test.c").read_text() == "int f() {\n\treturn g ();\n}\n"
    assert (mixed / "test.ts").read_text().splitlines()[1] == "  x();"
    # A late error in another language must not leave the first file reformatted.
    c, ts = Path("a.c"), Path("z.ts")
    c.write_text("int x=1;")
    ts.write_text(src)
    for settings in ('style = "missing"', 'style = "linux"', 'space-after-comma = 1',
                     'indent = 0', '[fmt.typescript]\nstyle = "spaces4"'):
        config.write_text("[fmt.ts]\n" + settings + "\n")
        run(c, ts, status=1)
        assert c.read_text() == "int x=1;" and ts.read_text() == src, settings


def test_project():
    Path("cfabric.toml").write_text('''[package]
name = "hello"
version = "1.0.0"
language = "c"
toolchain = "cc"
[fmt]
exclude = ["src/generated*.c"]
[fmt.c]
style = "radare2"
[fmt.python]
space-after-comma = false
''')
    Path("src").mkdir()
    c = Path("src/main.c")
    c.write_text("int main(){return foo(1);}")
    c.chmod(0o755)
    py = Path("src/run.py")
    py.write_text('x=foo(1,2)   \n')
    generated = Path("src/generated-table.c")
    generated.write_text("int generated;")
    Path("vendor").mkdir()
    ignored = Path("vendor/f.c")
    ignored.write_text("int ignored;  ")
    Path("src/link.c").symlink_to(ignored.absolute())
    assert len(run("--check", status=1).splitlines()) == 2
    assert c.read_text().endswith("}")
    assert run("--stdout", c) == "int main() {\n\treturn foo (1);\n}\n"
    assert c.read_text().endswith("}")
    run()
    assert c.stat().st_mode & 0o777 == 0o755
    assert py.read_text() == "x = foo(1,2)\n"
    assert generated.read_text() == "int generated;"
    assert ignored.read_text() == "int ignored;  "
    stamp = c.stat().st_mtime_ns
    run("--check")
    run()
    assert stamp == c.stat().st_mtime_ns
    subprocess.run([CFPKG, "features"], check=True, capture_output=True)
    config = Path("cfpkg-fmt.toml")
    config.write_text('[fmt.c]\nindent-width = 2\nspace-before-prototypes = true\n')
    assert run("--stdout", c) == "int main() {\n  return foo(1);\n}\n"
    assert run("--lang", "c", "-", src="int f(void);") == "int f (void);\n"
    assert "foo (1)" in run("--config", "cfabric.toml", "--stdout", c)
    config.write_text('[fmt]\nindent = "tabs"\n[fmt.c]\nindent = 3\n')
    assert run("--stdout", c) == "int main() {\n   return foo(1);\n}\n"
    assert run("--indent", "tabs", "--stdout", c) == "int main() {\n\treturn foo(1);\n}\n"
    assert run("--lang", "rust", "-", src="fn f(){\nx();\n}") == "fn f() {\n\tx();\n}\n"
    code = "if a:\n    if b:\n        f()\n    g()\n"
    assert run("--lang", "py", "-", src=code) == "if a:\n\tif b:\n\t\tf()\n\tg()\n"
    assert run("--no-config", "--style", "radare2", "--indent=2", "--stdout", c) == (
        "int main() {\n  return foo (1);\n}\n")
    for value in ("0", "17", "-2", "none"):
        run("--indent", value, c, status=1)
    config.write_text('[fmt.c]\nindent-width = -1\n')
    run(c, status=1)
    config.write_text("invalid TOML")
    Path("cfabric.toml").write_text("invalid TOML")
    run("--config", config, "--no-config", c, status=1)
    run("--no-config", status=1)
    run("--no-config", "--style", "radare2", "--check", c)
    run("--no-config", c)
    assert c.read_text() == "int main() {\n    return foo(1);\n}\n"
    assert "foo (1)" in run("--no-config", "--style", "radare2", "--stdout", c)
    config.write_text('[fmt.python]\ncommand = ["tr", "a-z", "A-Z"]\n')
    run(py, status=1)
    assert run("--external", "--stdout", py) == "X = FOO(1,2)\n"
    for tool in ("false", "true"):
        config.write_text(f'[fmt.python]\ncommand = ["{tool}"]\n')
        run("--external", py, status=1)
        assert py.read_text() == "x = foo(1,2)\n"


def test_languages():
    registry = (ROOT / "tools/cfpkg/languages.def").read_text()
    langs = set(re.findall(r'^CFPKG_LANG\("([^"]+)"', registry, re.M))
    assert {line.split()[0] for line in run("--list-languages").splitlines()} == langs
    for lang in langs:
        assert run("--lang", lang, "-", src="abc  ") == "abc\n", lang
    assert run("--lang", "py", "-", src='x="""a,b   \nx=2"""\nprint(x,1)') == (
        'x = """a,b   \nx=2"""\nprint(x, 1)\n')
    assert run("--lang", "rust", "-", src="fn f(){\nlet x=foo(1,2);\n}") == (
        "fn f() {\n    let x = foo(1, 2);\n}\n")
    for lang in ("ts", "swift", "lua", "go"):
        assert run("--lang", lang, "-", src='x="a,b=c"') == 'x = "a,b=c"\n'
    for lang, literal in (("ts", 'const s = `x ${`a,b=c`}`;'),
                          ("swift", r'let s = "outer \(foo("a,b=c"))"'),
                          ("rust", r'let value = r"a\"; let b = "a,b=c";')):
        assert run("--no-config", "--lang", lang, "-", src=literal + "\n") == literal + "\n", lang
    for lang, literal in (("ts", '`a ${x}`'), ("js", '`a ${`x,y=z`}`'),
                          ("swift", r'"a \(x)"'), ("swift", r'"a \(foo("a,b=c"))"')):
        src = f'before=1\ns={literal}\nafter=f(1,2)\n'
        expected = f'before = 1\ns = {literal}\nafter = f(1, 2)\n'
        assert run("--no-config", "--lang", lang, "-", src=src) == expected, lang
    run("--lang", "unknown", "-", src="x", status=1)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        test_c()
        test_c_control_flow()
        test_languages()
        test_styles()
        test_project()
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        test_style_config()
    print("ok - cfpkg fmt")
