"""Compile a standalone upstream core module through the source sysroot."""
import os
from pathlib import Path
import sys
import tempfile

from test_cfpkg import run, simple_manifest, write_project


def main(library):
    source = (library / "core/src/num/flt2dec/estimator.rs").resolve(strict=True)
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib = root / "library"
        (lib / "core/src").mkdir(parents=True)
        (lib / "core/src/lib.rs").symlink_to(source)
        write_project(root, simple_manifest(), """use core::estimate_scaling_factor;
fn main() -> i32 {
    assert_eq!(estimate_scaling_factor(1, 10), 3);
    assert_eq!(estimate_scaling_factor(1, -10), -4);
    0
}
""")
        result = run(["run"], root, dict(os.environ, CFABRIC_RUST_SRC=str(lib)))
        if result.returncode:
            raise SystemExit(result.stderr + result.stdout)
        print(f"ok - {source}")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
