#!/usr/bin/env python3
"""Exercise native DWARF through the public compiler and system debug tools."""
from pathlib import Path
import platform
import re
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"
MICRO = ROOT / "tests/frontends/micro"
DWARF = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
DARWIN = platform.system() == "Darwin"


def run(*args, **kwargs):
    p = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, **kwargs)
    assert p.returncode == 0, (args, p.stdout, p.stderr)
    return p.stdout


def lines(output, source):
    if DWARF:
        run(DWARF, "--verify", output)
        dump = run(DWARF, "--debug-line", output)
        # end_sequence marks the first PC outside this function's range.
        records = re.findall(r"^0x([0-9a-f]+)\s+(\d+)\s+.*is_stmt(?!.*end_sequence)", dump, re.M)
    else:
        dump = run("readelf", "--debug-dump=decodedline", output)
        records = [(pc or '0', line) for line, pc in
                   re.findall(r"\s+(\d+)\s+0(?:x([0-9a-f]+))?\s+.*x$", dump, re.M)]
    assert source.name in dump and records, (source, dump)
    return {(int(pc, 16), int(line)) for pc, line in records}


def no_debug(output):
    data = output.read_bytes()
    assert b".debug_line" not in data and b"__debug_line" not in data, output


def test_output(td):
    source, header = td / "program.c", td / "helper.h"
    source.write_text('#include "helper.h"\nint main(int argc, char **argv) {\n'
                      '    int n = add(argc);\n    n *= 2;\n    return n - 10;\n}\n')
    header.write_text("int add(int n) {\n    return n + 4;\n}\n")
    plain, output, companion = td / "plain.o", td / "program", td / "symbols"
    split = f"--debug-file={companion}"
    run(CF, "-c", "-o", plain, source)
    no_debug(plain)
    run(CF, "-c", split, "-g0", "-o", output, source)
    assert not companion.exists() and plain.read_bytes() == output.read_bytes()
    for opts in (["-c"], ["--exe"]):
        for flag in ("-g", split):
            run(CF, *opts, flag, "-o", output, source)
            symbols = output if flag == "-g" else companion
            if flag == split:
                no_debug(output)
                if opts == ["-c"]:
                    assert plain.read_bytes() == output.read_bytes()
            rows = lines(symbols, source)
            assert header.name.encode() in symbols.read_bytes()
            assert 5 in {line for pc, line in rows}, rows
            if opts == ["--exe"]:
                run(output)
                assert min(pc for pc, line in rows) > 0
                if DARWIN and flag == split:
                    assert run(DWARF, "--uuid", output).split()[1] == run(DWARF, "--uuid", symbols).split()[1]
                if not DARWIN and shutil.which("addr2line"):
                    pc = next(pc for pc, line in rows if line == 5)
                    assert "program.c:5" in run("addr2line", "-e", symbols, hex(pc))
    for name in (source, output):
        before = name.read_bytes()
        p = subprocess.run([CF, "-c", f"--debug-file={name}", "-o", output, source],
                           capture_output=True)
        assert p.returncode and name.read_bytes() == before

    # Temporary objects disappear after linking. Both files must still resolve.
    first, second = td / "first.c", td / "second.c"
    first.write_text("int add(int n) {\n    return n + 4;\n}\n")
    second.write_text("int add(int);\nint main(void) {\n    return add(1) - 5;\n}\n")
    run(CF, "-g", "--jobs=2", "-o", output, first, second)
    run(output)
    assert lines(output, first) and lines(output, second)

    # Cross-target objects and boot images need target-endian addresses.
    for arch in ("arm32", "ppc32"):
        args = [CF, "--os=linux", f"--arch={arch}"]
        run(*args, "-c", "-o", plain, source)
        run(*args, "-c", split, "-o", output, source)
        assert output.read_bytes() == plain.read_bytes()
        assert lines(companion, source)
        run(*args, "--bare-metal", "-g", "-o", output, source)
        assert min(pc for pc, line in lines(output, source)) > 0


def test_frontends(td):
    samples = [ROOT / "examples/micro" / path for path, _ in
               runpy.run_path(str(MICRO / "test_micro_samples.py"))["CASES"]]
    for name, ext, _, body in runpy.run_path(str(MICRO / "test_micro_conformance.py"))["KERNELS"]:
        if name in ("ada_sum_sq", "odin_sum_sq", "d_sum_sq", "mojo_sum_sq"):
            source = td / (name + ext)
            source.write_text(body)
            samples.append(source)
    samples.extend([ROOT / "examples/fab/primes.fab", ROOT / "examples/lisp/fact.lisp",
                    ROOT / "examples/tforth/sum.tforth", ROOT / "examples/v/hello.v",
                    ROOT / "examples/asm/arm64-answer.s", MICRO / "q2/fixtures/swift_scalar.swift",
                    MICRO / "q2/fixtures/ts_scalar.ts"])
    output = td / "sample"
    for source in samples:
        flags = ["--exe"] if source.suffix == ".ts" else ["-c"]
        if source.suffix == ".vala":
            flags.append("--profile=libc")
        if source.suffix == ".s":
            flags.extend(["--arch=arm64", "--os=linux"])
        run(CF, "-g", *flags, "-o", output, source)
        numbers = {line for pc, line in lines(output, source)}
        assert min(numbers) >= 1 and 1 < max(numbers) <= len(source.read_text().splitlines()), (source, numbers)
        if source.suffix == ".ts":
            assert {5, 10} <= numbers, numbers
            assert run(output).strip() == "2870"
            companion = td / "ts.debug"
            run(CF, "--exe", f"--debug-file={companion}", "-o", output, source)
            no_debug(output)
            assert {line for pc, line in lines(companion, source)} == numbers
            assert run(output).strip() == "2870"
        if source.suffix == ".wren":
            # The method body, loop and print are emitted in different scopes.
            assert {5, 10, 11} <= numbers, numbers
        if source.suffix == ".py":
            assert {4, 9} <= numbers, numbers
    direct = td / "direct.tforth"
    direct.write_text(": gcd ( i64 i64 -- i64 )\n    begin dup 0 <> while\n"
                      "        swap over mod\n    repeat\n    drop\n;\n")
    run(CF, "-g", "--tforth-direct", "-c", "-o", output, direct)
    assert 3 in {line for pc, line in lines(output, direct)}
    print(f"Verified original source lines in {len(samples)} frontend samples")


if __name__ == "__main__":
    if not DWARF and not shutil.which("readelf"):
        print("SKIP DWARF tests require llvm-dwarfdump, dwarfdump or readelf")
    else:
        with tempfile.TemporaryDirectory() as directory:
            test_output(Path(directory))
            test_frontends(Path(directory))
        print("DWARF tests passed")
