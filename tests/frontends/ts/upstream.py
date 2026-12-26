#!/usr/bin/env python3
"""Compare local upstream applications and tests with their native runtimes."""
import argparse
import difflib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
COMPILER = ROOT / "cfabric"

# fast-json-stable-stringify 2.1.0 uses only these two Tape methods. Execute
# the unmodified tests under both runtimes and enforce their assertion plans.
TAPE = """
module.exports = function test(name, fn) {
    var count = 0, expected = -1;
    fn({
        plan: function (n) { expected = n; },
        equal: function (a, b) {
            if (a !== b) throw new Error(name + ": " + a + " != " + b);
            count++;
        }
    });
    if (expected !== count) throw new Error(name + ": assertion count " + count);
    console.log("ok", name, count);
};
"""


def run(*args, cwd):
    result = subprocess.run(args, cwd=cwd, timeout=30, capture_output=True,
                            env=dict(os.environ, DENO_DIR=str(cwd / ".deno")))
    if result.returncode:
        raise RuntimeError(f"{args} exited {result.returncode}\n{result.stderr.decode(errors='replace')}")
    return result.stdout


def compare(work, source, reference, cases, reference_source=None):
    exe = work / "native"
    run(COMPILER, "--lang=ts", "--exe", "-o", exe, source, cwd=work)
    matched = []
    for args in cases:
        expected = run(*reference, reference_source or source, *args, cwd=work)
        if not expected:
            raise RuntimeError(f"No reference output from {source} {args}")
        for command in [(COMPILER, "--lang=ts", source), (exe,)]:
            actual = run(*command, *args, cwd=work)
            if actual != expected:
                diff = difflib.diff_bytes(difflib.unified_diff, expected.splitlines(True),
                                            actual.splitlines(True))
                raise RuntimeError(f"{command} {args}\n" + b"".join(diff).decode(errors="replace"))
        matched.append(expected)
    return matched


def utfmt(work, repo):
    text = work / "mixed text.txt"
    text.write_text("<italic>Hi</italic> 東京 🚀 <bold>123</bold>\n", encoding="utf-8")
    cases = [(), (repo / "examples/text.utfmt",), (text,)]
    compare(work, repo / "ts/main.ts", ["deno", "run", "--cached-only", "--no-config",
                                        f"--allow-read={repo},{work}"], cases)
    print(f"utfmt passed {len(cases)} CLI cases")


def stable(work, package):
    manifest = json.loads((package / "package.json").read_text())
    if (manifest["name"], manifest["version"]) != ("fast-json-stable-stringify", "2.1.0"):
        raise ValueError("Expected fast-json-stable-stringify 2.1.0")
    dest = work / manifest["name"]
    tape = dest / "node_modules/tape"
    tape.mkdir(parents=True)
    (tape / "index.js").write_text(TAPE)
    for name in ("package.json", "index.js"):
        shutil.copyfile(package / name, dest / name)
    for folder in ("test", "example"):
        (dest / folder).mkdir()
        for source in sorted((package / folder).glob("*.js")):
            shutil.copyfile(source, dest / folder / source.name)
    tests = sorted((dest / "test").glob("*.js"))
    examples = sorted((dest / "example").glob("*.js"))
    if len(tests) != 4 or len(examples) != 4:
        raise ValueError("Expected four upstream test files and four examples")
    total = 0
    for source in tests:
        output, = compare(work, source, ["node"], [()])
        total += sum(line.startswith(b"ok ") for line in output.splitlines())
    if total != 16:
        raise RuntimeError(f"Expected 16 tests, got {total}")
    for source in examples:
        compare(work, source, ["node"], [()])
    print(f"{manifest['name']} passed {total} tests and {len(examples)} examples")


# Only the synchronous Jest methods used in the original spec.
JEST = """
const test: any = (name: string, fn: any) => {
    fn();
    console.log("ok", name);
};
test.each = (rows: string[][]) => (name: string, fn: any) => {
    for (const row of rows) {
        fn(row[0], row[1]);
        console.log("ok", row[0]);
    }
};
function expect(actual: any): any {
    return {
        toEqual: (expected: string) => {
            if (actual !== expected) throw new Error("expected " + expected + ", got " + actual);
        },
        toThrow: (expected: string) => {
            try { actual(); } catch (e) {
                if (e.message.includes(expected)) return;
                throw e;
            }
            throw new Error("expected an exception");
        }
    };
}
"""


def env_replace(work, package):
    manifest = json.loads((package / "package.json").read_text())
    if (manifest["name"], manifest["version"]) != ("@pnpm/config.env-replace", "1.1.0"):
        raise ValueError("Expected @pnpm/config.env-replace 1.1.0")
    src = work / "env-replace.spec.ts"
    src.write_text(JEST + (package / src.name).read_text())
    shutil.copyfile(package / "env-replace.ts", work / "env-replace.ts")
    # Keep tsc independent of ambient @types from the parent checkout.
    (work / "types").mkdir()
    (work / "env.d.ts").write_text(
        "declare namespace NodeJS { interface ProcessEnv { [key: string]: string | undefined; } }")
    run("tsc", "--module", "commonjs", "--target", "es2020", "--typeRoots", "types",
        "--outDir", "compiled", src, "env.d.ts", cwd=work)
    js = work / "compiled/env-replace.spec.js"
    output, = compare(work, src, ["node"], [()], reference_source=js)
    if sum(line.startswith(b"ok ") for line in output.splitlines()) != 8:
        raise RuntimeError("Expected all eight environment substitution tests")
    print(f"{manifest['name']} passed 8 tests")


# The upstream parser fixture only needs a synchronous test callback and
# the callable and equal forms of assert. Keep all four checks intact.
MACHO_HARNESS = """
function test(name: string, fn: any): void {
    fn();
    console.log("ok", name);
}
const assert: any = (condition: any) => {
    if (!condition) throw new Error("assertion failed");
};
assert.equal = (actual: any, expected: any) => {
    if (actual != expected) throw new Error("expected " + expected + ", got " + actual);
};
"""


def macho(work, repo):
    root = work / "macho"
    shutil.copytree(repo / "lib", root / "lib")
    (root / "test/bins").mkdir(parents=True)
    shutil.copyfile(repo / "test/bins/ls", root / "test/bins/ls")
    spec = (repo / "test/api.test.ts").read_text()
    for line in ("import { test } from 'vitest'", 'import assert from "assert";'):
        if spec.count(line) != 1:
            raise ValueError(f"Unexpected macho-ts spec, missing {line}")
        spec = spec.replace(line, "")
    src = root / "test/runner.ts"
    src.write_text(MACHO_HARNESS + spec)
    (root / "package.json").write_text('{"type":"commonjs"}')
    run("tsc", "--target", "es2020", "--module", "commonjs", "--moduleResolution", "node",
        "--types", "node", "--typeRoots", repo / "node_modules/@types", "--skipLibCheck",
        "--esModuleInterop", "--outDir", "compiled", src, cwd=root)
    js = root / "compiled/test/runner.js"
    compare(root, src, ["node"], [()], reference_source=js)
    print("macho-ts passed the upstream binary fixture test")


def which(work, package):
    source = package / "bin/node-which"
    exe = work / "node-which"
    run(COMPILER, "--lang=ts", "--exe", "-o", exe, source, cwd=work)
    missing = work / "not-installed"
    cases = [(), ("sh",), ("/bin/sh",), ("-s", "sh"), ("-a", "sh"),
             ("--", "sh"), ("-z",), (missing,), (missing, "sh"), ("sh", missing)]
    for args in cases:
        def invoke(*command):
            result = subprocess.run([*command, *args], cwd=work, timeout=30, capture_output=True)
            return result.returncode, result.stdout, result.stderr

        expected = invoke("node", source)
        for command in [(COMPILER, "--lang=ts", source), (exe,)]:
            actual = invoke(*command)
            if actual != expected:
                raise RuntimeError(f"{command} {args} expected {expected!r}, got {actual!r}")
    print(f"which passed {len(cases)} CLI cases")


def r2rea(work, repo):
    root = work / "r2rea"
    for name in ("cliBuiltinArguments.ts", "domain/result.ts", "process/snapshotEnvironment.ts"):
        dest = root / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(repo / "src" / name, dest)
    (root / "package.json").write_text('{"type":"module"}')
    src = root / "runner.ts"
    src.write_text("""
        import {parseCliGlobalArguments, cliCompletionShell} from "./cliBuiltinArguments.js";
        import {snapshotEnvironment, omitEnvironmentSettings} from "./process/snapshotEnvironment.js";
        import {ok, err} from "./domain/result.js";
        const parsed = parseCliGlobalArguments(process.argv.slice(2));
        console.log(JSON.stringify(parsed.command), JSON.stringify(parsed.commandIndices),
                    parsed.timings, parsed.flags.has("--help"), cliCompletionShell({COMPLETE:"zsh"}));
        const values = {Path:"first", PATH:"second", x:"3"};
        console.log(JSON.stringify(snapshotEnvironment(values, "darwin")));
        console.log(JSON.stringify(omitEnvironmentSettings(values, new Set(["x"]))));
        console.log(JSON.stringify(ok(42)), JSON.stringify(err("failure")));
    """)
    run(repo / "node_modules/.bin/tsc", "--target", "es2023", "--module", "nodenext",
        "--types", "node", "--typeRoots", repo / "node_modules/@types", "--strict",
        "--skipLibCheck", "--outDir", "compiled", src, cwd=root)
    cases = [(), ("--help", "version", "--timings"), ("--format", "json", "info"),
             ("--version",), ("--", "--help"), ("info", "--columns=name", "file with spaces")]
    compare(root, src, ["node"], cases, reference_source=root / "compiled/runner.js")
    print(f"r2rea passed {len(cases)} argument and environment cases")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--utfmt", type=Path, help="utfmt checkout with ts/main.ts")
    parser.add_argument("--stable", type=Path, help="fast-json-stable-stringify 2.1.0 package")
    parser.add_argument("--env-replace", type=Path, help="@pnpm/config.env-replace 1.1.0 package")
    parser.add_argument("--macho", type=Path, help="macho-ts checkout with Node type declarations")
    parser.add_argument("--which", type=Path, help="which 2.0.2 with isexe installed")
    parser.add_argument("--r2rea", type=Path, help="r2rea checkout with TypeScript and Node types")
    args = parser.parse_args()
    if not any(vars(args).values()):
        parser.error("select at least one upstream checkout")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        if args.utfmt:
            utfmt(work, args.utfmt.resolve())
        if args.stable:
            stable(work, args.stable.resolve())
        if args.env_replace:
            env_replace(work, args.env_replace.resolve())
        if args.macho:
            macho(work, args.macho.resolve())
        if args.which:
            which(work, args.which.resolve())
        if args.r2rea:
            r2rea(work, args.r2rea.resolve())


if __name__ == "__main__":
    main()
