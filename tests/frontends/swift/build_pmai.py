"""Link a CFabric entry point with the local Apple Swift pmai debug objects."""
import argparse
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
OUTPUT = ROOT / "build" / "pmai-hybrid"

# CFabric's synchronous native C ABI cannot call the Swift async ABI directly.
# Start the real CLI on the main actor and let libdispatch drive its event loop.
BRIDGE = """@testable import MaiCLI
import Dispatch
import Darwin

@_cdecl("pmai_run")
public func pmaiRun() -> Int {
    Task { @MainActor in
        await MaiCLI.run()
        exit(0)
    }
    dispatchMain()
}
"""
ADAPTER = """@_extern(c) func pmai_run() -> Int
func run() async { pmai_run() }
"""


def build(package):
    sources = package / "Sources"
    products = (package / ".build/debug").resolve()
    intermediates = package / ".build/out/Intermediates.noindex"
    listing = intermediates / "MaiCore.build/Debug/pmai-p.build/Objects-normal/arm64/pmai.LinkFileList"
    if not listing.is_file():
        raise SystemExit(f"Missing {listing}. This hybrid build needs a local Xcode debug build of pmai.")
    objects = [Path(name) for name in shlex.split(listing.read_text())]
    if not objects or objects[0] != listing.with_name("Main.o"):
        raise SystemExit("Expected the MaiCommand entry object first in pmai.LinkFileList")
    objects = objects[1:]
    if not objects or any(obj.parent.resolve() != products or obj.suffix != ".o" or not obj.is_file()
                          for obj in objects):
        raise SystemExit("Expected existing debug product objects in pmai.LinkFileList")

    OUTPUT.mkdir(parents=True, exist_ok=True)
    entry = OUTPUT / "entry.swift"
    bridge = OUTPUT / "bridge.swift"
    main = (sources / "MaiCommand/Main.swift").read_text()
    if not main.startswith("import MaiCLI\n"):
        raise SystemExit("Unexpected MaiCommand imports")
    # Flatten the one imported entry declaration. Leave the two entry bodies intact.
    entry.write_text(ADAPTER + (sources / "MaiCLI/MaiCLI.swift").read_text() +
                     main.removeprefix("import MaiCLI\n"))
    bridge.write_text(BRIDGE)
    subprocess.run([ROOT / "cfabric", "-c", "-o", entry.with_suffix(".o"), entry], check=True)

    checkouts = package / ".build/checkouts"
    includes = [products, products / "include",
                checkouts / "swift-atomics/Sources/_AtomicsShims/include",
                checkouts / "swift-numerics/Sources/_NumericsShims/include",
                checkouts / "mlx-swift/Source/Cmlx/include"]
    includes.extend(sorted(checkouts.glob("swift-nio/Sources/CNIO*/include")))
    includes.extend(sorted(checkouts.glob("swift-crypto/Sources/CCrypto*/include")))
    flags = ["-parse-as-library", "-swift-version", "6", "-module-cache-path", OUTPUT / "cache"]
    for directory in includes:
        flags.extend(["-I", directory])
    for name in ("CMaiWinHTTP", "CMaiTerminal", "CMaiPluginABI"):
        module = intermediates / "GeneratedModuleMaps" / (name + ".modulemap")
        flags.extend(["-Xcc", f"-fmodule-map-file={module}"])
    subprocess.run(["swiftc", *flags, "-c", bridge, "-o", bridge.with_suffix(".o")], check=True)

    executable = OUTPUT / "pmai"
    link = ["swiftc", "-L", products, entry.with_suffix(".o"), bridge.with_suffix(".o"),
            *objects, "-lc++", "-Xlinker", "-dead_strip"]
    for name in ("Foundation", "Metal", "Accelerate", "Network", "Security",
                 "SystemConfiguration", "CoreFoundation"):
        link.extend(["-framework", name])
    for flag in ("-sectcreate", "__TEXT", "__info_plist", sources / "MaiCLI/VoiceInfo.plist"):
        link.extend(["-Xlinker", flag])
    subprocess.run([*link, "-lresolv", "-liconv", "-lforwiroh", "-ltokenizers_rust-macos",
                    "-o", executable], check=True)
    for bundle in products.glob("*.bundle"):
        shutil.copytree(bundle, OUTPUT / bundle.name, dirs_exist_ok=True)
    shutil.copy2(products / "mlx.metallib", OUTPUT)
    return executable


def smoke(executable):
    with tempfile.TemporaryDirectory() as home:
        env = dict(HOME=home, CFFIXED_USER_HOME=home, PMAI_HOME=home + "/.pmai",
                   PATH="/usr/bin:/bin", TERM="dumb", NO_COLOR="1")
        def run(*args, commands=""):
            return subprocess.run([executable, *args], input=commands, cwd=home, env=env,
                                  stdout=subprocess.PIPE, text=True, timeout=30, check=True).stdout
        version = run("--version").strip()
        output = run(commands="/help\n/version\n/exit\n")
        if not version or "/help keys" not in output or version not in output.split("/help keys")[-1]:
            raise SystemExit("Missing REPL help or version output")
        print(f"pmai {version} passed /help, /version and /exit")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pmai", type=Path)
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise SystemExit("This hybrid build requires Apple Silicon macOS")
    binary = build(args.pmai.resolve() / "MaiCore")
    print(binary, flush=True)
    if args.smoke:
        smoke(binary)
