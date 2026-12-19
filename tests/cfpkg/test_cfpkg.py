#!/usr/bin/env python3
"""cfpkg M0/M1 tests: CLI skeleton, TOML/selftest, manifest/build/run."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFPKG = ROOT / "cfpkg"
CFABRIC = ROOT / "cfabric"
SELFTEST = ROOT / "build" / "cfpkg_selftest"


def run(args, cwd=None, env=None):
    return subprocess.run(
        [str(CFPKG), *args], capture_output=True, text=True, cwd=cwd or ROOT,
        env=env,
    )


def write_project(path, manifest, source="fn main() -> i32 {\n    println!(\"ok\");\n    0\n}\n"):
    path.mkdir(parents=True, exist_ok=True)
    (path / "cfabric.toml").write_text(manifest)
    (path / "src").mkdir(exist_ok=True)
    if source is not None:
        (path / "src" / "main.rs").write_text(source)


def simple_manifest(name="demo", extra=""):
    return (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + extra
    )


def test_version():
    for flag in ("--version", "-V", "version"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        out = res.stdout.strip()
        assert re.fullmatch(r"cfpkg \d+\.\d+\.\d+", out), f"{flag} -> {out!r}"
        assert res.stderr == "", f"{flag} wrote stderr: {res.stderr!r}"


def test_help():
    for flag in ("--help", "-h", "help"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        assert res.stdout.startswith("Usage: cfpkg <command> [options]"), res.stdout
        assert "--version" in res.stdout
        assert "help" in res.stdout
        assert "build" in res.stdout
        assert "run" in res.stdout
        assert res.stderr == ""


def test_help_command():
    for command in ("new", "init", "build", "run", "clean"):
        res = run([command, "--help"])
        assert res.returncode == 0, f"{command} --help failed: {res.stderr!r}"
        assert res.stdout.startswith(f"Usage: cfpkg {command}"), res.stdout
        assert res.stderr == ""


def test_no_arguments():
    res = run([])
    assert res.returncode == 2, f"expected exit 2, got {res.returncode}"
    assert res.stdout == ""
    assert "Usage: cfpkg" in res.stderr


def test_unknown_command():
    res = run(["frobnicate"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown command 'frobnicate'" in res.stderr
    assert "Try 'cfpkg --help'" in res.stderr


def test_unknown_option():
    res = run(["--definitely-not-an-option"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown option '--definitely-not-an-option'" in res.stderr


def test_extra_arguments():
    res = run(["--version", "extra"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unexpected argument 'extra'" in res.stderr


def test_selftest():
    assert SELFTEST.is_file(), f"missing selftest binary: {SELFTEST} (run: make test-cfpkg)"
    res = subprocess.run([str(SELFTEST)], capture_output=True, text=True, cwd=ROOT)
    assert res.returncode == 0, f"selftest failed:\n{res.stdout}\n{res.stderr}"
    match = re.search(r"cfpkg selftest: (\d+) checks passed", res.stdout)
    assert match, f"unexpected selftest output: {res.stdout!r}"
    assert int(match.group(1)) > 200
    assert res.stderr == "", f"selftest wrote stderr: {res.stderr!r}"


def test_new_build_run_clean():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["new", "demo"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created binary package 'demo'" in res.stdout
        demo = tmp / "demo"
        manifest = (demo / "cfabric.toml").read_text()
        assert 'name = "demo"' in manifest
        assert 'language = "rust"' in manifest
        assert (demo / "src" / "main.rs").is_file()

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        dev_bin = demo / "target" / "host" / "dev" / "bin" / "demo"
        assert dev_bin.is_file()
        assert os.access(dev_bin, os.X_OK)
        direct = subprocess.run([str(dev_bin)], capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout.strip() == "Hello, world!"

        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n", repr(res.stdout)
        assert "Compiling demo v0.1.0 (dev)" in res.stderr

        res = run(["run", "--release"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"
        rel_bin = demo / "target" / "host" / "release" / "bin" / "demo"
        assert rel_bin.is_file()
        assert "Compiling demo v0.1.0 (release)" in res.stderr

        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert not (demo / "target").exists()
        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr


def test_new_existing_path_fails():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "demo").mkdir()
        res = run(["new", "demo"], cwd=tmp)
        assert res.returncode != 0
        assert "already exists" in res.stderr

        res = run(["new", "bad.name"], cwd=tmp)
        assert res.returncode != 0
        assert "invalid package name" in res.stderr

        res = run(["new"], cwd=tmp)
        assert res.returncode == 2
        assert "missing package path" in res.stderr


def test_init_preserves_source():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        project = tmp / "existing"
        project.mkdir()
        (project / "src").mkdir()
        (project / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n    println!("custom");\n    0\n}\n'
        )
        res = run(["init"], cwd=project)
        assert res.returncode == 0, res.stderr
        assert (project / "cfabric.toml").is_file()
        assert 'name = "existing"' in (project / "cfabric.toml").read_text()
        res = run(["run"], cwd=project)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "custom\n"

        res = run(["init"], cwd=project)
        assert res.returncode != 0
        assert "already exists" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["init", "fresh"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        fresh = tmp / "fresh"
        assert (fresh / "cfabric.toml").is_file()
        assert (fresh / "src" / "main.rs").is_file()
        res = run(["run"], cwd=fresh)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"


def test_build_from_subdirectory():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp / "demo", simple_manifest("demo"))
        res = run(["build"], cwd=tmp / "demo" / "src")
        assert res.returncode == 0, res.stderr
        assert (tmp / "demo" / "target" / "host" / "dev" / "bin" / "demo").is_file()


def test_build_failures():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "could not find cfabric.toml" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, "[package]\nname = \n")
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert re.search(r"cfabric\.toml:2:\d+: error: expected a value", res.stderr), res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, "[package]\nversion = \"0.1.0\"\nlanguage = \"rust\"\n")
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "cfabric.toml:1:" in res.stderr
        assert "missing required key 'package.name'" in res.stderr

    cases = [
        ("[package]\nname = \"bad name\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\n",
         "invalid package name"),
        ("[package]\nname = \"demo\"\nversion = \"1.2\"\nlanguage = \"rust\"\n",
         "invalid package version"),
        ("[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlanguage = \"python\"\n",
         "unsupported language"),
        ("[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\nkind = \"lib\"\n",
         "not supported yet"),
        (simple_manifest(extra="edition = \"2021\"\n"), "unknown key 'package.edition'"),
        (simple_manifest(extra="[dependencies]\nutil = { path = \"../util\" }\n"),
         "dependencies are not supported yet"),
        (simple_manifest(extra="[features]\nffi = []\n"), "features are not supported yet"),
        (simple_manifest(extra="[profile.dev]\nopt = 1\n"), "unknown key 'profile.dev.opt'"),
        (simple_manifest("demo", "[[bin]]\npath = \"../main.rs\"\n"),
         "invalid binary path"),
    ]
    for manifest, needle in cases:
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            write_project(tmp, manifest)
            res = run(["build"], cwd=tmp)
            assert res.returncode != 0, f"{needle}: unexpectedly succeeded"
            assert re.search(r"cfabric\.toml:\d+:\d+: error:", res.stderr), res.stderr
            assert needle in res.stderr, f"{needle}: {res.stderr!r}"

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, simple_manifest("demo"), source=None)
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "source file 'src/main.rs' not found" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(
            tmp,
            simple_manifest("demo"),
            source="fn main() -> i32 {\n    let x: i32 = ;\n    0\n}\n",
        )
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert res.stderr, "expected compiler diagnostics"
        assert not (tmp / "target" / "host" / "dev" / "bin" / "demo").exists()


def test_profile_options():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = simple_manifest(
            "demo",
            "[profile.ci]\ndebug = false\nflags = [\"-g0\"]\n",
        )
        write_project(tmp, manifest)
        res = run(["build", "--profile", "ci"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "ci" / "bin" / "demo").is_file()
        assert "Compiling demo v0.1.0 (ci)" in res.stderr

        res = run(["build", "--profile=missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown profile 'missing'" in res.stderr

        res = run(["build", "--release", "--profile", "dev"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr

        res = run(["build", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown target 'wasm'" in res.stderr

        res = run(["build", "--unknown-option"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown option '--unknown-option'" in res.stderr


def test_language_without_provider():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(
            tmp,
            "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlanguage = \"vala\"\n",
        )
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "no language provider registered for 'vala'" in res.stderr


def test_cfabric_override_and_run_args():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, simple_manifest("demo"))

        res = run(["build", "--cfabric", str(tmp / "missing-cfabric")], cwd=tmp)
        assert res.returncode != 0
        assert "cfabric executable not found" in res.stderr

        env = os.environ.copy()
        env["CFABRIC"] = str(CFABRIC)
        res = run(["build"], cwd=tmp, env=env)
        assert res.returncode == 0, res.stderr

        res = run(["run", "--", "--ignored-flag"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"

        res = run(["run", "extra"], cwd=tmp)
        assert res.returncode == 2
        assert "unexpected argument" in res.stderr


def main():
    if not CFPKG.is_file():
        print(f"missing cfpkg binary: {CFPKG} (run: make cfpkg)", file=sys.stderr)
        return 1
    tests = [
        test_version,
        test_help,
        test_help_command,
        test_no_arguments,
        test_unknown_command,
        test_unknown_option,
        test_extra_arguments,
        test_selftest,
        test_new_build_run_clean,
        test_new_existing_path_fails,
        test_init_preserves_source,
        test_build_from_subdirectory,
        test_build_failures,
        test_profile_options,
        test_language_without_provider,
        test_cfabric_override_and_run_args,
    ]
    for test in tests:
        test()
        print(f"ok - {test.__name__}")
    print(f"cfpkg tests: {len(tests)} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
