#!/usr/bin/env python3
"""cfpkg tests: CLI, manifest/build/run, deps/tests/targets, workspaces/cache, cargo import."""
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

os.environ.setdefault("CFPKG_OFFLINE", "1")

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


def copy_example(name, dest, ignore_generated_manifests=False):
    patterns = ["target", "cfpkg.lock"]
    if ignore_generated_manifests:
        patterns.append("cfabric.toml")
    shutil.copytree(
        ROOT / "examples" / name,
        dest,
        ignore=shutil.ignore_patterns(*patterns),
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
    for command in ("new", "init", "build", "run", "check", "test", "clean", "tree", "metadata", "add", "remove", "package", "install", "import-cargo"):
        res = run([command, "--help"])
        assert res.returncode == 0, f"{command} --help failed: {res.stderr!r}"
        assert res.stdout.startswith(f"Usage: cfpkg {command}"), res.stdout
        assert res.stderr == ""
        res = run(["help", command])
        assert res.returncode == 0, f"help {command} failed: {res.stderr!r}"
        assert res.stdout.startswith(f"Usage: cfpkg {command}"), res.stdout
        assert res.stderr == ""
    res = run(["help", "version"])
    assert res.returncode == 0
    assert res.stdout.strip() == f"cfpkg {re.search(r'cfpkg (\S+)', run(['--version']).stdout).group(1)}"
    res = run(["help", "frobnicate"])
    assert res.returncode == 2
    assert "unknown command 'frobnicate'" in res.stderr
    res = run(["help", "build", "extra"])
    assert res.returncode == 2
    assert "unexpected argument" in res.stderr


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

        lock = (demo / "cfpkg.lock").read_text()
        assert 'name = "demo"' in lock
        assert 'path = "."' in lock
        assert re.search(r'checksum = "[0-9a-f]{64}"', lock)

        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n", repr(res.stdout)
        assert "Fresh demo v0.1.0 (dev)" in res.stderr
        assert "Compiling" not in res.stderr

        mtime = dev_bin.stat().st_mtime_ns
        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Fresh demo v0.1.0 (dev)" in res.stderr
        assert dev_bin.stat().st_mtime_ns == mtime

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


def test_scaffold_variants():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        res = run(["new", "--lib", "libpkg"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created library package 'libpkg'" in res.stdout
        libpkg = tmp / "libpkg"
        manifest = (libpkg / "cfabric.toml").read_text()
        assert 'kind = "lib"' in manifest
        assert (libpkg / "src" / "lib.rs").is_file()
        assert not (libpkg / "src" / "main.rs").exists()
        res = run(["test"], cwd=libpkg)
        assert res.returncode == 0, res.stderr
        assert "test result: ok. 1 passed" in res.stdout
        res = run(["check"], cwd=libpkg)
        assert res.returncode == 0, res.stderr
        res = run(["build"], cwd=libpkg)
        assert res.returncode != 0
        assert "cannot build a library package as the root" in res.stderr

        res = run(["new", "--bin", "binpkg"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created binary package 'binpkg'" in res.stdout
        assert (tmp / "binpkg" / "src" / "main.rs").is_file()

        res = run(["new", "--name", "custom-name", "weird-dir"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        custom = tmp / "weird-dir"
        assert 'name = "custom-name"' in (custom / "cfabric.toml").read_text()
        res = run(["run"], cwd=custom)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"

        # init --lib preserves existing library source.
        existing = tmp / "existing-lib"
        (existing / "src").mkdir(parents=True)
        (existing / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 7 }\n"
        )
        res = run(["init", "--lib"], cwd=existing)
        assert res.returncode == 0, res.stderr
        assert "Initialized library package 'existing-lib'" in res.stdout
        assert 'kind = "lib"' in (existing / "cfabric.toml").read_text()
        assert (existing / "src" / "lib.rs").read_text() == (
            "pub fn value() -> i32 { 7 }\n"
        )

        res = run(["init", "--name", "renamed", "another"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "another" / "src" / "main.rs").is_file()
        assert 'name = "renamed"' in (
            tmp / "another" / "cfabric.toml"
        ).read_text()

        # Workspace scaffolding for new and init.
        res = run(["new", "--workspace", "ws"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created workspace at ws" in res.stdout
        ws = tmp / "ws"
        assert (ws / "crates").is_dir()
        assert 'members = ["crates/*"]' in (ws / "cfabric.toml").read_text()
        res = run(["new", "--name", "member", "crates/app"], cwd=ws)
        assert res.returncode == 0, res.stderr
        res = run(["run"], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"

        existing_ws = tmp / "existing-ws"
        existing_ws.mkdir()
        (existing_ws / "README.md").write_text("keep me\n")
        res = run(["init", "--workspace"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        assert "Initialized workspace at ." in res.stdout
        assert (existing_ws / "README.md").read_text() == "keep me\n"
        assert 'members = ["crates/*"]' in (
            existing_ws / "cfabric.toml"
        ).read_text()
        assert (existing_ws / "crates").is_dir()
        res = run(["new", "crates/app"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        res = run(["build"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        assert (existing_ws / "target" / "host" / "dev" / "bin" / "app").is_file()

        res = run(["init", "--workspace"], cwd=existing_ws)
        assert res.returncode != 0
        assert "already exists" in res.stderr

        # Option validation.
        res = run(["new", "--lib", "--bin", "bad"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["new", "--workspace", "--lib", "bad2"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["new", "--name", "bad.name", "bad3"], cwd=tmp)
        assert res.returncode == 2
        assert "invalid package name" in res.stderr
        res = run(["new", "--name"], cwd=tmp)
        assert res.returncode == 2
        assert "--name requires a package name" in res.stderr
        res = run(["init", "--bad-option"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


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
        (simple_manifest(extra="edition = \"2021\"\n"), "unknown key 'package.edition'"),
        (simple_manifest(extra="[dependencies]\nutil = { path = \"../util\", bogus = \"1\" }\n"),
         "unknown key 'dependencies.util.bogus'"),
        (simple_manifest(extra="[dependencies]\nutil = \"../util\"\n"),
         "must be a table with path, version or git"),
        (simple_manifest(extra="[features]\nffi = [\"missing\"]\n"),
         "unknown feature 'missing'"),
        (simple_manifest(extra="[target.wasm]\nbackend = \"jvm\"\n"),
         "invalid target.wasm.backend"),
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


def write_lib(root, name, source, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "lib"\n'
        + deps
    )
    (root / "cfabric.toml").write_text(manifest)
    (root / "src" / "lib.rs").write_text(source)



def write_cargo_lib(root, name, version, source, lib_path=None, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    src_dir = (root / Path(lib_path).parent) if lib_path else (root / "src")
    src_dir.mkdir(parents=True, exist_ok=True)
    lib_file = root / (lib_path or "src/lib.rs")
    lib_file.write_text(source)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        f'version = "{version}"\n'
        + deps
    )
    if lib_path:
        manifest += f'\n[lib]\npath = "{lib_path}"\n'
    (root / "Cargo.toml").write_text(manifest)


def write_crate_archive(cache_dir, name, version, source, deps=""):
    """Write a minimal Cargo .crate archive without invoking cargo."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    path = cache_dir / f"{name}-{version}.crate"
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        f'version = "{version}"\n'
        + deps
    ).encode()
    files = {
        "Cargo.toml": manifest,
        "src/lib.rs": source.encode(),
    }
    with tarfile.open(path, "w:gz") as tar:
        for rel, data in files.items():
            info = tarfile.TarInfo(f"{name}-{version}/{rel}")
            info.size = len(data)
            info.mode = 0o644
            tar.addfile(info, io.BytesIO(data))
    return path


def cargo_sparse_path(name):
    n = len(name)
    if n == 1:
        return f"1/{name}"
    if n == 2:
        return f"2/{name}"
    if n == 3:
        return f"3/{name[0]}/{name}"
    return f"{name[:2]}/{name[2:4]}/{name}"


def add_online_index_line(index_dir, name, version, crate_path, yanked=False):
    index_file = index_dir / cargo_sparse_path(name)
    index_file.parent.mkdir(parents=True, exist_ok=True)
    record = {
        "name": name,
        "vers": version,
        "deps": [],
        "cksum": hashlib.sha256(crate_path.read_bytes()).hexdigest(),
        "features": {},
        "yanked": yanked,
    }
    with index_file.open("a") as handle:
        handle.write(json.dumps(record, separators=(",", ":")) + "\n")


def write_app(root, name, source, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + deps
    )
    (root / "cfabric.toml").write_text(manifest)
    (root / "src" / "main.rs").write_text(source)


def test_path_dependencies_and_crate_namespaces():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = tmp / "base"
        util = tmp / "util"
        app = tmp / "app"
        write_lib(
            base,
            "base",
            """
pub fn shared() -> i32 { 2 }
pub mod inner {
    pub fn val() -> i32 { 3 }
}
fn secret() -> i32 { 99 }
""",
        )
        write_lib(
            util,
            "util",
            """
use base::inner::val;
pub fn shared() -> i32 { 7 }
pub fn combine(x: i32) -> i32 { x + val() + base::shared() + self::shared() }
""",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        write_app(
            app,
            "app",
            """
use util::combine;
use util::shared as util_shared;
fn main() -> i32 {
    println!("{}", combine(10) + base::shared() + util_shared());
    0
}
""",
            deps='\n[dependencies]\nutil = { path = "../util" }\nbase = { path = "../base" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "31\n", repr(res.stdout)
        graph = app / "target" / "cfg" / "rust-crates.txt"
        assert graph.is_file()
        graph_text = graph.read_text()
        assert "root app" in graph_text
        assert "dep util base" in graph_text
        assert "dep app util" in graph_text

        # Library packages cannot be built as the root entry.
        res = run(["build"], cwd=base)
        assert res.returncode != 0
        assert "cannot build a library package as the root" in res.stderr

        # Cross-crate privacy.
        write_app(
            app,
            "app",
            "use base::secret;\nfn main() -> i32 { println!(\"{}\", secret()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "private" in res.stderr, res.stderr

        # Transitive crates are not directly importable.
        write_app(
            app,
            "app",
            "use base::shared;\nfn main() -> i32 { println!(\"{}\", shared()); 0 }\n",
            deps='\n[dependencies]\nutil = { path = "../util" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "not a dependency" in res.stderr, res.stderr

        # Invalid dependency path.
        write_app(
            app,
            "app",
            "fn main() -> i32 { 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../missing" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "is not a directory" in res.stderr, res.stderr

        # Dependency cycles are diagnosed.
        write_lib(base, "base", "pub fn shared() -> i32 { 2 }\n",
                  deps='\n[dependencies]\nutil = { path = "../util" }\n')
        write_app(app, "app", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nutil = { path = "../util" }\n')
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "cycle" in res.stderr, res.stderr


def feature_manifest(name, features, extra=""):
    return (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + extra
        + features
    )


def test_check_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = feature_manifest(
            "demo",
            "[features]\n"
            "default = [\"ffi\"]\n"
            "ffi = []\n"
            "extra = [\"ffi\"]\n",
        )
        source = """
#[cfg(feature = "ffi")]
const BASE: i32 = 100;
#[cfg(not(feature = "ffi"))]
const BASE: i32 = 200;
#[cfg(feature = "extra")]
fn extra() -> i32 { 7 }
#[cfg(not(feature = "extra"))]
fn extra() -> i32 { 0 }
fn main() -> i32 {
    println!("{}", BASE + extra());
    0
}
"""
        write_project(tmp, manifest, source=source)
        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "100\n", res.stdout

        res = run(["run", "--no-default-features"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "200\n", res.stdout

        res = run(["run", "--no-default-features", "--features", "extra"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "107\n", res.stdout

        res = run(["build", "--all-features"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        res = run(["run", "--features=missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown feature 'missing'" in res.stderr

        # check type-checks without emitting an artifact.
        (tmp / "target" / "host" / "dev" / "bin" / "demo").unlink(missing_ok=True)
        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Checking demo v0.1.0 (dev)" in res.stderr
        assert not (tmp / "target" / "host" / "dev" / "bin" / "demo").exists()

        write_project(tmp, manifest, source="fn main() -> i32 { missing + 1 }\n")
        res = run(["check"], cwd=tmp)
        assert res.returncode != 0
        assert "undefined" in res.stderr, res.stderr


def test_test_harness():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = feature_manifest(
            "tests",
            "[features]\n"
            "default = []\n"
            "extra = []\n",
        )
        source = """
fn main() -> i32 { 0 }
#[test]
fn passes() { assert_eq!(2 + 2, 4); }
#[test]
fn fails() { assert_eq!(1, 2); }
#[cfg(feature = "extra")]
#[test]
fn extra_test() { assert!(true); }
#[cfg(not(feature = "extra"))]
#[test]
fn no_extra() { assert!(true); }
"""
        write_project(tmp, manifest, source=source)
        res = run(["test"], cwd=tmp)
        assert res.returncode != 0, "failing test should fail the suite"
        assert "running 3 tests" in res.stdout, res.stdout
        assert "tests::passes ... ok" in res.stdout, res.stdout
        assert "tests::fails ... FAILED" in res.stdout, res.stdout
        assert "tests::no_extra ... ok" in res.stdout, res.stdout
        assert "2 passed; 1 failed" in res.stdout, res.stdout

        # Remove the failing test and check feature gating of test functions.
        write_project(tmp, manifest, source=source.replace(
            "#[test]\nfn fails() { assert_eq!(1, 2); }\n", ""))
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "running 2 tests" in res.stdout
        assert "tests::extra_test" not in res.stdout
        assert "2 passed; 0 failed" in res.stdout

        res = run(["test", "--features", "extra"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "tests::extra_test ... ok" in res.stdout
        assert "tests::no_extra" not in res.stdout

    # Library packages can run their tests without a binary entry point.
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(
            tmp,
            "mathlib",
            """
pub fn add(a: i32, b: i32) -> i32 { a + b }
#[test]
fn adds() { assert_eq!(add(2, 3), 5); }
""",
        )
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "mathlib::adds ... ok" in res.stdout
        assert "1 passed; 0 failed" in res.stdout


def test_targets_wasm_and_verilog():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = (
            "[package]\n"
            'name = "wasm-demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "[target.wasm]\n"
            'backend = "wasm"\n'
            "[target.fpga]\n"
            'backend = "verilog"\n'
            'flags = ["--gc-functions"]\n'
        )
        source = """
#[hw]
fn add(a: i32, b: i32) -> i32 { a + b }
fn main() -> i32 {
    add(20, 22)
}
"""
        write_project(tmp, manifest, source=source)
        res = run(["build", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        wasm = tmp / "target" / "wasm" / "dev" / "bin" / "wasm-demo.wasm"
        assert wasm.is_file()
        assert wasm.read_bytes()[:4] == b"\x00asm"
        if shutil.which("node"):
            res = run(["run", "--target", "wasm"], cwd=tmp)
            assert res.returncode == 42, (res.returncode, res.stderr)
            # Exercise the generated runner beyond the former 1024-byte buffer.
            if os.pathconf(tmp, "PC_PATH_MAX") > 1400:
                deep = tmp.joinpath(*(["p" * 180] * 6))
                write_project(deep, manifest, source=source)
                res = run(["run", "--target", "wasm"], cwd=deep)
                assert res.returncode == 42, (res.returncode, res.stderr)
                assert (deep / "target/cfg/wasm-runner.js").is_file()

        res = run(["build", "--target", "fpga"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        verilog = tmp / "target" / "fpga" / "dev" / "rtl" / "wasm-demo.v"
        assert verilog.is_file()
        assert "module add" in verilog.read_text()
        res = run(["run", "--target", "fpga"], cwd=tmp)
        assert res.returncode != 0
        assert "cannot be run directly" in res.stderr

        # Custom runner substitutes {artifact}.
        runner = tmp / "runner.js"
        runner.write_text("process.exit(0)\n")
        manifest2 = manifest + 'runner = ["node", "' + str(runner) + '", "{artifact}"]\n'
        # Attach runner to wasm target by replacing target section.
        manifest2 = (
            "[package]\n"
            'name = "wasm-demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "[target.wasm]\n"
            'backend = "wasm"\n'
            'runner = ["node", "' + str(runner) + '", "{artifact}"]\n'
        )
        write_project(tmp, manifest2, source=source)
        res = run(["run", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 0, res.stderr

    if shutil.which("node"):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            manifest = (
                "[package]\n"
                'name = "wasm-print"\n'
                'version = "0.1.0"\n'
                'language = "rust"\n'
                'kind = "bin"\n'
                "[target.wasm]\n"
                'backend = "wasm"\n'
            )
            write_project(
                tmp,
                manifest,
                source='fn main() -> i32 { println!("wasm says {}", 42); 0 }\n',
            )
            res = run(["run", "--target", "wasm"], cwd=tmp)
            assert res.returncode == 0, res.stderr
            assert res.stdout == "wasm says 42\n", res.stdout


def test_cache_lockfile_and_dep_rebuild():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(
            tmp / "base",
            "base",
            "pub fn value() -> i32 { 10 }\n",
        )
        app = tmp / "app"
        write_app(
            app,
            "app",
            "use base::value;\nfn main() -> i32 { println!(\"{}\", value()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "10\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        artifact = app / "target" / "host" / "dev" / "bin" / "app"
        mtime = artifact.stat().st_mtime_ns
        lock_path = app / "cfpkg.lock"
        lock_before = lock_path.read_text()
        assert 'name = "base"' in lock_before
        assert 'path = "../base"' in lock_before
        assert re.search(r'checksum = "[0-9a-f]{64}"', lock_before)

        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "Compiling" not in res.stderr
        assert artifact.stat().st_mtime_ns == mtime
        assert lock_path.read_text() == lock_before

        # Editing the path dependency changes its checksum, rebuilds, and
        # updates the lockfile.
        (tmp / "base" / "src" / "lib.rs").write_text("pub fn value() -> i32 { 55 }\n")
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "55\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert artifact.stat().st_mtime_ns != mtime
        lock_after = lock_path.read_text()
        assert lock_after != lock_before
        assert 'name = "base"' in lock_after

        res = run(["check"], cwd=app)
        assert res.returncode == 0, res.stderr
        res = run(["check"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr


def test_graph_and_check_cache():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg-home"
        env = dict(os.environ, CFPKG_HOME=str(home), CFPKG_OFFLINE="1",
                   CFPKG_ASSUME_DEPS_CHECKED="0")
        env.pop("CFPKG_NO_CACHE", None)
        write_lib(tmp / "base", "base",
                  "pub fn value() -> i32 { 10 }\n")
        app = tmp / "app"
        write_app(
            app, "app",
            "fn main() -> i32 { println!(\"{}\", base::value()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        graph_dir = home / "cache" / "graphs"
        check_dir = home / "cache" / "checks"
        assert len(list(graph_dir.glob("*.graph"))) == 1
        assert len(list(check_dir.glob("*.ok"))) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "status " in graph_text
        assert "trusted " not in graph_text
        ok_file = next(check_dir.glob("*.ok"))
        assert "cfpkg-check-v1" in ok_file.read_text()
        assert "cfabric " in ok_file.read_text()

        # Force the compiler invocation again: the resolved target graph must
        # come from the graph cache and the dependency from the check cache.
        shutil.rmtree(app / "target" / "cfg" / "fingerprints")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert "Checking app v0.1.0 (dev)" in res.stderr
        assert len(list(graph_dir.glob("*.graph"))) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted base\n" in graph_text

        # Changing the dependency tree/source invalidates its cached checksum;
        # a newly introduced type error must still be reported.
        (tmp / "base" / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { missing_symbol }\n"
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        assert "undefined variable 'missing_symbol'" in res.stderr
        assert len(list(graph_dir.glob("*.graph"))) >= 2


def test_assume_deps_checked_and_failure_progress():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg-home"
        env = dict(os.environ, CFPKG_HOME=str(home), CFPKG_OFFLINE="1",
                   CFPKG_ASSUME_DEPS_CHECKED="0")
        env.pop("CFPKG_NO_CACHE", None)
        write_lib(tmp / "d1", "d1", "pub fn a() -> i32 { 1 }\n")
        write_lib(tmp / "d2", "d2", "pub fn b() -> i32 { missing_symbol }\n")
        app = tmp / "app"
        write_app(
            app, "app", "fn main() -> i32 { d1::a() + d2::b() }\n",
            deps=('\n[dependencies]\n'
                  'd1 = { path = "../d1" }\n'
                  'd2 = { path = "../d2" }\n'),
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        assert "missing_symbol" in res.stderr
        check_dir = home / "cache" / "checks"
        ok_files = list(check_dir.glob("*.ok"))
        assert len(ok_files) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted " not in graph_text

        # The dependency that completed before the failure is now cached.
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" in graph_text

        # Simulate a stale cfabric identity in the cache entry. By default the
        # dependency is rechecked; the explicit dev flag reuses it.
        ok_file = ok_files[0]
        text = ok_file.read_text()
        lines = text.splitlines()
        lines[1] = "cfabric stale-id"
        ok_file.write_text("\n".join(lines) + "\n")
        res = run(["check", "--assume-deps-checked"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" in graph_text

        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" not in graph_text

        # Fixing the second dependency lets it complete and enter the cache.
        (tmp / "d2" / "src" / "lib.rs").write_text("pub fn b() -> i32 { 2 }\n")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert len(list(check_dir.glob("*.ok"))) == 2


def test_workspace_restore_failure():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "workspace"
        root.mkdir()
        (root / "cfabric.toml").write_text('[workspace]\nmembers = ["app"]\n')
        # A successful runner can still make the original directory unavailable.
        runner = root / "move.py"
        runner.write_text("from pathlib import Path\n"
                          "root = Path(__file__).parent\n"
                          "root.rename(root.with_name('moved'))\n")
        target = f'[target.host]\nrunner = ["python3", "{runner}"]\n'
        write_project(root / "app", simple_manifest("app", target))
        res = run(["run", "-p", "app"], cwd=root)
        assert res.returncode != 0
        assert "cannot restore working directory" in res.stderr, res.stderr


def test_workspaces():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'exclude = ["crates/ignored"]\n'
        )
        shared = tmp / "crates" / "shared"
        app1 = tmp / "crates" / "app1"
        app2 = tmp / "crates" / "app2"
        ignored = tmp / "crates" / "ignored"
        write_lib(
            shared,
            "shared",
            "pub fn value() -> i32 { 40 }\n"
            "#[test]\nfn shared_test() { assert_eq!(value(), 40); }\n",
        )
        dep = '\n[dependencies]\nshared = { path = "../shared" }\n'
        write_app(
            app1,
            "app1",
            "use shared::value;\n"
            "#[test]\nfn app1_test() { assert!(value() > 0); }\n"
            "fn main() -> i32 { println!(\"{}\", value() + 1); 0 }\n",
            deps=dep,
        )
        write_app(
            app2,
            "app2",
            "use shared::value;\n"
            "#[test]\nfn app2_test() { assert!(value() > 0); }\n"
            "fn main() -> i32 { println!(\"{}\", value() + 2); 0 }\n",
            deps=dep,
        )
        write_app(ignored, "ignored", "fn main() -> i32 { 0 }\n")
        ignored_manifest = (ignored / "cfabric.toml").read_text()
        (ignored / "cfabric.toml").write_text(ignored_manifest + dep)

        # Build every member from the workspace root using the shared target dir.
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        bin1 = tmp / "target" / "host" / "dev" / "bin" / "app1"
        bin2 = tmp / "target" / "host" / "dev" / "bin" / "app2"
        assert bin1.is_file() and bin2.is_file()
        assert not (tmp / "target" / "host" / "dev" / "bin" / "ignored").exists()
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "Compiling app2 v0.1.0 (dev)" in res.stderr
        assert "Checking shared v0.1.0 (dev)" in res.stderr

        lock = (tmp / "cfpkg.lock").read_text()
        for name in ('"app1"', '"app2"', '"shared"'):
            assert f"name = {name}" in lock
        assert "ignored" not in lock

        # Shared workspace lockfile -> no-op rebuild is fresh.
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh") == 3, res.stderr

        # Package selection and workspace run.
        res = run(["run", "-p", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "41\n"
        res = run(["run"], cwd=tmp)
        assert res.returncode != 0
        assert "multiple binaries" in res.stderr
        res = run(["run", "--package=app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "-p", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "not a member" in res.stderr

        # Building inside a member uses the workspace target directory.
        res = run(["build"], cwd=app1)
        assert res.returncode == 0, res.stderr
        assert "Fresh app1 v0.1.0 (dev)" in res.stderr
        assert not (app1 / "target").exists()
        assert bin1.is_file()

        # Editing a shared library rebuilds both dependent members.
        (shared / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 50 }\n"
            "#[test]\nfn shared_test() { assert_eq!(value(), 50); }\n"
        )
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "Compiling app2 v0.1.0 (dev)" in res.stderr
        res = run(["run", "-p", "app1"], cwd=tmp)
        assert res.stdout == "51\n"

        # Workspace tests run for every member.
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "shared::shared_test ... ok" in res.stdout
        assert "app1::app1_test ... ok" in res.stdout
        assert "app2::app2_test ... ok" in res.stdout
        res = run(["test", "-p", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1::app1_test ... ok" in res.stdout
        assert "app2::app2_test" not in res.stdout

        res = run(["clean"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert not (tmp / "target").exists()


def test_multiple_binary_targets():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = (
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[[bin]]\n"
            'name = "one"\n'
            'path = "src/one.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "two"\n'
            'path = "src/two.rs"\n'
        )
        write_project(tmp, manifest, source=None)
        (tmp / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one"); 0 }\n'
            "#[test]\nfn one_test() { assert!(true); }\n"
        )
        (tmp / "src" / "two.rs").write_text(
            'fn main() -> i32 { println!("two"); 0 }\n'
            "#[test]\nfn two_test() { assert!(true); }\n"
        )

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        one_bin = tmp / "target" / "host" / "dev" / "bin" / "one"
        two_bin = tmp / "target" / "host" / "dev" / "bin" / "two"
        assert one_bin.is_file() and two_bin.is_file()
        assert res.stderr.count("Compiling multi v0.1.0 (dev)") == 2
        mtime_one = one_bin.stat().st_mtime_ns
        mtime_two = two_bin.stat().st_mtime_ns

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 2
        assert "Compiling" not in res.stderr
        assert one_bin.stat().st_mtime_ns == mtime_one
        assert two_bin.stat().st_mtime_ns == mtime_two

        # Rebuilding only one binary leaves the other untouched.
        (tmp / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one!"); 0 }\n'
            "#[test]\nfn one_test() { assert!(true); }\n"
        )
        res = run(["build", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Compiling multi v0.1.0 (dev)" in res.stderr
        assert one_bin.stat().st_mtime_ns != mtime_one
        assert two_bin.stat().st_mtime_ns == mtime_two

        res = run(["run"], cwd=tmp)
        assert res.returncode != 0
        assert "multiple binary targets; use --bin" in res.stderr
        res = run(["run", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "one!\n"
        res = run(["run", "--bin=two"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "two\n"
        res = run(["run", "--bin", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown binary target 'missing'" in res.stderr

        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Checking multi v0.1.0 (dev)") == 2
        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 2
        res = run(["check", "--bin", "two"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 1
        res = run(["check", "--lib"], cwd=tmp)
        assert res.returncode != 0
        assert "has no library target" in res.stderr
        res = run(["build", "--lib"], cwd=tmp)
        assert res.returncode != 0
        assert "has no library target" in res.stderr

        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "one::one_test ... ok" in res.stdout
        assert "two::two_test ... ok" in res.stdout
        assert "test result: ok. 2 passed; 0 failed" in res.stdout
        res = run(["test", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "one::one_test ... ok" in res.stdout
        assert "two_test" not in res.stdout
        assert "test result: ok. 1 passed; 0 failed" in res.stdout

        res = run(["build", "--bin", "one", "--lib"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["build", "--bin"], cwd=tmp)
        assert res.returncode == 2
        assert "--bin requires a target name" in res.stderr


def test_mixed_library_and_binary_package():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        demo = tmp / "demo"
        manifest = (
            "[package]\n"
            'name = "demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[lib]\n"
            'name = "calc"\n'
            'path = "src/lib.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "tool"\n'
            'path = "src/main.rs"\n'
        )
        write_project(demo, manifest, source=None)
        (demo / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 40 }\n"
            "#[test]\nfn calc_test() { assert_eq!(value(), 40); }\n"
        )
        (demo / "src" / "main.rs").write_text(
            "use calc::value;\n"
            "#[test]\nfn tool_test() { assert!(value() > 0); }\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        tool_bin = demo / "target" / "host" / "dev" / "bin" / "tool"
        assert tool_bin.is_file()
        assert "Compiling demo v0.1.0 (dev)" in res.stderr

        res = run(["run", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        assert "Fresh demo v0.1.0 (dev)" in res.stderr

        res = run(["check"], cwd=demo)
        assert res.returncode == 0, res.stderr
        res = run(["check", "--lib"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh demo v0.1.0 (dev)") == 1
        res = run(["check", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh demo v0.1.0 (dev)") == 1

        res = run(["test", "--lib"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "calc::calc_test ... ok" in res.stdout
        assert "tool_test" not in res.stdout
        res = run(["test", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "tool_test ... ok" in res.stdout
        res = run(["build", "--lib"], cwd=demo)
        assert res.returncode != 0
        assert "cannot build a library package as the root" in res.stderr
        res = run(["run", "--lib"], cwd=demo)
        assert res.returncode != 0
        assert "cannot run a library target" in res.stderr

        # A mixed package can be used as a path dependency through its library.
        app = tmp / "app"
        write_app(
            app,
            "app",
            "use calc::value;\n"
            'fn main() -> i32 { println!("{}", value()); 0 }\n',
            deps='\n[dependencies]\ndemo = { path = "../demo" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"


def test_import_cargo_multiple_and_mixed_targets():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src" / "bin").mkdir(parents=True)
        (tmp / "Cargo.toml").write_text(
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
        )
        (tmp / "src" / "lib.rs").write_text("pub fn value() -> i32 { 40 }\n")
        (tmp / "src" / "main.rs").write_text(
            "use multi::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        (tmp / "src" / "bin" / "helper.rs").write_text(
            'fn main() -> i32 { println!("helper"); 0 }\n'
        )
        res = run(["import-cargo"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        manifest = (tmp / "cfabric.toml").read_text()
        assert 'kind = "bin"' in manifest
        assert "[lib]" in manifest
        assert manifest.count("[[bin]]") == 2
        assert 'name = "multi"' in manifest
        assert 'name = "helper"' in manifest

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "dev" / "bin" / "multi").is_file()
        assert (tmp / "target" / "host" / "dev" / "bin" / "helper").is_file()
        res = run(["run", "--bin", "multi"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--bin", "helper"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "helper\n"


def test_workspace_target_filters():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
        )
        for name, message in (("app1", "41"), ("app2", "42")):
            member = tmp / "crates" / name
            write_app(
                member,
                name,
                f'fn main() -> i32 {{ println!("{message}"); 0 }}\n',
            )

        res = run(["run", "--bin", "app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--bin", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "defines binary target 'missing'" in res.stderr
        res = run(["check", "--bin", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr
        # Only app1 was checked, not app2.
        assert res.stderr.count("Checking app1 v0.1.0 (dev)") == 1
        assert "app2" not in res.stderr
        res = run(["run", "-p", "app1", "--bin", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "41\n"


def test_dependency_renames_and_aliases():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        real = tmp / "real"
        write_lib(real, "real", "pub fn value() -> i32 { 40 }\n")

        app1 = tmp / "app1"
        write_app(
            app1,
            "app1",
            "use alias::value;\n"
            'fn main() -> i32 { println!("{}", value()); 0 }\n',
            deps='\n[dependencies]\nalias = { package = "real", path = "../real" }\n',
        )
        res = run(["run"], cwd=app1)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"
        graph = (app1 / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate alias " in graph
        assert "dep app1 alias" in graph
        lock = (app1 / "cfpkg.lock").read_text()
        assert 'name = "real"' in lock
        assert 'deps = ["real"]' in lock

        # A dependency key that differs from the package name needs package = "..." .
        bad = tmp / "bad"
        write_app(
            bad,
            "bad",
            "use alias::value;\nfn main() -> i32 { println!(\"{}\", value()); 0 }\n",
            deps='\n[dependencies]\nalias = { path = "../real" }\n',
        )
        res = run(["build"], cwd=bad)
        assert res.returncode != 0
        assert "use package = \"real\" to rename" in res.stderr

        # The same package can be exposed through two aliases at once.
        app2 = tmp / "app2"
        write_app(
            app2,
            "app2",
            "fn main() -> i32 { println!(\"{}\", foo::value() + bar::value()); 0 }\n",
            deps=(
                "\n[dependencies]\n"
                'foo = { package = "real", path = "../real" }\n'
                'bar = { package = "real", path = "../real" }\n'
            ),
        )
        res = run(["run"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "80\n"
        graph = (app2 / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate foo " in graph and "crate bar " in graph
        assert "dep app2 foo" in graph and "dep app2 bar" in graph
        lock = (app2 / "cfpkg.lock").read_text()
        assert 'deps = ["real"]' in lock
        assert '"real", "real"' not in lock


def test_optional_dependencies_and_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "maybe", "maybe", "pub fn magic() -> i32 { 7 }\n")

        opt = tmp / "opt"
        write_project(
            opt,
            "[package]\n"
            'name = "opt"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
            source=(
                '#[cfg(feature = "with-maybe")]\n'
                'fn main() -> i32 { println!("{}", maybe::magic()); 0 }\n'
                '#[cfg(not(feature = "with-maybe"))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        res = run(["run"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        graph = (opt / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate maybe " in graph
        assert "dep opt maybe" in graph

        res = run(["run"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        assert "Fresh opt v0.1.0 (dev)" in res.stderr

        res = run(["run", "--no-default-features"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        graph = (opt / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate maybe " not in graph
        res = run(["run", "--no-default-features", "--features", "with-maybe"],
                  cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"

        # Optional dependencies also get an implicit feature of the same name.
        implicit = tmp / "implicit"
        write_project(
            implicit,
            "[package]\n"
            'name = "implicit"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["maybe"]\n',
            source=(
                '#[cfg(feature = "maybe")]\n'
                'fn main() -> i32 { println!("{}", maybe::magic()); 0 }\n'
                '#[cfg(not(feature = "maybe"))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        res = run(["run"], cwd=implicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        res = run(["run", "--no-default-features"], cwd=implicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"


def test_dependency_feature_propagation():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "featlib"
        write_lib(
            lib,
            "featlib",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps='\n[features]\ndefault = ["magic"]\nmagic = []\n',
        )
        main = 'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n'

        default_app = tmp / "default-app"
        write_app(
            default_app,
            "default-app",
            main,
            deps='\n[dependencies]\nfeatlib = { path = "../featlib" }\n',
        )
        res = run(["run"], cwd=default_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        no_default = tmp / "no-default"
        write_app(
            no_default,
            "no-default",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
            ),
        )
        res = run(["run"], cwd=no_default)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"

        explicit = tmp / "explicit"
        write_app(
            explicit,
            "explicit",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false, '
                'features = ["magic"] }\n'
            ),
        )
        res = run(["run"], cwd=explicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        member = tmp / "member"
        write_app(
            member,
            "member",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
                "\n[features]\n"
                'default = ["boost"]\n'
                'boost = ["featlib/magic"]\n'
            ),
        )
        res = run(["run"], cwd=member)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features"], cwd=member)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"


def test_import_cargo_dependency_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        real = tmp / "real"
        (real / "src").mkdir(parents=True)
        (real / "Cargo.toml").write_text(
            "[package]\n"
            'name = "real"\n'
            'version = "0.2.0"\n'
            "\n"
            "[features]\n"
            'default = ["magic"]\n'
            "magic = []\n"
        )
        (real / "src" / "lib.rs").write_text(
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n"
        )
        maybe = tmp / "maybe"
        (maybe / "src").mkdir(parents=True)
        (maybe / "Cargo.toml").write_text(
            "[package]\n"
            'name = "maybe"\n'
            'version = "0.1.0"\n'
        )
        (maybe / "src" / "lib.rs").write_text("pub fn magic() -> i32 { 7 }\n")

        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            "\n"
            "[dependencies]\n"
            'alias = { package = "real", path = "../real", '
            'default-features = false, features = ["magic"] }\n'
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n'
            'extra = ["alias/magic"]\n'
        )
        (app / "src" / "main.rs").write_text(
            '#[cfg(feature = "with-maybe")]\n'
            'fn main() -> i32 { println!("{} {}", alias::value(), maybe::magic()); 0 }\n'
            '#[cfg(not(feature = "with-maybe"))]\n'
            'fn main() -> i32 { println!("{}", alias::value()); 0 }\n'
        )
        for pkg in (real, maybe, app):
            res = run(["import-cargo"], cwd=pkg)
            assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert 'alias = { path = "../real", package = "real", default-features = false, features = ["magic"] }' in manifest
        assert 'maybe = { path = "../maybe", optional = true }' in manifest
        assert 'with-maybe = ["dep:maybe"]' in manifest
        assert 'extra = ["alias/magic"]' in manifest

        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42 7\n"
        res = run(["run", "--no-default-features"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_tree_and_metadata():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
        )
        base = tmp / "crates" / "base"
        write_lib(base, "base", "pub fn value() -> i32 { 40 }\n")
        maybe = tmp / "crates" / "maybe"
        write_lib(maybe, "maybe", "pub fn extra() -> i32 { 2 }\n")
        app = tmp / "crates" / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'base = { path = "../base" }\n'
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
            source=(
                "use base::value;\n"
                '#[cfg(feature = "with-maybe")]\n'
                "#[allow(dead_code)]\n"
                "fn extra() -> i32 { maybe::extra() }\n"
                'fn main() -> i32 { println!("{}", value()); 0 }\n'
            ),
        )

        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        assert "├──" in res.stdout or "└──" in res.stdout
        res = run(["tree", "--depth", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        res = run(["tree", "--depth", "0"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " not in res.stdout
        res = run(["tree", "--no-default-features"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " not in res.stdout
        res = run(["tree"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        res = run(["tree", "--workspace"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        res = run(["tree", "-p", "base"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "app v0.1.0 " not in res.stdout
        res = run(["tree", "-p", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "not a member" in res.stderr or "not found" in res.stderr
        res = run(["tree", "--depth", "bad"], cwd=app)
        assert res.returncode == 2
        assert "invalid depth" in res.stderr
        res = run(["tree", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr

        res = run(["metadata"], cwd=app)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert meta["version"] == 1
        assert re.fullmatch(r"\d+\.\d+\.\d+", meta["cfpkg_version"])
        assert Path(meta["workspace_root"]) == tmp.resolve()
        assert Path(meta["target_directory"]) == (tmp / "target").resolve()
        names = sorted(pkg["name"] for pkg in meta["packages"])
        assert names == ["app", "base", "maybe"]
        members = sorted(meta["workspace_members"])
        assert len(members) == 3
        app_pkg = next(pkg for pkg in meta["packages"] if pkg["name"] == "app")
        assert app_pkg["id"] in members
        assert any(m == app_pkg["id"] for m in members)
        assert any(t["name"] == "app" and t["kind"] == ["bin"]
                   for t in app_pkg["targets"])
        assert app_pkg["features"] == {
            "default": ["with-maybe"],
            "with-maybe": ["dep:maybe"],
        }
        deps = {dep["name"]: dep for dep in app_pkg["dependencies"]}
        assert Path(deps["base"]["path"]) == base.resolve()
        assert deps["maybe"]["optional"] is True
        assert meta["resolve"]["root"] == app_pkg["id"]
        resolve_nodes = {node["id"]: node for node in meta["resolve"]["nodes"]}
        app_node = resolve_nodes[app_pkg["id"]]
        base_pkg = next(pkg for pkg in meta["packages"] if pkg["name"] == "base")
        assert base_pkg["id"] in app_node["dependencies"]
        assert "default" in app_node["features"]
        assert "with-maybe" in app_node["features"]

        res = run(["metadata"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        ws_meta = json.loads(res.stdout)
        assert ws_meta["resolve"]["root"] is None
        assert len(ws_meta["workspace_members"]) == 3

        res = run(["metadata", "--no-deps"], cwd=app)
        assert res.returncode == 0, res.stderr
        nd_meta = json.loads(res.stdout)
        assert len(nd_meta["packages"]) == 3
        assert nd_meta["resolve"] is None

        res = run(["metadata", "--format-version", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert json.loads(res.stdout)["version"] == 1
        res = run(["metadata", "--format-version=2"], cwd=app)
        assert res.returncode != 0
        assert "unsupported metadata format version" in res.stderr
        res = run(["metadata", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_add_and_remove_commands():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = tmp / "base"
        extra = tmp / "extra"
        write_lib(base, "base", "pub fn value() -> i32 { 40 }\n")
        write_lib(
            extra,
            "extra",
            "pub fn more() -> i32 { 2 }\n",
            deps='\n[features]\na = []\nb = []\n',
        )
        app = tmp / "app"
        write_project(
            app,
            "# top comment\n"
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[features]\n"
            'default = []\n',
            source=(
                "use base::value;\n"
                'fn main() -> i32 { println!("{}", value()); 0 }\n'
            ),
        )

        res = run(["add", "base", "--path", "../base"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Added base to [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert "# top comment" in manifest
        assert 'base = { path = "../base" }' in manifest
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"

        # Updating an existing dependency replaces its entry.
        res = run(["add", "base", "--path", "../base", "--optional"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Updated base in [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert manifest.count('base = { path = "../base"') == 1
        assert "optional = true" in manifest

        res = run(
            ["add", "alias", "--package", "extra", "--path", "../extra",
             "--no-default-features", "--features", "a,b"],
            cwd=app,
        )
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert ('alias = { path = "../extra", package = "extra", '
                'default-features = false, features = ["a", "b"] }') in manifest

        res = run(
            ["add", "basedev", "--package", "base", "--path", "../base",
             "--dev"],
            cwd=app,
        )
        assert res.returncode == 0, res.stderr
        assert "Added basedev to [dev-dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert "[dev-dependencies]" in manifest
        assert 'basedev = { path = "../base", package = "base" }' in manifest

        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "extra v0.1.0 " in res.stdout

        res = run(["remove", "base"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Removed base from [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert 'base = { path = "../base", optional = true }' not in manifest
        assert "basedev" in manifest
        res = run(["remove", "basedev", "--dev"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert "basedev" not in manifest
        res = run(["remove", "missing"], cwd=app)
        assert res.returncode != 0
        assert "not found in [dependencies]" in res.stderr

        # Feature references protect optional dependencies from removal.
        dep = tmp / "maybe"
        write_lib(dep, "maybe", "pub fn m() -> i32 { 1 }\n")
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
        )
        res = run(["remove", "maybe"], cwd=app)
        assert res.returncode != 0
        assert "referenced by feature 'with-maybe'" in res.stderr

        # Error handling.
        res = run(["add", "base"], cwd=app)
        assert res.returncode == 2
        assert "missing --path" in res.stderr
        res = run(["add", "bad name", "--path", "../base"], cwd=app)
        assert res.returncode == 2
        assert "invalid dependency name" in res.stderr
        res = run(["add", "base", "--path", "../missing"], cwd=app)
        assert res.returncode != 0
        assert "is not a directory" in res.stderr
        res = run(["add", "wrong", "--path", "../base"], cwd=app)
        assert res.returncode != 0
        assert "use --package base to rename" in res.stderr
        res = run(["remove", "base", "--dev"], cwd=app)
        assert res.returncode != 0
        assert "not found in [dev-dependencies]" in res.stderr
        res = run(["add", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_build_scripts():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        manifest = (
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
        )
        write_project(
            app,
            manifest,
            source=(
                '#[cfg(from_build)]\n'
                'fn main() -> i32 { println!("from"); 0 }\n'
                '#[cfg(other_cfg)]\n'
                'fn main() -> i32 { println!("other"); 0 }\n'
                '#[cfg(not(any(from_build, other_cfg)))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:rerun-if-changed=src/main.rs");\n'
            '    println!("cargo:rustc-check-cfg=cfg(from_build)");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            '    println!("cargo:warning=hello from build");\n'
            "}\n"
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"
        assert "warning: app: hello from build" in res.stderr
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"
        assert "Fresh app v0.1.0 (dev)" in res.stderr

        # Changing build script cfg output invalidates the fingerprint.
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=other_cfg"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "other\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        (app / "build.rs").write_text(
            'fn main() { println!("cargo::warning=no cfg now"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        assert "warning: app: no cfg now" in res.stderr

        # build = false disables an existing build.rs.
        (app / "cfabric.toml").write_text(manifest + "build = false\n")
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        assert "warning:" not in res.stderr

        # Explicit build script paths.
        (app / "tools").mkdir()
        (app / "tools" / "gen.rs").write_text(
            'fn main() { println!("cargo::rustc-cfg=other_cfg"); }\n'
        )
        (app / "cfabric.toml").write_text(
            manifest + 'build = "tools/gen.rs"\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "other\n"

        # Compile and runtime failures surface as errors.
        (app / "cfabric.toml").write_text(manifest + 'build = "bad.rs"\n')
        (app / "bad.rs").write_text("not rust\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "failed to compile build script" in res.stderr
        (app / "cfabric.toml").write_text(manifest)
        (app / "build.rs").write_text("fn main() -> i32 { 7 }\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "build script for package 'app' failed (exit 7)" in res.stderr

        # Build scripts run for path dependencies as well.
        lib = tmp / "genlib"
        write_lib(
            lib,
            "genlib",
            '#[cfg(dep_cfg)]\n'
            "pub fn value() -> i32 { 40 }\n"
            '#[cfg(not(dep_cfg))]\n'
            "pub fn value() -> i32 { 1 }\n",
        )
        (lib / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=dep_cfg"); }\n'
        )
        dep_app = tmp / "dep_app"
        write_app(
            dep_app,
            "dep_app",
            'fn main() -> i32 { println!("{}", genlib::value()); 0 }\n',
            deps='\n[dependencies]\ngenlib = { path = "../genlib" }\n',
        )
        res = run(["run"], cwd=dep_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"


def test_build_script_cache_and_rerun_directives():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "watched.txt").write_text("one\n")
        (tmp / "assets").mkdir()
        (tmp / "assets" / "data.txt").write_text("a\n")

        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                '#[cfg(build_ok)]\n'
                'fn main() -> i32 { println!("ok"); 0 }\n'
                '#[cfg(not(build_ok))]\n'
                'fn main() -> i32 { println!("off"); 0 }\n'
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=script ran");\n'
            '    println!("cargo:rustc-cfg=build_ok");\n'
            '    println!("cargo:rerun-if-changed=../watched.txt");\n'
            '    println!("cargo:rerun-if-changed=../assets");\n'
            '    println!("cargo:rerun-if-env-changed=CFPKG_TEST_ENV");\n'
            "}\n"
        )

        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "warning: app: script ran" in res.stderr
        assert list((app / "target" / "cfg" / "build").glob("*/build"))

        # Cached build script does not rerun and does not replay warnings.
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "script ran" not in res.stderr

        # Watched file changes rerun the script, even if the package is fresh.
        (tmp / "watched.txt").write_text("two\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # Watched directory changes also rerun the script.
        (tmp / "assets" / "data.txt").write_text("b\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # Changes to unrelated package files rebuild the package but do not
        # rerun the script once rerun-if-changed directives are present.
        (app / "src" / "main.rs").write_text(
            '#[cfg(build_ok)]\n'
            'fn main() -> i32 { println!("ok!"); 0 }\n'
            '#[cfg(not(build_ok))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "script ran" not in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # rerun-if-env-changed tracks exact environment values.
        env = os.environ.copy()
        env.pop("CFPKG_TEST_ENV", None)
        res = run(["build"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr
        env1 = env.copy()
        env1["CFPKG_TEST_ENV"] = "one"
        res = run(["build"], cwd=app, env=env1)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        res = run(["build"], cwd=app, env=env1)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr
        env2 = env.copy()
        env2["CFPKG_TEST_ENV"] = "two"
        res = run(["build"], cwd=app, env=env2)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr

        # Without rerun directives, any package tree change reruns the script.
        plain = tmp / "plain"
        write_project(
            plain,
            "[package]\n"
            'name = "plain"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                '#[cfg(from_build)]\n'
                'fn main() -> i32 { println!("on"); 0 }\n'
                '#[cfg(not(from_build))]\n'
                'fn main() -> i32 { println!("off"); 0 }\n'
            ),
        )
        (plain / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=plain ran");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            "}\n"
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: plain ran" in res.stderr
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "plain ran" not in res.stderr
        (plain / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("on!"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: plain ran" in res.stderr
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "plain ran" not in res.stderr

        # A failed script does not poison the cache; fixing it works again.
        (plain / "build.rs").write_text("fn main() -> i32 { 5 }\n")
        res = run(["build"], cwd=plain)
        assert res.returncode != 0
        assert "failed (exit 5)" in res.stderr
        (plain / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=recovered");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            "}\n"
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: recovered" in res.stderr


def test_import_cargo_build_scripts():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        auto = tmp / "auto"
        (auto / "src").mkdir(parents=True)
        (auto / "Cargo.toml").write_text(
            "[package]\n"
            'name = "auto"\n'
            'version = "0.1.0"\n'
        )
        (auto / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        (auto / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("from"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import-cargo"], cwd=auto)
        assert res.returncode == 0, res.stderr
        auto_manifest = (auto / "cfabric.toml").read_text()
        assert "build =" not in auto_manifest
        res = run(["run"], cwd=auto)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"

        custom = tmp / "custom"
        (custom / "src").mkdir(parents=True)
        (custom / "tools").mkdir()
        (custom / "Cargo.toml").write_text(
            "[package]\n"
            'name = "custom"\n'
            'version = "0.1.0"\n'
            'build = "tools/gen.rs"\n'
        )
        (custom / "tools" / "gen.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=custom_cfg"); }\n'
        )
        (custom / "src" / "main.rs").write_text(
            '#[cfg(custom_cfg)]\n'
            'fn main() -> i32 { println!("custom"); 0 }\n'
            '#[cfg(not(custom_cfg))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import-cargo"], cwd=custom)
        assert res.returncode == 0, res.stderr
        manifest = (custom / "cfabric.toml").read_text()
        assert 'build = "tools/gen.rs"' in manifest
        res = run(["run"], cwd=custom)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "custom\n"

        disabled = tmp / "disabled"
        (disabled / "src").mkdir(parents=True)
        (disabled / "Cargo.toml").write_text(
            "[package]\n"
            'name = "disabled"\n'
            'version = "0.1.0"\n'
            "build = false\n"
        )
        (disabled / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        (disabled / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("from"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import-cargo"], cwd=disabled)
        assert res.returncode == 0, res.stderr
        manifest = (disabled / "cfabric.toml").read_text()
        assert "build = false" in manifest
        res = run(["run"], cwd=disabled)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "off\n"


def test_weak_dependency_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "featlib"
        write_lib(
            lib,
            "featlib",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps='\n[features]\nmagic = []\n',
        )

        # Weak reference on a non-optional dependency applies its feature.
        plain = tmp / "plain"
        write_app(
            plain,
            "plain",
            'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
                "\n[features]\n"
                'default = ["boost"]\n'
                'boost = ["featlib?/magic"]\n'
            ),
        )
        res = run(["run"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"

        # A weak reference does not activate an optional dependency by itself.
        optional = tmp / "optional"
        write_app(
            optional,
            "optional",
            '#[cfg(feature = "with-lib")]\n'
            'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n'
            '#[cfg(not(feature = "with-lib"))]\n'
            'fn main() -> i32 { println!("none"); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", optional = true, '
                'default-features = false }\n'
                "\n[features]\n"
                'default = ["with-lib"]\n'
                'with-lib = ["dep:featlib", "featlib?/magic"]\n'
                'boost = ["featlib?/magic"]\n'
            ),
        )
        res = run(["run"], cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features", "--features", "boost"],
                  cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        graph = (optional / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate featlib " not in graph
        res = run(["run", "--no-default-features", "--features",
                   "boost,with-lib"], cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_workspace_default_members():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'default-members = ["crates/app1"]\n'
        )
        core = tmp / "crates" / "core"
        write_lib(core, "core", "pub fn base() -> i32 { 10 }\n")
        app1 = tmp / "crates" / "app1"
        write_app(
            app1,
            "app1",
            "use core::base;\n"
            'fn main() -> i32 { println!("{}", base() + 1); 0 }\n',
            deps='\n[dependencies]\ncore = { path = "../core" }\n',
        )
        app2 = tmp / "crates" / "app2"
        write_app(
            app2,
            "app2",
            "use core::base;\n"
            'fn main() -> i32 { println!("{}", base() + 2); 0 }\n',
            deps='\n[dependencies]\ncore = { path = "../core" }\n',
        )

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        bin1 = tmp / "target" / "host" / "dev" / "bin" / "app1"
        bin2 = tmp / "target" / "host" / "dev" / "bin" / "app2"
        assert bin1.is_file()
        assert not bin2.exists()
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "app2" not in res.stderr
        lock = (tmp / "cfpkg.lock").read_text()
        for name in ('"app1"', '"app2"', '"core"'):
            assert f"name = {name}" in lock

        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "11\n"

        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr
        assert "app2" not in res.stderr

        res = run(["build", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert bin1.is_file() and bin2.is_file()
        assert "app2" in res.stderr

        res = run(["check", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr and "app2" in res.stderr
        assert "core" in res.stderr

        # Running from a member still builds that member, while --workspace
        # selects the whole workspace.
        run(["clean"], cwd=tmp)
        res = run(["build"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert bin2.is_file() and not bin1.exists()
        run(["clean"], cwd=tmp)
        res = run(["build", "--workspace"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert bin1.is_file() and bin2.is_file()

        res = run(["build", "--bin", "app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app2" in res.stderr

        res = run(["metadata"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 3

        res = run(["tree"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1 v0.1.0 " in res.stdout
        assert "app2 v0.1.0 " not in res.stdout
        res = run(["tree", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1 v0.1.0 " in res.stdout
        assert "app2 v0.1.0 " in res.stdout


def test_import_cargo_target_specific_deps_and_default_members():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "Cargo.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'default-members = ["crates/app"]\n'
        )
        base = tmp / "crates" / "base"
        (base / "src").mkdir(parents=True)
        (base / "Cargo.toml").write_text(
            "[package]\n"
            'name = "base"\n'
            'version = "0.1.0"\n'
            "\n"
            "[features]\n"
            "magic = []\n"
        )
        (base / "src" / "lib.rs").write_text(
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 40 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n"
        )
        app = tmp / "crates" / "app"
        (app / "src").mkdir(parents=True)
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            "\n"
            "[target.'cfg(unix)'.dependencies]\n"
            'base = { path = "../base" }\n'
            "\n"
            "[target.x86_64-unknown-linux-gnu.dependencies]\n"
            'base = { path = "../base" }\n'
            "\n"
            "[features]\n"
            'default = ["boost"]\n'
            'boost = ["base?/magic"]\n'
        )
        (app / "src" / "main.rs").write_text(
            "use base::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        res = run(["import-cargo", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "target-specific [dependencies] under [target.cfg(unix)] applied unconditionally" in res.stderr
        assert "ignoring duplicate target-specific dependency 'base'" in res.stderr
        root = (tmp / "cfabric.toml").read_text()
        assert 'default-members = ["crates/app"]' in root
        app_manifest = (app / "cfabric.toml").read_text()
        assert 'base = { path = "../base" }' in app_manifest
        assert app_manifest.count("base = {") == 1
        assert 'boost = ["base?/magic"]' in app_manifest

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "dev" / "bin" / "app").is_file()
        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_package_archive():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "# package fixture\n"
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source='fn main() -> i32 { println!("packaged"); 0 }\n',
        )
        (app / "README.md").write_text("hello\n")
        (app / "src" / "nested").mkdir()
        (app / "src" / "nested" / "data.txt").write_text("data\n")
        (app / ".keep").write_text("keep\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr

        res = run(["package", "--list"], cwd=app)
        assert res.returncode == 0, res.stderr
        listed = set(res.stdout.splitlines())
        assert listed == {
            "cfabric.toml", "README.md", ".keep",
            "src/main.rs", "src/nested/data.txt",
        }
        archive = app / "target" / "package" / "app-0.1.0.tar"
        assert not archive.exists()

        res = run(["package"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Packaged app v0.1.0 to " in res.stdout
        assert archive.is_file()
        with tarfile.open(archive, "r:") as tar:
            names = set(tar.getnames())
            files = {m.name for m in tar.getmembers() if m.isfile()}
            assert files == {
                "cfabric.toml", "README.md", ".keep",
                "src/main.rs", "src/nested/data.txt",
            }
            assert not any(name.startswith("target") for name in names)
            assert "cfpkg.lock" not in names

        # Archives are deterministic and parent directories are created.
        custom = tmp / "out" / "deep" / "custom.tar"
        res = run(["package", "--output", str(custom)], cwd=app)
        assert res.returncode == 0, res.stderr
        assert custom.is_file()
        assert custom.read_bytes() == archive.read_bytes()

        # The archive contains everything needed to build the package.
        extracted = tmp / "extracted"
        extracted.mkdir()
        with tarfile.open(archive, "r:") as tar:
            tar.extractall(extracted)
        res = run(["run"], cwd=extracted)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "packaged\n"

        # Packages with path dependencies are rejected for now.
        base = tmp / "base"
        write_lib(base, "base", "pub fn value() -> i32 { 1 }\n")
        write_app(
            app,
            "app",
            'fn main() -> i32 { println!("{}", base::value()); 0 }\n',
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["package"], cwd=app)
        assert res.returncode != 0
        assert "path dependencies are not supported in package archives" in res.stderr

        res = run(["package", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_install_command():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source='fn main() -> i32 { println!("installed-ok"); 0 }\n',
        )
        prefix = tmp / "prefix"
        res = run(["install", "--root", str(prefix)], cwd=app)
        assert res.returncode == 0, res.stderr
        installed = prefix / "bin" / "app"
        assert installed.is_file()
        assert os.access(installed, os.X_OK)
        assert "Installed app to " in res.stdout
        assert (app / "target" / "host" / "release" / "bin" / "app").is_file()
        direct = subprocess.run([str(installed)], capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout == "installed-ok\n"

        dev_prefix = tmp / "dev-prefix"
        res = run(["install", "--root", str(dev_prefix), "--profile", "dev"],
                  cwd=app)
        assert res.returncode == 0, res.stderr
        assert (dev_prefix / "bin" / "app").is_file()
        assert (app / "target" / "host" / "dev" / "bin" / "app").is_file()

        # Multiple binaries: --bin selects one, default installs all.
        multi = tmp / "multi"
        write_project(
            multi,
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[[bin]]\n"
            'name = "one"\n'
            'path = "src/one.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "two"\n'
            'path = "src/two.rs"\n',
            source=None,
        )
        (multi / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one"); 0 }\n'
        )
        (multi / "src" / "two.rs").write_text(
            'fn main() -> i32 { println!("two"); 0 }\n'
        )
        one_prefix = tmp / "one-prefix"
        res = run(["install", "--root", str(one_prefix), "--bin", "one"],
                  cwd=multi)
        assert res.returncode == 0, res.stderr
        assert (one_prefix / "bin" / "one").is_file()
        assert not (one_prefix / "bin" / "two").exists()
        all_prefix = tmp / "all-prefix"
        res = run(["install", "--root", str(all_prefix)], cwd=multi)
        assert res.returncode == 0, res.stderr
        assert (all_prefix / "bin" / "one").is_file()
        assert (all_prefix / "bin" / "two").is_file()
        direct = subprocess.run([str(all_prefix / "bin" / "two")],
                                capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout == "two\n"

        lib = tmp / "lib"
        write_lib(lib, "lib", "pub fn value() -> i32 { 1 }\n")
        res = run(["install", "--root", str(tmp / "lib-prefix")], cwd=lib)
        assert res.returncode != 0
        assert "has no binary targets to install" in res.stderr
        res = run(["install", "--root", str(tmp / "lib-prefix"), "--lib"],
                  cwd=lib)
        assert res.returncode != 0
        assert "cannot install a library target" in res.stderr
        res = run(["install", "--workspace"], cwd=app)
        assert res.returncode == 2
        assert "does not support --workspace" in res.stderr
        res = run(["install", "--root"], cwd=app)
        assert res.returncode == 2
        assert "--root requires a directory" in res.stderr
        res = run(["install", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_env_macro_and_rustc_env():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                "fn main() -> i32 {\n"
                '    if env!("GREETING") == "hello world" {\n'
                '        println!("match");\n'
                "    } else {\n"
                '        println!("mismatch");\n'
                "    }\n"
                "    0\n"
                "}\n"
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:rustc-env=GREETING=hello world");\n'
            '    println!("cargo:warning=env script");\n'
            "}\n"
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "match\n"
        assert "warning: app: env script" in res.stderr
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "match\n"
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "env script" not in res.stderr

        # Changing rustc-env value invalidates the build fingerprint.
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=GREETING=other"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "mismatch\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr

        # env! reads the process environment during compilation as well.
        external = tmp / "external"
        write_project(
            external,
            "[package]\n"
            'name = "external"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                "fn main() -> i32 {\n"
                '    if env!("EXTERNAL_VALUE") == "xyz" {\n'
                '        println!("ext");\n'
                "    } else {\n"
                '        println!("no");\n'
                "    }\n"
                "    0\n"
                "}\n"
            ),
        )
        env = os.environ.copy()
        env.pop("EXTERNAL_VALUE", None)
        env["EXTERNAL_VALUE"] = "xyz"
        res = run(["run"], cwd=external, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ext\n"
        env.pop("EXTERNAL_VALUE", None)
        run(["clean"], cwd=external)
        res = run(["build"], cwd=external, env=env)
        assert res.returncode != 0
        assert "environment variable 'EXTERNAL_VALUE' is not defined" in res.stderr

        # Dependency build-script rustc-env values are available too.
        lib = tmp / "envlib"
        write_lib(
            lib,
            "envlib",
            "pub fn value() -> i32 {\n"
            '    if env!("DEP_VALUE") == "40" { 40 } else { 1 }\n'
            "}\n",
        )
        (lib / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=DEP_VALUE=40"); }\n'
        )
        dep_app = tmp / "dep_app"
        write_app(
            dep_app,
            "dep_app",
            'fn main() -> i32 { println!("{}", envlib::value()); 0 }\n',
            deps='\n[dependencies]\nenvlib = { path = "../envlib" }\n',
        )
        res = run(["run"], cwd=dep_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"

        # Build-script env vars (OUT_DIR, CARGO_PKG_NAME, etc.) must not leak
        # into cfabric compilation after the build script finishes.
        leak_app = tmp / "leak_app"
        write_app(
            leak_app,
            "leak_app",
            'fn main() -> i32 { println!("{}", env!("CARGO_PKG_NAME")); 0 }\n',
        )
        (leak_app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=LEAK_CHECK=ok"); }\n'
        )
        leak_env = os.environ.copy()
        for var in ("OUT_DIR", "CARGO_MANIFEST_DIR", "CARGO_PKG_NAME",
                    "CARGO_PKG_VERSION", "PROFILE", "DEBUG", "OPT_LEVEL",
                    "TARGET", "HOST"):
            leak_env.pop(var, None)
        res = run(["build"], cwd=leak_app, env=leak_env)
        assert res.returncode != 0, "CARGO_PKG_NAME leaked from build script"
        assert "environment variable 'CARGO_PKG_NAME' is not defined" in res.stderr

        # Duplicate rustc-env directives must unwind cleanly without corrupting
        # subsequent targets in the same workspace invocation.
        ws = tmp / "dup_ws"
        (ws / "crates" / "first" / "src").mkdir(parents=True)
        (ws / "crates" / "second" / "src").mkdir(parents=True)
        (ws / "cfabric.toml").write_text(
            '[workspace]\nmembers = ["crates/first", "crates/second"]\n'
        )
        (ws / "crates" / "first" / "cfabric.toml").write_text(
            '[package]\nname = "first"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
        )
        (ws / "crates" / "first" / "build.rs").write_text(
            'fn main() {\n'
            '    println!("cargo:rustc-env=DUP_KEY=one");\n'
            '    println!("cargo:rustc-env=DUP_KEY=two");\n'
            '}\n'
        )
        (ws / "crates" / "first" / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n'
            '    if env!("DUP_KEY") == "two" { println!("two"); } else { println!("bad"); }\n'
            '    0\n'
            '}\n'
        )
        (ws / "crates" / "second" / "cfabric.toml").write_text(
            '[package]\nname = "second"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
        )
        (ws / "crates" / "second" / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n'
            '    if env!("DUP_KEY") == "orig" { println!("orig"); } else { println!("bad"); }\n'
            '    0\n'
            '}\n'
        )
        dup_env = os.environ.copy()
        dup_env["DUP_KEY"] = "orig"
        res = run(["build", "--workspace"], cwd=ws, env=dup_env)
        assert res.returncode == 0, res.stderr
        r1 = run(["run", "-p", "first"], cwd=ws, env=dup_env)
        assert r1.returncode == 0 and r1.stdout == "two\n", r1.stdout + r1.stderr
        r2 = run(["run", "-p", "second"], cwd=ws, env=dup_env)
        assert r2.returncode == 0 and r2.stdout == "orig\n", r2.stdout + r2.stderr


def test_import_cargo_basic():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "lib"
        (lib / "src").mkdir(parents=True)
        lib_cargo = (
            "[package]\n"
            'name = "shared"\n'
            'version = "0.1.0"\n'
            'edition = "2021"\n'
            "\n"
            "[lib]\n"
            'path = "src/lib.rs"\n'
        )
        (lib / "Cargo.toml").write_text(lib_cargo)
        (lib / "src" / "lib.rs").write_text("pub fn value() -> i32 { 40 }\n")

        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        app_cargo = (
            "[package]\n"
            'name = "demo-app"\n'
            'version = "0.2.0"\n'
            'edition = "2021"\n'
            "\n"
            "[dependencies]\n"
            'shared = { path = "../lib", version = "0.1.0" }\n'
            "\n"
            "[dev-dependencies]\n"
            'shared = { path = "../lib" }\n'
            "\n"
            "[features]\n"
            'default = ["extra"]\n'
            "extra = []\n"
            "\n"
            "[profile.dev]\n"
            "debug = true\n"
        )
        (app / "Cargo.toml").write_text(app_cargo)
        main_rs = (
            "use shared::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        (app / "src" / "main.rs").write_text(main_rs)

        res = run(["import-cargo", "--dry-run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "===" in res.stdout
        assert '[package]' in res.stdout
        assert 'name = "demo-app"' in res.stdout
        assert 'version = "0.2.0"' in res.stdout
        assert 'kind = "bin"' in res.stdout
        assert '[[bin]]' in res.stdout
        assert 'path = "src/main.rs"' in res.stdout
        assert 'shared = { path = "../lib" }' in res.stdout
        assert "[dev-dependencies]" in res.stdout
        assert "[features]" in res.stdout
        assert "[profile.dev]" in res.stdout
        assert "debug = true" in res.stdout
        assert "ignored package.edition" in res.stderr
        assert "ignored version field for path dependency" in res.stderr
        assert not (app / "cfabric.toml").exists()
        assert (app / "Cargo.toml").read_text() == app_cargo
        assert (app / "src" / "main.rs").read_text() == main_rs

        # Convert the library manifest explicitly and the app package.
        res = run(["import-cargo"], cwd=lib)
        assert res.returncode == 0, res.stderr
        assert "Wrote " in res.stdout
        lib_cfabric = (lib / "cfabric.toml").read_text()
        assert 'name = "shared"' in lib_cfabric
        assert 'kind = "lib"' in lib_cfabric
        assert '[lib]' in lib_cfabric
        assert 'path = "src/lib.rs"' in lib_cfabric
        assert (lib / "Cargo.toml").read_text() == lib_cargo

        res = run(["import-cargo", "Cargo.toml"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert 'name = "demo-app"' in manifest
        assert "shared = { path = \"../lib\" }" in manifest

        # Refuses to overwrite without --force; --force rewrites.
        res = run(["import-cargo"], cwd=app)
        assert res.returncode != 0
        assert "already exists (use --force to overwrite)" in res.stderr
        res = run(["import-cargo", "--force"], cwd=app)
        assert res.returncode == 0, res.stderr

        # The generated manifests are directly buildable and runnable.
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Error cases.
        res = run(["import-cargo", "--bogus"], cwd=app)
        assert res.returncode == 2
        assert "unknown option '--bogus'" in res.stderr
        res = run(["import-cargo", "one", "two"], cwd=app)
        assert res.returncode == 2
        assert "unexpected argument 'two'" in res.stderr
        res = run(["import-cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "could not find Cargo.toml" in res.stderr


def test_import_cargo_workspace():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "Cargo.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'exclude = ["crates/old"]\n'
            "\n"
            "[workspace.package]\n"
            'version = "0.3.0"\n'
            "\n"
            "[workspace.dependencies]\n"
            'shared = { path = "crates/shared" }\n'
        )
        shared = tmp / "crates" / "shared"
        app = tmp / "crates" / "app"
        old = tmp / "crates" / "old"
        for d in (shared, app, old):
            (d / "src").mkdir(parents=True)
        (shared / "Cargo.toml").write_text(
            "[package]\n"
            'name = "shared"\n'
            "version = { workspace = true }\n"
            "\n"
            "[lib]\n"
            'path = "src/lib.rs"\n'
        )
        (shared / "src" / "lib.rs").write_text("pub fn answer() -> i32 { 41 }\n")
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            "version = { workspace = true }\n"
            "\n"
            "[dependencies]\n"
            "shared = { workspace = true }\n"
        )
        (app / "src" / "main.rs").write_text(
            "use shared::answer;\n"
            'fn main() -> i32 { println!("{}", answer() + 1); 0 }\n'
        )
        (old / "Cargo.toml").write_text(
            "[package]\n"
            'name = "old"\n'
            'version = "0.1.0"\n'
        )
        (old / "src" / "main.rs").write_text("fn main() -> i32 { 0 }\n")

        res = run(["import-cargo", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        root = (tmp / "cfabric.toml").read_text()
        assert "[workspace]" in root
        assert 'members = ["crates/*"]' in root
        assert 'exclude = ["crates/old"]' in root
        assert root.count("Generated by cfpkg import-cargo") == 1
        assert (app / "cfabric.toml").is_file()
        assert (shared / "cfabric.toml").is_file()
        assert not (old / "cfabric.toml").exists()
        app_manifest = (app / "cfabric.toml").read_text()
        assert 'version = "0.3.0"' in app_manifest
        assert 'shared = { path = "../shared" }' in app_manifest
        shared_manifest = (shared / "cfabric.toml").read_text()
        assert 'version = "0.3.0"' in shared_manifest
        assert 'kind = "lib"' in shared_manifest

        res = run(["run", "-p", "app"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Virtual workspace requires --workspace.
        for d in (app / "cfabric.toml", shared / "cfabric.toml"):
            d.unlink()
        (tmp / "cfabric.toml").unlink()
        res = run(["import-cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "virtual Cargo workspace" in res.stderr
        assert "--workspace" in res.stderr


def test_import_cargo_unsupported_and_best_effort():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src").mkdir()
        (tmp / "src" / "main.rs").write_text("fn main() -> i32 { 0 }\n")
        (tmp / "Cargo.toml").write_text(
            "[package]\n"
            'name = "netapp"\n'
            'version = "0.1.0"\n'
            "\n"
            "[dependencies]\n"
            'serde = "1.0"\n'
            'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }\n'
            'local = { path = "../local" }\n'
            "\n"
            "[dev-dependencies]\n"
            'tokio = "1"\n'
            "\n"
            "[build-dependencies]\n"
            'cc = "1"\n'
        )
        cargo_before = (tmp / "Cargo.toml").read_text()
        res = run(["import-cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "build-dependencies are not supported" in res.stderr
        assert "crates.io dependency" not in res.stderr
        assert "git dependencies are not supported" not in res.stderr
        assert not (tmp / "cfabric.toml").exists()

        res = run(["import-cargo", "--dry-run", "--best-effort"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert 'serde = { version = "1.0" }' in res.stdout
        assert 'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }' in res.stdout
        assert 'local = { path = "../local" }' in res.stdout
        assert 'tokio = { version = "1" }' in res.stdout
        assert "# TODO: build-dependencies are not supported yet" in res.stdout
        assert "warning:" in res.stderr
        assert not (tmp / "cfabric.toml").exists()

        res = run(["import-cargo", "--best-effort"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        manifest = (tmp / "cfabric.toml").read_text()
        assert "Best-effort conversion" in manifest
        assert 'serde = { version = "1.0" }' in manifest
        assert 'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }' in manifest
        assert (tmp / "Cargo.toml").read_text() == cargo_before

        # Best-effort must still prune feature entries that reference dropped
        # dependencies so the generated manifest stays valid for metadata/tree.
        feat_proj = tmp / "feat_proj"
        (feat_proj / "src").mkdir(parents=True)
        (feat_proj / "src" / "lib.rs").write_text("pub fn ok() -> i32 { 0 }\n")
        (feat_proj / "Cargo.toml").write_text(
            '[package]\nname = "feat_proj"\nversion = "0.1.0"\n'
            '[build-dependencies]\n'
            'cc = "1"\n'
            '[features]\n'
            'default = []\n'
            'alloc = []\n'
            'bench_extra = ["cc/real_blackbox"]\n'
        )
        res = run(["import-cargo", "--best-effort"], cwd=feat_proj)
        assert res.returncode == 0, res.stderr
        assert "unavailable dependency 'cc'" in res.stderr
        generated = (feat_proj / "cfabric.toml").read_text()
        assert 'bench_extra = []' in generated
        non_comment = "\n".join(
            line for line in generated.split("[features]")[1].splitlines()
            if not line.lstrip().startswith("#")
        )
        assert "cc/real_blackbox" not in non_comment
        meta = run(["metadata", "--format-version", "1"], cwd=feat_proj)
        assert meta.returncode == 0, meta.stderr
        tree = run(["tree"], cwd=feat_proj)
        assert tree.returncode == 0, tree.stderr


def test_vendor_registry_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_cargo_lib(tmp / "app" / "vendor" / "helper-1.2.0", "helper", "1.2.0",
                        "pub fn value() -> i32 { 40 }\n")
        write_cargo_lib(tmp / "app" / "vendor" / "helper-1.3.0", "helper", "1.3.0",
                        "pub fn value() -> i32 { 42 }\n")
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        lock = (app / "cfpkg.lock").read_text()
        assert 'source = "registry"' in lock
        assert 'name = "helper"' in lock
        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "helper v1.3.0" in res.stdout
        res = run(["metadata", "--format-version", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        names = {p["name"]: p for p in meta["packages"]}
        assert "helper" in names and names["helper"]["version"] == "1.3.0"

        # No vendor/cache candidate: clear offline diagnostic.
        app2 = tmp / "app2"
        write_app(app2, "app2", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "1.2" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(tmp / "empty-home")
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_crate_archive_registry_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg_home"
        cache = home / "registry" / "cache" / "index.crates.io-test"
        write_crate_archive(cache, "helper", "1.2.0", "pub fn value() -> i32 { 40 }\n")
        archive = write_crate_archive(cache, "helper", "1.3.0", "pub fn value() -> i32 { 42 }\n")
        archive_bytes = archive.read_bytes()
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        extracted = home / "registry" / "src" / "cfabric-archives" / "helper-1.3.0"
        assert (extracted / "Cargo.toml").is_file()
        assert (extracted / "src" / "lib.rs").is_file()
        assert archive.read_bytes() == archive_bytes
        assert not (home / "registry" / "src" / "cfabric-archives" / "helper-1.2.0").exists()

        # Cargo's archive cache is also available behind the read-only opt-in.
        cargo_home = tmp / "cargo_home"
        cargo_cache = cargo_home / "registry" / "cache" / "idx"
        other_archive = write_crate_archive(
            cargo_cache, "other", "2.0.0", "pub fn val() -> i32 { 7 }\n")
        other_bytes = other_archive.read_bytes()
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", other::val()); 0 }\n",
                  deps='\n[dependencies]\nother = { version = "2.0" }\n')
        env2 = os.environ.copy()
        env2["CFPKG_HOME"] = str(tmp / "archive_home")
        env2["HOME"] = str(tmp / "nohome2")
        env2["CARGO_HOME"] = str(cargo_home)
        env2.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr
        env2["CFPKG_USE_CARGO_CACHE"] = "1"
        res = run(["run"], cwd=app2, env=env2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        assert other_archive.read_bytes() == other_bytes
        assert (tmp / "archive_home" / "registry" / "src" / "cfabric-archives" /
                "other-2.0.0" / "Cargo.toml").is_file()


def test_crate_archive_security():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg_home"
        cache = home / "registry" / "cache" / "idx"
        cache.mkdir(parents=True)
        # Symlink entries are rejected.
        bad_link = cache / "linked-1.0.0.crate"
        with tarfile.open(bad_link, "w:gz") as tar:
            manifest = b'[package]\nname = "linked"\nversion = "1.0.0"\n'
            info = tarfile.TarInfo("linked-1.0.0/Cargo.toml")
            info.size = len(manifest)
            tar.addfile(info, io.BytesIO(manifest))
            link = tarfile.TarInfo("linked-1.0.0/src")
            link.type = tarfile.SYMTYPE
            link.linkname = "../outside"
            tar.addfile(link)
        app = tmp / "app"
        write_app(app, "app", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nlinked = { version = "1.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        res = run(["build"], cwd=app, env=env)
        assert res.returncode != 0
        assert "unsupported tar entry type" in res.stderr

        # Path traversal is rejected before extracting outside the temp tree.
        bad_path = cache / "escape-1.0.0.crate"
        with tarfile.open(bad_path, "w:gz") as tar:
            manifest = b'[package]\nname = "escape"\nversion = "1.0.0"\n'
            info = tarfile.TarInfo("escape-1.0.0/Cargo.toml")
            info.size = len(manifest)
            tar.addfile(info, io.BytesIO(manifest))
            evil = b"owned"
            info = tarfile.TarInfo("escape-1.0.0/../../escaped.txt")
            info.size = len(evil)
            tar.addfile(info, io.BytesIO(evil))
        app2 = tmp / "app2"
        write_app(app2, "app2", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nescape = { version = "1.0" }\n')
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "unsafe or unexpected path" in res.stderr
        assert not (tmp / "escaped.txt").exists()

        # Corrupt gzip trailers are rejected (no checksum bypass).
        good = cache / "tampered-1.0.0.crate"
        write_crate_archive(cache, "tampered", "1.0.0", "pub fn x() -> i32 { 1 }\n")
        data = bytearray(good.read_bytes())
        data[-8] ^= 0xff
        good.write_bytes(data)
        app3 = tmp / "app3"
        write_app(app3, "app3", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\ntampered = { version = "1.0" }\n')
        res = run(["build"], cwd=app3, env=env)
        assert res.returncode != 0
        assert "gzip CRC32 mismatch" in res.stderr


def test_lock_graph_renamed_dependency_avoids_crate_name_collision():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "serde", "serde", "pub fn value() -> i32 { 1 }\n")
        write_lib(tmp / "serde_core", "serde_core", "pub fn value() -> i32 { 2 }\n")
        semver = tmp / "semver"
        semver.mkdir(parents=True)
        (semver / "src").mkdir()
        (semver / "src" / "lib.rs").write_text("pub fn value() -> i32 { 3 }\n")
        (semver / "Cargo.toml").write_text(
            "[package]\n"
            'name = "semver"\n'
            'version = "1.0.0"\n'
            "[dependencies]\n"
            'serde = { package = "serde_core", path = "../serde_core", optional = true }\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{} {}\", serde::value(), semver::value()); 0 }\n",
                  deps=(
                      "\n[dependencies]\n"
                      'serde = { path = "../serde" }\n'
                      'semver = { path = "../semver" }\n'
                  ))
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1 3\n"


def test_dependency_feature_union_across_repeated_edges():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "extra", "extra", "pub fn value() -> i32 { 42 }\n")
        write_lib(
            tmp / "util", "util",
            '#[cfg(feature = "extra")]\n'
            "pub fn value() -> i32 { extra::value() }\n"
            '#[cfg(not(feature = "extra"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps=(
                "\n[dependencies]\n"
                'extra = { path = "../extra", optional = true }\n'
                "\n[features]\n"
                'extra = ["dep:extra"]\n'
            ),
        )
        write_lib(
            tmp / "mid", "mid", "pub fn value() -> i32 { 2 }\n",
            deps='\n[dependencies]\nutil = { path = "../util" }\n',
        )
        app = tmp / "app"
        write_app(
            app, "app",
            'fn main() -> i32 { println!("{}", util::value()); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'mid = { path = "../mid" }\n'
                'util = { path = "../util", features = ["extra"] }\n'
            ),
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_self_dev_dependency_is_ignored():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_app(app, "app", 'fn main() -> i32 { println!("ok"); 0 }\n',
                  deps='\n[dev-dependencies]\napp = { path = "." }\n')
        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0" in res.stdout
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"


def test_external_target_dependency_and_implicit_feature():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dep = tmp / "app" / "vendor" / "parking-2.0.0"
        dep.mkdir(parents=True)
        (dep / "src").mkdir()
        (dep / "src" / "lib.rs").write_text("pub fn val() -> i32 { 5 }\n")
        (dep / "Cargo.toml").write_text(
            "[package]\n"
            'name = "parking"\n'
            'version = "2.0.0"\n')
        user = tmp / "app" / "vendor" / "listener-1.0.0"
        user.mkdir(parents=True)
        (user / "src").mkdir()
        (user / "src" / "lib.rs").write_text("pub fn value() -> i32 { parking::val() }\n")
        (user / "Cargo.toml").write_text(
            "[package]\n"
            'name = "listener"\n'
            'version = "1.0.0"\n'
            "[features]\n"
            'default = ["std", "extra"]\n'
            'std = ["parking"]\n'
            'extra = ["missing-target-dep/feat"]\n'
            "[target.'cfg(not(target_family = \"wasm\"))'.dependencies.parking]\n"
            'version = "2.0.0"\n'
            "optional = true\n"
            "[target.'cfg(windows)'.dependencies.missingwin]\n"
            'version = "9.9.9"\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", listener::value()); 0 }\n",
                  deps='\n[dependencies]\nlistener = { version = "1.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(tmp / "empty-home")
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "5\n"


def test_proc_macro_path_dependency_is_skipped():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        macros = tmp / "macros"
        macros.mkdir(parents=True)
        (macros / "src").mkdir()
        (macros / "src" / "lib.rs").write_text("compile_error!(\"not compiled\");\n")
        (macros / "Cargo.toml").write_text(
            "[package]\n"
            'name = "macros"\n'
            'version = "0.1.0"\n'
            "[lib]\n"
            "proc-macro = true\n")
        app = tmp / "app"
        write_app(app, "app",
                  'fn main() -> i32 { println!("ok"); 0 }\n',
                  deps='\n[dependencies]\nmacros = { path = "../macros" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"
        graph = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate macros" not in graph


def test_online_registry_fetch():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        mock_index = tmp / "mock-index"
        mock_crates = tmp / "mock-crates"
        for version, value, yanked in [
            ("1.2.0", 40, False),
            ("1.3.0", 42, False),
            ("1.4.0", 99, True),
        ]:
            crate = write_crate_archive(
                mock_crates / "helper", "helper", version,
                f"pub fn value() -> i32 {{ {value} }}\n")
            add_online_index_line(mock_index, "helper", version, crate, yanked)

        home = tmp / "cfpkg_home"
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env["CFPKG_OFFLINE"] = "0"
        env["CFPKG_INDEX_URL"] = f"file://{mock_index}"
        env["CFPKG_CRATES_URL"] = f"file://{mock_crates}"
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        env.pop("CFPKG_CURL", None)

        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        cached = home / "registry" / "cache" / "cfabric-online" / "helper-1.3.0.crate"
        assert cached.is_file()
        extracted = home / "registry" / "src" / "cfabric-archives" / "helper-1.3.0"
        assert (extracted / "Cargo.toml").is_file()
        assert not (home / "registry" / "cache" / "cfabric-online" /
                    "helper-1.4.0.crate").exists()

        # Once cached, the extracted archive remains usable offline.
        env_offline = env.copy()
        env_offline["CFPKG_OFFLINE"] = "1"
        env_offline["CFPKG_INDEX_URL"] = "file:///definitely/missing"
        res = run(["run"], cwd=app, env=env_offline)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Downloaded checksums are verified against the sparse index.
        bad_crate = write_crate_archive(
            mock_crates / "badsum", "badsum", "1.0.0",
            "pub fn value() -> i32 { 7 }\n")
        index_file = mock_index / cargo_sparse_path("badsum")
        index_file.parent.mkdir(parents=True, exist_ok=True)
        wrong = "0" * 64
        index_file.write_text(json.dumps({
            "name": "badsum", "vers": "1.0.0", "deps": [],
            "cksum": wrong, "features": {}, "yanked": False,
        }, separators=(",", ":")) + "\n")
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", badsum::value()); 0 }\n",
                  deps='\n[dependencies]\nbadsum = { version = "1.0" }\n')
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "checksum mismatch for downloaded crate" in res.stderr
        assert not (home / "registry" / "cache" / "cfabric-online" /
                    "badsum-1.0.0.crate").exists()
        assert bad_crate.is_file()

        # CFPKG_OFFLINE disables network fetches entirely.
        app3 = tmp / "app3"
        write_app(app3, "app3", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nonlynear = { version = "1.0" }\n')
        res = run(["build"], cwd=app3, env=env_offline)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_manifest_source_validation():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        cases = [
            ('helper = { path = "../x", git = "../y" }\n', "path and git are mutually exclusive"),
            ('helper = { git = "../x", branch = "a", tag = "b" }\n', "mutually exclusive"),
            ('helper = { }\n', "is missing a source"),
            ('helper = { version = "" }\n', "empty version requirement"),
        ]
        for i, (dep, needle) in enumerate(cases):
            app = tmp / f"app{i}"
            write_app(app, "app", "fn main() -> i32 { 0 }\n",
                      deps="\n[dependencies]\n" + dep)
            res = run(["check"], cwd=app)
            assert res.returncode != 0
            assert needle in res.stderr, res.stderr


def test_cfpkg_home_and_cargo_cache_fallback():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        cargo_source = "pub fn value() -> i32 { 41 }\n"
        home = tmp / "cfpkg_home"
        write_cargo_lib(home / "registry" / "src" / "index" / "helper-1.0.0",
                        "helper", "1.0.0", cargo_source)
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value() + 1); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "1.0.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # CARGO_HOME is opt-in and requires .cargo-ok.
        cargo_home = tmp / "cargo_home"
        crate_dir = cargo_home / "registry" / "src" / "idx" / "other-2.0.0"
        write_cargo_lib(crate_dir, "other", "2.0.0", "pub fn val() -> i32 { 7 }\n")
        (crate_dir / ".cargo-ok").write_text("")
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", other::val()); 0 }\n",
                  deps='\n[dependencies]\nother = { version = "2.0.0" }\n')
        env2 = os.environ.copy()
        env2["CFPKG_HOME"] = str(tmp / "empty_cfpkg")
        env2["HOME"] = str(tmp / "nohome2")
        env2["CARGO_HOME"] = str(cargo_home)
        env2.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr
        env2["CFPKG_USE_CARGO_CACHE"] = "1"
        res = run(["run"], cwd=app2, env=env2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"

        # Missing .cargo-ok must not be trusted from CARGO_HOME.
        (crate_dir / ".cargo-ok").unlink()
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_registry_checksum_and_symlink_security():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        crate_dir = tmp / "app" / "vendor" / "secure"
        write_cargo_lib(crate_dir, "secure", "1.0.0", "pub fn value() -> i32 { 9 }\n")
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", secure::value()); 0 }\n",
                  deps='\n[dependencies]\nsecure = { version = "1.0.0" }\n')
        lib_hash = hashlib.sha256((crate_dir / "src" / "lib.rs").read_bytes()).hexdigest()
        cargo_hash = hashlib.sha256((crate_dir / "Cargo.toml").read_bytes()).hexdigest()
        checksum = (
            '{"files":{"Cargo.toml":"%s","src/lib.rs":"%s"},"package":null}'
            % (cargo_hash, lib_hash)
        )
        (crate_dir / ".cargo-checksum.json").write_text(checksum)
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "9\n"

        (crate_dir / "src" / "lib.rs").write_text("pub fn value() -> i32 { 99 }\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "checksum mismatch" in res.stderr

        # Fix checksum, then reject symlink inside external dependency.
        lib_hash2 = hashlib.sha256((crate_dir / "src" / "lib.rs").read_bytes()).hexdigest()
        (crate_dir / ".cargo-checksum.json").write_text(
            '{"files":{"Cargo.toml":"%s","src/lib.rs":"%s"},"package":null}'
            % (cargo_hash, lib_hash2))
        outside = tmp / "outside.txt"
        outside.write_text("secret")
        (crate_dir / "link").symlink_to(outside)
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "symlink" in res.stderr


def test_local_git_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        repo = tmp / "gitdep"
        write_cargo_lib(repo, "gitdep", "0.1.0", "pub fn val() -> i32 { 41 }\n")
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
        rev = subprocess.run(["git", "rev-parse", "HEAD"], cwd=repo,
                             capture_output=True, text=True, check=True).stdout.strip()
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", gitdep::val() + 1); 0 }\n",
                  deps=f'\n[dependencies]\ngitdep = {{ git = "../gitdep", rev = "{rev}" }}\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        lock = (app / "cfpkg.lock").read_text()
        assert 'source = "git"' in lock
        assert f'rev = "{rev}"' in lock

        # Add a second commit and ask for the old revision: local checkout
        # must not be mutated or silently accepted.
        (repo / "src" / "lib.rs").write_text("pub fn val() -> i32 { 99 }\n")
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "second"], cwd=repo, check=True)
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "check it out explicitly" in res.stderr


def test_external_crate_features_and_workspace_vendor():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        inner = tmp / "app" / "vendor" / "inner-1.0.0"
        write_cargo_lib(inner, "inner", "1.0.0", "pub fn val() -> i32 { 40 }\n")
        outer = tmp / "app" / "vendor" / "outer-2.0.0"
        write_cargo_lib(
            outer, "outer", "2.0.0",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 1 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { inner::val() + 2 }\n",
            deps='\n[dependencies]\ninner = { version = "1.0", optional = true }\n'
                 '[features]\ndefault = ["dep:inner"]\nmagic = []\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", outer::value()); 0 }\n",
                  deps='\n[dependencies]\nouter = { version = "^2.0" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        graph = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "dep outer inner" in graph

        # Workspace root vendor/ applies to member packages.
        ws = tmp / "ws"
        (ws / "crates" / "app" / "src").mkdir(parents=True)
        (ws / "cfabric.toml").write_text('[workspace]\nmembers = ["crates/*"]\n')
        write_cargo_lib(ws / "vendor" / "helper", "helper", "1.0.0",
                        "pub fn val() -> i32 { 42 }\n")
        (ws / "crates" / "app" / "cfabric.toml").write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
            '[dependencies]\nhelper = { version = "1.0" }\n')
        (ws / "crates" / "app" / "src" / "main.rs").write_text(
            'fn main() -> i32 { println!("{}", helper::val()); 0 }\n')
        res = run(["run", "-p", "app"], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_import_cargo_registry_and_git_build():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        repo = tmp / "gitdep"
        write_cargo_lib(repo, "gitdep", "0.1.0", "pub fn val() -> i32 { 1 }\n")
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        write_cargo_lib(app / "vendor" / "helper", "helper", "1.2.0",
                        "pub fn value() -> i32 { 40 }\n")
        (app / "Cargo.toml").write_text(
            "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
            "[dependencies]\n"
            'helper = "1.2.0"\n'
            'gitdep = { git = "../gitdep" }\n'
        )
        (app / "src" / "main.rs").write_text(
            "fn main() -> i32 { println!(\"{}\", helper::value() + gitdep::val() + 1); 0 }\n"
        )
        res = run(["import-cargo"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert 'helper = { version = "1.2.0" }' in manifest
        assert 'gitdep = { git = "../gitdep" }' in manifest
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"



def test_examples_cfpkg_demo():
    with tempfile.TemporaryDirectory() as tmp:
        demo = Path(tmp) / "cfpkg-demo"
        copy_example("cfpkg-demo", demo)

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "warning: checksum: checksum build script ran" in res.stderr
        assert (demo / "target" / "host" / "dev" / "bin" / "app").is_file()
        assert not (demo / "target" / "host" / "dev" / "bin" / "tools").exists()
        lock = (demo / "cfpkg.lock").read_text()
        for name in ('"app"', '"checksum"', '"codec"', '"testkit"', '"tools"'):
            assert f"name = {name}" in lock

        expected_default = (
            "payload-len: 9\n"
            "crc32: 3421780262\n"
            "build-tag: cfpkg-demo\n"
            "build-script: yes\n"
            "base64-len: 12\n"
            "base64-prefix: 77 84 73 122\n"
        )
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "checksum build script ran" not in res.stderr

        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.1.0 (dev)" in res.stderr

        # rerun-if-env-changed and rerun-if-changed rerun the script while
        # preserving cached outputs/warnings behavior.
        env = os.environ.copy()
        env.pop("CFPKG_DEMO_REBUILD", None)
        env["CFPKG_DEMO_REBUILD"] = "one"
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr
        assert res.stdout == expected_default
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" not in res.stderr
        env["CFPKG_DEMO_REBUILD"] = "two"
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr

        lib = demo / "crates" / "checksum" / "src" / "lib.rs"
        lib.write_text(lib.read_text() + "\n// watched source change\n")
        res = run(["build"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr

        res = run(["run", "--no-default-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "payload-len: 9\n"

        res = run(["run", "--no-default-features", "--features", "extended"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == (
            "payload-len: 9\n"
            "crc32: 3421780262\n"
            "adler32: 152961502\n"
            "fnv1a64: 492395637191921148\n"
            "build-tag: cfpkg-demo\n"
            "build-script: yes\n"
        )

        res = run(["run", "--features", "compress"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "lz77-sum: 345\n" in res.stdout
        assert "base64-len: 12\n" in res.stdout

        expected_tools = (
            "checksum vectors: ok\n"
            "base64 prefix: 77 84 73 122\n"
            "lz77 sum: 345\n"
            "build-tag: cfpkg-demo\n"
        )
        res = run(["run", "-p", "tools"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_tools
        assert (demo / "target" / "host" / "dev" / "bin" / "tools").is_file()

        res = run(["test"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "crc32_matches_testkit" in res.stdout
        assert "base64_encodes_known_prefix" in res.stdout
        assert "test result: ok." in res.stdout

        res = run(["test", "--workspace", "--all-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        for name in ("adler32_vector", "fnv1a64_vector", "lz77_vectors",
                     "extended_digests_match_testkit"):
            assert name in res.stdout

        res = run(["build", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Checking checksum v0.1.0 (dev)" in res.stderr

        res = run(["tree", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        for name in ("app v0.1.0", "checksum v0.1.0", "codec v0.1.0",
                     "testkit v0.1.0", "tools v0.1.0"):
            assert name in res.stdout

        res = run(["metadata"], cwd=demo)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 5
        assert sorted(p["name"] for p in meta["packages"]) == [
            "app", "checksum", "codec", "testkit", "tools"
        ]

        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert not (demo / "target").exists()


def test_examples_cargo_import_demo():
    with tempfile.TemporaryDirectory() as tmp:
        demo = Path(tmp) / "cargo-import-demo"
        copy_example("cargo-import-demo", demo, ignore_generated_manifests=True)
        assert not list(demo.rglob("cfabric.toml"))

        res = run(["import-cargo", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "ignored package.edition" in res.stderr
        root = (demo / "cfabric.toml").read_text()
        assert "[workspace]" in root
        assert 'members = ["crates/*"]' in root
        assert 'default-members = ["crates/app"]' in root

        app = (demo / "crates" / "app" / "cfabric.toml").read_text()
        assert 'version = "0.2.0"' in app
        assert 'checksum = { path = "../checksum" }' in app
        assert ('fancy = { path = "../extra", package = "extra", '
                'optional = true }') in app
        assert 'default = ["with-fancy"]' in app
        assert 'with-fancy = ["dep:fancy", "fancy/double"]' in app

        checksum = (demo / "crates" / "checksum" / "cfabric.toml").read_text()
        assert 'kind = "lib"' in checksum
        assert "[lib]" in checksum
        assert 'name = "digest"' in checksum
        assert "adler32 = []" in checksum
        extra = (demo / "crates" / "extra" / "cfabric.toml").read_text()
        assert "double = []" in extra
        assert (demo / "crates" / "tools" / "cfabric.toml").is_file()

        expected_default = (
            "crc32: 3421780262\n"
            "adjusted: 160525\n"
            "build-script: yes\n"
            "build-tag: import-demo\n"
        )
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "warning: checksum: import demo build script ran" in res.stderr
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.2.0 (dev)" in res.stderr
        assert "import demo build script ran" not in res.stderr

        res = run(["run", "--no-default-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "crc32: 3421780262\nbuild-tag: import-demo\n"

        res = run(["test"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "crc32_vector" in res.stdout
        assert "adjusted_crc32" in res.stdout

        res = run(["build", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert (demo / "target" / "host" / "dev" / "bin" / "tools").is_file()
        res = run(["run", "-p", "tools"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "tools crc32: 3421780262\nbuild-tag: import-demo\n"

        res = run(["metadata"], cwd=demo)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 4
        assert sorted(p["name"] for p in meta["packages"]) == [
            "app", "checksum", "extra", "tools"
        ]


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
        test_scaffold_variants,
        test_build_from_subdirectory,
        test_build_failures,
        test_path_dependencies_and_crate_namespaces,
        test_check_features,
        test_test_harness,
        test_targets_wasm_and_verilog,
        test_cache_lockfile_and_dep_rebuild,
        test_graph_and_check_cache,
        test_assume_deps_checked_and_failure_progress,
        test_workspace_restore_failure,
        test_workspaces,
        test_multiple_binary_targets,
        test_mixed_library_and_binary_package,
        test_workspace_target_filters,
        test_dependency_renames_and_aliases,
        test_optional_dependencies_and_features,
        test_dependency_feature_propagation,
        test_weak_dependency_features,
        test_workspace_default_members,
        test_tree_and_metadata,
        test_add_and_remove_commands,
        test_package_archive,
        test_install_command,
        test_build_scripts,
        test_build_script_cache_and_rerun_directives,
        test_env_macro_and_rustc_env,
        test_import_cargo_basic,
        test_import_cargo_workspace,
        test_import_cargo_unsupported_and_best_effort,
        test_import_cargo_multiple_and_mixed_targets,
        test_import_cargo_dependency_features,
        test_import_cargo_target_specific_deps_and_default_members,
        test_import_cargo_build_scripts,
        test_vendor_registry_dependencies,
        test_manifest_source_validation,
        test_cfpkg_home_and_cargo_cache_fallback,
        test_crate_archive_registry_dependencies,
        test_crate_archive_security,
        test_dependency_feature_union_across_repeated_edges,
        test_self_dev_dependency_is_ignored,
        test_lock_graph_renamed_dependency_avoids_crate_name_collision,
        test_external_target_dependency_and_implicit_feature,
        test_proc_macro_path_dependency_is_skipped,
        test_online_registry_fetch,
        test_registry_checksum_and_symlink_security,
        test_external_crate_features_and_workspace_vendor,
        test_local_git_dependencies,
        test_import_cargo_registry_and_git_build,
        test_examples_cfpkg_demo,
        test_examples_cargo_import_demo,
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
