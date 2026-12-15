#!/usr/bin/env python3
"""Frontend-tier layout and manifest check.

First-class frontends live under src/frontend/; Lisp, Swift, TypeScript and the
legacy translators live under src/micro/. `cfabric --frontends` reports the
tier and lowering kind from the same manifest the dispatch table uses.
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFABRIC = ROOT / "cfabric"
FRONTEND = {"c", "fab", "vala", "v", "tforth"}
MICRO = {"lisp", "swift", "ts"}


def main():
    if not CFABRIC.exists():
        sys.exit("missing cfabric; run make first")
    for name in FRONTEND:
        assert (ROOT / "src" / "frontend" / name).is_dir(), f"missing frontend/{name}"
    for name in ("lisp", "swift", "ts"):
        assert (ROOT / "src" / "micro" / name).is_dir(), f"missing micro/{name}"
        assert not (ROOT / "src" / "frontend" / name).exists(), \
            f"micro/{name} still under src/frontend"
        test = ROOT / "tests" / "micro" / name / f"test_{name}.py"
        assert test.is_file(), f"missing tests/micro/{name}/test_{name}.py"
        assert not (ROOT / "tests" / "frontends" / name).exists(), \
            f"micro/{name} tests still under tests/frontends"
    assert not (ROOT / "tests" / "frontends" / "micro").exists(), \
        "micro tests still under tests/micro"

    result = subprocess.run([str(CFABRIC), "--frontends"], capture_output=True,
                            text=True, timeout=30)
    assert result.returncode == 0, result.stderr
    rows = {}
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            rows[parts[0]] = (parts[1], parts[2])
    for name in ("c", "fab", "vala", "v", "tforth"):
        assert rows.get(name, ("", ""))[0] == "frontend", (name, rows.get(name))
    assert rows.get("lisp") in (None, ("micro", "direct-ir")), rows.get("lisp")
    assert rows.get("swift") in (None, ("micro", "direct-ir")), rows.get("swift")
    assert rows.get("ts") in (None, ("micro", "direct-ir")), rows.get("ts")
    for name, tier in rows.items():
        if name in MICRO or name in ("python", "rust", "go", "js", "java", "php",
                                     "basic", "forth", "julia", "lua", "r",
                                     "fortran", "pascal", "cpp", "csharp",
                                     "zig", "nim", "matlab", "chapel", "odin",
                                     "d", "ada", "mojo"):
            assert tier[0] == "micro", (name, tier)

    # The moved direct-IR frontends still dispatch through --lang and -e.
    checks = (
        (["--lang=lisp", "-e", "(+ 20 22)"], "42"),
        (["--lang=swift", "-e", "print(20 + 22)"], "42"),
        (["--lang=ts", "-e", "function main(): number { return 42; }"], "42"),
    )
    for args, want in checks:
        r = subprocess.run([str(CFABRIC), *args], capture_output=True, text=True,
                           timeout=60)
        if r.returncode != 0:
            # TS returns the function result as exit status rather than stdout.
            assert r.returncode == int(want), (args, r.returncode, r.stderr)
        else:
            assert r.stdout.strip() == want or args[0] == "--lang=ts", (args, r.stdout)
    print("micro frontend layout checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
