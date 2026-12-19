#!/usr/bin/env python3
"""Run Wren's upstream conformance suite through cfabric's hosted VM profile.

The upstream test runner expects `bin/wren_test` inside its checkout. This
harness builds an isolated temp view (symlinked tests + a wrapper that invokes
`cfabric --lang=wrenvm`), so the checkout itself is never modified.

Examples:
  WREN_REPO=/path/to/wren python3 tests/frontends/wren/run_upstream_suite.py
  python3 tests/frontends/wren/run_upstream_suite.py --fetch --suite language
  python3 tests/frontends/wren/run_upstream_suite.py --wren-repo ../wren --gc-stress
"""
import argparse
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
PINNED = "99d2f0b8fc2686134b32b18166e037639f7e9f2c"

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


def fetch_pinned(dest):
    cmds = [
        ["git", "init", "-q", dest],
        ["git", "-C", dest, "remote", "add", "origin",
         "https://github.com/wren-lang/wren.git"],
        ["git", "-C", dest, "fetch", "-q", "--depth", "1", "origin", PINNED],
        ["git", "-C", dest, "checkout", "-q", "FETCH_HEAD"],
    ]
    for cmd in cmds:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           text=True)
        if r.returncode != 0:
            sys.stderr.write(f"fetch failed: {' '.join(cmd)}\n{r.stderr}")
            return False
    return True


def clean_output(raw):
    raw = ANSI_RE.sub("", raw).replace("\r", "\n")
    lines = []
    for line in raw.split("\n"):
        s = line.strip()
        if not s:
            continue
        # test.py repaints a one-line progress counter; keep only final/error text.
        if "Passed:" in s and "Failed:" in s and "tests passed" not in s:
            continue
        if s.startswith("FAIL") or "tests passed" in s or "tests failed" in s or \
           "Expected " in s or "Missing expected" in s or "Unexpected" in s or \
           "got:" in s or "Timed out" in s:
            lines.append(s)
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wren-repo", default=os.environ.get("WREN_REPO", ""))
    ap.add_argument("--suite", default="language",
                    help="upstream test.py suite argument (default: language)")
    ap.add_argument("--gc-stress", action="store_true",
                    help="collect on every allocation (profile-specific env)")
    ap.add_argument("--profile", choices=("wrenvm", "wren-native"),
                    default="wrenvm",
                    help="CFabric Wren profile to run the suite through")
    ap.add_argument("--fetch", action="store_true",
                    help="fetch the pinned upstream revision into a temp checkout")
    args = ap.parse_args()

    if not os.path.isfile(CFABRIC):
        sys.stderr.write(f"missing {CFABRIC}; run make first\n")
        return 2

    with tempfile.TemporaryDirectory(prefix="cf_wren_upstream_") as tmp:
        repo = args.wren_repo
        if not repo and args.fetch:
            repo = os.path.join(tmp, "wren")
            if not fetch_pinned(repo):
                return 2
        if not repo:
            sys.stderr.write("set --wren-repo PATH, WREN_REPO, or pass --fetch\n")
            return 2
        repo = os.path.abspath(repo)
        test_py = os.path.join(repo, "util", "test.py")
        test_dir = os.path.join(repo, "test")
        if not os.path.isfile(test_py) or not os.path.isdir(test_dir):
            sys.stderr.write(f"{repo} does not look like a Wren checkout\n")
            return 2

        harness = os.path.join(tmp, "harness")
        os.makedirs(os.path.join(harness, "util"))
        os.makedirs(os.path.join(harness, "bin"))
        shutil.copy2(test_py, os.path.join(harness, "util", "test.py"))
        for extra in ("test", "example"):
            src = os.path.join(repo, extra)
            if os.path.isdir(src):
                os.symlink(src, os.path.join(harness, extra))
        wrapper = os.path.join(harness, "bin", "wren_test")
        with open(wrapper, "w") as f:
            f.write("#!/bin/sh\nexec " + shlex.quote(CFABRIC) +
                    " --lang=" + args.profile + " \"$@\"\n")
        os.chmod(wrapper, 0o755)

        env = os.environ.copy()
        if args.gc_stress:
            if args.profile == "wren-native":
                env["CF_WREN_NATIVE_GC_STRESS"] = "1"
            else:
                env["CF_WREN_GC_STRESS"] = "1"
        r = subprocess.run([sys.executable, os.path.join(harness, "util", "test.py"),
                            args.suite],
                           cwd=harness, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        summary = clean_output(r.stdout)
        if summary:
            print(summary)
        if args.gc_stress and args.profile == "wrenvm":
            print("Note: upstream GC-stress currently exposes known VM root bugs "
                  "(attribute tests) and two 5s timeouts on this workload.")
        return r.returncode


if __name__ == "__main__":
    sys.exit(main())
