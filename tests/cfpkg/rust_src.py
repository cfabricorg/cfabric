"""Compile standalone upstream core modules through the source sysroot."""
import os
from pathlib import Path
import argparse
import tempfile

from test_cfpkg import run, simple_manifest, write_project


def main(library):
    source = (library / "core/src/num/flt2dec/estimator.rs").resolve(strict=True)
    libm = (library / "core/src/num/libm.rs").resolve(strict=True)
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib = root / "library"
        (lib / "core/src").mkdir(parents=True)
        (lib / "core/src/estimator.rs").symlink_to(source)
        (lib / "core/src/libm.rs").symlink_to(libm)
        (lib / "core/src/lib.rs").write_text("""mod estimator;
mod libm;
pub fn estimate_scaling_factor(mant: u64, exp: i16) -> i16 {
    estimator::estimate_scaling_factor(mant, exp)
}
pub fn cube_root(n: f64) -> f64 { libm::cbrt(n) }
""")
        write_project(root, simple_manifest(), """use core::{estimate_scaling_factor, cube_root};
fn main() -> i32 {
    assert_eq!(estimate_scaling_factor(1, 10), 3);
    assert_eq!(estimate_scaling_factor(1, -10), -4);
    assert!(cube_root(8.0) > 1.999);
    assert!(cube_root(8.0) < 2.001);
    0
}
""")
        result = run(["run"], root, dict(os.environ, CFABRIC_RUST_SRC=str(lib)))
        if result.returncode:
            raise SystemExit(result.stderr + result.stdout)
        print(f"ok - {source}")
        print(f"ok - {libm}")
        for name, body in {
            "alloc": "pub fn add() -> i32 { 0 }",
            "rustc-demangle": "pub fn check(v: i32) -> i32 { v }",
            "hashbrown": "pub fn code() -> i32 { alloc::add() + 40 }",
            "std_detect": "pub fn code() -> i32 { libc::value() + alloc::add() }",
            "cfg-if": "#[macro_export] macro_rules! result { () => { 1 } }",
            "libc": "pub fn value() -> i32 { 40 }",
            "unwind": "extern crate libc; pub fn code() -> i32 { crate::libc::value() + 1 }",
            "std": "extern crate unwind as unw; #[cfg(backtrace_in_libstd)] pub fn answer() -> i32 { rustc_demangle::check(unw::code()) + cfg_if::result!() + std_detect::code() - hashbrown::code() }",
        }.items():
            directory = lib / name / "src"
            directory.mkdir(parents=True)
            (directory / "lib.rs").write_text(body)
        write_project(root, simple_manifest(), "#[cfg(not(backtrace_in_libstd))] fn main() -> i32 { std::answer() - 42 }")
        result = run(["run"], root, dict(os.environ, CFABRIC_RUST_SRC=str(lib)))
        if result.returncode:
            raise SystemExit(result.stderr + result.stdout)
        print("ok - std support crate dependencies")


def stage(library, target, caches):
    """Assemble a separate source tree from local, lockfile-pinned archives."""
    import hashlib
    import io
    import tarfile
    import tomllib

    packages = tomllib.loads((library / "Cargo.lock").read_text())["package"]
    archives = {}
    for name in ("cfg-if", "hashbrown", "libc", "rustc-demangle"):
        matches = [p for p in packages if p["name"] == name and "checksum" in p]
        if len(matches) != 1:
            raise SystemExit(f"expected a unique registry package for {name}")
        package = matches[0]
        stem = f"{name}-{package['version']}"
        filename = stem + ".crate"
        archive = next((d / filename for d in caches if (d / filename).is_file()), None)
        if not archive:
            raise SystemExit(f"missing {filename} in --cache directories")
        data = archive.read_bytes()
        if hashlib.sha256(data).hexdigest() != package["checksum"]:
            raise SystemExit(f"checksum mismatch for {archive}")
        archives[name] = (stem, data)

    target.mkdir()
    with tempfile.TemporaryDirectory(dir=target) as td:
        for name, (stem, data) in archives.items():
            with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as crate:
                crate.extractall(td, filter="data")
            (Path(td) / stem).rename(target / name)
    for name in ("core", "alloc", "std", "std_detect", "unwind",
                 "compiler-builtins", "portable-simd", "stdarch"):
        (target / name).symlink_to((library / name).resolve(strict=True))
    print(f"CFABRIC_RUST_SRC={target.resolve()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("--stage", type=Path, help="assemble a new library tree instead of running tests")
    parser.add_argument("--cache", nargs="+", type=Path, help="local directories of .crate archives")
    args = parser.parse_args()
    if args.stage:
        if not args.cache:
            parser.error("--stage requires --cache")
        stage(args.library, args.stage, args.cache)
    else:
        main(args.library)
