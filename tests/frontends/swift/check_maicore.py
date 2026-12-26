#!/usr/bin/env python3
"""Opt-in macOS comparison against a trusted pmai checkout and Apple Swift."""
import argparse
import json
from itertools import product
from collections import Counter
from pathlib import Path
import subprocess
import tempfile
from uuid import UUID

ROOT = Path(__file__).resolve().parents[3]
COMPILER = ROOT / "cfabric"
DRIVER = """for count in 0...5 {
    for n in -7...7 {
        print(ListIndex.resolve(String(n), count: count) ?? -1)
    }
}
"""


def compare(sources, tmp):
    main = tmp / "main.swift"
    # The CFabric subset supports integer arrays only.
    main.write_text(DRIVER + "".join(
        f'print(ListIndex.resolve("{value}", count: 3) ?? -1)\n'
        for value in ("", "+2", "02", " 1", "3x", "9223372036854775808", "-9223372036854775808")))
    inputs = [sources / "ListIndex.swift", main]
    expected = tmp / "reference"
    actual = tmp / "candidate"
    subprocess.run(["swiftc", "-swift-version", "6", "-module-cache-path", tmp / "cache", *inputs,
                    "-o", expected], check=True, timeout=120)
    subprocess.run([COMPILER, "-o", actual, *inputs], check=True, timeout=60)
    reference = subprocess.check_output([expected], timeout=10)
    result = subprocess.check_output([actual], timeout=10)
    if result != reference:
        raise SystemExit(f"ListIndex mismatch: expected {reference!r}, got {result!r}")
    print(f"ListIndex.resolve matched swiftc on {len(result.splitlines())} cases", flush=True)


def compare_output(main, tmp, label):
    outputs = []
    for compiler in ("swiftc", COMPILER):
        exe = tmp / (label + "-" + Path(compiler).name)
        flags = ["-swift-version", "6", "-module-cache-path", tmp / "cache"] if compiler == "swiftc" else []
        subprocess.run([compiler, *flags, "-o", exe, main], check=True, timeout=120)
        outputs.append(subprocess.check_output([exe], text=True, timeout=10).splitlines())
    return outputs


def compare_enums(sources, tmp):
    source = (sources / "AgentModels.swift").read_text()
    start = source.index("public enum AgentRole:")
    end = source.index("public enum BinarySource:", start)
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + """
print(AgentRole.assistant.rawValue)
print(AgentRole(rawValue: "user") == AgentRole.user)
print(AgentRole(rawValue: "invalid") == nil)
print(ImageDetail.automatic.rawValue)
let encoded = try JSONEncoder().encode(ImageDetail.automatic)
for byte in encoded { print(byte) }
""")
    reference, result = compare_output(main, tmp, "enums")
    if result != reference or json.loads(bytes(map(int, result[4:]))) != "auto":
        raise SystemExit(f"AgentModels enum mismatch: expected {reference!r}, got {result!r}")
    print("AgentRole lookup and ImageDetail JSON encoding matched swiftc", flush=True)


def compare_titles(sources, tmp):
    source = (sources / "AgentChat.swift").read_text()
    constants = source.index("  public static let placeholderTitle")
    fields = source.index("  public var id:", constants)
    methods = source.index("  public static func isDisposable(")
    end = source.index("\n  }", source.index("  public static func isPlaceholderTitle(", methods))
    excerpt = "import Foundation\nstruct AgentChat {\n" + source[constants:fields] + source[methods:end+4] + "\n}\n"
    cases = []
    for title in ("", " \\t\\n", "New chat", "  New chat\\r", "New  chat", "Named"):
        for active, busy, kept in product(("true", "false"), repeat=3):
            cases.append(f'print(AgentChat.isDisposable(title: "{title}", hasConversation: {active}, '
                         f'isBusy: {busy}, isKept: {kept}))')
    main = tmp / "main.swift"
    main.write_text(excerpt + "\n".join(cases))
    outputs = compare_output(main, tmp, "titles")
    if outputs[0] != outputs[1] or len(outputs[1]) != len(cases):
        raise SystemExit(f"AgentChat.isDisposable mismatch: {outputs!r}")
    print(f"AgentChat.isDisposable matched swiftc on {len(cases)} cases", flush=True)


def compare_fragments(sources, tmp):
    # Exercise complete declarations from files whose remaining types or
    # task-group methods are still outside the frontend subset.
    chat, boundary, _ = (sources / "AgentChat.swift").read_text().partition("public struct AgentChat:")
    if not boundary:
        raise SystemExit("Cannot locate the end of the AgentChatFork excerpt")
    signal, boundary, _ = (sources / "AgentChangeSignal.swift").read_text().partition("public func wait(")
    if not boundary:
        raise SystemExit("Cannot locate the start of AgentChangeSignal.wait")
    main = tmp / "main.swift"
    main.write_text(chat + "\n" + signal + """}
let id = UUID()
print(id.uuidString)
print(ChatSession.legacyID(for: id))
print(ChatSession.newID())
print(ChatSession.newID())
let root = UUID()
let fork = AgentChatFork(parentID: id, rootID: root)
print(fork == AgentChatFork(parentID: id, rootID: root))
print(fork != AgentChatFork(parentID: root, rootID: id))
let signal = AgentChangeSignal()
print(signal.revision)
signal.notify()
print(signal.revision)
signal.notify()
print(signal.revision)
print(root)
let encoded: Data = try JSONEncoder().encode(fork)
print(encoded.count)
for byte in encoded { print(byte) }
""")
    for compiler in ("swiftc", COMPILER):
        exe = tmp / ("fragments-" + Path(compiler).name)
        flags = ["-swift-version", "6", "-module-cache-path", tmp / "cache"] if compiler == "swiftc" else []
        subprocess.run([compiler, *flags, "-o", exe, main], check=True, timeout=120)
        lines = subprocess.check_output([exe], text=True, timeout=10).splitlines()
        original, legacy, first, second, same, different, *tail = lines
        revisions = tail[:3]
        root, length, *octets = tail[3:]
        payload = bytes(map(int, octets))
        if len(payload) != int(length) or json.loads(payload) != {"parentID": original, "rootID": root}:
            raise SystemExit(f"{compiler} encoded an incorrect AgentChatFork: {payload!r}")
        if (legacy != str(UUID(original)) or first == second or
                any(str(UUID(value)) != value for value in (first, second)) or
                same != "true" or different != "true" or revisions != ["0", "1", "2"]):
            raise SystemExit(f"{compiler} failed the MaiCore excerpt check: {lines!r}")
    print("ChatSession, AgentChatFork and AgentChangeSignal.notify excerpts passed with both compilers", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, nargs="?", default=ROOT.parent / "pmai")
    parser.add_argument("--scan", action="store_true", help="also report first errors per file")
    args = parser.parse_args()
    sources = args.checkout.resolve() / "MaiCore/Sources/MaiCore"
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        compare(sources, tmp)
        compare_fragments(sources, tmp)
        compare_titles(sources, tmp)
        compare_enums(sources, tmp)
        if args.scan:
            files = sorted(sources.rglob("*.swift"))
            errors = Counter()
            for path in files:
                run = subprocess.run([COMPILER, "-c", "-o", tmp / "unit.o", path],
                                     capture_output=True, text=True, timeout=60)
                if run.returncode < 0:
                    raise SystemExit(f"{path}: compiler exited with signal {-run.returncode}")
                if run.returncode:
                    first = run.stderr.partition("\n")[0]
                    errors[first.partition("swift: ")[2] or first] += 1
            print(f"{len(files) - sum(errors.values())}/{len(files)} compiled in isolation")
            for message, count in errors.most_common():
                print(f"{count:3} {message}")


if __name__ == "__main__":
    main()
