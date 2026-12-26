"""Compile standalone upstream core modules through the source sysroot."""
import os
from pathlib import Path
import sys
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


if __name__ == "__main__":
    main(Path(sys.argv[1]))
