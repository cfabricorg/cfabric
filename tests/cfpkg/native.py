"""End-to-end tests for the standalone cc build graph."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CFPKG = Path(os.environ.get("CFPKG_TEST_BIN_DIR", ROOT)).resolve() / "cfpkg"


def run(*args, expected=0, **env):
    p = subprocess.run([CFPKG, *args], env={**os.environ, **env},
                       capture_output=True, text=True, timeout=30)
    assert p.returncode == expected, (args, p.returncode, p.stdout, p.stderr)
    return p


def test_native():
    Path("src/nested").mkdir(parents=True)
    Path("src/nested/add.c").write_text('#include "value.h"\nint add(void) { return VALUE; }\n')
    Path("src/nested/value.h").write_text("#define VALUE 42\n")
    Path("src/skip.c").write_text("#error excluded\n")
    Path("demo.c").write_text("int add(void); int main(void) { return add(); }\n")
    manifest = Path("cfabric.toml")
    Path("options.toml").write_text("""
[vars]
NUMBER = "10"
[build]
defines = ["NUMBER=${NUMBER}"]
[toolchain.alternate]
cc = "cc"
os = "fixture"
arch = "testcpu"
[platform.fixture]
defines = ["PLATFORM"]
[arch.testcpu]
defines = ["CPU"]
""")
    manifest.write_text("""
include = ["options.toml"]
[package]
name = "demo"
version = "1.0.0"
language = "c"
toolchain = "cc"

[lib]
name = "math"
type = ["static", "shared"]
sources = ["src/**/*.c"]
exclude = ["src/skip.c"]

[[bin]]
name = "demo"
sources = ["demo.c"]
links = ["math"]

[[rule]]
inputs = ["version"]
outputs = ["src/nested/generated.h"]
command = "cp {input} {output}"

[file."src/nested/add.c"]
generated = ["src/nested/generated.h"]

[install]
headers = ["src/nested/value.h"]
pkg-config = true

[task.test]
depends = ["build"]
command = "echo tested"

[task.loop]
depends = ["loop"]
""")
    Path("version").write_text("/* generated */")
    assert "test" in run("tasks").stdout
    assert "cycle" in run("task", "loop", expected=1).stderr
    run("build", "--dry-run")
    assert not Path("target").exists()
    run("build", "-j4", "--compile-commands")
    assert len(json.loads(Path("compile_commands.json").read_text())) == 2
    assert Path("src/nested/generated.h").is_file()
    assert run("test").stdout.strip() == "tested"
    assert not run("build", "--explain").stderr
    run("run", expected=42)
    Path("src/nested/value.h").write_text("#define VALUE 123\n")
    result = run("run", "--explain", "-j", "2", expected=123)
    assert "add.c" in result.stderr and "-c demo.c" not in result.stderr
    run("install", "--prefix", "/usr", DESTDIR="stage")
    stage = Path("stage/usr")
    assert (stage / "bin/demo").exists()
    assert (stage / "include/value.h").exists()
    assert "-lmath" in (stage / "lib/pkgconfig/demo.pc").read_text()
    header = stage / "include/value.h"
    data = header.read_bytes()
    header.write_text("changed")
    run("uninstall", "--prefix", "/usr", "--destdir", "stage", expected=1)
    assert (stage / "bin/demo").exists()
    header.write_bytes(data)
    run("uninstall", "--prefix", "/usr", "--destdir", "stage")
    assert not list(p for p in stage.rglob("*") if p.is_file())
    with manifest.open("a") as f:
        f.write('[task.bad]\ncommand = "exit 7"\n'
                '[task.after]\ndepends = ["bad"]\ncommand = "touch unexpected"\n')
    run("task", "after", "-j", expected=7)
    assert not Path("unexpected").exists()
    run("build", "-j0", expected=1)
    original = manifest.read_text()
    manifest.write_text(original.replace('["static", "shared"]', '["shared"]'))
    run("run", expected=123)
    manifest.write_text(original)
    run("clean")
    run("check")
    assert not Path("target/host/dev/bin/demo").exists()
    with manifest.open("a") as f:
        f.write('[probe.HAVE_PUTS]\nheaders = ["stdio.h"]\nfunction = "puts"\n')
    Path("demo.c").write_text("#if !HAVE_PUTS || !defined(CPU) || !defined(PLATFORM)\n"
                              "#error configuration\n#endif\nint main(void){return NUMBER;}\n")
    run("run", "--target", "alternate", NUMBER="17", expected=17)
    assert "Usage: cfpkg task" in run("help", "task").stdout
    assert "Usage: cfpkg uninstall" in run("uninstall", "--help").stdout

    # An external cc needs the actual arguments from pkg-config, including
    # quoted include directories. This mock keeps the suite self-contained.
    Path("pc dir").mkdir()
    Path("pc dir/native.h").write_text("#define NATIVE 41\n")
    Path("pkg-config").write_text(
        "#!/bin/sh\n"
        "test \"$2\" = 'demo >= 1' || exit 2\n"
        "if test \"$1\" = --cflags; then echo '-I\"pc dir\"'; else echo '-lm'; fi\n"
    )
    Path("pkg-config").chmod(0o755)
    manifest.write_text('[package]\nname = "demo"\nversion = "1.0.0"\nlanguage = "c"\n'
                        'toolchain = "cc"\npkg-config = ["demo >= 1"]\n'
                        '[bin]\npath = "demo.c"\n[file."demo.c"]\nflags = ["-DINC=1"]\n')
    Path("demo.c").write_text('#include "native.h"\nint main(void){return NATIVE + INC;}\n')
    run("run", PKG_CONFIG="./pkg-config", expected=42)


def test_features():
    manifest = Path("cfabric.toml")
    manifest.write_text("""
[package]
name = "demo"
version = "1.0.0"
language = "c"
toolchain = "cc"

[features]
default = ["ui"]
ui = ["color-mode"]
trace = []
[features.color-mode]
enables = ["ui"]
defines = ["COLOR=2"]
libs = ["m"]

[group.color]
feature = "color-mode"
sources = ["color.c"]
[bin]
sources = ["main.c"]
groups = ["color"]
""")
    Path("color.c").write_text("int color(void) { return COLOR; }")
    Path("main.c").write_text("""
int color(void);
int main(void) {
    int result = 0;
#ifdef CFPKG_FEATURE_UI
    result += 1;
#endif
#ifdef CFPKG_FEATURE_COLOR_MODE
    result += color();
#endif
#ifdef CFPKG_FEATURE_TRACE
    result += 4;
#endif
    return result;
}
""")
    assert run("features", "-d", "-q").stdout == "trace\n"
    assert run("features", "-e", "-q").stdout == "ui\ncolor-mode\n"
    assert run("features", "-nf", "trace", "-a", "-q").stdout == "ui\ntrace\ncolor-mode\n"
    assert "ui (*)" in run("features", "--tree", "ui").stdout
    assert "color.c" in run("features", "color-mode").stdout
    for name, status in (("trace", 1), ("missing", 1), ("ui", 0)):
        result = run("features", "--has", name, expected=status)
        assert not result.stdout and not result.stderr
    run("features", "--has", "color-mode", "--no-features=color-mode", expected=1)
    run("run", expected=3)
    run("r", "-f", "trace", expected=7)
    run("r", "-n", "-f", "trace", expected=4)
    run("r", "-nf", "trace", expected=4)
    run("r", "-n", "--", "-nf", "trace")
    assert "requires a value" in run("b", "-nf", expected=1).stderr
    run("run", "--no-default-features")
    run("run", "--all-features", expected=7)
    run("run", "--no-features=color-mode", expected=1)
    run("run", "--no-default-features", "--features=trace,ui", "--features", "ui", expected=7)
    run("run", expected=3)
    plan = run("build", "--dry-run", "--all-features", "--no-features", "color-mode")
    assert "-DCFPKG_FEATURE_TRACE" in plan.stderr
    assert "color.c" not in plan.stderr and "-lm" not in plan.stderr
    assert "unknown feature" in run("check", "--features", "typo", expected=1).stderr
    assert "both enabled and disabled" in run(
        "build", "--features", "ui", "--no-features", "ui", expected=1).stderr
    original = manifest.read_text()
    manifest.write_text(original.replace("trace = []", 'trace = { conflicts = ["color-mode"] }'))
    for command in ("build", "features"):
        assert "conflicts with" in run(command, "-f", "trace", expected=1).stderr
    manifest.write_text(original.replace("trace = []", "color_mode = []"))
    assert "ambiguous feature macro" in run("build", expected=1).stderr
    manifest.write_text(original.replace("trace = []", 'trace = ["typo"]'))
    assert "unknown feature" in run("build", expected=1).stderr


def test_library_versions():
    manifest = Path("cfabric.toml")
    manifest.write_text("""
[package]
name = "versioned"
version = "3.2.1"
language = "c"
toolchain = "cc"

[lib]
name = "answer"
type = ["shared"]
path = "answer.c"
soversion = 2

[bin]
path = "app.c"
links = ["answer"]
""")
    Path("answer.c").write_text("int answer(void) { return 42; }\n")
    Path("app.c").write_text("int answer(void); int main(void) { return answer(); }\n")
    run("run", expected=42)
    darwin = sys.platform == "darwin"
    real, abi, link = (("libanswer.3.2.1.dylib", "libanswer.2.dylib", "libanswer.dylib")
                       if darwin else ("libanswer.so.3.2.1", "libanswer.so.2", "libanswer.so"))
    lib = Path("target/host/dev/lib")
    assert os.readlink(lib / link) == abi and os.readlink(lib / abi) == real
    assert (lib / real).is_file() and not (lib / real).is_symlink()
    assert not run("build", "--explain").stderr
    (lib / abi).unlink()
    run("build")
    assert os.readlink(lib / abi) == real
    if darwin:
        metadata = subprocess.check_output(["otool", "-L", lib / real], text=True)
        assert f"@rpath/{abi}" in metadata and "current version 3.2.1" in metadata, metadata
        assert "compatibility version 2.0.0" in metadata
    elif shutil.which("readelf"):
        metadata = subprocess.check_output(["readelf", "-d", lib / real], text=True)
        assert "(SONAME)" in metadata and f"[{abi}]" in metadata
    stage = Path("stage/usr")
    run("install", "--prefix", "/usr", DESTDIR="stage")
    assert os.readlink(stage / "lib" / link) == abi
    assert os.readlink(stage / "lib" / abi) == real
    assert subprocess.run([stage / "bin/versioned"]).returncode == 42
    alias = stage / "lib" / link
    alias.unlink()
    alias.symlink_to(real)
    run("uninstall", "--prefix", "/usr", DESTDIR="stage", expected=1)
    assert (stage / "lib" / real).exists()
    alias.unlink()
    alias.symlink_to(abi)
    run("uninstall", "--prefix", "/usr", DESTDIR="stage")
    assert not list((stage / "lib").iterdir())
    linux = manifest.read_text() + '\n[toolchain.elf]\nos = "linux"\n'
    manifest.write_text(linux)
    assert "-Wl,-soname,libanswer.so.2" in run("build", "--target", "elf", "--dry-run").stderr
    manifest.write_text(linux.replace("soversion = 2", 'soversion = "../oops"'))
    assert "soversion" in run("build", expected=1).stderr


def test_frontends():
    # A separate target directory guarantees that dry runs list every action.
    for entry in ("src", "tools", "include", "third_party", "cfabric.toml"):
        Path(entry).symlink_to(ROOT / entry)

    def plan(*options):
        return run("build", "--bin", "cfabric", "--dry-run", *options).stderr

    assert "required by swift" in run("features", "-nf", "swift").stdout
    assert "swift" in run("features", "--reverse", "c").stdout
    result = json.loads(run("features", "-nf", "swift", "-j").stdout)
    assert [f["name"] for f in result["features"]] == ["c", "swift"]
    swift = result["features"][1]
    assert "CF_FRONTEND_SWIFT=1" in swift["defines"]
    assert "src/frontend/swift/*.c" in swift["sources"]
    assert "requires 'c'" in run("features", "-nf", "swift", "--no-features", "c",
                                expected=1).stderr
    default = plan()
    assert default == plan("--all-features")
    assert "-DCF_FRONTEND_TYPED_FORTH=1" in default
    assert "src/frontend/c/c_checked.c" in default and "src/ir/checked.c" in default
    assert "third_party/wren/" in default and "src/micro/micro_" in default
    assert "src/frontend/ts/ts_json.c" not in default

    lua = plan("-nf", "lua")
    assert "-DCF_FRONTEND_LUA=1" in lua and "-DCF_FRONTEND_C=0" in lua
    assert "src/frontend/lua/" in lua and "src/frontend/c/" not in lua
    assert "-DCF_LEGACY_MICRO=0" in lua and "src/micro/micro_" not in lua
    assert "src/ir/checked.c" not in lua and "src/frontend/wrenvm/" not in lua
    assert "-DCF_FRONTEND_C=1" in plan("-nf", "swift")
    assert "-DCF_FRONTEND_CHECKED_C=0" in plan("--no-features", "checked-c")
    assert "requires 'c'" in run("b", "-nf", "fab", "--no-features", "c",
                                "--dry-run", expected=1).stderr
    assert "at least one" in run("b", "-n", "--dry-run", expected=1).stderr
    features = json.loads(run("metadata").stdout)["packages"][0]["features"]
    assert features["swift"] == ["c"] and "lua" in features["default"]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="cfpkg native ") as tmp:
        os.chdir(tmp)
        test_native()
        test_features()
    with tempfile.TemporaryDirectory(prefix="cfpkg versions ") as tmp:
        os.chdir(tmp)
        test_library_versions()
    with tempfile.TemporaryDirectory(prefix="cfpkg frontends ") as tmp:
        os.chdir(tmp)
        test_frontends()
    print("ok - native build graph")
