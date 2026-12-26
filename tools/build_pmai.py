#!/usr/bin/env python3
"""Build a hybrid macOS pmai REPL from a trusted sibling checkout.

Run make cfabric, then python3 tools/build_pmai.py [../pmai].
SwiftPM builds MaiCLI and its dependencies. Replay Swift Build's debug link
with CFabric's CMaiTerminal objects, leaving SwiftPM's products untouched.
Requires the macOS Swift Build backend with XCBuildData manifests.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/pmai"


def link_command(products):
    manifests = products.parents[1].glob(
        "Intermediates.noindex/XCBuildData/*.xcbuilddata/manifest.json")
    for path in sorted(manifests, key=lambda p: p.stat().st_mtime, reverse=True):
        commands = json.loads(path.read_bytes())["commands"]
        for command in commands.values():
            args = command.get("args", [])
            if "-o" in args and args[args.index("-o") + 1] == str(products / "pmai"):
                if Path(args[0]).name == "swiftc":
                    return args
    sys.exit("Missing Swift Build debug link command for pmai. Run make repl-build in pmai.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, nargs="?", default=ROOT.parent / "pmai")
    parser.add_argument("--reuse", action="store_true", help="reuse existing SwiftPM debug objects")
    options = parser.parse_args()
    if sys.platform != "darwin":
        sys.exit("This build requires macOS.")
    checkout = options.checkout.resolve()
    if not options.reuse:
        subprocess.run(["make", "-C", checkout, "repl-build"], check=True)

    core = checkout / "MaiCore"
    products = core / ".build/out/Products/Debug"
    args = link_command(products)
    target = args[args.index("-target") + 1]
    match = re.fullmatch(r"(arm64|x86_64)-apple-macos(?:x)?([\d.]+)", target)
    if not match:
        sys.exit(f"Unsupported Swift target {target}")
    arch = "arm64" if match[1] == "arm64" else "x64"
    env = dict(os.environ, MACOSX_DEPLOYMENT_TARGET=match[2])
    source = core / "Sources/CMaiTerminal"
    OUT.mkdir(parents=True, exist_ok=True)
    objects = []
    for name in ("terminal", "process"):
        obj = OUT / (name + ".o")
        subprocess.run([ROOT / "cfabric", "--arch=" + arch, "-c", "-I", source / "include",
                        "-o", obj, source / (name + ".c")], env=env, check=True)
        objects.append(str(obj))

    lists = [a for a in args if a.startswith("@") and a.endswith("/pmai.LinkFileList")]
    if len(lists) != 1:
        sys.exit("Expected one pmai.LinkFileList in Swift Build's link command")
    files = shlex.split(Path(lists[0][1:]).read_text())
    original = str(products / "CMaiTerminal.o")
    if files.count(original) != 1:
        sys.exit("Expected one CMaiTerminal.o in the SwiftPM link inputs")
    i = files.index(original)
    files[i:i + 1] = objects
    i = args.index(lists[0])
    args[i:i + 1] = files

    # Keep linker side outputs out of SwiftPM's cache and let ld sign the binary.
    for flag in ("-object_path_lto", "-dependency_info"):
        if flag in args:
            i = args.index(flag)
            args[i + 2] = str(OUT / Path(args[i + 2]).name)
    if "-no_adhoc_codesign" in args:
        i = args.index("-no_adhoc_codesign")
        del args[i - 1:i + 1]
    args[args.index("-o") + 1] = str(OUT / "pmai")
    subprocess.run(args, check=True)
    if (products / "mlx.metallib").exists():
        shutil.copy2(products / "mlx.metallib", OUT)
    print(OUT / "pmai")


if __name__ == "__main__":
    main()
