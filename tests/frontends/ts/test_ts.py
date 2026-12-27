#!/usr/bin/env python3
"""Exercise the TypeScript frontend through the CLI and the native JIT ABI."""
import ctypes
import json
import os
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
COMPILER = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "cfabric"
LIBRARY = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else ROOT / (
    "libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so"
)


def run(*args, expected=0, error="", stdout="", no_opt=False, program=COMPILER):
    env = os.environ.copy()
    if no_opt:
        env["CF_NO_OPT"] = "1"
    result = subprocess.run([program, *args], env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode == expected and error in result.stderr and result.stdout == stdout, result


def test_cli():
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = Path(tmp) / "lines.ts", Path(tmp) / "lines"
        src.write_text("""
            import {createInterface} from "node:readline";
            const lines = createInterface({input:process.stdin, crlfDelay:Infinity});
            for await (const line of lines) console.log(line);
        """)
        run("--exe", "-o", exe, src)
        for command in ([COMPILER, src], [exe]):
            data = "x"*4095 + "🚀\r\n\nhello\rlast"
            result = subprocess.run(command, input=data, capture_output=True, text=True, timeout=5)
            assert result.returncode == 0 and result.stdout == "x"*4095 + "🚀\n\nhello\nlast\n", result
    for options in (["--lang=ts"], ["-x", "ts", "-"]):
        piped = subprocess.run([COMPILER, *options], input='console.log("pipe");',
                               text=True, capture_output=True, timeout=10)
        assert piped.returncode == 0 and piped.stdout == "pipe\n", piped
    parsed = subprocess.run([COMPILER, "--parse-only", "--lang=ts", "-"],
                            input="const x: number = 42;", text=True, capture_output=True, timeout=10)
    assert parsed.returncode == 0, parsed
    run("--lang=ts", "-e", """
        const max = 16_000_000;
        console.log(max, 1_2.3_4e0_2, 0xff_ff, 1_2_3n);
    """, stdout="16000000 1234 65535 123\n")
    for bad in ("12_", "1__2", "0x1_f_", "1.0_e2", "1e1_"):
        run("--lang=ts", "-e", f"console.log({bad});", expected=1, error="separator")
    for no_opt in (False, True):
        run(ROOT / "examples" / "ts" / "hello.ts", stdout="Hello, world!\n", no_opt=no_opt)
        for name, status in (("arithmetic", 42), ("sum", 55), ("factorial", 120)):
            run(ROOT / "examples" / "ts" / f"{name}.ts", expected=status, no_opt=no_opt)
        run("--lang=ts", "-e", """
            function main(): number {
                if (false && spin()) return 1;
                if (true || spin()) return 42;
                return 1;
            }
            function spin(): boolean { return spin(); }
        """, expected=42, no_opt=no_opt)
        run("--lang=typescript", "-e", "function main(): void { return noop(); }\n"
            "function noop(): void {}", no_opt=no_opt)
        run("--lang=ts", "-e", r'''
            console.log('before: 100% ' + increment((1 + 2)));
            function main(): void { console.log("brace } and \"quote\""); }
            console.log("after\tdeclaration");
            function increment(a: number): number { return a + 0.25; }
        ''', stdout='before: 100% 3.25\nafter\tdeclaration\nbrace } and "quote"\n', no_opt=no_opt)

    for source, error in (
        ("function main(a: number): number { return a; }", "main must have no parameters"),
        ("function main(): number { return true; }", "expected number, got boolean"),
        ("function main(): number { if (true) return 1; }", "without returning a value"),
        ("function main(): void { const x = 1; x = 2; }", "cannot assign to const"),
        ("function main(): void { { let x = 1; } x = 2; }", "unknown variable 'x'"),
        ("function main(): number { return f(1); } function f(): number { return 1; }",
         "too many arguments"),
        ("function main(): number {\n/* never closed", "line 2: TypeScript: unterminated"),
        ('console.warn("oops");', "console supports only log()"),
        ('console.log("unterminated);', "unterminated string literal"),
        ('function f(): void {} console.log("value: " + f());', "cannot convert void to string"),
    ):
        run("--lang=ts", "-e", source, expected=1, error=error)


def test_dos32():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "hi.ts"
        source.write_text('console.log("Hello, world!");\n')
        result = subprocess.run([COMPILER, "--os=dos", "--target=i386-dos", "hi.ts"],
                                cwd=root, env=dict(os.environ, CF_RT_CORE_TRACE="1"),
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 0 and "[rt-core]" not in result.stderr, result
        image = (root / "a.exe").read_bytes()
        assert len(image) == 512 and image[:6] == b"MZ\x00\x00\x01\x00"
        payload = b"Hello, world!\r\n$"
        assert image[46:] == payload.ljust(512 - 46, b"\0")

        piped = subprocess.run([COMPILER, "--lang=ts", "--target=i386-dos", "-", "-o", "pipe.exe"],
                               input=source.read_text(), cwd=root, capture_output=True, text=True, timeout=10)
        assert piped.returncode == 0 and (root / "pipe.exe").read_bytes() == image, piped
        for arch in ("8086", "z80"):
            com = root / f"{arch}.com"
            run(f"--arch={arch}", "-o", com, source)
            assert len(com.read_bytes()) == 28 and com.read_bytes().endswith(payload)

        binary = root / "hi.exe"
        source.write_text('console.log(`Hello, ${"DOS"}!`);\n')
        run("--target=i386-dos", source, "-o", binary, no_opt=True)
        assert binary.read_bytes()[46:] == b"Hello, DOS!\r\n$".ljust(512 - 46, b"\0")
        for code, error in (
            ('console.log("a\\0b");', "ASCII text without NUL"),
            ('console.log(JSON.stringify({x: 1}));', "i386-dos has no hosted TypeScript runtime"),
            ('console.log("oops);', "unterminated string literal"),
        ):
            run("--target=i386-dos", "--lang=ts", "-o", root / "bad.exe", "-e", code,
                expected=1, error=error)
            assert not (root / "bad.exe").exists()


def test_scalar_object():
    if sys.platform not in ("darwin", "linux"):
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "range.ts"
        source.write_text("""
            type Addr = number;
            export function valid(addr: Addr): boolean {
                return Number.isSafeInteger(addr) && addr >= 0;
            }
            export function whole(x: number): boolean { return Number.isInteger(x); }
            export function bounded(x: number): boolean { return Number.isFinite(x); }
            export function unordered(x: number): boolean { return Number.isNaN(x); }
            export function same(x: number, y: number): boolean { return Object.is(x, y); }
            export function truth(x: number): boolean { return !!x; }
            export function equal(x: number, y: number): boolean { return x === y; }
            export function unequal(x: number, y: number): boolean { return x !== y; }
            export function choose(a: number, b: number): number { return a < b ? a : b; }
            export function sign(x: number): boolean {
                const positive: boolean = x ? x > 0 : false;
                return positive;
            }
            export function count(n: number): number {
                let i = 0;
                while (i < n) {
                    if (++i > 1) return 2;
                }
                return i;
            }
            export function bytes(bits: number, sign: -1 | 1): number {
                return Math.ceil(Math.abs(bits) / 8) * sign + Math.floor(bits / 8);
            }
        """)
        host = root / "host.c"
        host.write_text("""
            #include <math.h>
            #include <stdbool.h>
            extern bool valid(double), whole(double), bounded(double), unordered(double);
            extern bool same(double, double);
            extern bool truth(double), equal(double, double), unequal(double, double);
            extern double choose(double, double);
            extern bool sign(double);
            extern double count(double);
            extern double bytes(double, double);
            int main(void) {
                return !(bytes(9, 1) == 3 && bytes(-9, -1) == -4
                         && !truth(NAN) && !truth(0) && !truth(-0.0) && truth(-1)
                         && truth(0.125) && truth(INFINITY) && truth(-INFINITY)
                         && equal(0, -0.0) && !equal(NAN, NAN) && !equal(1, NAN)
                         && unequal(NAN, 1) && unequal(NAN, NAN) && !unequal(0, -0.0)
                         && choose(NAN, 1) == 1 && isnan(choose(1, NAN))
                         && signbit(choose(0, -0.0)) && !signbit(choose(-0.0, 0))
                         && sign(1) && !sign(0) && !sign(-1) && !sign(NAN)
                         && count(NAN) == 0 && count(1) == 1 && count(2) == 2
                         && same(NAN, NAN) && !same(0, NAN) && !same(-0.0, 0)
                         && same(-0.0, -0.0) && same(INFINITY, INFINITY) && !same(3, 4)
                         && bounded(-0.25) && !bounded(-INFINITY) && !bounded(NAN)
                         && unordered(NAN) && !unordered(INFINITY) && !unordered(0)
                         && valid(-0.0) && valid(9007199254740991.) && !valid(9007199254740992.)
                         && !valid(-1) && !valid(0.25) && !valid(NAN) && !valid(INFINITY)
                         && whole(-1) && whole(1e100) && !whole(-0.75) && !whole(NAN)
                         && !whole(-INFINITY) && !whole(INFINITY));
            }
        """)
        obj, app = root / "range.o", root / "app"
        for no_opt in (False, True):
            run("-c", "-o", obj, source, no_opt=no_opt)
            run(host, obj, "-o", app, program="cc")
            run(program=app)


def test_executable_size():
    if sys.platform not in ("darwin", "linux"):
        return
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "hello.ts"
        binary = Path(directory) / "hello"
        for code, output in (
            ('console.log("Hello");', "Hello\n"),
            (r'console.log("🍕\0\uD800");', "🍕\0\ufffd\n"),
        ):
            source.write_text(code, encoding="utf-8")
            run("--exe", source, "-o", binary)
            run(program=binary, stdout=output)
            if sys.platform == "darwin" and platform.machine().lower() == "arm64":
                # Two 16 KiB Mach-O pages plus link-edit metadata.
                size = binary.stat().st_size
                assert size < 40 * 1024, (code, size)


def test_unused_call_results():
    source = "export function show(s: string): void { console.log(s); }"
    for arch in ("arm64", "x64"):
        result = subprocess.run([COMPILER, "--arch=" + arch, "--emit-only", "--netlist",
                                 "--lang=ts", "-e", source], capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, result
        calls = [line for line in result.stderr.splitlines() if "EXTERN_CALL" in line]
        assert any("extern=__cf_ts_string_log" in line for line in calls), calls
        for line in calls:
            if "extern=__cf_ts_string_log" in line or "extern=__cf_ts_string_release" in line:
                assert "reg=-" in line, line


def test_size_report():
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "sizes.ts"
        source.write_text("""
class Base {
  depth(n: number): number { return n > 0 ? this.depth(n - 1) + 1 : 0; }
}
class Derived extends Base {}
function helper(values: number[], n: number): number[] {
  return n > 0 ? helper(values.map((value) => value * 2), n - 1) : values;
}
console.log(new Derived().depth(3), helper([1, 2], 2).length);
""", encoding="utf-8")
        result = subprocess.run([COMPILER, "--size-report", "--emit-only", source],
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, result
        report = result.stderr
        assert "=== Code size by function" in report and "=== Code size by file ===" in report, report
        for label in ("Base.depth (copy for Derived)", "helper  ",
                      "<callback>  ", "sizes.ts:3", "sizes.ts:6", "sizes.ts:7"):
            assert label in report, (label, report)


def write_spec(path, methods, prefix=""):
    path.write_text(f'''
        import {{ NativeModuleRegistry, type NativeModule, type Int32 }} from "cfabric:native";
        export interface Spec extends NativeModule {{ {methods} }}
        export default NativeModuleRegistry.getEnforcing<Spec>("{prefix}",);
    ''')


STRING_SOURCE = r'''
    function decorate(text: string, value: number): string {
        return text + value + "!";
    }

    function piece(text: string): string {
        console.log(text);
        return text;
    }

    function main(): void {
        const label = "total" + "= ";
        let message: string = label;
        if (message === label) message = decorate(message, 42);
        console.log(message);
        console.log(1 + 2 + "x");
        console.log("x" + 1 + 2);
        console.log(message + " " + true);
        console.log("a\0b" + "\uD83C" + "\uDF55");
        const high = "\uD83C";
        const low = "\uDF55";
        console.log((high + "") + (low + "!"));
        console.log((piece("a") + piece("b")) + (piece("c") + piece("d")));
        console.log("n=" + 1000000000000001);
        console.log(decorate("n=", 1000000000000001));
        console.log(decorate("n=", -0));
        console.log(decorate("n=", 1 / 0));
        console.log(decorate("n=", 0 / 0));
        console.log(decorate("n=", 1e-6));
        console.log(decorate("n=", 1e-7));
        console.log(decorate("n=", 1e20));
        console.log(decorate("n=", 1e21));
        console.log(decorate("n=", 5e-324));
        let i = 0;
        while (i < 3) {
            const result = decorate("", i);
            i = i + 1;
            if (i === 3) console.log(result);
        }
    }
'''
STRING_OUTPUT = (
    "total= 42!\n3x\nx12\ntotal= 42! true\na\0b🍕\n🍕!\na\nb\nc\nd\nabcd\n"
    "n=1000000000000001\nn=1000000000000001!\nn=0!\nn=Infinity!\nn=NaN!\n"
    "n=0.000001!\nn=1e-7!\nn=100000000000000000000!\nn=1e+21!\nn=5e-324!\n2!\n"
)


def test_strings():
    for no_opt in (False, True):
        run("--lang=ts", "-e", STRING_SOURCE, stdout=STRING_OUTPUT, no_opt=no_opt)
    if platform.machine().lower() in ("arm64", "aarch64") and sys.platform in ("darwin", "linux"):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "strings.ts"
            source.write_text(STRING_SOURCE)
            output = Path(directory) / "strings"
            object_file = output.with_suffix(".o")
            run("--exe", "-o", output, source)
            run(program=output, stdout=STRING_OUTPUT)
            # One object is one unit, and the runtime is a second one: -c says so.
            run("-c", "-o", object_file, source, expected=1,
                error="TypeScript needs two objects")


def test_bigint_values():
    source = """
        function id(value: bigint): bigint { return value; }
        function main(): void {
            const value = id(12345678901234567890123456789012345678901234567890n);
            console.log(value.toString());
            console.log(`hex=${0xffff_ffff_ffff_ffffn.toString(16)}`);
            console.log(typeof value + "/" + !0n);
            console.log([0b1010n, 0o177n, BigInt(true), BigInt(" -42 ")].join("/"));
            const boxed: any = BigInt("0xffffffffffffffff");
            console.log(boxed === 18446744073709551615n);
            console.log(boxed.toString(36));
            console.log(0n !== 0);
            console.log(BigInt(9007199254740992));
            console.log(Number(9007199254740993n));
            console.log(Number(9007199254740995n));
            console.log(BigInt("0b11"));
        }
    """
    expected = ("12345678901234567890123456789012345678901234567890\n"
                "hex=ffffffffffffffff\nbigint/true\n10/127/1/-42\ntrue\n3w5e11264sgsf\n"
                "true\n9007199254740992\n9007199254740992\n9007199254740996\n3\n")
    run("--parse-only", "--lang=ts", "-e", source)
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    if platform.machine().lower() in ("arm64", "aarch64") and sys.platform in ("darwin", "linux"):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "big.ts"
            path.write_text(source)
            run("--exe", "-o", path.with_suffix(""), path)
            run(program=path.with_suffix(""), stdout=expected)
    for expr, error in (
        ("1.2n", "numeric literal"), ("1e3n", "numeric literal"), ("0xff_n", "separator"),
        ("1__2n", "separator"), ("01n", "leading zero"), ("BigInt(1.5)", "integer"),
        ('BigInt("-0x12")', "invalid BigInt"), ("1n.toString(37)", "radix"),
        ("JSON.stringify({x: 1n})", "serialize a BigInt"),
    ):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)
    run("--lang=ts", "-e", "function main(): void { const x: any = 1; const y: bigint = x; }",
        expected=1, error="expected bigint")


def test_bigint_arithmetic():
    source = """
        function main(): void {
            let a = BigInt("18446744073709551615");
            const b: any = 4294967297n;
            const x = {value: a};
            console.log(a * a);
            console.log(a++);
            console.log([a, a / b, a % b, -a / b, -a % b].join("/"));
            console.log([x.value--, x.value].join("/"));
            a -= 1n;
            console.log([a + (-a), b + a, b - a, "x" + a].join("/"));
            console.log([a > 18446744073709551616, a < 18446744073709551616,
                         -0.5 < 0n, 9007199254740993n > 9007199254740992, b <= 4294967297n,
                         1n < (0 / 0), 0n >= (-1 / 0), 3n < (1 / 0)].join("/"));
            console.log([false ? 1n / 0n : 42n, -5n / 3n, -5n % 3n, -5 % 3].join("/"));
            console.log(0xffffffffffffffffn * 0xffffffffffffffffn);
            const high = BigInt(9223372036854775808);
            console.log([high + high, -high - high, a / high, a % high,
                         0xffffffffn * 0xffffffffn, high - a, a - a].join("/"));
        }
    """
    expected = ("340282366920938463426481119284349108225\n18446744073709551615\n"
                "18446744073709551616/4294967295/1/-4294967295/-1\n"
                "18446744073709551615/18446744073709551614\n"
                "0/18446744078004518912/-18446744069414584318/x18446744073709551615\n"
                "false/true/true/true/true/false/true/true\n42/-1/-2/-2\n"
                "340282366920938463426481119284349108225\n"
                "18446744073709551616/-18446744073709551616/1/9223372036854775807/"
                "18446744065119617025/-9223372036854775807/0\n")
    run("--parse-only", "--lang=ts", "-e", source)
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    for expr, error in (("2n / 0n", "division by zero"), ("-1n % 0n", "division by zero"),
                        ("BigInt(1) + 1", "cannot mix"), ("1 - 2n", "cannot mix")):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)
    netlist = subprocess.check_output(
        [COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e",
         "console.log((-3n * 1234567890123456789n + 4n) / 5n);"], text=True, stderr=subprocess.STDOUT)
    assert "STR_ADDR" in netlist and "extern=__cf_ts_arithmetic" not in netlist


def test_bigint_width():
    source = """
        function main(): void {
            const values = {negative: -1n, bits: 128};
            const v = BigInt("0xffffffffffffffff");
            console.log(BigInt.asUintN(values.bits, values.negative));
            console.log([BigInt.asIntN(64, v), BigInt.asIntN(65, v), BigInt.asIntN(0, v),
                         BigInt.asUintN(32, -v), BigInt.asIntN(1, v)].join("/"));
            console.log([BigInt.asIntN(33, 4294967296n), BigInt.asUintN(33, -1n),
                         BigInt.asIntN(32, 0x80000000n), BigInt.asUintN(0, -42n)].join("/"));
            console.log(BigInt.asIntN(9007199254740991, values.negative));
            console.log(BigInt.asUintN(7.9, values.negative));
        }
    """
    expected = ("340282366920938463463374607431768211455\n-1/18446744073709551615/0/1/-1\n"
                "-4294967296/8589934591/-2147483648/0\n-1\n127\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    for width in ("-1", "9007199254740992"):
        run("--lang=ts", "-e", f"BigInt.asUintN({width}, 1n);", expected=1, error="invalid BigInt width")


def test_bigint_bits():
    source = """
        function main(): void {
            const mask = (1n << 128n) - 1n;
            const a: any = BigInt("-4294967297");
            const nested: Array<Array<bigint>> = [[a]];
            console.log((mask & a).toString(16));
            console.log([~a, a ^ -1n, a | 0xffffffffn, nested[0][0] >> 32n,
                         a >> 1000000000000000000000000n, 0n << 0x100000000n].join("/"));
            console.log([1n << 127n, 1n >> -65n, -5n >> 1n, a << -1n, a >> -1n,
                         1n | 2n ^ 3n & 6n, 1n << 1n + 2n, -1n ^ -1n].join("/"));
            console.log([-1 >>> 0, 1 << 31, -12 >> 1, 0x80000000 >> 31, ~0,
                         0x100000001 & 3, 5 << 33, 1.5 ^ 3, (0/0) | 2].join("/"));
        }
    """
    expected = ("fffffffffffffffffffffffeffffffff\n4294967296/4294967296/-4294967297/-2/-1/0\n"
                "170141183460469231731687303715884105728/36893488147419103232/-3/"
                "-2147483649/-8589934594/1/8/0\n4294967295/-2147483648/-6/-1/-1/1/10/2/2\n")
    run("--parse-only", "--lang=ts", "-e", source)
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    for expr, error in (("2n >>> 1n", "unsigned right shift"), ("2n << 3", "cannot mix"),
                        ("1n << 0x100000000n", "shift is too large"), ("1 & 2n", "cannot mix")):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)


def test_compound_operators():
    logical = """
        function main(): void {
            let flag = false;
            let calls = 0;
            const visit = () => {flag ||= ++calls === 1;};
            visit(); visit();
            console.log(flag, calls);
            const obj = {a: "", b: 0};
            console.log(obj.a ||= "ok", obj.a ||= ++calls, obj.b &&= ++calls);
            console.log(obj.a &&= "yes", obj.b ??= 4, calls);
        }
    """
    run("--parse-only", "--lang=ts", "-e", logical)
    for no_opt in (False, True):
        run("--lang=ts", "-e", logical, no_opt=no_opt, stdout="true 1\nok ok 0\nyes 0 1\n")
    source = """
        function main(): void {
            let a = 1n;
            a <<= 96n;
            a |= 255n;
            a >>= 8n;
            console.log(a.toString(16));
            const rows: Array<Array<bigint>>=[[3n]];
            let i = 0;
            console.log(rows[0][i++] *= 4n);
            rows[0][0] /= 3n;
            const o = {x: 7n};
            o.x &= 5n;
            o.x ^= rows[0][0];
            console.log([i, rows[0][0], o.x].join("/"));
            let n = -1;
            n >>>= 24;
            n %= 7;
            console.log(n);
        }
    """
    run("--parse-only", "--lang=ts", "-e", source)
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout="10000000000000000000000\n12\n1/4/1\n3\n", no_opt=no_opt)


def test_exponentiation():
    run("--lang=ts", "-e", """
        function bit(index: number): number { return Math.pow(2, index); }
        console.log(bit(32), bit(-2), Math.pow(0, 0), Math.pow(-1, 0.5));
    """, stdout="4294967296 0.25 1 NaN\n")
    source = """
        function main(): void {
            let x = BigInt("-3");
            x **= 33n;
            console.log([x, (-3n) ** 33n, 2 ** 3 ** 2, 2n ** 3n ** 2n, (-1n) ** 0x100000000n,
                         0n ** 0n, 2 ** -3, 2n ** 128n, 2n ** 256n].join("/"));
        }
    """
    expected = f"-5559060566555523/-5559060566555523/512/512/1/1/0.125/{2**128}/{2**256}\n"
    run("--parse-only", "--lang=ts", "-e", source)
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    for expr, error in (("2n ** -1n", "exponent"), ("-1n ** 2n", "parenthesize"),
                        ("2n ** 3", "cannot mix"), ("3n ** 0x100000000n", "exponent")):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)


def test_bigint_exceptions():
    source = """
        function divide(n: bigint): bigint { return 7n / n; }
        function main(): void {
            const x: any = BigInt("4294967296");
            try { console.log(divide(0n)); } catch (e) { console.log(e.name + "/" + e.message); }
            try { BigInt("12xyz"); } catch (e) { console.log(e.name); }
            try { BigInt(1.5); } catch (e) { console.log(e.name); }
            try { BigInt(); } catch (e) { console.log(e.name); }
            try { console.log(x + 2); } catch (e) { console.log(e.name); }
            try { console.log(+x); } catch (e) { console.log(e.name); }
            try { x.toString(1); } catch (e) { console.log(e.name); }
            try { BigInt.asIntN(-1, x); } catch (e) { console.log(e.name); }
            try { BigInt.asUintN(8, 2); } catch (e) { console.log(e.name); }
            try { console.log(2n ** -1n); } catch (e) { console.log(e.name); }
            console.log(x + divide(2n));
        }
    """
    expected = ("RangeError/BigInt division by zero\nSyntaxError\nRangeError\nTypeError\n"
                "TypeError\nTypeError\nRangeError\nRangeError\nTypeError\nRangeError\n4294967299\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)


def test_integer_guards_and_freeze():
    source = """
        function main(): void {
            const x = {width: 64, inner: [7]};
            console.log([Object.isFrozen(x), Object.freeze(x) === x, Object.isFrozen(x),
                         Object.isFrozen(x.inner), Object.freeze(3n) === 3n].join("/"));
            x.inner.push(8);
            console.log(x.inner.join("/"));
            console.log([Number.isInteger(x.width), Number.isInteger(1n), Number.isInteger("1"),
                         Number.isInteger(0/0), Number.isInteger(1/0), Number.isInteger(-0.2),
                         Number.isInteger(), Number.isInteger(1e30)].join("/"));
            console.log([Number.isSafeInteger(Number.MAX_SAFE_INTEGER),
                         Number.isSafeInteger(Number.MIN_SAFE_INTEGER - 1),
                         BigInt(Number.MIN_SAFE_INTEGER)].join("/"));
        }
    """
    expected = ("false/true/true/false/true\n7/8\ntrue/false/false/false/false/false/false/true\n"
                "true/false/-9007199254740991\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    for init, write in (("{x: 1}", "a.x = 2"), ("[1]", "a[0] = 2"), ("[]", "a.push(1)")):
        run("--lang=ts", "-e", f"function main(): void {{ const a = {init}; Object.freeze(a); {write}; }}",
            expected=1, error="cannot modify frozen value")


def test_dynamic_values():
    run("--lang=ts", "-e", """
        const obj: any = {a:"12"};
        console.log(5 & obj.foo, obj.a-1, obj.a*3, obj.foo|4, ~obj.foo);
        console.log(obj.foo - 1, obj.foo >>> 2, obj.a ^ 7);
    """, stdout="0 11 36 4 -1\nNaN 0 11\n")
    run("--lang=ts", "-e", """
        function same(x: any, y: any): boolean { return Object.is(x, y); }
        const a = {};
        console.log(same(0, -0), same(Number.NaN, Number.NaN), same(a, a), same(a, {}), same("1", 1));
        console.log(Object.is(true, false), Object.is(), Object.is(undefined), Object.is(1n, 1n));
    """, stdout="false true true false false\nfalse true true true\n")
    run("--lang=ts", "-e", """
        enum K { First = "first", Second = "second" }
        let count = 0;
        function key(): string { count++; return K.First; }
        const obj = { [key()]: count, [2 + 3]: "ok", [K.Second]() { return 7; } };
        console.log(obj.first, obj[5], obj.second(), count);
    """, stdout="1 ok 7 1\n")
    run("--lang=ts", "-e", """
        for (const x of [Number.NaN, Number.NEGATIVE_INFINITY, 0.25, null, "4", 1n]) {
            console.log(Number.isFinite(x), Number.isNaN(x));
        }
        console.log(Number.isFinite("0"), Number.isNaN("x"), Number.isFinite());
    """, stdout="false true\nfalse false\ntrue false\n" + "false false\n" * 3 + "false false false\n")
    source = """
        function add(left: any, right: any): any {
            return left + right;
        }

        function typed(value: string): string {
            return value;
        }

        function main(): void {
            let value: any = 40;
            value = add(value, 2);
            const number: number = value;
            console.log("number=" + number);
            value = add(value, "!");
            console.log(typed(value));
            const prefix = "result" + value;
            console.log(prefix);
            console.log(value + " result");
            if (value === "42!" && value !== 42) console.log(add(null, true));
            if (!add(undefined, 1)) console.log("missing=" + undefined);
            const nan = add(undefined, 1);
            if (nan !== nan) console.log(nan);
            value = false;
            if (!value) console.log(add(value, " value"));
            console.log(add(null, " pointer"));
        }
    """
    output = "number=42\n42!\nresult42!\n42! result\n1\nmissing=undefined\nNaN\nfalse value\nnull pointer\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=output, no_opt=no_opt)
    run("--lang=ts", "-e", """
        function main(): void {
            const dynamic: any = "text";
            const number: number = dynamic;
        }
    """, expected=1, error="expected number at typed value boundary")


def test_json():
    source = r'''
        function response(request: any): any {
            const params = request.params;
            const index = 0;
            const first = params[index]["text"];
            const length: number = params.length;
            return {jsonrpc: "2.0", id: request.id, result: [first, length, null, true]};
        }

        function main(): void {
            const reply = response(JSON.parse('{"id":42,"params":[{"text":"\\uD83C\\uDF55"}]}'));
            const text: string = JSON.stringify(reply);
            console.log(text);
            console.log(JSON.parse(text).result[0]);
            console.log(JSON.stringify({b: 3, 10: 0, "2": true, 1: null,
                                        "4294967295": 4, missing: undefined, "01": 5}));
            console.log(JSON.stringify(JSON.parse('{"a":0,"__proto__":9,"a":2,"1":null}')));
            console.log(JSON.stringify(JSON.parse(' \r\n [] \t')));
            console.log(JSON.stringify([{}, [], , undefined, 0 / 0, 1 / 0, -0]));
            console.log(JSON.stringify(JSON.parse('[-0,1e400,1.25e-2,5e-324,true,false,null]')));
            console.log(1 / JSON.parse('-0'));
            console.log(JSON.stringify(JSON.parse('[-999999999999999,9007199254740993,3e-1,4.5]')));
            console.log(JSON.stringify(JSON.parse('{"plain":"π","escaped":"a\\tb","empty":""}')));
            console.log(JSON.stringify({first: true, skip: undefined, last: null}));
            console.log(JSON.stringify(JSON.parse('"\\b\\f\\n\\r\\t\\u0000\\u001F\\ud800\\\\\\"\\/"')));
            console.log(JSON.stringify(undefined));
            const data = {reply, default: 42, nested: {a: 1}};
            const other = {a: 1};
            if (data.reply === reply && data.nested !== other) console.log(data.default);
            if (reply.result[99] === undefined && reply.result["01"] === undefined)
                console.log(reply.missing);
            const zero: number = JSON.parse("-0");
            console.log(1 / zero);
        }
    '''
    output = (
        '{"jsonrpc":"2.0","id":42,"result":["🍕",1,null,true]}\n'
        '🍕\n'
        '{"1":null,"2":true,"10":0,"b":3,"4294967295":4,"01":5}\n'
        '{"1":null,"a":2,"__proto__":9}\n'
        '[]\n'
        '[{},[],null,null,null,null,0]\n'
        '[0,null,0.0125,5e-324,true,false,null]\n'
        '-Infinity\n'
        '[-999999999999999,9007199254740992,0.3,4.5]\n'
        '{"plain":"π","escaped":"a\\tb","empty":""}\n'
        '{"first":true,"last":null}\n'
        '"\\b\\f\\n\\r\\t\\u0000\\u001f\\ud800\\\\\\"/"\n'
        'undefined\n42\nundefined\n-Infinity\n'
    )
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=output, no_opt=no_opt)
    # The whole corpus through the catalog's JSON, not just the archive's.
    run("--rt=synth", "--lang=ts", "-e", source, stdout=output)
    if platform.machine().lower() in ("arm64", "aarch64") and sys.platform in ("darwin", "linux"):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "json.ts"
            path.write_text(source)
            output_path = path.with_suffix("")
            object_file = path.with_suffix(".o")
            run("--exe", "-o", output_path, path)
            run(program=output_path, stdout=output)
            run("-c", "-o", object_file, path, expected=1,
                error="TypeScript needs two objects")

    for malformed in ("", "01", ".5", "1.", "1e+", "NaN", "[,]", "[1,]", "[1 2]", "{} []",
                      '{"a":1,}', '{a:1}', '"\\x41"', '"\\u12"', '"\n"', '"\0"', '\u00a0null'):
        arg = json.dumps(malformed)
        run("--lang=ts", "-e", f"console.log(JSON.parse({arg}));", expected=1,
            error="JSON.parse: invalid JSON at UTF-16 offset")
    run("--rt=synth", "--lang=ts", "-e", 'console.log(JSON.parse("[,]"));', expected=1,
        error="JSON.parse: invalid JSON at UTF-16 offset")
    run("--rt=synth", "--lang=ts", "-e",
        f"console.log(JSON.stringify(JSON.parse({json.dumps(many := '{\"a\":1,\"b\":[true,null,1.25e-2]}')})));",
        stdout='{"a":1,"b":[true,null,0.0125]}\n')
    nested = "[" * 257 + "0" + "]" * 257
    run("--lang=ts", "-e", f"console.log(JSON.parse({json.dumps(nested)}));", expected=1,
        error="JSON.parse: nesting limit exceeded")
    many_keys = json.dumps({f"key_{i}": i for i in range(80)}, separators=(",", ":"))
    run("--lang=ts", "-e", f"console.log(JSON.stringify(JSON.parse({json.dumps(many_keys)})));",
        stdout=many_keys + "\n")
    run("--lang=ts", "-e", """
        function main(): void {
            let tree: any = null;
            let i = 0;
            while (i < 30000) {
                tree = {previous: tree};
                i = i + 1;
            }
        }
    """)
    run("--lang=ts", "-e", "console.log(JSON.parse('null').field);", expected=1,
        error="cannot read a property of null or undefined")


def test_concat_lowering():
    source = """
        export function join(x: number, y: string): string {
            return ("number=" + x) + (y + true);
        }
        export function folded(): string {
            return ("boolean=" + true) + ("/" + 1e-6);
        }
        function main(): void {
            console.log("result: " + join(42, ", "));
        }
    """
    env = os.environ.copy()
    env["CF_NO_OPT"] = "1"  # Count calls before backend inlining.
    result = subprocess.run([COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", source],
                            env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result
    assert result.stderr.count("extern=__cf_ts_join_parts") == 1, result.stderr
    assert result.stderr.count("extern=__cf_ts_log_parts") == 1, result.stderr
    run("--lang=ts", "-e", source, stdout="result: number=42, true\n")


def test_nested_blocks_are_not_closures():
    nested = """
        function sumBlocks(n: number): number {
            let s = 0;
            for (let i = 0; i < n; i++) {
                if (i > 2) {
                    for (let j = 0; j < 2; j++) s += i + j;
                }
            }
            return s;
        }
        console.log(sumBlocks(5));
    """
    env = os.environ.copy()
    env["CF_NO_OPT"] = "1"
    result = subprocess.run([COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", nested],
                            env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result
    # A nested if/for block is not a callback: locals must stay unboxed.
    for helper in ("__cf_ts_any_array", "__cf_ts_item", "__cf_ts_write_cell"):
        assert f"extern={helper}" not in result.stderr, (helper, result.stderr)
    run("--lang=ts", "-e", nested, stdout="16\n")

    captured = """
        function closure(n: number): number {
            let s = 0;
            const read = () => s;
            for (let i = 0; i < n; i++) s += i + read();
            return s;
        }
        function method(n: number): number {
            let s = 0;
            const o = { add() { s += n; return s; } };
            o.add();
            return s;
        }
        console.log(closure(3), method(4));
    """
    result = subprocess.run([COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", captured],
                            env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result
    assert "extern=__cf_ts_write_cell" in result.stderr, result.stderr
    run("--lang=ts", "-e", captured, stdout="4 4\n")


def test_examples():
    examples = ROOT / "examples" / "ts"
    outputs = {
        "json.ts": '{"service":"api","firstPort":443,"portCount":2,"tls":true}\n',
        "json-rpc.ts": (
            '{"jsonrpc":"2.0","id":1,"result":42}\n'
            '{"jsonrpc":"2.0","id":2,"error":{"code":-32601,"message":"Method not found"}}\n'
        ),
        "strings.ts": "Inventory: bolt x42, ready=true\nGrouped sum = 6\nLeft to right = 42\nUnicode = 🍕\n",
        "dynamic.ts": (
            "Numeric + = 42\nString + = 42 bolts\nBoolean = false\nNull = null\nUndefined = undefined\n"
        ),
        "numbers.ts": (
            "Exact integer = 1000000000000001\nNegative zero = 0\nInfinity = Infinity\nNaN = NaN\n"
            "Fixed = 0.000001\nScientific = 1e-7\nSmallest positive = 5e-324\n"
        ),
    }
    for name, output in outputs.items():
        for no_opt in (False, True):
            run(examples / name, stdout=output, no_opt=no_opt)


def test_switch():
    source = """
        enum Op { Add = "+", Mul = "*", Sub = "-" }
        function commutative(op: Op): boolean {
            switch (op) {
            case Op.Add:
            case Op.Mul: return true;
            default: return false;
            }
        }
        function trace(value: string): string { console.log(value); return value; }
        function main(): void {
            console.log(commutative(Op.Mul));
            console.log(commutative(Op.Sub));
            switch (trace("item")) {
            case trace("other"): break;
            case trace("item"): console.log("match");
            default: console.log("default");
            case trace("skipped"): console.log("fallthrough"); break;
            }
            let result = "";
            for (let i = 0; i < 5; i++) {
                switch (i) {
                case 0: continue;
                case "1": result += "wrong"; break;
                default: result += i; break;
                case 2: { const part = "two" + i; result += part; continue; }
                case 3: switch (result) {default: result += "three"; break;} break;
                }
                result += "!";
            }
            console.log(result);
        }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt,
            stdout="true\nfalse\nitem\nother\nitem\nmatch\ndefault\nfallthrough\n1!two2three!4!\n")
    for body, error in (
        ("case 1: return 1;", "without returning"),
        ("default: break;", "without returning"),
        ("default: default: return 2;", "duplicate default"),
        ("default: continue;", "outside loop"),
        ("case 1: const x = 1; return x;", "in a block"),
    ):
        run("--lang=ts", "-e", "function main(): number {switch(1) {" + body + "}}",
            expected=1, error=error)


def test_enums():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "ops.ts").write_text("""
            export enum Op { Add = "+", Sub = "-", }
            export enum Width { Default, Byte = 8, Next, Signed = -1 }
            export type Name = | "plus" | "minus";
            export const ops: Record<Name, Op> = {plus: Op.Add, minus: Op.Sub};
            export function get(list: ReadonlyArray<Op>): Op {return list[0];}
        """)
        src = root / "main.ts"
        src.write_text("""
            import {Op, Width as Size, get, ops} from "./ops";
            console.log(JSON.stringify(Op));
            console.log(get([ops.plus]));
            console.log(JSON.stringify([Size.Default, Size.Next, Size[8], Size[-1]]));
            console.log(Op["+"]);
        """)
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout='{"Add":"+","Sub":"-"}\n+\n[0,9,"Byte","Signed"]\nundefined\n')
    run("--lang=ts", "-e", 'enum E {A="a", B}', expected=1, error="requires an initializer")
    run("--lang=ts", "-e", 'enum E {A=fn()}', expected=1, error="enum literal")


def test_call_statements():
    run("--lang=ts", "-e", '"literal".trim(); [1, 2].push(3); console.log("ok");', stdout="ok\n")
    source = """
        function check(label: string, ok: boolean): void {
            if (!ok) throw new Error(`FAIL ${label}`);
            console.log(`PASS ${label}`);
        }
        check("mixed", [1, null, undefined, "a", true].join("|") === "1|||a|true",);
        check("empty", [].join() === "");
        check("comma", ["a", "b"].join() === "a,b");
        check("UTF-16", ["a", "b"].join("🍕") === "a🍕b");
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout="PASS mixed\nPASS empty\nPASS comma\nPASS UTF-16\n")
        run("--lang=ts", "-e", source.split('check("mixed"')[0] + 'check("🍕", false);',
            expected=1, no_opt=no_opt, error="Error: FAIL 🍕")
    run("--lang=ts", "-e", 'function fail(): number {throw Error("bad");} fail();',
        expected=1, error="Error: bad")


def test_class_factories():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "list.js").write_text("""
            (function() {
                var List;
                module.exports = List = (function() {
                    class List {
                        constructor(items) { this.items = items || []; }
                        contains(item) { return this.items.indexOf(item) !== -1; }
                        item(i) { return this.items[i] || null; }
                        append(item) { this.items.push(item); }
                    };
                    Object.defineProperty(List.prototype, 'length', {
                        get: function() { return this.items.length; }
                    });
                    return List;
                }).call(this);
            }).call(this);
        """)
        src = root / "app.ts"
        src.write_text("""
            import List from "./list";
            const a = new List(["one", "two"]);
            console.log(a.length);
            console.log(a.item(0));
            console.log(a.contains("two"));
            console.log(a.contains("missing"));
            a.append("three");
            console.log(a.length);
            const Counter = (function() {
                class Inner { n = 1; }
                Object.defineProperty(Inner.prototype, "size", {
                    get: function() { return this.n; },
                    set: function(n) { this.n = n; },
                });
                return Inner;
            })();
            const p = new Counter();
            p.size += 4;
            console.log(p.size);
            class Score {
                n = 0;
                get value(): number { return this.n; }
                set value(n: number) { this.n = n; }
            }
            const s = new Score();
            s.value = 6;
            s.value++;
            console.log(s.value);
        """)
        want = "2\none\ntrue\nfalse\n3\n5\n7\n"
        run("--parse-only", src)
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout=want)
        exe = root / "classes"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
    for code, error in (
        ("const C = (function(){ class A {} return B; })();", "expected factory class"),
        ("const C = (function(){ class A {} work(); return A; })();", "expected 'Object'"),
        ("class A { get x(a) { return a; } }", "invalid accessor signature"),
        ("class A { set x() {} }", "invalid accessor signature"),
        ("class A { get x() {return 1;} } const a = new A(); a.x = 2;", "cannot assign to getter"),
    ):
        run("--lang=ts", "-e", code, expected=1, error=error)


def test_prototype_data():
    source = """
        let calls = 0;
        function shared() { calls++; return {n: 7}; }
        const Box = (function() {
            class C { label() { return this.prefix + this.n; } }
            C.prototype.prefix = "#";
            C.prototype.n = 1;
            Object.defineProperty(C.prototype, "shared", {value: shared()});
            return C;
        })();
        const a = new Box();
        const b = new Box();
        console.log(calls);
        console.log(a.shared === b.shared);
        console.log(JSON.stringify(a));
        a.n++;
        console.log(a.label());
        console.log(b.label());
        console.log(JSON.stringify(a));
    """
    want = '1\ntrue\n{}\n#2\n#1\n{"n":2}\n'
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout=want)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "prototype"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", source + "a.shared = 9;", expected=1, error="read-only prototype")


def test_index_of():
    source = """
        const item = {};
        const values = [item, "one", 1, "one", false];
        console.log(values.indexOf("one", 2));
        console.log(values.indexOf(1));
        console.log(values.indexOf("one", -2));
        console.log(values.indexOf("one", -1));
        console.log(values.indexOf(false, -20));
        console.log(values.indexOf(item));
        console.log(values.indexOf({}));
        console.log("a🌐a".indexOf("a", 1));
        console.log("text".indexOf("x", -1));
        console.log("abc".indexOf("", 10));
        console.log("abc".indexOf("abcd"));
    """
    run("--lang=ts", "-e", source, stdout="3\n2\n3\n-1\n4\n0\n-1\n3\n2\n3\n-1\n")


def test_update_expressions():
    source = """
        let count = 0;
        const obj = {a: {b: 1}};
        function key() { count++; return "b"; }
        function test() {
            let x = 0;
            console.log(x = obj.a[key()] += 5);
            console.log(obj.a.b++);
            console.log(obj.a.b);
            console.log((x = 2, x++, x + 3));
            const arr = [3];
            arr[arr.length] = 4;
            console.log(arr[0]++);
            console.log(arr.join("/"));
            return x += 2, x;
        }
        console.log(test());
        console.log(count);
        console.log(void count++);
        console.log(count);
        class Box {
            set name(v) { this.label = v + "!"; }
            get name() { return this.label; }
        }
        const b = new Box();
        console.log(b.name = "x" + count);
        console.log(b.name);
    """
    want = "6\n6\n7\n6\n3\n4/4\n5\n1\nundefined\n2\nx2\nx2!\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "updates"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "--parse-only", "-e", """
        var wrap = (t,e) => () => (e || t((e={exports:{}}).exports,e), e.exports);
        var mode = (a,b) => !!(a & b || a | b);
    """)
    run("--lang=ts", "--parse-only", "-e", "(a,b) = 1;", expected=1, error="invalid assignment")
    run("--lang=ts", "-e", "const a = []; a[3] = 0;", expected=1, error="dense array index")
    run("--lang=ts", "-e", "const a = null; a.x = 0;", expected=1, error="expected object")


def test_function_constructors():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "reader.js").write_text("""
            function Reader(start) {
                this.x = start || 1;
            }
            module.exports = Reader;
            Reader.prototype.label = function label() { return this.name() + this.x; };
            Reader.prototype.name = function() { return "base"; };
        """)
        (root / "parser.js").write_text("""
            const util = require("util");
            const Reader = require("./reader");
            function Parser() { Reader.call(this); }
            util.inherits(Parser, Reader);
            exports.Parser = Parser;
            Parser.prototype.name = function() { return "child"; };
            Parser.prototype.step = function() { this.x++; };
        """)
        src = root / "app.ts"
        src.write_text("""
            import * as api from "./parser";
            import Parent from "./reader";
            const p = new api.Parser();
            function runParser() { p.step(); return p.label(); }
            console.log(runParser());
            console.log(new Parent(4).label());
        """)
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout="child2\nbase4\n")
        exe = root / "prototype_methods"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout="child2\nbase4\n")
    run("--lang=ts", "-e", """
        import {inherits as extend} from "node:util";
        function A(n){ this.n = n; }
        function B(n){ A.call(this, n + 1); }
        extend(B, A);
        A.prototype.read = function() { return this.n; };
        B.prototype.read = function() { return this.n + 1; };
        A.prototype.write = function(n) { this.n = n; };
        console.log(new B(3).read());
        console.log(new A(3).read());
    """, stdout="5\n3\n")
    run("--lang=ts", "-e", """
        const {inherits} = require("util");
        function A(){} function B(){}
        inherits(A, B); inherits(B, A);
    """, expected=1, error="cyclic constructor inheritance")


def test_js_methods():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        module = root / "lib.js"
        module.write_text("""
            module.exports = class Example {
                value(a, b) { return a + b; }
                read() { return this.value(); }
                value(a = "last") { return a; }
            };
        """)
        src = root / "app.ts"
        src.write_text("""
            import Example from "./lib.js";
            console.log(new Example().read());
            console.log(new Example().value("ok"));
        """)
        run(src, stdout="last\nok\n")
        module.write_text("class Bad { constructor() {} constructor() {} }")
        run("--lang=ts", module, expected=1, error="duplicate method")


def test_inheritance():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "base.js").write_text("""
            module.exports = (function() {
                class Base {
                    x = 1;
                    constructor(n) { this.x += n; }
                    describe() { return this.name() + this.x; }
                    name() { return this.prefix; }
                    add(n) { this.x += n; }
                    get count() { return this.x; }
                }
                Base.prototype.prefix = "B";
                return Base;
            })();
        """)
        src = root / "app.ts"
        src.write_text("""
            import Base from "./base.js";
            class Middle extends Base { label = "ok"; }
            class Child extends Middle {
                constructor(n: number) { var t = n; super(t); this.add(2); }
                name(): string { return super.name() + "C"; }
                add(n: number): void { super.add(n + 1); }
            }
            const c = new Child(5);
            console.log(c.describe());
            console.log(c.count);
            console.log(c.label);
            console.log(new Base(3).describe());
            console.log(new Middle(2).describe());
            console.log(new Child(1).describe());
        """)
        want = "BC9\n9\nok\nB4\nB3\nBC5\n"
        run("--parse-only", src)
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout=want)
        exe = root / "derived"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
    for code, error in (
        ("class A extends A {}", "previously declared base"),
        ("class A { f(){ super.f(); } }", "requires a derived class"),
        ("class B extends A { constructor() {} }", "must call super()"),
        ("class B extends A { constructor() {super();super();} }", "exactly once"),
        ("class B extends A { constructor() {this.x = 1; super();} }", "expected super()"),
        ("class B extends A { f() {super.g();} }", "unknown superclass method"),
    ):
        prefix = "class A {} " if code.startswith("class B") else ""
        run("--lang=ts", "-e", prefix + code, expected=1, error=error)


def test_counter_series():
    source = """
        function sum(i: number, stop: number, s: number): number {
            while (i < stop) { s += i; i++; }
            return s;
        }
        function fixed(): number {
            let s = 0;
            for (let j = 0; j < 11; ++j) s += j;
            return s;
        }
        console.log(fixed(), sum(2,7,3), sum(-3,4,0), sum(9,4,5), sum(0,4.5,0));
        console.log(sum(0,10,9007199254740992), sum(0,10,0.1), sum(0,10,Number.NaN));
        console.log(sum(134217726,134217729,0), sum(134217726,134217728,0));
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt,
            stdout="55 23 0 5 10\n9007199254741032 45.1 NaN\n402653181 268435453\n")


def test_repeated_field_sum():
    source = """
        function read(o: any): any { return o.amount; }
        function add(o: any, s: number, start: number, n: number): number {
            for (let i = start; i < n; i++) s += read(o);
            return s;
        }
        function direct(o: any, n: number): number {
            let v = 1;
            let j = 2;
            while (j < n) { v += o.amount; j++; }
            return v + j;
        }
        function by(n: number, step: number, s: number): number {
            for (let i = 0; i < n; ++i) s += step;
            return s;
        }
        function modified(o: any, n: number): number {
            let s = 0;
            for (let i = 0; i < n; i++) { s += read(o); o.amount++; }
            for (let i = 0; i < n; i++) s += o.amount * 2;
            for (let i = 0; i < n; i++) s += s;
            return s;
        }
        const a = {amount: 2};
        console.log(add(a, -1, 2, 19), add(a, 2, 5, 3), add(a, 3, 0, 13.5), direct(a, 19));
        console.log(add({amount: -3}, 50, 0, 10), by(100, 4, -1), modified({amount: 2}, 10));
        console.log(add({amount: 1}, 9007199254740991, 0, 10), add({amount: 0.1}, 0, 0, 10), by(10, 0.1, 0));
        console.log(add({amount: 1}, 0.25, 0, 10), add({amount: 2}, 9007199254740992, 0, 10));
        console.log(Object.is(add({amount: -0}, -0, 0, 10), -0), Object.is(add({amount: 0}, -0, 0, 10), 0));
        console.log(add({amount: Number.NaN}, 0, 0, 10), add({amount: Number.POSITIVE_INFINITY}, 0, 0, 10));
        let calls = 0;
        const g = {get amount() { calls++; return calls; }};
        console.log(add(g, 0, 0, 0), calls);
        console.log(add(g, 0, 0, 10), calls);
        console.log(add(Object.create({amount: 9}), 1, 0, 10));
        console.log(add(null, 4, 1, 1));
        function fixed(o: any): number {
            let v = 1;
            for (let k = 3; k < 15; k++) v += o.amount;
            return v;
        }
        console.log(fixed(a), fixed({amount: true}), fixed({}));
    """
    want = """33 2 31 54
20 399 312320
9007199254740992 0.9999999999999999 0.9999999999999999
10.25 9007199254741012
true true
NaN Infinity
0 0
55 10
91
4
25 13 NaN
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout=want)
    for arch in ("arm64", "x64"):
        ir = subprocess.check_output(
            [COMPILER, "--arch=" + arch, "--netlist", "--emit-only", "--lang=ts", "-e", source],
            text=True, stderr=subprocess.STDOUT)
        for name in ("add", "direct", "fixed", "by", "modified"):
            body = ir.split("=== IP Core: " + name + " ", 1)[1].split("=== IP Core:", 1)[0]
            assert ("extern=__cf_ts_own_number" in body) == (name in ("add", "direct", "fixed")), name
            if name != "modified":
                assert "FMUL" in body, name


def test_scalar_objects():
    source = """
        class Point {
            y: number;
            x: number;
            constructor(a: number, b: number) { this.x = a; this.y = b; }
            norm(): number { return this.x * this.x + this.y * this.y; }
        }
        class Pair {
            constructor(public x: number, public y: number) {}
            value() { return this.x * (this.y + 1); }
        }
        function sum(n: number): number {
            let s = 0;
            for (let i = 0; i < n; i++) {
                const p = new Point(i, 1);
                const q = new Pair(i, 2);
                const o = {x: i, y: i + 2};
                s += p.norm() + q.value() + o.y;
                s += new Point(1, i).norm();
            }
            return s;
        }
    """
    for arch in ("arm64", "x64"):
        ir = subprocess.check_output(
            [COMPILER, "--arch=" + arch, "--netlist", "--emit-only", "--lang=ts", "-e", source],
            text=True, stderr=subprocess.STDOUT)
        body = ir.split("=== IP Core: sum ", 1)[1].split("=== IP Core:", 1)[0]
        assert "FMUL" in body and "CALL" not in body, body

    escapes = """
        function check(): void {
            let a: any[] = [];
            for (let i = 0; i < 3; i++) {
                const p = new Point(i, i + 2);
                a.push(p);
                const o = {x: i, y: 1};
                o.x++;
                console.log(o.x);
            }
            console.log(JSON.stringify(a), a[1] instanceof Point, a[1].norm());
            a[1].x = 4;
            console.log(a[1].norm(), a[1] === a[2]);
            let v = 1;
            for (let i = 0; i < 2; i++) {
                const p = new Point(v++, v++);
                const alias = p;
                alias.x += 3;
                console.log(p.norm());
            }
        }
        console.log(sum(10));
        check();
    """
    descriptors = """
        class X {
            constructor(public x: number) {}
            read(): number { return this.x; }
        }
        let count = 0;
        Object.defineProperty(X.prototype, "x", {
            set(v: number) { count += v; }, get() { return count; }
        });
        for (let i = 1; i < 4; i++) {
            const a = new X(i);
            console.log(a.read());
        }
    """
    captures = """
        class Point { constructor(public x: number) {} }
        for (let i = 0; i < 3; i++) {
            const p = new Point(i);
            const o = {f() { return p.x; }};
            console.log(o.f());
        }
    """
    fields = """
        function field(o: any): any { return o.x; }
        function check(): void {
            const a = {x: 2};
            let total = 0;
            for (let i = 0; i < 5; i++) {
                total += field(a);
                a.x++;
            }
            console.log(total);
            const mixed: any[] = [a, {x: "text"}, {}];
            for (let i = 0; i < 3; i++) console.log(field(mixed[i]), field({x: i}) + 1);
            let changes = 0;
            const g = {get x() { changes++; return changes; }};
            for (let i = 0; i < 4; i++) total += field(g);
            console.log(total, changes);
        }
        check();
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source + escapes, no_opt=no_opt,
            stdout='790\n1\n2\n3\n[{"y":2,"x":0},{"y":3,"x":1},{"y":4,"x":2}] true 10\n25 false\n20\n52\n')
        run("--lang=ts", "-e", descriptors, no_opt=no_opt, stdout="1\n3\n6\n")
        run("--lang=ts", "-e", captures, no_opt=no_opt, stdout="0\n1\n2\n")
        run("--lang=ts", "-e", fields, no_opt=no_opt,
            stdout="20\n7 1\ntext 2\nundefined 3\n30 4\n")


def test_classes():
    run("--lang=ts", "-e", """
        const read = <T extends {a: number; b: number}>(v: T) => v.a + v.b;
        const a = 1, b = 2, c = 3;
        console.log(read({a:5,b:6}), a < b + c && c > (0));
    """, stdout="11 true\n")
    explicit = """
        function first<T>(value: T): T { return value; }
        class Echo { pick<T>(v: T): T { return v; } }
        const obj = new Echo();
        const value = first<Array<number>>([42]);
        console.log(obj.pick<number>(value[0]), first<string>("ok"), 1 < 2 && 3 > (2));
    """
    run("--parse-only", "--lang=ts", "-e", explicit)
    run("--lang=ts", "-e", explicit, stdout="42 ok true\n")
    run("--parse-only", "--lang=ts", "-e", 'load<typeof import("./a.js")>();')
    source = """
        class Box<T> {
            constructor(public value: T) {}
            getValue(): T { return this.value; }
        }
        class Label extends Box<string> {}
        const label: Box<string> = new Label("hello");
        const n = new Box<number>(42);
        console.log(label.getValue(), n.getValue());
    """
    run("--parse-only", "--lang=ts", "-e", source)
    run("--lang=ts", "-e", source, stdout="hello 42\n")
    run("--lang=ts", "-e", """
        class Adapter {
            constructor(n: number, protected map: (x: number) => number) {}
            read(): number { return this.map(3); }
        }
        class Derived extends Adapter {
            constructor() { super(0, (x: number) => x * 2); }
            again(): number { return this.map(this.read()); }
        }
        console.log(new Derived().again());
    """, stdout="12\n")
    run("--lang=ts", "-e", """
        class Text {
            calls = 0;
            toString(): string { this.calls++; return "item"; }
        }
        const values = [new Text()];
        console.log(`${values[0]}:${values[0].calls} ${null} ${undefined}`);
    """, stdout="item:1 null undefined\n")
    run("--lang=ts", "-e", """
        class Tree {
            constructor(public nodes: Leaf[] = []) {}
            first(): Leaf { return this.nodes[0]; }
        }
        class Leaf { constructor(public n: number) {} }
        console.log(new Tree([new Leaf(42)]).first().n);
    """, stdout="42\n")
    for suffix in ("", "type Later = number;"):
        run("--lang=ts", "-e", "function read(x: Later) {return x;} " + suffix,
            expected=1, error="unsupported type 'Later'")
    run("--lang=ts", "-e", """
        type Result<T, E = string> = | { readonly ok: true; value: T } | { ok: false; error: E };
        type Identity<T> = T;
        function read(r: Result<number, string>): Identity<number> { return r.value; }
        console.log(read({ok:true, value:42}));
    """, stdout="42\n")
    run("--lang=ts", "-e", "type Box<T> = T; function f(x: T) {}", expected=1, error="unsupported type")
    run("--lang=ts", "-e", """
        type Result<T, E> = { ok: true; value: T } | { ok: false; error: E };
        const ok = <T,>(value: T): Result<T, never> => ({ok:true, value});
        const wrap = async <T extends object>(x: T): Promise<Result<T, never>> => ok(x);
        console.log(ok(42).value, (await wrap({n:7})).value.n);
    """, stdout="42 7\n")
    run("--lang=ts", "-e", """
        const read = (x: number): { nested: { n: number }; label?: string } => ({nested:{n:x}});
        const pick = (x: boolean): "yes" | "no" => x ? "yes" : "no";
        const num = (x: number): 1 | 2 => x ? 1 : 2;
        console.log(read(7).nested.n, pick(true), num(0));
    """, stdout="7 yes 2\n")
    generic = """
        type T = number;
        function identity<T>(x: T): T { return x; }
        class Visitor {
            static first<T extends object>(items: T[]): T { return items[0]; }
            accept<Result>(fn: (value: number) => Result, n: number): Result {
                const apply = (value: number): Result => fn(value);
                return apply(n + 1);
            }
        }
        function twice(x: T): T { return 2 * x; }
        const visitor = new Visitor();
        console.log(identity("name"), Visitor.first([{value: 4}]).value,
                    visitor.accept((x: number) => "ok" + x, 6), twice(7));
    """
    run("--parse-only", "--lang=ts", "-e", generic)
    run("--lang=ts", "-e", generic, stdout="name 4 ok7 14\n")
    errors = """
        class Failure extends Error {}
        class Invalid extends TypeError {
            constructor(public code: number) { super("invalid " + code); }
        }
        class Detailed extends Invalid {}
        try { throw new Failure("parse"); } catch (e) {
            console.log(e instanceof Error, e instanceof Failure, e instanceof Invalid, e.message);
        }
        const ctor = Detailed;
        const err = new ctor(3);
        console.log(err instanceof Detailed, err instanceof TypeError, err instanceof Error,
                    err.code, String(err));
        console.log(new Failure().message === "", String(new Invalid(4)));
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", errors, no_opt=no_opt, stdout=(
            "true true false parse\ntrue true true 3 TypeError: invalid 3\ntrue TypeError: invalid 4\n"))
    logger = """
        class Logger {
            static level: "info" | "debug" = "info";
            static readonly initial: string = Logger.level;
            static set(level: string): void { Logger.level = level; }
            private write(tag: string, ...args: any[]): void { console.log(tag, ...args); }
            log(...args: any[]): void { this.write(Logger.level, ...args); }
        }
        const logger = new Logger();
        logger.log(1, "msg");
        Logger.set("debug");
        logger.log();
        console.log(...[Logger.initial, Logger.level]);
    """
    run("--parse-only", "--lang=ts", "-e", logger)
    run("--lang=ts", "-e", logger, stdout="info 1 msg\ndebug\ninfo debug\n")
    radix = """
        class Statement {
            toString(indent = 0): string { return " ".repeat(indent) + "return"; }
        }
        const stmts = [new Statement()];
        console.log(stmts[0].toString(1), stmts[0].toString(0));
        class Address {
            constructor(public value: number) {}
            toString(): string { return "0x" + this.value.toString(16); }
            next(step = 4): number { return this.value + step; }
        }
        const box = {addr: new Address(4294967297)};
        console.log(box.addr.toString(), box.addr.next(), box.addr.next(8));
        console.log((0).toString(2), (-31).toString(16), (35).toString(36));
        console.log(Number.MAX_SAFE_INTEGER.toString(16), (1.25).toString(10));
        console.log((18446744073709551616).toString(16));
    """
    run("--lang=ts", "-e", radix,
        stdout=" return return\n0x100000001 4294967301 4294967305\n0 -1f z\n1fffffffffffff 1.25\n10000000000000000\n")
    blocks = """
        class Block {
            constructor(public address: number) {}
            endAddress(): number { return this.address + 4; }
        }
        const byAddress = new Map<number, Block>();
        function block(address: number): Block {
            let found = byAddress.get(address);
            if (!found) {
                found = new Block(address);
                byAddress.set(address, found);
            }
            return found;
        }
        console.log(block(12).endAddress(), block(12) === block(12), block(16).address);
    """
    run("--lang=ts", "-e", blocks, stdout="16 true 16\n")
    run("--lang=ts", "-e", "class A {} class B {} function f() { let x = new A(); x = new B(); }",
        expected=1, error="assignment changes the instance type")
    abstract = """
        export abstract class Expr {
            abstract readonly tag: string;
            abstract render(): string;
            declare absent?: boolean;
            info?: Info & {values: ReadonlyMap<number, ReadonlySet<string>>};
        }
        interface Info { name: string; }
        class Lit extends Expr {
            constructor(public readonly tag: string) { super(); }
            override render(): string { return this.tag; }
        }
        const x = new Lit("ok");
        console.log(x.render(), Object.keys(x).join(","));
    """
    run("--parse-only", "--lang=ts", "-e", abstract)
    run("--lang=ts", "-e", abstract, stdout="ok info,tag\n")
    wide = """
        class Memory {
            constructor(public base: string, a: string, b: string, c: string, d: string,
                        e: string, f: string, g: string, public offset: string, public end: string) {}
        }
        function sum(a: number, b: number, c: number, d: number, e: number,
                     f: number, g: number, h: number, i: number, j: number): number {
            return a + b + c + d + e + f + g + h + i + j;
        }
        const m = new Memory("reg", "a", "b", "c", "d", "e", "f", "g", "8", "9");
        console.log(m.base, m.offset, m.end, sum(1,2,3,4,5,6,7,8,9,10));
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", wide, stdout="reg 8 9 55\n", no_opt=no_opt)
    static_methods = """
        class TypeInfo {
            constructor(public name: string) {}
            static float(bits: 32 | 64): TypeInfo {
                return new TypeInfo(bits === 32 ? "float" : "double");
            }
            static width(bits = 32): number { return bits / 8; }
            width(): number { return 7; }
            toString(): string { return this.name; }
        }
        class Derived extends TypeInfo { width(): number { return 9; } }
        function pick(flag: boolean): TypeInfo {
            if (flag) return new Derived("sub");
            return new TypeInfo("base");
        }
        const f = TypeInfo.width;
        console.log(Derived.float(64).toString(), TypeInfo.width(), new TypeInfo("t").width(), f(16));
        console.log(pick(true).width(), pick(false).width());
    """
    run("--parse-only", "--lang=ts", "-e", static_methods)
    run("--lang=ts", "-e", static_methods, stdout="double 4 7 2\n9 7\n")
    properties = """
        type BitSize = number;
        interface Named { name: string; }
        class Operand implements Named {
            private label?: string;
            constructor(public readonly name: string, private size: BitSize = 32) {
                this.label = this.name + this.size;
            }
            protected readonly(): string { return this.label; }
        }
        class Register extends Operand {
            constructor(name: string, public entry = false, readonly offset?: number) {
                super(name);
                console.log(this.readonly(), this.entry, this.offset);
            }
        }
        new Register("a");
        new Register("b", true, 42);
    """
    run("--parse-only", "--lang=ts", "-e", properties)
    for no_opt in (False, True):
        run("--lang=ts", "-e", properties, stdout="a32 false undefined\nb32 true 42\n", no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "cursor.ts").write_text("""
            export default class Cursor {
                text: string;
                pos: number = 0;
                constructor(value: string) { this.text = value; }
                next(): string {
                    const c = this.text[this.pos];
                    this.pos++;
                    return c;
                }
                skip(n: number = 1): void { this.pos += n; }
                pair(): string { return this.next() + this.next(); }
            }
            export class Other {
                next() { return "other"; }
            }
        """)
        src = root / "app.ts"
        src.write_text("""
            import Reader, { Other as Another } from "./cursor.js";
            const shared = new Reader("abc");
            const text = new Reader("sample").pair();
            function main(): void {
                const x: Reader = new Reader("abcdef");
                x.skip();
                console.log(x.pair());
                const y = x;
                y.pos = 0;
                console.log(x.next());
                console.log(shared.next());
                console.log(shared.next());
                console.log(new Another().next());
                console.log(text.trim());
                const stats = {count: 1};
                stats.count += 2;
                console.log(stats.count);
            }
        """)
        want = "bc\na\na\nb\nother\nsa\n3\n"
        for no_opt in (False, True):
            run(src, stdout=want, no_opt=no_opt)
        exe = root / "classes"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
    for code, error in (
        ('class A { f(){} f(){} }', "duplicate method"),
        ('class A {} console.log(new A().bad());', "unknown instance method"),
        ('class A {constructor(x){}} const a = new A();', "too few arguments"),
        ('class A {n = f();}', "unknown function 'f'"),
        ('class A {} class B {} let a = new A(); a = new B();', "changes the instance type"),
    ):
        run("--lang=ts", "-e", code, expected=1, error=error)


def test_exceptions():
    source = """
        function fail(msg: string): number { throw new Error(msg); }
        function recurse(i: number): number {
            if (i > 0) return recurse(i - 1);
            return fail("deep");
        }
        function nested(): string {
            try {
                try {
                    const n = recurse(4);
                    return "skipped";
                } catch (e: unknown) {
                    console.log((e as Error).name);
                    throw e;
                }
            } catch (outer: any) { return outer.message; }
        }
        function test(n: number): number {
            try { if (n > 0) throw 3; return 2; } catch (e) { return e; }
        }
        try {
            console.log(nested());
            console.log(test(1) + test(0));
            throw "caught";
        } catch (e) { console.log(e); }
        try { throw "x"; } catch { console.log("ok"); }
        try { console.log("normal"); } catch { console.log("skipped"); }
        function main(): void {
            for (let i = 0; i < 2; i++) {
                try { const x: any = {k: i}; throw x; }
                catch (e) { console.log(e.k); continue; }
            }
        }
    """
    want = "Error\ndeep\n5\ncaught\nok\nnormal\n0\n1\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "exceptions"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", 'function f() { throw Error("oops"); } try { f(); } catch (e) { throw e; }',
        expected=1, error="Error: oops")
    run("--lang=ts", "-e", 'try {} catch {} finally { console.log(7); }', stdout="7\n")
    run("--lang=ts", "-e", 'try {} catch (e: string) {}', expected=1, error="any or unknown")
    run("--lang=ts", "-e", 'try {} catch (e) {} console.log(e);', expected=1, error="unknown variable")


def test_templates():
    source = r"""
        const label = `first
second`;
        function part(n: number): number { console.log(n); return n; }
        function main(): void {
            const s = `a${part(1) + 2}${part(2)}`;
            console.log(`${s} ${{key: "}"}.key} ${`nested ${true}`}`);
            console.log(`escaped \` \${x} 🍕`);
            console.log(`${label} ${undefined} ${null}`);
        }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt,
            stdout="1\n2\na32 } nested true\nescaped ` ${x} 🍕\nfirst\nsecond undefined null\n")
    for source, error in (
        ("console.log(`missing", "unterminated template literal"),
        ("console.log(`missing ${1", "unterminated template interpolation"),
        ("console.log(`${}`);", "expected an expression"),
        ("console.log(`a\nb`);\nconsole.log(missing);", "line 3: TypeScript: unknown variable"),
    ):
        run("--lang=ts", "-e", source, expected=1, error=error)


def test_conditional_expressions():
    for no_opt in (False, True):
        run("--lang=ts", "-e", """
            function mixed(b: boolean, value: any): number { return b ? 4 : value; }
            function select(x: number): number { return x ? 1 : "skip", x ? 2 : 3; }
            let v = true ? 1 : 2;
            v = "ok";
            console.log(mixed(true, "unused"), mixed(false, 5), select(0), select(1), v);
        """, no_opt=no_opt, stdout="4 5 3 2 ok\n")
    source = """
        function unexpected(): any { console.log("unexpected"); return 0; }
        function read(o?: {nested?: {field: string}}): string {
            return o?.nested?.field.trim() ?? "missing";
        }
        function label(input: unknown): string {
            const text = typeof input === "string" ? input : "other";
            return text.includes("!") ? "urgent" : text;
        }
        function main(): void {
            console.log(false ? unexpected() : true ? "chosen" : unexpected());
            console.log((0 ?? unexpected()) + 2);
            console.log(false ?? unexpected());
            console.log(read());
            console.log(read({}));
            console.log(read({nested: {field: " yes "}}));
            console.log(null?.[unexpected()].x);
            console.log((null ?? "fallback") || unexpected());
            console.log("" || "other");
            console.log("nonempty" && 7);
            console.log(({} as {x?: string} | undefined)?.x ?? "default");
            console.log(["item"]?.[0]!.slice(1));
            console.log(label("!"));
            console.log(label(null));
            console.log(typeof null + typeof 0 + typeof "a" + typeof true + typeof [] + typeof undefined);
        }
    """
    output = ("chosen\n2\nfalse\nmissing\nmissing\nyes\nundefined\nfallback\nother\n7\n"
              "default\ntem\nurgent\nother\nobjectnumberstringbooleanobjectundefined\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout=output)
    for expr, error in (
        ("(null?.x).y", "cannot read a property"),
        ("true ? 1", "conditional expression"),
        ("null ?? 1 && 2", "parenthesize"),
        ("false || 1 ?? 2", "parenthesize"),
    ):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)


def test_native_property_keys():
    number = "function item(a: any, i: number): number { return a[i]; }"
    ir = subprocess.check_output(
        [COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", number],
        text=True, stderr=subprocess.STDOUT)
    assert "extern=__cf_ts_get_number" in ir and "extern=__cf_ts_any_expect_number" not in ir, ir
    assert "__cf_ts_any_retain" not in ir and "__cf_ts_any_release" not in ir, ir
    for no_opt in (False, True):
        run("--lang=ts", "-e", """
            function main(): void {
                let a = [7];
                const old: number = a[(a = [9], 0)];
                console.log(old, a[0]);
            }
        """, no_opt=no_opt, stdout="7 9\n")
        run("--lang=ts", "-e", number + """
            function discard(a: any): number { return a[0], 42; }
            console.log(item([7], -0), item({"1.5": 3}, 1.5), discard(["skip"]));
        """, no_opt=no_opt, stdout="7 3 42\n")
        for array in ('["wrong"]', '[]'):
            run("--lang=ts", "-e", number + f"item({array}, 0);", no_opt=no_opt,
                expected=1, error="expected number")
    strings = r"""
        function length(s: string): number { return s.length; }
        function nonempty(s: string): boolean { return !!s; }
    """
    ir = subprocess.check_output(
        [COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", strings],
        text=True, stderr=subprocess.STDOUT)
    assert "extern=__cf_ts_any_" not in ir and "extern=__cf_ts_get_" not in ir, ir
    assert "extern=__cf_ts_string_" not in ir, ir
    for no_opt in (False, True):
        run("--lang=ts", "-e", strings + r"""
            function main(): void {
                let n = "xyz".length;
                n = "ok";
                console.log(length(""), length("a\0🍕"), "\uD800".length, ("foo" + 1).length,
                            nonempty(""), nonempty("\0"), "hi".length === true, n);
            }
        """, no_opt=no_opt, stdout="0 4 1 4 false true false ok\n")
    reads = """
        function at(a: any, i: number): any { return a[i]; }
        function named(a: any, name: string): any { return a[name]; }
        function field(a: any): any { return a.x; }
    """
    for arch in ("arm64", "x64"):
        ir = subprocess.check_output(
            [COMPILER, "--arch=" + arch, "--netlist", "--emit-only", "--lang=ts", "-e", reads],
            text=True, stderr=subprocess.STDOUT)
        assert "extern=__cf_ts_any_from_number" not in ir, ir
        assert "extern=__cf_ts_any_from_string" not in ir, ir
    source = reads + """
        function main(): void {
            const a = [{x: 7}, {x: 8}];
            const saved = at(a, 1);
            a.length = 1;
            console.log(field(saved), named(at(a, -0), "x"), at(a, 1), at(a, -1), at(a, 0.5));
            const o = {"0": 1, "-1": 2, "1.5": 3, "NaN": 4, "Infinity": 5, "4294967295": 6};
            console.log(at(o, -0), at(o, -1), at(o, 1.5), at(o, Number.NaN),
                        at(o, Number.POSITIVE_INFINITY), at(o, 4294967295), at("abc", 1));
            const key: any = 0;
            console.log(a[key].x, a[Number.NaN], a[Number.POSITIVE_INFINITY]);
        }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt,
            stdout="8 7 undefined undefined undefined\n1 2 3 4 5 6 b\n7 undefined undefined\n")
    for expr in ("null[0]", "undefined.x"):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error="cannot read a property")


def test_builtin_methods():
    run("--lang=ts", "-e", """
        const a = [{x: 1}, {x: 2}];
        const b = [1, 2, 3];
        const saved = a[1];
        a.length = b.length = 1;
        console.log(a.length, b.length, a[1], saved.x);
        a.length = 0;
        a.push(saved);
        console.log(a[0].x);
    """, stdout="1 1 undefined 2\n2\n")
    for length in ("-1", "1.5", "Number.NaN"):
        run("--lang=ts", "-e", f"const a = [1, 2]; a.length = {length};", expected=1, error="invalid array length")
    splice = """
        const a = [1, 2, 3];
        console.log(a.splice(1, 1, 4, 5, 6).join(), a.join());
        console.log(a.splice(-4, 3, 2).join(), a.join());
        console.log(a.splice().length, a.splice(1, undefined).length, a.splice(-2).join(), a.join());
        const item = {n: 1};
        const list = [item];
        console.log(list.splice(0, 1, {n: 2})[0] === item, list[0].n);
    """
    run("--lang=ts", "-e", splice, stdout="2 1,4,5,6,3\n4,5,6 1,2,3\n0 0 2,3 1\ntrue 2\n")
    run("--lang=ts", "-e", """
        const values = Array.from({length: 3}, (_, i) => i + 1);
        const copy = Array.from(values);
        console.log(copy !== values, copy.join());
        console.log(Array.from({length: 3, 0: "a", 2: "c"}).join(":"));
        try { Array.from(null); } catch (e) { console.log(e instanceof TypeError); }
    """, stdout="true 1,2,3\na::c\ntrue\n")
    run("--lang=ts", "-e", """
        const list = [1, 2, 3];
        console.log(list.at(-1), list.at(-3.9), list.at(-4), list.at(3), list.at(-0.2));
        console.log(list.reverse() === list, list.join(), [].reverse().at(0));
        console.log("xy".at(-1), "ab".at(), list.at(Number.POSITIVE_INFINITY));
    """, stdout="3 1 undefined undefined 1\ntrue 3,2,1 undefined\ny a undefined\n")
    order = r"""
        function letter(s: string): boolean { return s >= "a" && s <= "z"; }
        const items: any = ["10", "2"];
        console.log(letter("a"), letter("z"), letter("A"), items[0] < items[1]);
        console.log("a" < "aa", "a" > "a", "\u0100" > "\u00ff", "a\0b" > "a\0a");
    """
    run("--lang=ts", "-e", order, stdout="true true false true\ntrue false true true\n")
    repeat = """
        function indent(s: string, n: number): string {return s.repeat(n);}
        const x: any = {s: "go"};
        console.log(indent("ab", 3.75), x.s.repeat(2), indent("🍕", 3));
        console.log("x".repeat(-0.2).length, "x".repeat(Number.NaN).length, "a".repeat(1));
        for (const n of [-1, Number.POSITIVE_INFINITY, 1e15]) {
            try { console.log(indent("ab", n)); }
            catch (e) { console.log(e instanceof RangeError); }
        }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", repeat, no_opt=no_opt,
            stdout="ababab gogo 🍕🍕🍕\n0 0 a\ntrue\ntrue\ntrue\n")
    run("--lang=ts", "-e", """
        const stack = [{n: 1}, {n: 2}];
        const last = stack.pop();
        console.log(stack.unshift(last, {n: 3}), stack.shift() === last);
        console.log(stack.pop().n, stack.pop().n, stack.pop() === undefined);
        console.log(stack.unshift(...[last]), stack.pop().n, stack.shift() === undefined);
        const obj: any = {pop() {return 7;}, unshift(a, b) {return a+b;}};
        console.log(obj.pop(), obj.unshift(1, 2));
    """, stdout="3 true\n1 3 true\n1 2 true\n7 3\n")
    source = r"""
        function fields(text: string, separator = ","): string[] {
            const out: string[] = [];
            let start = 0;
            for (let i = 0; i < text.length; i++) {
                if (separator.includes(text[i])) {
                    out.push(text.slice(start, i).trim());
                    start = i + 1;
                }
            }
            out.push(text.slice(start).trim());
            return out.filter(Boolean);
        }
        function main(): void {
            console.log(JSON.stringify(fields("\uFEFF x ,, \t🍕 ,a\u3000")));
            console.log(JSON.stringify(fields(" a||b;x ", "|;")));
            const items = [0, -0, 0/0, 1, null, false, undefined, "", [], {}];
            console.log(items.push("ok"));
            const kept = items.filter(Boolean);
            console.log(JSON.stringify(kept));
            console.log(items.length);
            console.log("x\0y".includes("\0y"));
            console.log("abc".includes(""));
            console.log("a🍕bc".slice(-4.5, -2));
            console.log("abc".slice(-0.2, 1/0));
            console.log("abc".slice(0/0, -9).length);
            console.log(Math.max(0, -1) + Math.min(7, 9));
            console.log(1 / Math.max(-0, 0));
            console.log(1 / Math.min(0, -0));
            console.log(Math.max(0/0, 2));
            const xs = [3, 1, 4];
            console.log(Math.min(...xs), Math.max(-1, ...xs, 2), Math.min(7, 9, 3), Math.max(2));
            console.log(Math.min(...[]), Math.max(), Math.min(...[1, 0/0, 2]));
            console.log(1 / Math.min(...[0, -0]), 1 / Math.max(...[-0, 0]));
        }
    """
    output = ('["x","🍕","a"]\n["a","b","x"]\n11\n[1,[],{},"ok"]\n11\n'
              'true\ntrue\n🍕\nabc\n0\n7\nInfinity\n-Infinity\nNaN\n'
              '1 4 3 2\nInfinity -Infinity NaN\n-Infinity Infinity\n')
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout=output)
    for expr, error in (
        ("{}.push(1)", "expected array"),
        ("[1].filter(false)", "only filter(Boolean)"),
        ('"x".includes(1)', "expected string"),
        ('"x".trim(1)', "after method arguments"),
    ):
        run("--lang=ts", "-e", f"console.log({expr});", expected=1, error=error)


def test_simd_escape_loop():
    source = """
        function escape(width: number, maxIter: number, ci: number): number {
            let sum = 0;
            for (let x = 0; x < width; x++) {
                const cr = 2.5_5 * x / width - 2.0;
                let zr = 0; let zi = 0; let iter = 0;
                while (iter < maxIter && zr * zr + zi * zi <= 4.0) {
                    const next = zr * zr - zi * zi + cr;
                    zi = 2.0 * zr * zi + ci;
                    zr = next; iter++;
                }
                sum += iter;
            }
            return sum;
        }
        console.log(escape(31, 32, 0.3));
    """
    run("--lang=ts", "--no-simd", "-e", source, stdout="590\n")
    run("--lang=ts", "-e", source, stdout="590\n")
    # A product of different variables must not match the square.
    run("--lang=ts", "-e", source.replace("next = zr * zr", "next = zr * zi"), stdout="480\n")


def test_loops():
    source = """
        function main(): void {
            const text = "abcde";
            let result = "";
            for (let i = 0; i < text.length; i++) {
                const part = "[" + text[i] + "]";
                if (i === 1) continue;
                for (let j = 3; j > 0; j--) {
                    if (j === 1) break;
                    result += part;
                }
                if (i === 2) break;
            }
            let i = 0;
            for (; i < 4; i += 2) result += i;
            while (i > 0) {
                i--;
                if (i === 3) continue;
                result += i;
                break;
            }
            for (;;) { i -= 1; if (i === 0) break; }
            console.log(result + i);
        }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout="[a][a][c][c]0220\n")
        run("--lang=ts", "-e", """
            function main(): void {
                let steps = 0;
                for (let i = 0; i < 4; i += (1 + (0)), steps++) {
                    if (i === 3) break;
                    continue;
                }
                console.log(steps);
            }
        """, no_opt=no_opt, stdout="3\n")
    for statement, error in (
        ("for (let i = 0; i < 1; i++) {} i++;", "unknown variable"),
        ("const i = 1; i++;", "cannot assign to const"),
        ("let s = 'x'; s--;", "expected number"),
        ("continue;", "outside loop"),
        ("break;", "outside loop"),
    ):
        run("--lang=ts", "-e", "function main(): void {" + statement + "}", expected=1, error=error)


def test_rest_parameters():
    source = """
        function parts(first: string = "none", ...rest: string[]): string {
            return first + ":" + rest.join("-");
        }
        function many(...items) { return items.length; }
        class Message {
            text: string;
            constructor(...words: string[]) { this.text = words.join(" "); }
            add(...words) { return this.text + words.join(""); }
        }
        console.log(parts());
        console.log(parts("a"));
        console.log(parts(undefined, "a"));
        console.log(parts("a", "b", "c"));
        console.log(many());
        console.log(many(1,2,3,4,5,6,7,8,9,10));
        console.log(new Message("hello", "world").add("!", "!"));
    """
    want = "none:\na:\nnone:a\na:b-c\n0\n10\nhello world!!\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "rest"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    for params in ("...args, extra", "...args: number", "...args?", "...args = 1", "...args,"):
        run("--lang=ts", "-e", f"function f({params}) {{}}", expected=1, error="rest parameter")


def test_default_parameters():
    objects = """
        class Ref {
            constructor(public base?: any, public address = {bits: base?.size ?? 64, unit: "bytes"}) {}
        }
        let calls = 0;
        function next(): number { calls++; return calls; }
        function show(bits: number, x = [bits, next()], y = 0): void {
            console.log(x[0], x[1], y);
        }
        const a = new Ref();
        a.address.bits = 8;
        console.log(a.address.bits, new Ref().address.bits, new Ref({size: 32}, undefined).address.bits);
        show(7, undefined, next());
        show(9, [3, 5]);
        show(8);
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", objects, no_opt=no_opt, stdout="8 64 32\n7 2 1\n3 5 0\n8 3 0\n")
    source = """
        function main(): void {
            console.log(format("one"));
            const missing = {}.name;
            console.log(format("two", missing, 3, undefined, "end"));
            console.log(format("three", "!", 0, true));
            console.log(box(null));
            console.log(box(undefined));
        }
        function format(text: string, sep = ",", n: number = 2,
                        flag = false, tail?: string): string {
            return text + sep + n + sep + flag + sep + tail;
        }
        function box(value: unknown = "default"): unknown { return value; }
    """
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt,
            stdout="one,2,false,undefined\ntwo,3,false,end\nthree!0!true!undefined\nnull\ndefault\n")
    for source, error in (
        ("function f(a = 1, b: string): void {}", "required parameter"),
        ("function f(a: number = true): void {}", "expected number"),
        ("function f(a = other()): void {}", "other"),
        ("function f(a: string, b?: string): void {} function main(): void {f();}", "too few"),
    ):
        run("--lang=ts", "-e", source, expected=1, error=error)


def test_dynamic_method_string():
    run("--lang=ts", "-e", """
        class Handler {
            label(key: string): string {
                switch (key) {
                    case "named": return "known";
                    default: return key === undefined ? "missing" : "other";
                }
            }
        }
        const obj: any = {key: "named"};
        const h = new Handler();
        console.log(h.label(obj.key), h.label(obj.absent), h.label("unknown"));
    """, stdout="known missing other\n")


def test_missing_string_result():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "settings.ts").write_text("""
            function read(env: Record<string, string>, name: string): string {
                return env[name];
            }
            export function setting(name: string): string {
                const value = read({key: "found"}, name);
                return value === undefined ? "missing" : value;
            }
        """)
        src = root / "main.ts"
        src.write_text("""
            import {setting} from "./settings";
            console.log(setting("key"), setting("absent"));
        """)
        run(src, stdout="found missing\n")


def test_source_imports():
    run("--lang=ts", "-e", """
        type Op = {kind: "number", value: number} | {kind: "text", value: string};
        function read(op: Extract<Op, {kind: "number"}>): Exclude<number | string, string> {
            return op.value;
        }
        console.log(read({kind: "number", value: 42}));
    """, stdout="42\n")
    run("--lang=ts", "-e", """
        function width(): number { return 21; }
        function twice(x: ReturnType<typeof width>): ReturnType<typeof width> { return 2 * x; }
        function main(): ReturnType<typeof width> { return twice(width()); }
    """, expected=42)
    run("--lang=ts", "-e", """
        interface Reader { read(): {key: string}; }
        function record(): ReturnType<Reader["read"]> { return {key: "x"}; }
        console.log(record().key);
    """, stdout="x\n")
    run("--lang=ts", "-e", """
        const n = 2;
        { const local = n + 1; console.log(local); }
        { const local = n + 2; console.log(local); }
        console.log(n);
    """, stdout="3\n4\n2\n")
    run("--lang=ts", "-e", """
        const tag = (x: string): string | undefined => x || undefined;
        const count = (x: number): number | null => x || null;
        console.log(tag("ok"), tag(""), count(2), count(0));
    """, stdout="ok undefined 2 null\n")
    run("--lang=ts", "-e", """
        function apply(n: number, x: number = n + 1,
                       fn: (x: number) => number = twice): number { return fn(x); }
        function twice(x: number): number { return x * 2; }
        function main(): number {
            const twice = (x: number) => x + 1;
            return apply(19) + apply(1, 1, twice);
        }
    """, expected=42)
    run("--lang=ts", "-e", """
        function visit(at: (addr: number) => Fact | undefined): number {
            return at(40)?.value ?? 0;
        }
        interface Fact { value: number; }
        function main(): number { return visit((addr: number) => ({value: addr + 2})); }
    """, expected=42)
    predicate = """
        type Value = number | undefined;
        function known(x: Value): x is number { return x !== undefined; }
        const items: Value[] = [1, undefined, 0];
        console.log(known(0), known(undefined),
            items.filter((x: Value): x is number => x !== undefined).join(","));
    """
    run("--parse-only", "--lang=ts", "-e", predicate)
    run("--lang=ts", "-e", predicate, stdout="true false 1,0\n")
    contextual = """
        type Name = string;
        let type: Name = "x";
        type = "y";
        function trim(type: Name): Name {
            if (type.endsWith("&")) type = type.slice(0, -1);
            return type;
        }
        console.log(type, trim("int&"));
    """
    run("--parse-only", "--lang=ts", "-e", contextual)
    run("--lang=ts", "-e", contextual, stdout="y int\n")
    run("--lang=ts", "-e", """
        class Profile {
            constructor(public width: number = 32) {}
            static make(n: number) { return new Profile(n); }
        }
        class Parser {
            constructor(n: number, public profile: Profile = Profile.make(n)) {}
        }
        function twice(x: number): number { return x * 2; }
        function read(n: number, m: number = twice(n)): number { return m; }
        const a = new Parser(4);
        const b = new Parser(6, undefined);
        const c = new Parser(1, new Profile());
        console.log(a.profile.width, b.profile.width, c.profile.width, read(5), read(3, 7));
    """, stdout="4 6 32 10 7\n")
    run("--lang=ts", "-e", """
        function main(): number {
            const read = (offset?: number, scale = 2,): NonNullable<number> =>
                (offset ?? 20) * scale;
            return read() + read(0) + read(1);
        }
    """, expected=42)
    run("--lang=ts", "-e", """
        type Snapshot = {regs: Readonly<Record<string, number>>};
        const values: Snapshot["regs"] = {x0: 42};
        function read(map: typeof values, key: keyof typeof values): Readonly<number> {
            return map[key];
        }
        function main(): number { return read(values, "x0"); }
    """, expected=42)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        lib = root / "math.ts"
        lib.write_text("""
            type Width = number;
            function scale(x: Width): Width { return x * 2; }
            export namespace Layout {
                function align(x: Width): Width { return scale(x) + 1; }
                export function bytes(x: Width): Width { return align(x); }
            }
            export namespace Unused {
                export function text(x: number): string { return JSON.stringify(x); }
            }
        """)
        app = root / "layout.ts"
        (root / "types.ts").write_text("""
            type Bits = number;
            interface Visitor<T = unknown> { visit(x: T): void; }
            type Fields = Partial<Pick<Visitor, "visit">>;
            export {type Bits as Width, type Visitor};
            export type {External} from "./absent.ts";
        """)
        app.write_text("""
            import {Width, Visitor, External} from "./types.ts";
            function visit(v: Visitor<number>, x: External, rows: Iterable<readonly [string, Width]>): void {}
            function apply(f: (n: Width) => Width, n: Width): Width { return f(n); }
            function main(): (Width) { return apply((x) => x + 1, 31); }
        """)
        run(app, expected=32)
        app.write_text("""
            import {Layout} from "./math.ts";
            function align(x: number): number { return x; }
            function main(): number { return Layout.bytes(20) + align(1); }
        """)
        run("--parse-only", lib)
        run(app, expected=42)
        run("-c", "-o", root / "layout.o", app)
        run("--lang=ts", "-e", "namespace X { console.log(1); }",
            expected=1, error="function declaration in namespace")
        run("--lang=ts", "-e", "namespace X { function hidden() {} } X.hidden();",
            expected=1, error="not exported")
        (root / "nested").mkdir()
        lib = root / "items.ts"
        lib.write_text("""
            export type Width = 8 | 16 | 32;
            export interface Item { readonly name: string; tags?: string[]; }
            export type Items = readonly Item[];
            export const item: Item = {name: helper(), tags: ["first"]};
            function helper(): string { return "leaf"; }
            export function name(items: Items): string { return items[0].name; }
            console.log("loaded");
        """)
        (root / "nested" / "use.ts").write_text("""
            import {item, name as read} from "../items.js";
            export function main(x: string): string { return x; }
            export function show(): string { return read([item]); }
            console.log("nested");
        """)
        app = root / "app.ts"
        app.write_text("""
            import {type Width as Bits, item} from "./items.ts";
            export {type Bits, item};
            export {type External} from "./absent.ts";
            function main(): Bits { return 16; }
        """)
        run(app, expected=16, stdout="loaded\n")
        app.write_text("""
            import type {External} from "./absent.ts";
            import {type Other as Unused} from "./also-absent";
            console.log("root");
            import {show, main as echo} from "./nested/use";
            import {item, type Item, name,} from "./items.ts";
            function helper(): string { return "local"; }
            function main(): number {
                const other: Item = {name: helper()};
                console.log(echo(show()) + " " + name([other]) + " " + item.tags[0]);
                return 42;
            }
        """)
        expected = "loaded\nnested\nroot\nleaf local first\n"
        for no_opt in (False, True):
            run(app, stdout=expected, expected=42, no_opt=no_opt)
        if platform.machine().lower() in ("arm64", "aarch64") and sys.platform in ("darwin", "linux"):
            run("--exe", "-o", root / "app", app)
            run(program=root / "app", stdout=expected, expected=42)

        for source, error in (
            ('import {helper} from "./items";', "is not exported"),
            ('import {missing} from "./items";', "is not exported"),
            ('import {item, name as item} from "./items";', "duplicate binding"),
            ('import {item} from "./missing";', "cannot resolve module"),
            ('import {item} from "./app";', "circular import"),
            ('const early = late; const late = 1;', "before initialization"),
            ('import {item} from "./items"; console.log(helper());', "unknown function 'helper'"),
        ):
            app.write_text(source)
            run(app, expected=1, error=error)
        app.write_text('import {broken} from "./items";')
        lib.write_text('export function broken(): number {\nreturn false;\n}')
        run(app, expected=1, error="items.ts:2: TypeScript: expected number")


def test_parse_only():
    check = ("--parse-only", "--lang=ts", "-e")
    run(*check, 'console.log("not executed"); throw new Error("not thrown");')
    run(*check, r'''
        import * as fs from "node:fs";
        import run, {type Flags} from "uninstalled";
        import {missing} from "./absent.js";
        interface Options { flags?: Flags; paths: { [key: string]: string }; }
        let count = 0;
        export class Reader {
            pending: Record<string, Promise<string>> = {};
            constructor(opt: Options) { this.opt = opt; }
            async read(file: string, root: string = file): Promise<void> {
                const {path: name, data} = await run(file);
                for (const [k, v] of Object.entries(data)) {
                    this.pending[k] ??= (async () => await v)();
                }
                try {
                    const result = await import(root);
                    result[name]!(...data);
                } catch (e: unknown) {
                    if (e instanceof Error) throw e;
                } finally {
                    delete this.pending[file];
                }
            }
        }
        async function main(argv: string[]) {
            let item;
            function choose(x) { return x?.name ?? "other"; }
            const build = function (x: config.Settings) { return {...x, [x.key]: 1}; };
            do { count++; } while (count < 3);
            return new Reader(build(argv)).read(argv[0]);
        }
        main(process.argv).catch((err) => console.error("error", err));
    ''')
    run(*check, r'''
        const filter = ({name: n}) => /[/\\\0]/.test(n);
        const clean = (x: string): string => x.replace(/^"/, "").replace(/"$/, "");
        const half = (n = 0x10) => n / 2;
        const text = items.map(async (x) => "ok" + x).join();
        const value = cond ? (other ? a : b) : c;
        const first = (function() { return /^"/; })();
        const message = 'x' + (a / 3) / 5;
    ''')
    run("--parse-only", *sorted((ROOT / "examples/ts").rglob("*.ts")), ROOT / "include/cfabric-native.d.ts")
    with tempfile.TemporaryDirectory() as directory:
        first = Path(directory) / "first.ts"
        second = Path(directory) / "second.ts"
        first.write_text('#!/usr/bin/env node\n"use strict";\nimport * as p from "node:unavailable";\n')
        second.write_text('declare module "vendor";\nexport const f = () => {\n  const o = ;\n};\n')
        run("--parse-only", first, second, expected=1, error="second.ts:3: TypeScript: expected an expression")
        run("--emit-only", first, expected=1, error="first.ts:3: TypeScript: unsupported built-in module 'node:unavailable'")
        run("--parse-only", first, ROOT / "src/main.c", expected=1, error="requires TypeScript")
        run("--parse-only", "--exe", first, expected=1, error="without output")
    for source, error in (
        ("import * from 'missing';", "expected 'as'"),
        ("function f(): void { const x = ; }", "expected an expression"),
        ("const f = (a: number) => { if (x) { return x + ; } };", "expected an expression"),
        ("class C { async f() { await ; } }", "expected an expression"),
        ("const t = `x${}`;", "expected a template expression"),
        ("const pattern = /[abc/;", "unterminated regular expression"),
        ("const a = null ?? false && true;", "parenthesize"),
        ("const a = obj?.a = 1;", "invalid assignment target"),
        ("for (const x of ) {}", "expected an expression"),
        ("try {} catch (e:) {}", "unsupported type"),
        ("try {}", "expected catch or finally"),
        ("interface T { foo: ; }", "unsupported type"),
        ("class C { field: Promise<string = x; }", "after type arguments"),
        ("const n = " + "(" * 150 + "1" + ")" * 150 + ";", "nesting limit"),
    ):
        run(*check, source, expected=1, error=error)


def test_namespace_imports():
    run("--lang=ts", "-e", "console.log(0b001, 0B10_10, 0o700, 0O7_77, 0o400000000000000003)",
        stdout="1 10 448 511 9007199254740996\n")
    for literal in ("0b2", "0o8", "0b102", "0o78", "0b1_"):
        run("--lang=ts", "-e", "const n = " + literal, expected=1)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        lib = root / "items.ts"
        lib.write_text("""
            'use strict';
            export { make as default, make, answer as value, };
            const answer = 0x2a;
            function make(n: number): [number, number] { return [n, answer]; }
        """)
        app = root / "app.ts"
        app.write_text('''#!/usr/bin/env node
            import pick, * as lib from "./items.js";
            import {make as pair, value} from "./items";
            console.log(lib.make(0X10)[0]);
            console.log(lib.default(3)[1]);
            console.log(lib.value);
            console.log(pair(value)[1]);
            console.log(pick(123)[0]);
        ''')
        for no_opt in (False, True):
            run(app, no_opt=no_opt, stdout="16\n42\n42\n42\n123\n")
        app.write_text('import * as lib from "./items"; console.log(lib.answer);')
        run(app, expected=1, error="'answer' is not exported")
        app.write_text('declare module "vendor"; declare module "other";')
        run("--emit-only", app)
    for code, error in (
        ("const a = 0x;", "expected hexadecimal digits"),
        ("const a = 0x0g;", "invalid hexadecimal literal"),
        ("export { missing };", "unknown export"),
        ("const a = 1; export { a, a };", "duplicate export"),
        ("export const a = 1; export { a };", "duplicate export"),
        ("const a = 1; export {a as b}; console.log(b);", "unknown variable"),
    ):
        run("--lang=ts", "-e", code, expected=1, error=error)


def test_star_exports():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "values.ts").write_text("""
            export default 99;
            export let count = 1;
            export function inc() { count++; }
            const local = 42;
            export { local as answer };
        """)
        (root / "left.ts").write_text('export * from "./values"; export const clash = 2;')
        (root / "right.ts").write_text('export * from "./values"; export const clash = 3;')
        barrel = root / "index.ts"
        stars = """
            export * as core from "./values.js"
            export * from "./left.js"
            export * from "./right.js";
            export type * from "./missing";
            export type * as Types from "./missing";
        """
        barrel.write_text(stars)
        app = root / "app.ts"
        app.write_text("""
            import { core, inc, count, answer } from "./index";
            import * as ns from "./index";
            console.log(core.default, ns.core.answer, count);
            inc();
            console.log(core.count, count, answer);
        """)
        for no_opt in (False, True):
            run(app, no_opt=no_opt, stdout="99 42 1\n2 2 42\n")
        for name in ("default", "clash", "local"):
            app.write_text(f'import {{ {name} as x }} from "./index";')
            run("--emit-only", app, expected=1, error=f"'{name}' is not exported")
        app.write_text('import { clash, answer } from "./index"; console.log(clash, answer);')
        barrel.write_text('export const answer = 7;' + stars + 'export { clash } from "./right";')
        run(app, stdout="3 7\n")
        barrel.write_text(stars + 'console.log(answer);')
        run("--emit-only", barrel, expected=1, error="unknown variable")
        barrel.write_text(stars + 'export * as core from "./right";')
        run("--emit-only", barrel, expected=1, error="duplicate export")
        run("--lang=ts", "--parse-only", "-e", stars)
        run("--lang=ts", "--parse-only", "-e", 'export * as x "./lib";', expected=1, error="identifier")


def test_generator_syntax():
    check = ("--lang=ts", "--parse-only", "-e")
    run(*check, """
        export default function* <T>(item: T): Generator<T, void, unknown> {
            const input = yield item;
            yield* [input];
            yield;
            yield /foo/;
            yield `hello`;
        }
        util.hide(inst, Symbol.iterator, function* () { yield inst; });
        const obj = { *[Symbol.iterator]() { yield 1; }, async *read() { yield await f(); } };
        class A { static *items() { yield* obj; } *more() { yield 2; } }
        async function* read() { for await (const x of chunks) yield await x; }
    """)
    for bad in ("yield 1;", "function f() { yield 1; }",
                "function* f() { const inner = () => yield 1; }",
                "function* f() { function g() { yield 1; } }",
                "function* f() { yield*; }", "function* () {}"):
        run(*check, bad, expected=1, error="TypeScript")


def test_native_generators():
    source = """
        let hits = 0;
        function* steps(n: number): Generator<number, number, number> {
            hits++;
            const input = yield n;
            for (let i = 0; i < 2; i++) yield input + i;
            return 42;
        }
        function* outer() {
            const result = yield* steps(7);
            yield* [result, 8];
            yield;
            return 9;
        }
        const a = outer(), b = outer();
        console.log(hits);
        console.log(a.next().value, b.next().value, hits);
        console.log(a.next(10).value, b.next(20).value, a.next().value);
        console.log(a.next().value, a.next().value, a.next().done);
        const last = a.next();
        console.log(last.value, last.done, a.next().done, a.next().value);
        function make(inst: any) {
            Object.defineProperty(inst, Symbol.iterator, { value: function* () { yield inst; } });
            return inst;
        }
        const item = make({ id: 17 });
        for (const x of item) console.log(x === item, x.id);
        const obj = { *[Symbol.iterator]() { yield* [1, 2]; } };
        console.log([...obj].join(","), Array.from(obj).join(","));
        class Counter { *values() { yield 11; } }
        const counter = new Counter();
        console.log(counter.values().next().value);
        function* fail() { yield 1; throw new Error("boom"); }
        const it = fail();
        try { for (const n of it) console.log(n); } catch (e) { console.log(e.message); }
        console.log(it.next().done);
    """
    expected = "0\n7 7 2\n10 20 11\n42 8 false\n9 true true undefined\ntrue 17\n1,2 1,2\n11\n1\nboom\ntrue\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        # A standalone heap also exercises reuse of pooled strings and property tables.
        exe = root / "generators"
        run("--exe", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=expected)
        (root / "values.js").write_text("""
            export default function* (items) {
                for (const item of items) {
                    if (item === 0) continue;
                    yield item;
                }
            }
            export function* delegate(items) { return yield* items; }
        """)
        (root / "index.js").write_text('export * as core from "./values.js"; export * from "./values.js";')
        app = root / "app.js"
        app.write_text("""
            import { core, delegate } from "./index.js";
            const items = delegate(core.default([3, 0, 4]));
            console.log([...items].join(","));
        """)
        run("--lang=ts", app, stdout="3,4\n")
    for code, error in (
        ("async function* f() { yield 1; }", "native async generators"),
        ("function* f(): number { yield 1; }", "iterator return type"),
        ("function* f() { console.log(yield 1); }", "unsupported yield expression"),
        ("function* f() { try { yield 1; } finally {} }", "cannot suspend"),
    ):
        run("--lang=ts", "--emit-only", "-e", code, expected=1, error=error)


def test_default_imports():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "values.ts").write_text("""
            export interface Value { name: string; }
            export declare var host: Value;
            declare function log(text: string): void;
            export const name = "shared";
            export default {name};
        """)
        (root / "read.ts").write_text("""
            import entry, {type Value, name} from "./values.ts";
            export default function read(item: Value): string {
                return entry.name + ":" + item.name + ":" + name;
            }
        """)
        (root / "make.ts").write_text("""
            export default function(s: string): unknown { return {name: s}; }
        """)
        app = root / "app.ts"
        app.write_text("""
            import read from "./read";
            import {default as make} from "./make";
            import item from "./values.js";
            console.log(read(make("local")));
            console.log(item.name);
        """)
        for no_opt in (False, True):
            run(app, no_opt=no_opt, stdout="shared:local:shared\nshared\n")
        app.write_text('import {host} from "./values"; console.log(host.name);')
        run(app, expected=1, error="ambient 'host' requires a host implementation")
        app.write_text('import {read} from "./read";')
        run(app, expected=1, error="'read' is not exported")
        app.write_text('declare function external(): void; external();')
        run(app, expected=1, error="ambient 'external' requires a host implementation")
        app.write_text('declare global { const value: number; } export {};')
        run("--emit-only", app)
        app.write_text("""
            interface Device { fields(): import("./missing.ts").Field[]; }
            type Item = { type: import("./missing.ts").Kind };
            declare function host(item: import("./missing.ts").Item): void;
            type Kind = import("./missing.ts").Kind;
            console.log("erased");
        """)
        run("--parse-only", app)
        run(app, stdout="erased\n")


def test_native_imports():
    with tempfile.TemporaryDirectory() as directory:
        directory = Path(directory)
        spec = directory / "NativeLibC.ts"
        source = directory / "app.ts"
        write_spec(spec, "abs(value: Int32): Int32;")
        imports = '''
            import LibC from "./NativeLibC.js";
            import SameLib from "./NativeLibC.ts";
        '''
        source.write_text(imports + "function main(): number { return LibC.abs(-SameLib.abs(-42.75)); }")
        run(source, expected=42)
        run(source, expected=42, no_opt=True)

        source.write_text(imports + "function main(): number { return LibC.abs(true); }")
        run(source, expected=1, error="expected number, got boolean")
        source.write_text(imports + "function main(): number { return LibC.unknown(42); }")
        run(source, expected=1, error="unknown native method 'unknown'")
        write_spec(spec, "abs(value: Int32): Int32;", "ts_test_missing_")
        source.write_text(imports + "function main(): number { return LibC.abs(-42); }")
        run(source, expected=1, error="ts_test_missing_abs")
        spec.write_text(spec.read_text().replace("getEnforcing<Spec>", "getEnforcing<Wrong>"))
        run(source, expected=1, error="registry must use interface 'Spec'")


def test_shared_lifetime():
    if sys.platform not in ("darwin", "linux"):
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "store.ts").write_text("""
            const state = {count: 41};
            export function next(): number { state.count += 1; return state.count; }
        """)
        src = root / "plugin.ts"
        src.write_text("""
            import {next} from "./store.ts";
            const first = next();
            function main(): void { next(); }
            export function tick(): number { return first + next(); }
            export function argc(): number { return process.argv.length; }
        """)
        for no_opt in (False, True):
            output = root / ("plain.so" if no_opt else "optimized.so")
            run("-shared", "-o", output, src, no_opt=no_opt)
            lib = ctypes.CDLL(str(output))
            lib.cf_ts_init.restype = lib.cf_ts_fini.restype = None
            lib.tick.restype = lib.argc.restype = ctypes.c_double
            lib.cf_ts_fini()
            for _ in range(2):
                lib.cf_ts_init()
                assert lib.argc() == 0
                assert lib.tick() == 85
                lib.cf_ts_init()
                assert lib.tick() == 86
                lib.cf_ts_fini()
                assert lib.tick() == 87
                lib.cf_ts_fini()
        src.write_text("export function cf_ts_init(): void {}")
        run("-shared", "-o", root / "duplicate.so", src, expected=1, error="reserved shared library symbol")


def test_native_strings_and_handles():
    identity = "export function identity(s: string): string { return s; }"
    ir = subprocess.check_output(
        [COMPILER, "--netlist", "--emit-only", "--lang=ts", "-e", identity],
        text=True, stderr=subprocess.STDOUT)
    assert ir.count("extern=__cf_ts_string_retain") == 1 and "__cf_ts_string_release" not in ir, ir
    for no_opt in (False, True):
        run("--lang=ts", "-e", identity + """
            function update(s: string): string { s += "!"; return s; }
            function last(x: any): any { for (x of ["a", "b"]) {} return x; }
            function main(): void {
                let s = "hello".trim();
                const copy = identity(s);
                s = "new";
                console.log(update(copy), last(copy), copy, s);
            }
        """, no_opt=no_opt, stdout="hello! b hello new\n")
    if sys.platform not in ("darwin", "linux"):
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "NativeSession.ts").write_text("""
            import type { NativeHandle, NativeModule } from "cfabric:native";
            import { NativeModuleRegistry } from "cfabric:native";
            export interface Spec extends NativeModule {
                echo(session: NativeHandle, text: string): string;
                owner(session: NativeHandle): NativeHandle;
            }
            export default NativeModuleRegistry.getEnforcing<Spec>("test_");
        """)
        src = root / "plugin.ts"
        src.write_text("""
            import type {NativeHandle as Session} from "cfabric:native";
            import Native from "./NativeSession.js";
            const prefix = "π/";
            export function echo(session: Session, value: string): string {
                return Native.echo(Native.owner(session), prefix + value) + "!";
            }
        """)
        shim = root / "host.c"
        shim.write_text("""
            #include <cfabric-ts.h>
            #include <stdlib.h>
            static int token;
            CfTsNativeHandle test_owner(CfTsNativeHandle session) { return session; }
            CfTsString *test_echo(CfTsNativeHandle session, CfTsString *text) {
                if (session != &token) return cf_ts_string_from_utf8("wrong", 5);
                token++;
                return cf_ts_string_retain(text);
            }
            extern CfTsString *echo(CfTsNativeHandle, CfTsString *);
            int check(const char *input, size_t length, const char *expected, size_t size) {
                cf_ts_init();
                CfTsString *arg = cf_ts_string_from_utf8(input, length);
                CfTsString *out = echo(&token, arg);
                cf_ts_string_release(arg);
                size_t n;
                char *s = cf_ts_string_to_utf8(out, &n);
                char *z = cf_ts_string_to_utf8(out, NULL);
                int ok = n == size && !s[n] && !z;
                for (size_t i = 0; ok && i < n; i++) ok = s[i] == expected[i];
                free(s);
                free(z);
                cf_ts_string_release(out);
                cf_ts_fini();
                return ok ? token : -1;
            }
        """)
        obj = root / "host.o"
        subprocess.run(["cc", "-fPIC", "-I", ROOT / "include", "-c", shim, "-o", obj], check=True)
        for no_opt in (False, True):
            output = root / ("plain.so" if no_opt else "optimized.so")
            run("-shared", "-o", output, obj, src, no_opt=no_opt)
            lib = ctypes.CDLL(str(output))
            lib.check.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
            arg = "你好\0🍕".encode()
            expected = "π/你好\0🍕!".encode()
            for i in range(1, 4):
                assert lib.check(arg, len(arg), expected, len(expected)) == i
        src.write_text("""
            import type { NativeHandle } from "cfabric:native";
            function forge(): NativeHandle { return 1; }
        """)
        run("--emit-only", src, expected=1, error="expected NativeHandle, got number")


def test_mixed_link():
    for language, args, source in (
        ("c", [], "int noop(void) { return 0; }"),
        ("fab", [], "noop() -> i32 = 0"),
        ("vala", ["--profile=posix"], "public int noop() { return 0; }"),
    ):
        probe = subprocess.run([COMPILER, f"--lang={language}", *args, "--emit-only", "-e", source],
                               capture_output=True, text=True, timeout=10)
        if f"frontend '{language}' was disabled" in probe.stderr or "unknown option" in probe.stderr:
            return  # The example uses frontends excluded from a minimal build.
        assert probe.returncode == 0, probe
    examples = ROOT / "examples" / "ts"
    inputs = [
        ROOT / "examples/c/ts/native/math.c",
        examples / "native/math.fab",
        examples / "native/math.vala",
        examples / "native.ts",
    ]
    text = "C, Fab, and Vala are linked into this program.\nResult = 42\n"
    run("--link", "--profile=posix", *inputs, stdout=text)
    if sys.platform in ("darwin", "linux"):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "native-demo"
            run("--profile=posix", "--jobs=2", "-o", output, *inputs)
            run(program=output, stdout=text)


def test_library():
    lib = ctypes.CDLL(str(LIBRARY))
    lib.cf_compile_ts.argtypes = [ctypes.c_char_p]
    lib.cf_compile_ts.restype = ctypes.c_int
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_last_error.restype = ctypes.c_char_p
    source = b"""
        type BitSize = 8 | 16 | 32 | 64;
        type Addr = number;
        type Offset = Addr;
        type Flag = boolean;
        export function advance(base: Addr, bits: BitSize, enabled: Flag): Offset {
            return enabled ? base + bits / 8 : base;
        }
        export function select(a: number, useA: boolean, b: number): number {
            if (useA) return a;
            return b;
        }
        function le(a: number, b: number): boolean {
            if (a <= b) return true;
            return false;
        }
        function ne(a: number, b: number): boolean { return a !== b; }
        function multiplyAdd(a: number, b: number, c: number): number { return a * b + c; }
    """
    assert lib.cf_compile_ts(source) == 0, lib.cf_last_error()
    number, boolean = ctypes.c_double, ctypes.c_bool

    def function(name, result, *params):
        address = lib.cf_get_fn(name)
        assert address, name
        return ctypes.CFUNCTYPE(result, *params)(address)

    advance = function(b"advance", number, number, number, boolean)
    assert advance(4294967296, 64, True) == 4294967304 and advance(1, 32, False) == 1
    select = function(b"select", number, number, boolean, number)
    assert select(1.25, True, 2.5) == 1.25 and select(1.25, False, 2.5) == 2.5
    le = function(b"le", boolean, number, number)
    ne = function(b"ne", boolean, number, number)
    nan = float("nan")
    assert le(1, 2) and le(1, 1) and not le(2, 1) and not le(nan, 1) and not le(1, nan)
    assert not ne(1, 1) and ne(2, 1) and ne(nan, nan)
    multiply_add = function(b"multiplyAdd", number, number, number, number)
    assert multiply_add(134217729, 134217727, -18014398509481984) == 0

    assert lib.cf_compile_ts(b"function broken(): boolean { return 2; }") == -1
    assert b"expected boolean, got number" in lib.cf_last_error()
    assert lib.cf_compile_ts(b"function main(): number { return 42.5; }") == 0, lib.cf_last_error()
    assert function(b"main", ctypes.c_int)() == 42
    assert select(4, True, 3) == 4

    assert lib.cf_compile_ts(b'''
        export function json_value(value: number): number {
            const text: string = JSON.stringify({values: [value]});
            return JSON.parse(text).values[0];
        }
    ''') == 0, lib.cf_last_error()
    assert function(b"json_value", number, number)(42.25) == 42.25

    logged = []

    @ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_char_p)
    def capture_puts(text):
        logged.append(text)
        return 0

    lib.cf_add_symbol.argtypes = [ctypes.c_char_p, ctypes.c_void_p]
    lib.cf_add_symbol.restype = ctypes.c_int
    assert lib.cf_add_symbol(b"puts", capture_puts) == 0
    assert lib.cf_compile_ts(b"function puts(): void {}") == 0, lib.cf_last_error()
    assert lib.cf_compile_ts(b'console.log("Hello, world!");') == 0, lib.cf_last_error()
    hello = function(b"main", ctypes.c_int)
    assert lib.cf_compile_ts(b'console.log("another string pool");') == 0, lib.cf_last_error()
    assert hello() == 0 and logged == [b"Hello, world!"]

    @ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_int32)
    def decrement(value):
        return value - 1

    assert lib.cf_add_symbol(b"ts_test_decrement", decrement) == 0
    with tempfile.TemporaryDirectory() as directory:
        spec = Path(directory) / "NativeHost.ts"
        write_spec(spec, "decrement(value: Int32): Int32;", "ts_test_")
        relative = os.path.relpath(spec)
        source = f'''
            import Host from "./{relative}";
            export function next(value: number): number {{ return Host.decrement(value); }}
        '''
        assert lib.cf_compile_ts(source.encode()) == 0, lib.cf_last_error()
        assert function(b"next", number, number)(-41) == -42


def test_directory_main():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "bin").mkdir()
        (root / "package.json").write_text('{"main":"./entry.js","exports":"./public.js"}')
        (root / "entry.js").write_text('module.exports = function () { return "main"; };')
        (root / "index.js").write_text('module.exports = function () { return "fallback"; };')
        src = root / "bin/cli.js"
        src.write_text('const a = require("../"); const b = require(".."); console.log(a(), b());')
        run("--lang=ts", src, stdout="main main\n")
        (root / "entry.js").unlink()
        run("--lang=ts", src, stdout="fallback fallback\n")


def test_packages():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        pkg = root / "node_modules" / "@example" / "math"
        (pkg / "lib").mkdir(parents=True)
        (pkg / "package.json").write_text(json.dumps({
            "exports": {".": {"types": "./unused.d.ts", "import": {"default": "./lib/main.js"}},
                        "./text": "./lib/text.js"},
            "main": "./unused.js", "metadata": [{"main": "ignored"}],
        }))
        (pkg / "lib/main.ts").write_text('export {sum as default} from "./add.js";')
        (pkg / "lib/add.js").write_text('export function sum(x, y) { return x + y; }')
        (pkg / "lib/text.js").write_text('export const prefix = "result: ";')
        nested = root / "src"
        nested.mkdir()
        for parent, result in ((root, 50), (nested, 40)):
            legacy = parent / "node_modules" / "legacy"
            legacy.mkdir(parents=True)
            (legacy / "package.json").write_text('{"main":"start.js"}')
            (legacy / "start.js").write_text(f'export default {result};')
        plain = root / "node_modules" / "plain"
        plain.mkdir()
        (plain / "index.ts").write_text('export const num = 2;')
        app = nested / "app.ts"
        app.write_text('''
            import sum from "@example/math";
            import { prefix } from "@example/math/text";
            import forty from "legacy";
            import { num } from "plain";
            console.log(prefix + sum(forty, num));
        ''')
        run(app, stdout="result: 42\n")
        exe = root / "result"
        run("--exe", "--gc-functions", "-o", exe, app)
        run(program=exe, stdout="result: 42\n")
        for spec, error in (("@example/math/lib/add", "no matching package export"),
                            ("legacy/../private", "invalid package name"),
                            ("missing-package", "cannot resolve package")):
            app.write_text(f'import thing from "{spec}";')
            run(app, expected=1, error=error)
        (pkg / "package.json").write_text('{"exports":"./../outside.ts"}')
        app.write_text('import value from "@example/math";')
        run(app, expected=1, error="invalid package entry")
        run("--parse-only", "--lang=ts", "-e", 'export {default as foo} from "./missing.js";')


def test_settled_promises():
    run("--lang=ts", "-e", """
        import {once, EventEmitter} from "node:events";
        const bus = new EventEmitter();
        const ready = once(bus, "ready");
        bus.emit("ready", "ok", 42);
        console.log((await ready).join(" "), bus.listenerCount("error"));
        const wait = once(bus, "drain");
        bus.emit("error", new Error("failed"));
        try { await wait; } catch (e) { console.log(e.message, bus.listenerCount("drain")); }
        const queued = once(bus, "error");
        queueMicrotask(() => bus.emit("error", 7));
        console.log((await queued)[0]);
    """, stdout="ok 42 0\nfailed 0\n7\n")
    run("--lang=ts", "-e", """
        async function collect() {
            let sum = 0;
            for await (const x of [Promise.resolve(2), 3]) sum += x;
            try { for await (const x of [Promise.reject("bad")]) console.log(x); }
            catch (e) { console.log(e); }
            return sum;
        }
        console.log(await collect());
    """, stdout="bad\n5\n")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "worker.ts").write_text("""
            export async function add(x: number): Promise<number> {
                return 1 + await Promise.resolve(x);
            }
            function fail() { throw new Error("boom"); }
            export async function failed() { return fail(); }
            export class Reader {
                async read(value: bigint): Promise<bigint> { return await value + 1n; }
            }
        """)
        src = root / "app.ts"
        src.write_text("""
            import {add, failed, Reader} from "./worker";
            const pending: Record<string, Promise<string>> = {x: Promise.resolve("ready")};
            async function adopt(x: Promise<string>): Promise<string> { return x; }
            async function main(): Promise<void> {
                console.log(await add(2));
                const reason = failed();
                console.log("before");
                try { await reason; } catch (e) { console.log(e.message); }
                console.log(await pending.x);
                console.log(Promise.resolve(pending.x) === pending.x);
                console.log(adopt(pending.x) === pending.x);
                console.log(await adopt(pending.x));
                console.log(await new Reader().read(0xffffffffffffffffn));
                console.log(JSON.stringify(reason));
            }
            await main();
            try { await Promise.reject("bad"); } catch (e) { console.log(e); }
            console.log(await Promise.resolve());
        """)
        want = "3\nbefore\nboom\nready\ntrue\nfalse\nready\n18446744073709551616\n{}\nbad\nundefined\n"
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout=want)
        exe = root / "async"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
    for code, error in (
        ('await Promise.reject("failed");', "Error: failed"),
        ("function f(){ return await 1; }", "await requires"),
        ("async function f(): number { return 1; }", "Promise return type"),
    ):
        run("--lang=ts", "-e", code, expected=1, error=error)


def test_namespace_cycle():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        src = root / "start.ts"
        src.write_text("""
            import {go} from "./other";
            export const text = "ready";
            function read() { return text; }
            export {read};
            console.log(go());
        """)
        other = root / "other.ts"
        other.write_text('import * as app from "./start"; export function go() { return app.read(); }')
        run(src, stdout="ready\n")
        exe = root / "cycle"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout="ready\n")
        for code in ("const x = app.read(); export function go() { return x; }",
                     "export function go() { return app.text; }"):
            other.write_text('import * as app from "./start"; ' + code)
            run(src, expected=1, error="circular namespace import")


def test_commonjs_namespace_cycle():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "constants.js").write_text('exports.label = "ok";')
        (root / "lib.js").write_text("""
            var lib = exports;
            lib.constants = require("./constants");
            lib.reader = require("./reader");
        """)
        reader = root / "reader.js"
        src = root / "app.ts"
        src.write_text('import lib from "./lib"; console.log(lib.reader.read());')
        for get in (
            'const lib = require("./lib"); const data = lib.constants;',
            'const data = require("./lib").constants;',
            'const {constants: data} = require("./lib");',
        ):
            reader.write_text(get + ' exports.read = function() { return data.label; };')
            run(src, stdout="ok\n")
        exe = root / "cycle"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout="ok\n")
        reader.write_text('const data = require("./lib").reader;')
        run(src, expected=1, error="circular require before export")
        (root / "lib.js").write_text('exports.state = {x: 1}; exports.reader = require("./reader");')
        reader.write_text('const data = require("./lib").state;')
        run(src, expected=1, error="circular require of uninitialized export")


def test_commonjs_placeholders():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        module = root / "module.js"
        module.write_text("""
            "use strict";
            Object.defineProperty(exports, "__esModule", { value: !0 });
            exports.read = exports.count = exports.unused = void 0;
            exports.count = 42;
            exports.read = function() { return "file"; };
            Object.defineProperty(exports, "label", {value: "ready"});
            exports.default = void 0;
            exports.default = "main";
        """)
        src = root / "app.ts"
        src.write_text("""
            import entry, {read, count, unused, label, __esModule} from "./module.js";
            console.log(__esModule);
            console.log(count);
            console.log(read());
            console.log(unused);
            console.log(label);
            console.log(entry);
        """)
        want = "true\n42\nfile\nundefined\nready\nmain\n"
        run(src, stdout=want)
        exe = root / "commonjs"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
        module.write_text("""
            let calls = 0;
            function effect() { calls++; }
            exports.x = void effect();
            exports.get = function() { return calls; };
        """)
        src.write_text('import {x, get} from "./module.js"; console.log(x); console.log(get());')
        run(src, stdout="undefined\n1\n")
        (root / "dependency.js").write_text("""
            exports.read = function (options = {}) { return options.count ?? 42; };
        """)
        module.write_text("""
            exports.answer = void 0;
            var dep = require("./dependency");
            Object.defineProperty(exports, "answer", {
                enumerable: true, get: function () { return dep.read; }
            });
        """)
        src.write_text('import {answer} from "./module.js"; console.log(answer());')
        run(src, stdout="42\n")
        module.write_text("exports.x = void 0; exports.x = 1; exports.x = 2;")
        run(src, expected=1, error="duplicate")


def test_commonjs():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "helper.js").write_text("""
            module.exports = helper
            helper.sync = sync
            function helper() { return 7 }
            function sync() { return 42 }
        """)
        src = root / "main.js"
        src.write_text("""
            var core
            if (true) { core = require('./helper') }
            console.log(core(), core.sync())
        """)
        run("--lang=ts", src, stdout="7 42\n")

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        pkg = root / "node_modules" / "counter"
        pkg.mkdir(parents=True)
        (pkg / "package.json").write_text(json.dumps({
            "exports": {"import": "./entry.js", "require": "./add.cjs"},
        }))
        (pkg / "add.cjs").write_text("""
            'use strict'
            var counter = 0
            exports.initial = counter
            counter += 1
            function add(value) { counter += value; return counter }
            exports.bump = add
            exports.answer = 42
        """)
        (pkg / "entry.js").write_text("""
            var lib = require('./add.cjs');
            const api = exports;
            api.bump = lib.bump;
            module.exports.answer = lib.answer;
            var twice = 0;
            api.twice = function (x) { return x + x; };
        """)
        (root / "helper.js").write_text("module.exports = function (x) { return x + 1; };")
        (root / "util.js").write_text("exports.next = require('./helper');")
        app = root / "app.ts"
        app.write_text("""
            import api, { bump } from "counter";
            var current = require("counter");
            const answer = require("counter").answer;
            const next = require("./util").next;
            const path = require("node:path");
            let sum = current.initial;
            for (var i = 0, j = 1; i < 3; i++, j += 2) { sum += j; }
            console.log(path.basename("folder/file"))
            console.log(sum);
            console.log(next(bump(sum)));
            console.log(current.bump(1));
            console.log(api.twice(api.answer));
            console.log(answer);
        """)
        expected = "file\n9\n11\n11\n84\n42\n"
        run(app, stdout=expected)
        exe = root / "result"
        run("--exe", "--gc-functions", "-o", exe, app)
        run(program=exe, stdout=expected)
        (root / "state.ts").write_text("export let count = 0;")
        for code, error in (
            ('import {count} from "./state"; count++;', "cannot assign to const"),
            ('var a = require("counter").missing;', "is not exported"),
            ('var a = require(name);', "a literal module name"),
            ('exports.x = 1; exports.x = 2;', "duplicate"),
        ):
            app.write_text(code)
            run(app, expected=1, error=error)
        run("--parse-only", "--lang=ts", "-e",
            "const obj = {get x() { return this.y == null; }, set x(v) { this.y = v; }, get: 1};")


def test_module_expressions():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "sum.js").write_text("""
            (function() {
                var Sum;
                module.exports = Sum = class Sum {
                    constructor(first) { this.n = first; }
                    add(...args) {
                        for (let i = 0; i < args.length; i++) this.n += args[i];
                        return this.n;
                    }
                };
            }).call(this);
        """)
        (root / "lib.ts").write_text("""
            export const Cell = class { value = 2; };
            export const inc = function (x: number): number { return x + 1; };
        """)
        src = root / "app.ts"
        src.write_text("""
            import Sum from "./sum";
            import { Cell, inc } from "./lib";
            const a = new Cell();
            console.log(new Sum(1).add(a.value, inc(2)));
        """)
        run("--parse-only", src, root / "lib.ts")
        run(src, stdout="6\n")
        exe = root / "expressions"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout="6\n")


def test_scoped_var():
    run("--lang=ts", "-e", """
        function read(flag: boolean) {
            console.log(value);
            if (flag) { var value = 1; } else { var value = 2; }
            var value;
            function nested(): number { var value = 3; return value; }
            return value + nested();
        }
        console.log(read(true), read(false));
        const cb = (n: number) => { if (n) { var x = n; } return x; };
        console.log(cb(8), cb(0));
    """, stdout="undefined\nundefined\n4 5\n8 undefined\n")


def test_declaration_lists():
    source = """
        var first, count = 1, pair = [count, 2], total = pair[0] + pair[1];
        const path = require("node:path"), base = path.basename("a/b");
        let text: string, word = base + total;
        const make = function() { return word; }, tail = "!";
        function main(): void {
            var a, b = 3, c;
            console.log(a);
            a = b;
            c = a + 1;
            console.log(c);
            console.log(first);
            console.log(text);
            console.log(make() + tail);
        }
    """
    want = "undefined\n4\nundefined\nundefined\nb3!\n"
    run("--lang=ts", "-e", source, stdout=want)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "vars"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", "const a = 1, b;", expected=1, error="constant declaration")
    run("--lang=ts", "-e", "var a = 2, ;", expected=1, error="expected an identifier")


def test_wrapped_modules():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "ops.js").write_text("""
            (function() {
                var inc, dec;
                inc = function (x) { return x + 1; };
                dec = function (x) { return x - 1; };
                module.exports.inc = inc;
                module.exports.dec = dec;
            }).call(this);
        """)
        (root / "lib.js").write_text("""
            (function() {
                'use strict';
                var up, dec, path, value = 40;
                ({inc: up, dec} = require("./ops"));
                path = require("node:path");
                const {basename: base} = require("path");
                exports.answer = up(up(value));
                exports.toPath = function (name) { return path.join(base(name), "file"); };
                exports.previous = dec;
            })();
        """)
        app = root / "app.ts"
        app.write_text("""
            const { answer, toPath, previous: prev } = require("./lib");
            var first, second;
            console.log(first);
            first = answer;
            second = prev(first);
            console.log(second);
            console.log(toPath("/a/b"));
        """)
        run(app, stdout="undefined\n41\nb/file\n")
        exe = root / "wrapped"
        run("--exe", "--gc-functions", "-o", exe, app)
        run(program=exe, stdout="undefined\n41\nb/file\n")
        for code, error in (
            ('(function() { console.log(1); });', "invoking module wrapper"),
            ('(function() { var x = 1; })(); console.log(x);', "end of wrapped module"),
            ('const {bad} = require("./ops");', "is not exported"),
            ('({inc} = require("./ops"));', "unknown variable"),
            ('const inc = 4; ({inc} = require("./ops"));', "uninitialized module variable"),
        ):
            app.write_text(code)
            run(app, expected=1, error=error)


def test_buffer_integers():
    source = """const b=Buffer.from([255,254,1,128,0,0,0,128]);
console.log(b.readInt8(), b.readUInt16LE(), b.readInt16BE(), b.readUInt32LE(), b.readIntLE(0,2));
console.log(b.readInt32LE(), b.readUint32BE(1), b.readIntBE(0,6), b.readUIntLE(0,6));
console.log([b.readBigInt64BE(), b.readBigInt64LE(), b.readBigUint64LE(), b.readBigUInt64BE()].join(" "));
try { b.readInt32BE(5); } catch (e) { console.log("bounds"); }
try { b.readUIntLE(0, 7); } catch (e) { console.log("width"); }
"""
    expected = """-1 65279 -2 2147614463 -257
-2147352833 4261511168 -8564768768 2147614463
-561300685979520 -9223372034707161345 9223372039002390271 18446182773023572096
bounds
width
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)


def test_node_buffer():
    run("--lang=ts", "-e", """
        import {constants} from "node:buffer";
        import * as buffer from "buffer";
        console.log(constants.MAX_STRING_LENGTH, buffer.constants.MAX_LENGTH, constants === buffer.constants);
    """, stdout="536870888 9007199254740991 true\n")
    source = r'''
        import {Buffer as Bytes} from "node:buffer";
        import buf from "buffer";
        function main(): void {
            const data = Bytes.from([0xca, 0xfe, 0xba, 0xbe, -1, 257, 99.9]);
            console.log(data[4] + ":" + data[5] + ":" + data[6]);
            console.log(Buffer.alloc(2, 65).toString());
            console.log(Buffer.alloc(2)[1]);
            const msg = buf.Buffer.from("Àççêñt🌐", "utf8");
            console.log(Buffer.isBuffer(Buffer.from(msg)));
            console.log(Buffer.isBuffer("text"));
            console.log(msg.slice(-4).toString());
            console.log(msg.subarray(0, 2).toString("utf-8"));
            console.log(msg.compare(Buffer.from(msg)));
            console.log(Buffer.from("ab").compare(Buffer.from("a")));
            console.log(Buffer.from([127]).compare(Buffer.from([128])));
            const parts = [Buffer.from("a\0"), Buffer.alloc(0), Buffer.from("b")];
            const joined = Buffer.concat(parts);
            console.log(joined.length);
            console.log(joined[1]);
            console.log(joined.slice(2).toString());
            console.log(joined.subarray(9, -5).length);
            console.log(Buffer.concat([]).length);
            const boxed: any = "test";
            console.log(boxed.slice(1, 3));
        }
    '''
    want = "255:1:99\nAA\n0\ntrue\nfalse\n🌐\nÀ\n0\n1\n-1\n3\n0\nb\n0\n0\nes\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "buf"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    for code, error in (
        ('Buffer.alloc(-1);', "invalid Buffer size"),
        ('Buffer.concat(["bad"]);', "expected Buffer"),
        ('Buffer.from("a", "hex");', "encodings"),
        ('Buffer.from([true]);', "expected number"),
    ):
        run("--lang=ts", "-e", code, expected=1, error=error)


def test_child_process():
    if os.name != "posix":
        return
    source = r'''
        import child, { execSync, spawn } from "node:child_process";
        import * as cp from "child_process";
        function onError(e: any): void { console.log(e.errno); }
        function command(code: string): Buffer { return execSync("printf foo; exit " + code); }
        function main(): void {
            try {
                console.log(command("0").toString());
                command("6");
                console.log("skipped");
            } catch (e) {
                console.log(e.status);
                console.log(e.stdout.toString());
                console.log(e.stderr.length);
                console.log(e.message);
            }
            console.log(execSync("printf hello").toString("utf8"));
            console.log(child.execSync("pwd", {cwd: "/", encoding: "utf8"}).trim());
            const literal = cp.spawnSync("/bin/sh", ["-c", "printf '%s' \"$1\"", "_", "🌐 * $PATH;"]);
            console.log(literal.stdout.toString());
            const result = cp.spawnSync("sh", ["-c", "printf out; printf err >&2; exit 7"], {encoding:"utf8"});
            console.log(result.stdout + ":" + result.stderr + ":" + result.status);
            const many = child.spawnSync("sh", ["-c", "head -c 100000 /dev/zero; head -c 90000 /dev/zero >&2"]);
            console.log(many.stdout.length + many.stderr.length);
            let output = Buffer.alloc(0);
            let status = -1;
            const proc = spawn("sh", ["-c", "printf first; printf second >&2; exit 8"]);
            proc.stdout.on("data", (chunk: Buffer) => { output = Buffer.concat([output, chunk]); });
            proc.stderr.on("data", chunk => console.log(chunk.toString()));
            proc.stdin.end();
            proc.on("error", onError).on("close", (code: number) => {
                if (code > 0) { status = code; return; }
                status = 0;
            });
            console.log(output.toString("utf8") + ":" + status);
            const normalExit = cp.spawnSync("sh", ["-c", "exit 127"]);
            console.log(normalExit.status);
            const badCwd = cp.spawnSync("sh", ["-c", "exit 0"], {cwd:"/no-such-dir/ts-test"});
            console.log(badCwd.error.errno);
            const bad = spawn("/no-such-command/ts-test");
            bad.on("error", onError);
            bad.stdout.on("data", () => { console.log("unexpected empty stream event"); });
        }
    '''
    want = "foo\n6\nfoo\n0\nexecSync failed with status 6\nhello\n/\n🌐 * $PATH;\nout:err:7\n190000\nsecond\nfirst:8\n127\n-2\n-2\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "child"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", 'import {execSync} from "child_process"; execSync("exit 6");',
        expected=1, error="execSync failed with status 6")
    run("--lang=ts", "-e", 'import {spawn} from "node:child_process"; spawn("sh", ["x\\0y"]);',
        expected=1, error="null byte")


def test_spread_and_destructure():
    source = """
        import {parseArgs} from "node:util";
        const options = {all: {type:"boolean", short:"a"}, output: {type:"string", short:"o"}};
        function parse(argv: string[]) {
            const {values, positionals: files} = parseArgs({
                args: argv.slice(2), options, allowPositionals: true,
            });
            return {all: false, ...values, _: files};
        }
        let calls = 0;
        function read() { calls++; return {x: 4, name: "value"}; }
        function show() {
            const {x, name: label, missing} = read();
            console.log(x + label);
            console.log(missing);
        }
        const rest = ["a", "b", "c"];
        const args = ["host", "script", "-a", "-o", "result", ...rest.slice(-2)];
        console.log(JSON.stringify(parse(args)));
        console.log(args.length);
        const dst = {n: 1};
        console.log(Object.assign(dst, {n: 2}, null, {key: true}) === dst);
        console.log(JSON.stringify({...dst, ...undefined, n: 3}));
        console.log(dst.n);
        show();
        console.log(calls);
    """
    want = ('{"all":true,"output":"result","_":["b","c"]}\n7\ntrue\n'
            '{"n":3,"key":true}\n2\n4value\nundefined\n1\n')
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "parse"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", "function f(){const {x} = {x: 1}; x = 2;}",
        expected=1, error="cannot assign to const")


def test_collection_helpers():
    run("--lang=ts", "-e", """
        const keys = ["first", "second"];
        keys.sort((a, b) => { console.log(a, b); return 0; });
        console.log(keys.join(","));
    """, stdout="second first\nfirst,second\n")
    run("--lang=ts", "-e", """
        const keys = ["a","b"];
        console.log(JSON.stringify(Object.fromEntries(keys.map((key) => [key, []]))));
        console.log(JSON.stringify(Object.fromEntries(new Map([["x",1]]))));
        const xs = [1,[2,[3]],4].flat(2);
        console.log(xs.filter(x=>![2,3].includes(x)).join());
        console.log([1,0/0].includes(0/0));
    """, stdout='{"a":[],"b":[]}\n{"x":1}\n1,4\ntrue\n')
    run("--lang=ts", "-e", """
        class Settings {
            config;
            constructor(options = {}) { this.config = options; }
        }
        function defaults(a = [], b = {}) {
            a.push(2);
            b.n = (b.n ?? 0) + 1;
            console.log(a.length,b.n);
        }
        defaults(); defaults(undefined, undefined); defaults([1],{n:2});
        const first = new Settings();
        const second = new Settings(undefined);
        console.log(first.config === second.config);
    """, stdout="1 1\n1 1\n2 3\nfalse\n")


def test_collections():
    derived = """
        class Scores extends Map<string, number> {
            override set(key: string, value: number): this {
                return super.set(key, value + 1);
            }
            override delete(key: string): boolean { return super.delete(key); }
            override clear(): void { super.clear(); }
        }
        const scores = new Scores([["a", 1]]);
        const box = {scores};
        console.log(scores instanceof Map, scores instanceof Scores, scores.get("a"));
        console.log(box.scores.set("b", 3) === scores, scores.get("b"), scores.size);
        console.log(scores.delete("a"), new Map(scores).get("b"));
        scores.clear();
        console.log(scores.size);
        class Names extends Set<string> {
            constructor() {super(["first"]); this.add("second");}
        }
        const ctor = Names;
        const names = new ctor();
        console.log(names instanceof Set, names.size, names.has("first"));
    """
    run("--parse-only", "--lang=ts", "-e", derived)
    for no_opt in (False, True):
        run("--lang=ts", "-e", derived, no_opt=no_opt,
            stdout="true true 2\ntrue 4 2\ntrue 4\n0\ntrue 2 true\n")
    run("--lang=ts", "-e", """
        const ctor = Map;
        const m = new ctor([["x", 2]]);
        console.log(m instanceof Map, m instanceof Set, m.get("x"));
        console.log(new Set() instanceof Set, new Map() instanceof ctor, {} instanceof Map);
        console.log(new WeakMap() instanceof WeakMap, new WeakSet() instanceof Set);
        console.log(Object.getPrototypeOf(m) === Map.prototype, m.keys() instanceof Map);
    """, stdout="true false 2\ntrue true false\ntrue false\ntrue false\n")
    source = """
        function run() {
            const orig = {ids:[1, 2]};
            for (const [k,v] of Object.entries({ids:[2, 3]})) {
                const o = orig[k];
                if (Array.isArray(o) && Array.isArray(v)) orig[k] = [...new Set([...o, ...v])];
            }
            console.log(JSON.stringify(orig));
            console.log(Object.keys({z:false,"10":1,"2":3,a:0}).join());
            const m: Map<string, number> = new Map<string, number>([["a",3],["b",1]]);
            m.set("a",5).set("c",7);
            console.log(m.size, m.get("a"), m.has("q"), m.delete("b"));
            m.forEach((v,k) => console.log(k,v));
            for (const [key,value] of m) {
                if (key === "a") { m.set("d",9); continue; }
                console.log(key,value);
            }
            const iter = m.keys();
            console.log(iter.next().value);
            m.delete("c");
            console.log([...iter].join(), iter.next().done);
            console.log(Array.from(m.values(), n=>n+1).join());
            m.clear();
            console.log(m.size, m.get("d"));
            const s = new Set([0,-0,0/0,0/0,1n,1n,1,"1"]);
            console.log(s.size, s.has(0/0), s.delete(1n));
            console.log([...new Set("a🪐aa")].join(""));
            const x = {}, y = {};
            const w = new WeakMap([[x,"ok"]]);
            const ws = new WeakSet([x]);
            console.log(w.get(x), w.has(y), ws.has(x), ws.delete(x));
            w.set(y,y);
            console.log(w.get(y) === y, w.delete(y));
            try { ws.add(1); } catch (e) { console.log(e.name); }
            const nums = new Set<number>();
            for (let i=0;i<100;i++) {
                const ref = {};
                if (ws.has(ref)) throw new Error("stale");
                ws.add(ref);
                nums.add(i);
            }
            for (const n of nums) if (n < 99) nums.delete(n);
            nums.add(101);
            console.log([...nums].join());
        }
        run();
    """
    want = ('{"ids":[1,2,3]}\n2,10,z,a\n3 5 false true\na 5\nc 7\nc 7\nd 9\na\nd true\n'
            '6,10\n0 undefined\n5 true true\na🪐\nok false true true\ntrue true\nTypeError\n99,101\n')
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "collections"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_async_flows():
    with tempfile.TemporaryDirectory() as tmp:
        source, binary = Path(tmp) / "async.ts", Path(tmp) / "async"
        (Path(tmp) / "part.ts").write_text("export const answer = 42;")
        source.write_text("""
            async function add(x: any) { return await x + 1; }
            const go = async (x = 2) => await add(x);
            const v = new Promise((resolve, reject) => {resolve(4); reject(7);});
            console.log(JSON.stringify(await Promise.all([v, go(), add(4)])));
            add(9).then(n => console.log(n));
            new Promise((resolve, reject) => {throw new Error("failed");})
                .catch(e => console.log(e.message)).finally(() => console.log("clean"));
            const next = new Promise(resolve => queueMicrotask(() => resolve(12)));
            console.log(await next);
            function f(x: any) {
                try { if (x) return 8; throw new Error("bad"); }
                finally { console.log("done"); }
            }
            try { console.log(f(true)); f(false); }
            catch(e) { console.log(e.message); }
            finally { console.log("end"); }
            let count = 0;
            const box: any = {};
            box.key ??= ++count;
            box.key ??= ++count;
            console.log(box.key, count);
            const part = await import("./part.js");
            console.log(part.answer);
            const other = "./absent.js";
            try { await import(other); } catch (err) { console.log(err.code); }
        """)
        want = ("[4,3,5]\n10\nfailed\nclean\n12\ndone\n8\ndone\nbad\nend\n"
                "1 1\n42\nERR_MODULE_NOT_FOUND\n")
        run(source, stdout=want)
        run("--exe", "-o", binary, source)
        run(program=binary, stdout=want)


def test_deno_cli():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        src, exe, path = root / "main.ts", root / "read", root / "input.txt"
        path.write_text("東京", encoding="utf-8")
        src.write_text("""
            console.log(Deno.args.length);
            for (const path of Deno.args) {
                try { console.log(await Deno.readTextFile(path)); }
                catch (e) { console.log(e.code); }
            }
        """)
        run(src, stdout="0\n")
        run(src, path, root / "missing", stdout="2\n東京\nENOENT\n")
        run("--exe", "-o", exe, src)
        run(path, root / "missing", program=exe, stdout="2\n東京\nENOENT\n")


def test_process_args():
    run("--lang=ts", "-e", """
        function platform(value: NodeJS.Platform): boolean { return value === "darwin"; }
        console.log(platform("darwin"), platform("linux"));
    """, stdout="true false\n")
    run("--lang=ts", "-e", """
        process.on("exit", (code) => console.log(code, process.exitCode));
        queueMicrotask(() => console.log("late"));
        process.exit(3);
        console.log("unreachable");
    """, stdout="3 3\n", expected=3)
    run("--lang=ts", "-e", "process.exitCode = 4; process.exit()", expected=4)
    run("--lang=ts", "-e", 'process.on("exit", () => process.exit(5)); process.exit(2)', expected=5)
    run("--lang=ts", "-e", """
        function read(env: NodeJS.ProcessEnv, key: string): any { return env[key]; }
        console.log(read({NODE_ENV: "test"}, "NODE_ENV"), read({}, "missing"));
    """, stdout="test undefined\n")
    run("--lang=ts", "-e", "function f(x: NodeJS.Missing): void {}", expected=1,
        error="unsupported NodeJS type")
    with tempfile.TemporaryDirectory() as tmp:
        source, binary = Path(tmp) / "args.ts", Path(tmp) / "args"
        source.write_text("""
            console.log(process.argv.slice(2).join(","), typeof process.platform, typeof process.env.PATH);
            process.exitCode = 7;
            process.on("exit", (code) => console.log(code));
            queueMicrotask(() => console.log("task"));
        """)
        want = "foo,bar string string\ntask\n7\n"
        run(source, "foo", "bar", stdout=want, expected=7)
        run(source, "--version", "bar", stdout=want.replace("foo", "--version"), expected=7)
        run("--exe", "--gc-functions", "-o", binary, source)
        run("foo", "bar", program=binary, stdout=want, expected=7)


def test_js_file_modules():
    run("--lang=ts", "-e", """
        import fs from "node:fs";
        import {stat} from "node:fs/promises";
        import {EventEmitter} from "node:events";
        const dir=fs.mkdtempSync("/tmp/cfabric-files-");
        const path=dir+"/input";
        fs.writeFileSync(path, "abcd");
        const fd=fs.openSync(path,"r");
        const data=Buffer.alloc(2);
        console.log(fs.readSync(fd,data,{position:1,length:2}),data.toString());
        fs.closeSync(fd);
        fs.mkdirSync(dir+"/a/b",{recursive:true});
        const dest=dir+"/a/b/dest";
        const out=fs.createWriteStream(dest);
        out.on("finish",()=>console.log("done"));
        fs.createReadStream(path).pipe(out);
        console.log(fs.readFileSync(dest,"utf8"),(await stat(dest)).size);
        fs.rmSync(dir,{recursive:true});
        console.log(fs.existsSync(dir));
    """, stdout="2 bc\ndone\nabcd 4\nfalse\n")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        (path / "before.js").write_text("""
            class Before {
                value() { const Later = require('./later'); return new Later().read(); }
            }
            module.exports = Before;
        """)
        (path / "later.js").write_text("""
            const Before = require('./before');
            class Later extends Before { read() { return 45; } }
            module.exports = Later;
        """)
        (path / "main.ts").write_text("""
            import Before from "./before.js";
            console.log(new Before().value());
        """)
        run(path / "main.ts", stdout="45\n")


def test_dynamic_classes():
    run("--lang=ts", "-e", """
        class A {
          value=2;
          constructor(x:any){this.value=x;}
          times(n:any){return this.value*n;}
          get twice(){return this.value*2;}
        }
        function dynamic(ctor:any){const a=new ctor(6);console.log(a["times"](8),a.twice,a instanceof ctor);}
        dynamic(A);
        const obj={get x(){return 2;}, foo(n){return this.x*n;}};
        console.log(obj.foo(5));
    """, stdout="48 12 true\n10\n")


def test_views_dates():
    run("--lang=ts", "-e", """
        const bytes = new Uint8Array(16);
        const view = new DataView(bytes.buffer, 1, 15);
        view.setUint32(0, 0x12345678);
        view.setFloat64(4, -5.25);
        bytes[0] = 2;
        bytes.set([3,4], 13);
        console.log(view.getUint16(0),view.getUint16(0,true),view.getFloat64(4),bytes[0],bytes[14]);
        console.log(bytes instanceof Uint8Array, view instanceof DataView, bytes.buffer instanceof ArrayBuffer, ArrayBuffer.isView(bytes));
        console.log(Buffer.from([128,0,0,0,0,0,0,1]).readBigUInt64BE(0));
        console.log(new Date(-1).toISOString(), new Date("1970-01-02T00:00:00.123Z").getTime(),new Date() instanceof Date);
    """, stdout="4660 13330 -5.25 2 4\ntrue true true true\n9223372036854775809\n"
                "1969-12-31T23:59:59.999Z 86400123 true\n")


def test_mixed_comparisons():
    run("--lang=ts", "-e", """
        const a: any = [1], b: any = 2, c: any = [3, 4], text: any = "10";
        console.log(a < b, b < c, c < b, b < text, Number(a), isFinite(c));
        console.log(["10"] < ["2"], [] >= 0, [null] < 1);
    """, stdout="true false false true 1 false\ntrue true true\n")


def test_array_text():
    run("--lang=ts", "-e", """
        const a:any = [1];
        a.push(a);
        a.push([2, null, 3]);
        console.log(String(a), a.join(":"));
        console.log(String([["x"], ["y", "z"]]));
    """, stdout="1,,2,,3 1::2,,3\nx,y,z\n")


def test_global_functions():
    run("--lang=ts", "-e", """
        function local(Promise: number) { return typeof Promise; }
        console.log(typeof Promise, typeof JSON, typeof Number, typeof Math, local(1));
    """, stdout="function object function object number\n")
    run("--lang=ts", "-e", """
        const finite = isFinite;
        console.log(finite("42"), isFinite(null), isFinite(true), Number.isFinite("42"));
        console.log(isFinite(), isFinite(NaN), isFinite(Infinity), isFinite(-Infinity));
    """, stdout="true true true false\nfalse false false false\n")
    run("--lang=ts", "-e", """
        console.log(String(123), Boolean(1), isNaN("x"), parseInt("0xf"), parseFloat("4.25px"));
        console.log(String.fromCharCode(65,66), btoa("abc"), atob("YWJj"), new Array(3).join("-"));
        console.log(Math.floor(-2.2), Math.abs(-5), Array.isArray(new Array(2)));
        console.log(typeof Object.defineProperty, Symbol() !== Symbol());
        const fn = Object.assign;
        console.log(fn({}, {test: 42}).test);
    """, stdout="123 true true 15 4.25\nAB YWJj abc --\n-3 5 true\nfunction true\n42\n")
    with tempfile.TemporaryDirectory() as tmp:
        js = Path(tmp) / "host.js"
        js.write_text("""
            function f(enabled) { if (enabled) return new missing.Type(); return 2; }
            console.log(f(false));
            try { f(true); } catch (e) { console.log(e.name); }
        """)
        run("--lang=ts", js, stdout="2\nReferenceError\n")


def test_nested_bindings():
    for no_opt in (False, True):
        run("--lang=ts", "-e", """
            function walk(n: number, v: { visit(n: number): void }) { v.visit(n); }
            function run(n: number) {
                let total = 0;
                walk(n, {visit(x) { total += x; }});
                const matches = (x: number) => {
                    let found = false;
                    walk(x, {visit(y) { if (y === n) found = true; }});
                    return found;
                };
                console.log(total, matches(n), matches(n+1));
            }
            run(4);
        """, stdout="4 true false\n", no_opt=no_opt)
    with tempfile.TemporaryDirectory() as tmp:
        js = Path(tmp) / "nested.js"
        js.write_text("""
            function run(flag) {
                function odd(n) { return n ? even(n - 1) : false; }
                function even(n) { return n ? odd(n - 1) : true; }
                if (flag) { var tmp = 4; }
                var i = 0, k, obj = {a:1, b:2, c:3}, out = [];
                delete obj.b;
                for (k in obj) out.push(k, ++obj[k]);
                do { ++i; if (i < 3) continue; --tmp; } while (i < 4);
                [tmp, i] = [i, tmp];
                console.log(odd(3), tmp, i, JSON.stringify(out), null == undefined, 0 != "0");
            }
            run(true);
        """)
        run("--lang=ts", js, stdout='true 4 2 ["a",2,"c",4] true false\n')
    run("--lang=ts", "-e", """
        function main(): void {
            const [first, ,third] = [1,2,3];
            const list = [{path:"a", name:"b"}];
            for (const {path:p, name} of list) console.log(p,name);
            list.forEach(({path:x}) => console.log(x,first,third));
        }
    """, stdout="a b\na 1 3\n")


def test_native_batches():
    with tempfile.TemporaryDirectory() as tmp:
        source, binary = Path(tmp) / "many.ts", Path(tmp) / "many"
        # Force more than 1 MiB between the first function and the end
        # of the JIT unit. The omitted slice bound needs an FP literal.
        steps = "x = x + 1;" * 18
        source.write_text("function tail(a: any) { return a.slice(2).join(); }\n" + "".join(
            f"function step{i}(x: number): number {{ {steps} return x; }}\n"
            for i in range(830)
        ) + "const shared = [1];\n" + "shared[0] += 1;\n" * 4450 +
            "console.log(step0(step415(step829(0))), shared[0], tail([1,2,3]));")
        run(source, stdout="54 4451 3\n")
        run("--gc-functions", "--exe", "-o", binary, source)
        run(program=binary, stdout="54 4451 3\n")


def test_compiled_regexp():
    inline = r"""
        function valid(s: string): boolean { return /^(ab|cd)+\d+$/i.test(s); }
        function digits(s: string): boolean { return new RegExp("^\\d+$").test(s); }
        function stored(s: string): boolean { const re = /ab+c/; return re.test(s); }
    """
    for arch in ("arm64", "x64"):
        ir = subprocess.check_output(
            [COMPILER, "--arch=" + arch, "--netlist", "--emit-only", "--lang=ts", "-e", inline],
            stderr=subprocess.STDOUT, text=True, timeout=10)
        assert ir.count("extern=__cf_ts_regexp_test") == 2, ir
        assert ir.count("extern=__cf_ts_regexp_compiled") == 1, ir
        assert ir.count("extern=__cf_ts_regexp_object_test") == 1, ir
        assert "extern=__cf_ts_regexp_method" not in ir and "extern=__cf_ts_any_array" not in ir, ir
    source = inline + r"""
        console.log(valid("ABcd7"), valid("cd"), valid("ab3\n"), digits("123"), digits("a"));
        console.log(stored("ab"), stored("xxabc"), stored("aba"), stored("abbbc"), /ab+c/.test(...["abc"]));
        console.log(/foo/.test("afoot"), /^foo/.test("xfoo"), /foo$/.test("xfoo"), /^foo$/.test("foo\n"));
        console.log(/^$/.test(""), /a*/.test(""), /a*$/.test("xx"), /^(ab)?$/.test("aba"));
        console.log(/^a.b$/.test("a\0b"), /^.$/.test("\r"), /[^a-z]/.test("\0"), /\S/.test("\0"));
        console.log(/a\/b/.test("a/b"), /a\$/.test("a$"), /\s+z/.test("\tz"), /\d+/.test(123));
        console.log(/undefined/.test(), /null/.test(null), /true/.test(true), /ab/.test("a" + "b"));
        const rx = /([a-z]+)(\d+)/i;
        const copy = rx;
        rx.lastIndex = 42;
        console.log(copy.test("!Ab12"), rx.test("!"), rx.source, rx.flags, rx.lastIndex, rx.exec("!Ab12")[2]);
        console.log("!Ab12".replace(rx, "$2"), "foo34".search(rx));
        console.log(new RegExp("^a\\d+$","i").test("A2"), RegExp("a\\sb").test("a b"));
        console.log(/a.+z/.test("a😃z"), /z+/.test("😃z"), /é/.test("é"), /a{2}/.test("aa"), /(?=a)a/.test("a"));
        const g = /a/g, y = /b/y;
        console.log(g.test("aa"), g.lastIndex, g.test("aa"), g.lastIndex, g.test("aa"), g.lastIndex);
        y.lastIndex = 1;
        console.log(y.test("ab"), y.lastIndex, y.test("ab"), y.lastIndex);
        let times = 0;
        function bump(): string { times++; return "yes"; }
        console.log(/yes/.test(bump(), bump()), times);
        try { const bad = /x/ii; } catch (e) { console.log(e.name); }
    """
    want = ("true false false true false\nfalse true false true true\ntrue false true false\ntrue true true false\n"
            "true false true true\ntrue true true true\ntrue true true true\n"
            "true false ([a-z]+)(\\d+) i 42 12\n!12 0\ntrue true\ntrue true true true true\n"
            "true 1 true 2 false 0\ntrue 2 false 0\ntrue 2\nSyntaxError\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "compiled-regexp"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_regexp():
    source = r"""
        function count(input: string): number {
            let n = 0;
            while (n < input.length) {
                const ch = input[n];
                if (/[a-zA-Z0-9._\/$:-]/.test(ch)) n++;
                else break;
            }
            return n;
        }
        const matches = (s: string) => s.length > 0 && /[0-9._"'}]/.test(s);
        console.log(count("Ab9._/$:-!"), matches("9"), matches("}"), matches("a"));
        const x = 8;
        console.log(x! / 2 / 2, !/[0-9._]/.test("A"));
        const r = /([a-z]+)(\d+)/gi;
        const m = r.exec("🪐 FoO123");
        console.log(m[0],m[1],m[2],m.index,r.lastIndex);
        console.log(r.test("x1"),r.lastIndex);
        const C = RegExp;
        console.log(new C('\u{1d306}','u').exec('𝌆')[0].length);
        console.log(new RegExp("[\\u{10000}-\\u{10ffff}]","u").test("🪐"));
        console.log("foo.bar.baz".split(".").join());
        console.log("abc".split("").join());
        console.log("testABC123".replace(/([a-z]+)(\d+)/i,"$2-$1"));
        console.log("a1b2".replace(/\d/g, c=>c+c));
        console.log("Apple App".match(/App/g).join());
        console.log("yea!".search(/[!]/));
        console.log("APP".replace("P","e"));
        console.log("hiho".lastIndexOf("h"));
        console.log("hey".substring(2,0));
        console.log("hi".startsWith("h"),"hi".endsWith("i"));
        console.log("hello".charCodeAt(1));
        console.log([1].concat([2],3,[4]).join());
        try { const invalid = new RegExp("("); } catch (e) { console.log(e.name); }
    """
    want = ("9 true true false\n2 true\n"
            "FoO123 FoO 123 3 9\nfalse 0\n2\ntrue\nfoo,bar,baz\na,b,c\n123-testABC\na11b22\n"
            "App,App\n3\nAeP\n2\nhe\ntrue true\n101\n1,2,3,4\nSyntaxError\n")
    run("--parse-only", "--lang=ts", "-e", source)
    run("--lang=ts", "-e", "if (/[0-9._]) {}", expected=1, error="unterminated regular expression")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "regexp"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_js_descriptors():
    run("--lang=ts", "-e", """
        try { throw new Error("bad"); }
        catch (e) { console.log(e instanceof Error, e.message, e instanceof TypeError); }
        const err = new RangeError("bad");
        err.name = "renamed";
        console.log(err instanceof RangeError, err instanceof Error, err instanceof TypeError);
        console.log({name: "Error", message: "bad"} instanceof Error);
    """, stdout="true bad false\ntrue true false\nfalse\n")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "error.js").write_text("""
            function Fault(message) { this.message = message; this.count = arguments.length; }
            Fault.prototype = Object.create(Error.prototype, {name:{value:Fault.name}});
            Object.defineProperties(Fault.prototype, {
                code:{get:function(){return this.message.length;}},
                text:{set:function(s){this.message = s;}}
            });
            exports.Fault = Fault;
        """)
        src = root / "example.ts"
        src.write_text("""
            import {Fault} from "./error.js";
            const err = new Fault("hello", 2);
            console.log(err.name, err.code, err.count, err instanceof Fault, err instanceof Error);
            err.text = "done";
            console.log(err.code, "code" in err, Object.keys(err).join());
            Object.defineProperty(err, "label", {get:function(){return this.message;}, enumerable:true});
            console.log(JSON.stringify(err));
            console.log(Object.getOwnPropertyDescriptor(Fault.prototype,"name").enumerable);
        """)
        want = 'Fault 5 2 true true\n4 true message,count\n{"message":"done","count":2,"label":"done"}\nfalse\n'
        for no_opt in (False, True):
            run(src, stdout=want, no_opt=no_opt)
        exe = root / "descriptors"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)


def test_callback_receivers():
    source = """
        function pick(list,predicate,ac=undefined) {
            if(ac === undefined) ac = Array.prototype;
            if (list && typeof ac.find === 'function') return ac.find.call(list, predicate);
        }
        console.log(pick([3,5],x=>x>4));
        const like = {"0":6,"1":9,length:2};
        console.log(Array.prototype.filter.call(like,(x,i,a)=>a===like && x>7).join());
        console.log(Array.prototype.map.apply([5,6],[x=>x+5]).join());
        console.log(Object.prototype.hasOwnProperty.call(like,1));
        const oc = Object;
        console.log(oc.isFrozen(oc.freeze({})));
        function sum(a,b){return a+b;}
        console.log(sum.call(null,2,3));
        for(const k in {a:1,b:2}) console.log(k);
        try { throw new TypeError("test"); } catch (e) {console.log(e.name,e.message);}
        console.log("Abc".toLowerCase(), "Abc".toUpperCase());
    """
    want = "5\n9\n10,11\ntrue\ntrue\n5\na\nb\nTypeError test\nabc ABC\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "prototype"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_named_expressions():
    source = """const rec = 40;
const fn = function rec(n: number) { return n ? n * rec(n-1) : 1; };
console.log(fn(4), fn.name, rec);
const same = function inner() { return inner; };
console.log(same() === same);
const shadow = function x(x: number) { return x; };
console.log(shadow(7));
function make(offset: number) {
    return function inner(n: number) { return n ? inner(n-1) + 1 : offset; };
}
console.log(make(5)(2), make(10)(3));
console.log((function self(){ return self; })().name);
"""
    expected = "24 rec 40\ntrue\n7\n7 13\nself\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=expected, no_opt=no_opt)


def test_native_callbacks():
    source = """
        export function sum(n: number): number {
            const f = () => 1;
            let s = 0;
            for (let i = 0; i < n; i++) { s += i; }
            return s;
        }
    """
    result = subprocess.run([COMPILER, "--emit-only", "--netlist", "--lang=ts", "-e", source],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result
    assert "__cf_ts_item" not in result.stderr and "__cf_ts_any_expect_number" not in result.stderr, result
    for no_opt in (False, True):
        run("--lang=ts", "-e", source + """
            function shared(n: number) {
                let ready = false;
                let count = 0;
                const read = () => n;
                const bump = () => { count++; ready = true; };
                let other = 1;
                const obj = { inc() { other++; } };
                n++;
                bump();
                obj.inc();
                console.log(ready, read(), n, count, other);
            }
            shared(sum(4));
        """, stdout="true 7 7 1 2\n", no_opt=no_opt)
    source = """
        import {EventEmitter} from "node:events";
        class Driver {
            events: EventEmitter;
            constructor() { this.events = new EventEmitter(); }
            notify(s: string) { this.events.emit("msg", s); }
        }
        function named(s: string) { console.log(s); }
        function run() {
            const driver = new Driver();
            let count = 0;
            const onMsg = (msg: string) => { count++; console.log("msg", msg); };
            driver.events.on("msg", onMsg).once("msg", named);
            console.log(driver.events.listeners("msg")[1] === named);
            driver.notify("one");
            driver.notify("two");
            driver.events.off("msg", onMsg);
            console.log(count);
            console.log(driver.events.emit("msg"));
            const list = [3, 1, 2, 10];
            console.log(list.filter(x => x > 1).map((x,i) => x+i).join());
            console.log(list.some(x => { count++; return x === 1; }));
            console.log(count);
            console.log(list.sort((x,y) => x-y) === list);
            console.log(list.join());
            console.log(list.toSorted().join());
            console.log(list.reduce((v,n) => v+n, 0));
            try { list.forEach(x => { throw "stop"; }); } catch(e) { console.log(e); }
        }
        run();
    """
    want = "true\nmsg one\none\nmsg two\n2\nfalse\n3,3,12\ntrue\n4\ntrue\n1,2,3,10\n1,10,2,3\n16\nstop\n"
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "events"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", """
        const Events = require("events");
        class Bus extends Events {}
        const bus = new Bus();
        function tail() { console.log("tail"); }
        bus.on("x", tail).prependOnceListener("x", function() {
            this.removeListener("x", tail);
            console.log(this.emit("x"));
        });
        console.log(bus.emit("x"));
        console.log(bus.listenerCount("x"));
        try { bus.emit("error", "bad"); } catch (e) { console.log(e); }
    """, stdout="false\ntail\ntrue\n0\nbad\n")


def test_string_words():
    # Strings are compared a word of four units at a time, so whatever builds
    # one must leave zeros after its text. Dirty the allocation pools first.
    source = r'''
        import path from "node:path";
        let dirt = "";
        for (let i = 0; i < 400; i++) dirt = ("~~~~~~~~~~~~~~~~~~~~~~~~" + i).slice(0, i % 24) + "~";
        const same = (a: any, b: string): void => {
            const o: any = {}; o[b] = 1;
            console.log(a === b, b === a, o[a] === 1, a === b + "x", a.slice(0, -1) === b.slice(0, b.length - 1));
        };
        same(path.join("a", ".", "b"), "a/b");
        same(path.normalize("x/./y/../zz/"), "x/zz/");
        same(path.relative("/a/b/c", "/a/d"), "../../d");
        same((255n).toString(16), "ff");
        same((-123456789n).toString(), "-123456789");
        same(atob("aGk="), "hi");
        same(btoa("hey you"), "aGV5IHlvdQ==");
        same(Buffer.from("h\u00e9llo").toString(), "h\u00e9llo");
        same(["ab", "cd"].join("-"), "ab-cd");
        same("ABCDEFGHI".toLowerCase(), "abcdefghi");
        same("  pad ".trim(), "pad");
        same("ab".repeat(5), "ababababab");
        same("a-b-c-d-e".replace("b", "xyz"), "a-xyz-c-d-e");
        same("v" + 12.5 + true, "v12.5true");
        same(JSON.parse('"te\\u0073t\\n!"'), "test\n!");
        const text: string = "abcd\0";
        console.log(text === "abcd", text === "abcd\0", "abc" + "\0" === "abc", "" === "\0");
        const kind = (e: any): number => {
            switch (e) { case "": return 1; case "abcd": return 2; case "abcde": return 3;
                         case "abcdefghi": return 4; case 5: return 5; default: return 0; }
        };
        console.log(kind(""), kind("abcd"), kind("abcde"), kind("abcdefghi"), kind(5), kind("abc"), kind(null), kind("abcd\0"));
        console.log(0.1 + 0.2, 19.99, 1e-7, 0.000001, 123456.789, -0.5, 1 / 3, 5e-324, 2.2250738585072014e-308, 1.005, 100.1);
        console.log(JSON.stringify(JSON.parse("[19.99,0.1,1234567.891,-3.14159,0.30000000000000004,1.7976931348623157e308]")));
        const hay = "abcabcabd\u6f22xyz";
        console.log(hay.indexOf("abd"), hay.indexOf("abcabd"), hay.indexOf("z"), hay.indexOf("zz"), hay.indexOf("\u6f22x"), hay.indexOf("abc", 1));
    '''
    want = "true true true false true\n" * 15 + (
        "false true false false\n1 2 3 4 5 0 0 0\n"
        "0.30000000000000004 19.99 1e-7 0.000001 123456.789 -0.5 0.3333333333333333 5e-324 "
        "2.2250738585072014e-308 1.005 100.1\n"
        "[19.99,0.1,1234567.891,-3.14159,0.30000000000000004,1.7976931348623157e+308]\n6 3 12 -1 9 3\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_borrowed_compares_and_remainders():
    # Comparing a local borrows it, unless the other operand reassigns it.
    # Remainders by a constant are inline for exact non-negative integers.
    source = r'''
        const vals: number[] = [0, -0, 1, -1, 5, 6, 7, -6, -7, 0.5, -0.5, 6.5, 1e15, 9007199254740991, 9007199254740992, 1e300, -1e300, 1 / 0, -1 / 0, 0 / 0, 5e-324, 4294967296, 2147483648, -2147483648, 123456789012345];
        const f = (x: number): string => Object.is(x, -0) ? "-0" : String(x);
        for (let i = 0; i < vals.length; i++) {
          const x = vals[i];
          console.log(f(x % 6), f(x % 1), f(x % 2), f(x % 1000), f(x % 2147483647), f(x % 9007199254740991), f(x % 2.5), f(x % -3), f(x % 0), f(x % 1e300));
        }
        let s: string = "a"; let n = 0;
        function same(a: string, b: string): boolean { return a === b; }
        for (let i = 0; i < 1000; i++) { s = s === "ab" ? "a" + String(i % 3) : "ab"; if (s === (s = "a" + String(i % 2))) n++; if (same(s, "a1")) n += 2; if (s !== s) n = -1; }
        console.log(s, n);
        let e: any = "x"; let m = 0;
        for (let i = 0; i < 100; i++) { if (e === "x") { e = i; m++; } else if (e !== "y") { e = i % 2 ? "x" : "y" + i; } else e = "x"; }
        console.log(m, e);
    '''
    want = """\
0 0 0 0 0 0 0 0 NaN 0
-0 -0 -0 -0 -0 -0 -0 -0 NaN -0
1 0 1 1 1 1 1 1 NaN 1
-1 -0 -1 -1 -1 -1 -1 -1 NaN -1
5 0 1 5 5 5 0 2 NaN 5
0 0 0 6 6 6 1 0 NaN 6
1 0 1 7 7 7 2 1 NaN 7
-0 -0 -0 -6 -6 -6 -1 -0 NaN -6
-1 -0 -1 -7 -7 -7 -2 -1 NaN -7
0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5 NaN 0.5
-0.5 -0.5 -0.5 -0.5 -0.5 -0.5 -0.5 -0.5 NaN -0.5
0.5 0.5 0.5 6.5 6.5 6.5 1.5 0.5 NaN 6.5
4 0 0 0 617454333 1000000000000000 0 1 NaN 1000000000000000
1 0 1 991 4194303 0 1 1 NaN 9007199254740991
2 0 0 992 4194304 1 2 2 NaN 9007199254740992
0 0 0 160 260391960 3630557584031773 0 0 NaN 0
-0 -0 -0 -160 -260391960 -3630557584031773 -0 -0 NaN -0
NaN NaN NaN NaN NaN NaN NaN NaN NaN NaN
NaN NaN NaN NaN NaN NaN NaN NaN NaN NaN
NaN NaN NaN NaN NaN NaN NaN NaN NaN NaN
5e-324 5e-324 5e-324 5e-324 5e-324 5e-324 5e-324 5e-324 NaN 5e-324
4 0 0 296 2 4294967296 1 1 NaN 4294967296
2 0 0 648 1 2147483648 0.5 2 NaN 2147483648
-2 -0 -0 -648 -1 -2147483648 -0.5 -2 NaN -2147483648
3 0 1 345 101629962 123456789012345 0 0 NaN 123456789012345
a1 1000
50 x
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_borrowed_elements():
    # A boxed element used at once is read inside its array without taking a
    # reference: aliasing, layout changes and getters must not notice.
    source = r'''
        const txt = (v: any): string => v === undefined ? "undef" : v === null ? "null" : typeof v === "string" ? v : JSON.stringify(v);
        const gs: any[] = ["a", "bb", 3, true, null, undefined, { x: 1, y: "why" }, [1, 2, "three"], 2.5, ""];
        function each(a: any[]): void {
            const idx: number[] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, -1, -0, 0.5, 4294967296, 0 / 0, 1 / 0];
            for (let k = 0; k < idx.length; k++) {
                const i = idx[k];
                console.log(k, a[i] === "a", a[i] !== "bb", "" === a[i], gs[i] === "a", gs[i] !== "", a[i] ? "T" : "F", gs[i] ? "T" : "F", txt(a[i]));
            }
        }
        each(gs);
        // packed numbers and booleans, and conversion between the layouts
        const nums: any = [1, 2, 3], flags: any = [true, false];
        console.log(nums[1] === "2", nums[1] ? 1 : 0, flags[1] ? 1 : 0, nums[7] ? 1 : 0); nums.push("4"); console.log(nums[3] === "4", nums[0] === "1", nums[1] * 2);
        // chains
        const objs: any[] = []; for (let i = 0; i < 6; i++) objs.push({ id: i * 1.5, name: "n" + i, tags: ["t" + i, i], in: { deep: [i, [i + 1]] } });
        function chains(o: any[]): number {
            let t = 0, j = 0;
            for (let i = 0; i < o.length; i++) {
                t += o[i].id; t += o[i].tags[1]; t -= o[i].in.deep[0]; t += o[i].in.deep[1][0]; t += o[i].tags.length + objs[i].tags.length;
                if (o[i].tags[0] === "t3" && objs[i].name === "n3") t += 1000;
                t += 2 * o[i].id - o[i].id / 4;
            }
            while (j < o.length) t += o[j++].id;
            let k = 0; const m: number[][] = [[1, 2], [3, 4], [5, 6]];
            t += m[k++][k] * 100; t += m[k][k = 1] * 10; t += m[(m[2] = [7, 8], 2)][0];
            return t;
        }
        console.log(chains(objs));
        // the array, an element or the variable changes while an element is in use
        let g: any = [["p", "q"], "r"];
        function swap(): number { g = [["P", "Q"], "R"]; const junk: any[] = []; for (let i = 0; i < 40; i++) junk.push(["j" + i, "k"]); return 1; }
        console.log(g[0][swap()], g[0][0]);
        console.log(g[1] === (g[1] = "new"), g[1]);
        const row: any[] = [["one", "two"]];
        console.log(row[0][(row[0] = ["ONE", "TWO"], row.length = 0, 1)], row.length);
        function cut(a: any[]): number { a.length = 0; for (let i = 0; i < 40; i++) a.push({ v: i }); return 0; }
        const vs: any[] = [{ v: "first" }]; console.log(vs[0].v + vs[cut(vs)].v);
        // strings and typed targets
        const words: string[] = ["alpha", "beta", "gamma"];
        function len(s: string): number { return s.length; }
        let total = 0; for (let i = 0; i < 9; i++) total += len(words[i % 3]) + words[i % 3].length;
        const w: string = words[1]; words[1] = "changed"; console.log(total, w, words[1]);
        const last: string = ["x" + total, "y" + total][1]; console.log(last, ["m" + total, "n"][0] === "m" + total, ["m" + total][0] === "m");
        // numbers against boxed values
        const mix: any[] = [1, 2.5, 0, -3, 0.5];
        for (let i = 0; i < mix.length; i++) console.log(10 - mix[i], mix[i] - 10, 10 * mix[i], 10 / mix[i], mix[i] / 10, 10 % mix[i], 1 + mix[i]);
        const big: any = 5n; try { console.log(2 * big); } catch (e) { console.log("mixed"); }
        console.log(Object.is(-0 * mix[0], -0));
        let s = 0; for (const q of [1, 2.5, 3] as any[]) s += q; console.log(s);
        const buf: any = Buffer.from("abc"), str: any = "héllo"; console.log(buf[1] ? 1 : 0, str[1] === "é", str[9] === "é", buf[0] * 2);
        // Getters that drop the last reference to their receiver.
        let g2: any = [{ get x() { g2 = null; const junk: any[] = []; for (let i = 0; i < 50; i++) junk.push({ x: i, y: "z" + i }); return this.y + junk.length; }, y: "kept" }];
        console.log(g2[0].x, g2);
        let h: any = { get v() { h = { v: "other" }; const j: any[] = []; for (let i = 0; i < 50; i++) j.push({ v: "q" + i }); return this.w + j.length; }, w: "mine" };
        console.log(h.v, h.v);
        function gone(a: any[]): void {
          a.push({ get p() { a.length = 0; const j: any[] = []; for (let i = 0; i < 50; i++) j.push({ p: "q" + i }); return this.q; }, q: "alive" });
          console.log(a[0].p, a.length);
        }
        gone([]);
    '''
    want = """\
0 true true false true true T T a
1 false false false false true T T bb
2 false true false false true T T 3
3 false true false false true T T true
4 false true false false true F F null
5 false true false false true F F undef
6 false true false false true T T {"x":1,"y":"why"}
7 false true false false true T T [1,2,"three"]
8 false true false false true T T 2.5
9 false true true false false F F 
10 false true false false true F F undef
11 false true false false true F F undef
12 true true false true true T T a
13 false true false false true F F undef
14 false true false false true F F undef
15 false true false false true F F undef
16 false true false false true F F undef
false 1 0 0
true false 4
1376.375
q P
false new
two 0
first0
84 beta changed
y84 true false
9 -9 10 10 0.1 0 2
7.5 -7.5 25 4 0.25 0 3.5
10 -10 0 Infinity 0 NaN 1
13 -13 -30 -3.3333333333333335 -0.3 1 -2
9.5 -9.5 5 20 0.05 0 1.5
mixed
true
6.5
1 true false 194
kept50 null
mine50 other
alive 0
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_module_variables():
    templates = """
        type Split<T> = T extends `${infer Head}_${infer Tail}` ? [Head,Tail] : never;
        type Key = `item.${number}`;
        function id<T>(value: T): T { return value; }
        type Id = typeof id<Key>;
        const key: Key = "item.7";
        console.log(id(key));
    """
    run("--parse-only", "--lang=ts", "-e", templates)
    run("--lang=ts", "-e", templates, stdout="item.7\n")
    overload = """
        function read<T>(x: T): T;
        function read(x: string): string;
        function read(x: any): any { return x; }
        console.log(read("item"), read(42));
    """
    run("--parse-only", "--lang=ts", "-e", overload)
    run("--lang=ts", "-e", overload, stdout="item 42\n")
    mapped = """
        type Copy<T> = { -readonly [K in keyof T]-?: T[K] };
        type Result<T> = [T] extends [never] ? string : Copy<T>;
        const x: Result<{readonly id:number}> = {id: 42};
        console.log(x.id);
    """
    run("--parse-only", "--lang=ts", "-e", mapped)
    run("--lang=ts", "-e", mapped, stdout="42\n")
    callbacks = """
        type Identity = <T>(value: T) => T;
        const id: Identity = <T>(value: T) => value;
        const make = (n: number): ((x: number) => number) => (x) => x + n;
        console.log(make(3)(4), id("hi"));
    """
    run("--parse-only", "--lang=ts", "-e", callbacks)
    run("--lang=ts", "-e", callbacks, stdout="7 hi\n")
    run("--lang=ts", "-e", """
        type Block = readonly [id: number, tag?: string];
        type Path = [string, ...string[]];
        const block: Block = [42];
        const path: Path = ["a","b"];
        console.log(block[0], path.join("/"));
    """, stdout="42 a/b\n")
    src = """
        let label!: string;
        function read() {
            let item!: number;
            item = <number>42;
            return {item, label} satisfies {item:number; label:string};
        }
        label = "ok";
        console.log(read().item, read().label, (<const>[1,2])[1]);
    """
    run("--parse-only", "--lang=ts", "-e", src)
    run("--lang=ts", "-e", src, stdout="42 ok 2\n")
    # Module variables live in registers or unboxed memory when they can.
    source = r'''
        // module variables: inferred types, sharing with functions, initialization order
        let n = 1, neg = -2.5, flag = true, s = "s", big = 5n, u: number | undefined, any1: any = 1;
        const c1 = 7, c2 = "c" + c1, c3 = [1, 2], c4 = { a: 1 }, c5 = c1 > 3, c6 = c1 * 2;
        n += 2; n++; n--; neg *= 2; flag = !flag; s += n; s += flag; big += 2n; big++; u = 4; any1 = "now text";
        console.log(n, neg, flag, s, String(big), u, any1, c1, c2, c3.length, c4.a, c5, c6);
        // becomes something else than it started as
        let mut = 0; const src: any = JSON.parse('["text", null, 3, true]');
        mut = src[0]; console.log(mut, typeof mut); mut = src[1]; console.log(mut); mut = src[2]; console.log(mut + 1);
        let mut2 = true; mut2 = src[0]; console.log(mut2);
        let mut3 = "x"; mut3 = src[1]; console.log(mut3);
        let viaFn = 0; function setIt(v: any): void { viaFn = v; } setIt("str"); console.log(viaFn); setIt(4); console.log(viaFn + 1);
        // shared with functions and closures
        let hits = 0, on = false, total: number = 0;
        function hit(k: number): number { hits++; total += k; on = !on; return hits; }
        for (let i = 0; i < 5; i++) hit(i); console.log(hits, total, on, hit(1) + hits);
        let inArrow = 0; const add = (k: number): number => { inArrow += k; return inArrow; }; add(2); inArrow++; add(3); console.log(inArrow);
        let inMethod = 0; const holder = { go() { inMethod++; return inMethod; } }; holder.go(); inMethod += 10; console.log(holder.go(), inMethod);
        let cbSum = 0; [1, 2, 3].forEach((x: number) => { cbSum += x; }); console.log(cbSum);
        class K { static made = 0; v: number; constructor() { K.made++; made++; this.v = made; } }
        let made = 0; new K(); new K(); console.log(made, K.made);
        // read or written too early
        function early(): number { return late; } function earlyWrite(): void { late2 = 5; } function earlyFlag(): boolean { return lateFlag; }
        let late = 3, lateFlag = true; console.log(early(), earlyFlag());
        let late2 = 1; earlyWrite(); console.log(late2);
        // shadowing, blocks, loops, NaN and -0
        let i = 100; for (let i = 0; i < 2; i++) { const n = i * 10; console.log(n); } console.log(i, n);
        { let s = 5; s++; console.log(s); } console.log(s);
        let nan = 0; nan = nan / 0; console.log(nan, Object.is(-0 * c1, -0)); function readNan(): number { return nan2; } let nan2 = 0; nan2 = 0 / nan2; console.log(readNan());
        let arr: string[] = ["a", "b"], cur = arr; arr = ["c"]; console.log(cur.length, arr[0], cur[1], cur === arr);
        let w = 3; while (w--) { if (w === 1) continue; console.log("w", w); } let sw = 2; switch (sw) { case 2: sw = 9; break; } console.log(sw);
        const nums: number[] = [1, 2, 3]; console.log(nums[7]); let sum = 0; for (const x of nums) sum += x; for (let k = 0; k < nums.length; k++) sum += nums[k]; console.log(sum);
        let obj = { k: 1 }; const same = obj; obj.k++; obj = { k: 50 }; console.log(same.k, obj.k); let und; console.log(und); und = 5; console.log(und);
        try { let t = 1; hits = 0; throw new Error("x" + t); } catch (e: any) { sum = 1; console.log(e.message, sum, hits); } finally { sum++; } console.log(sum);
    '''
    want = """\
3 -5 false s3false 8 4 now text 7 c7 2 1 true 14
text string
null
4
text
null
str
5
5 10 true 12
6
12 12
6
2 2
3 true
5
0
10
100 3
6
s3false
NaN true
NaN
2 c b false
w 2
w 0
9
undefined
12
2 50
undefined
5
x1 1 0
2
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_computed_property_sites():
    # More shapes than cache entries, reordered fields, and a getter that
    # re-enters the same read with a different key.
    source = """
        function column(rows: any[], key: string): number {
            let v = 0;
            for (let i = 0; i < rows.length; i++) v += rows[i][key];
            return v;
        }
        function bump(rows: any[]): number {
            let v = 0;
            for (let i = 0; i < rows.length; i++) {
                rows[i].x += 1;
                v += rows[i].x;
            }
            return v;
        }
        function alternating(o: any, n: number): number {
            let key = "x";
            let v = 0;
            for (let i = 0; i < n; i++) {
                v += o[key];
                key = key === "x" ? "y" : "x";
            }
            return v;
        }
        const a = {x: 1, y: 8};
        const rows: any[] = [a, {y: 7, x: 2}, {p: 9, x: 3, y: 6}, {a: 1, b: 2, y: 5, x: 4},
            {x: 5, d: 0, e: 0, f: 0, y: 4}, {a: 0, b: 1, c: 2, y: 3, x: 6},
            {x: 7, u: 1, y: 2}, {f: 2, x: 8, y: 1}, {y: 0, a: 2, x: 9}];
        console.log(column(rows, "x"), column(rows, "y"), bump(rows), bump(rows));
        console.log(column(rows, "x"), alternating(a, 40));
        let calls = 0;
        const g = {get x() { calls++; return column(rows, "y"); }};
        console.log(column([a, g, a, g], "x"), calls);
        console.log(column([Object.create(a), Object.freeze({x: 4}), {x: true}], "x"));
        console.log(column([{}, a], "x"), column(["cat", [1,2]], "length"));
        function heapKey(s: string): number {
            return column(rows, s.slice(1));
        }
        console.log(heapKey("!x"), heapKey("!y"), heapKey("!x"));
        function labels(rows: any[], key: string): string {
            let result = "";
            for (let i = 0; i < rows.length; i++) result += rows[i][key];
            return result;
        }
        const names: any[] = [{x: "a", y: "b"}, {x: "c", y: "d"}];
        console.log(labels(names, "x"), labels(names, "y"));
        const changed: any = {x: 4, y: 1};
        console.log(column([changed], "x"));
        console.log(delete changed.x);
        changed.x = 11;
        console.log(column([changed, changed], "x"));
        Object.defineProperty(changed, "x", {get() { return ++calls; }});
        console.log(column([changed, changed], "x"), calls);
        console.log(column([new Map([["a", 1]])], "size"));
    """
    expected = """45 36 54 63
63 220
78 2
8
NaN 5
63 36 63
ac bd
4
true
22
7 4
1
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, no_opt=no_opt, stdout=expected)
    for arch in ("arm64", "x64"):
        ir = subprocess.check_output(
            [COMPILER, "--arch=" + arch, "--netlist", "--emit-only", "--lang=ts", "-e", source],
            text=True, stderr=subprocess.STDOUT)
        body = ir.split("=== IP Core: column ", 1)[1].split("=== IP Core:", 1)[0]
        assert "extern=__cf_ts_key_field_at" in body
        assert "extern=__cf_ts_string_retain" not in body
        body = ir.split("=== IP Core: bump ", 1)[1].split("=== IP Core:", 1)[0]
        assert "extern=__cf_ts_field_at" in body


def test_property_sites():
    # Reads remember where a property was and borrow what they find: shapes, getters, deletes.
    source = r'''
        // property reads remember where the property was; objects of other shapes must not be confused
        const objs: any[] = [{ a: 1, b: "x" }, { b: "y", a: 2 }, { c: 0, a: 3 }, { a: { valueOf() { return 7; } } }, { get a() { return 9; }, b: "g" }, { b: "none" }, [5, 6], "text", { a: null }, { a: undefined }, { a: "str" }, { a: true }, { a: 5n }];
        function read(o: any): any { return o.a; }
        function kindOf(o: any): string { switch (o.b) { case "x": return "X"; case "y": return "Y"; case "g": return "G"; default: return typeof o.b; } }
        function num(o: any): string { switch (o.a) { case 1: return "one"; case 2: return "two"; case -3: return "neg"; default: return "?"; } }
        for (let r = 0; r < 3; r++) for (let i = 0; i < objs.length; i++) { const v = read(objs[i]); console.log(i, typeof v, v === 2, objs[i].a === 3, objs[i].a === "str", kindOf(objs[i]), num(objs[i]), objs[i].a !== 1, 9 === objs[i].a); }
        const cmp: any[] = [{ n: 1 }, { n: 2.5 }, { n: 0 / 0 }, { n: -1 }]; for (let i = 0; i < 4; i++) console.log((cmp[i].n < 2), (2 >= cmp[i].n), (cmp[i].n > cmp[(i + 1) % 4].n), cmp[i].n * 2, 3 - cmp[i].n);
        // the shape changes at one site
        const o: any = { p: 1, q: 2 }; let seen = ""; for (let i = 0; i < 6; i++) { seen += o.q + ","; if (i === 1) delete o.p; if (i === 2) o.q = "s"; if (i === 3) Object.defineProperty(o, "q", { get() { return "got"; }, configurable: true }); if (i === 4) { delete o.q; o.z = 1; } } console.log(seen);
        const many: any = {}; for (let i = 0; i < 40; i++) many["k" + i] = i; let ms = 0; for (let i = 0; i < 5; i++) { ms += many.k33; many.k33++; if (i === 2) delete many.k5; } console.log(ms, many.k5, many.k39);
        class Base { v = 1; hi() { return "hi" + this.v; } } class Der extends Base { w = 2; } const ds: any[] = [new Base(), new Der()]; for (let i = 0; i < 4; i++) console.log(ds[i % 2].v, ds[i % 2].w, ds[i % 2].hi());
        const mp: any = new Map([["a", 1]]); for (let i = 0; i < 2; i++) console.log(mp.size, mp.a); const err: any = new Error("boom"); for (let i = 0; i < 2; i++) console.log(err.message);
        // getters that change what is being read, in a loop
        const live: any[] = []; for (let i = 0; i < 4; i++) live.push({ id: i, tag: "t" + i, get boom() { live.length = 2; for (let k = 0; k < 30; k++) ({ junk: "j" + k }); return this.tag; } });
        function quiet(s: string): number { if (s === "t3") return 3; return s === "t1" ? 1 : 0; }
        let acc = ""; for (let i = 0; i < 4; i++) { if (live[3 - i]) acc += live[3 - i].boom + quiet(live[0].tag) + ";"; } console.log(acc, live.length);
        let nested = 0; const deep: any[] = [{ l: [{ m: { n: 1 } }, { m: { n: 2 } }] }, { l: [{ m: { n: "3" } }] }]; for (let i = 0; i < deep.length; i++) for (let j = 0; j < deep[i].l.length; j++) nested += Number(deep[i].l[j].m.n) + (deep[i].l[j].m.n === 2 ? 10 : 0); console.log(nested);
        function strs(a: string[]): string { let out = ""; for (let i = 0; i < a.length; i++) { const s = a[i]; a[i] = s + "!"; out += s + a[i] + quiet(a[i]); } return out; } console.log(strs(["t1", "t3", "zz"]));
    '''
    want = """\
0 number false false false X one false false
1 number true false false Y two true false
2 number false true false undefined ? true false
3 object false false false undefined ? true false
4 number false false false G ? true true
5 undefined false false false string ? true false
6 undefined false false false undefined ? true false
7 undefined false false false undefined ? true false
8 object false false false undefined ? true false
9 undefined false false false undefined ? true false
10 string false false true undefined ? true false
11 boolean false false false undefined ? true false
12 bigint false false false undefined ? true false
0 number false false false X one false false
1 number true false false Y two true false
2 number false true false undefined ? true false
3 object false false false undefined ? true false
4 number false false false G ? true true
5 undefined false false false string ? true false
6 undefined false false false undefined ? true false
7 undefined false false false undefined ? true false
8 object false false false undefined ? true false
9 undefined false false false undefined ? true false
10 string false false true undefined ? true false
11 boolean false false false undefined ? true false
12 bigint false false false undefined ? true false
0 number false false false X one false false
1 number true false false Y two true false
2 number false true false undefined ? true false
3 object false false false undefined ? true false
4 number false false false G ? true true
5 undefined false false false string ? true false
6 undefined false false false undefined ? true false
7 undefined false false false undefined ? true false
8 object false false false undefined ? true false
9 undefined false false false undefined ? true false
10 string false false true undefined ? true false
11 boolean false false false undefined ? true false
12 bigint false false false undefined ? true false
true true false 2 2
false false false 5 0.5
false false false NaN NaN
true true false -2 4
2,2,2,s,got,undefined,
175 undefined 39
1 undefined hi1
1 2 hi1
1 undefined hi1
1 2 hi1
1 undefined
1 undefined
boom
boom
t30;t10;t00; 2
16
t1t1!0t3t3!0zzzz!0
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_integer_loops():
    # Integer loop variables stay integers through %, bit operations and calls.
    source = r'''
        // integer loop variables in expressions, with and without calls in the loop
        function id(n: number): number { return n; }
        function show(label: string, v: number): void { console.log(label, v === 0 ? 0 : v, Object.is(v, -0) ? "-0" : ""); }
        function ops(from: number, to: number, step: number): number {
            let h = 0;
            for (let i = from; i < to; i++) {
                const r = i % 7, a = i & 5, o = i | 8, x = i ^ -3, l = i << 30, s = i >> 1, u = i >>> 1, m = -i >>> 28, up = i + 3, dn = i - 9;
                h = (h * 31 + r + a * 3 + o * 5 + x * 7 + l + s + u % 1000 + m + up * 2 + dn / 2) % 1000003; h += id(i) * 0.5;
                if (r === 0 && i <= 0) show("rem", r);
                let q = i + 1; q = q / 2; h += q; let z = i & 3; z += 0.25; h += z;
            }
            for (let i = to; i > from; i -= 2) { h += i % 5; h += id(i % 3); } for (let i = from; i < to; i += step) h += i % 4;
            let k = from; while (k < to) { h += (k % 3) * id(1); k += 3; } return h;
        }
        show("a", ops(-20, 20, 1)); show("b", ops(0, 100, 3)); show("c", ops(2147483600, 2147483660, 7)); show("d", ops(0.5, 9.5, 1.5)); show("e", ops(-0, 3, 1));
        for (let i = 0; i < 3; i++) { const j = i % 2; console.log(i % 2, `${i % 2}`, i & 1, typeof (i % 2), j === 1, j ? "odd" : "even", [i % 2, i + 1].length, JSON.stringify({ v: i % 2 }), String(i % 2), i % 2 === 0, (i % 2) / 0, 1 / -(i % 2), i % 2 || "zero", (i + 1) * 0.5, i - 1 < 0); }
        const m = new Map<number, string>(); for (let i = 0; i < 4; i++) m.set(i % 3, "v" + i); console.log(m.get(0), m.get(1), m.size);
        let big = 0; for (let i = 2147483640; i < 2147483655; i++) { big += id(i | 0); big += i >>> 0; } console.log(big);
        for (let i = 0; i < 2; i++) { const xs = [10, 20, 30]; xs[i % 2] += i + 1; xs[(i + 1) % 3] = i; console.log(JSON.stringify(xs), xs[i - 1], "abc"[i % 2], "abc".charAt(i + 1)); }
    '''
    want = """\
rem 0 -0
rem 0 -0
rem 0 
a -236092 
rem 0 
b -705838 
c 2148426532 
d -307135.5 
rem 0 -0
e -558693.25 
0 0 0 number false even 2 {"v":0} 0 true NaN -Infinity zero 0.5 true
1 1 1 number true odd 2 {"v":1} 1 false Infinity -1 1 1 false
0 0 0 number false even 2 {"v":0} 0 true NaN -Infinity zero 1.5 false
v3 v1 3
34359738338
[11,0,30] undefined a b
[10,22,1] 10 b c
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_array_views():
    # Loops keep the entries of an array while calls change, empty or grow it.
    source = r'''
        // Arrays indexed in loops while calls change, replace or grow them.
        const list: any[] = [{ v: 1 }, { v: 2 }, { v: 3 }, { v: 4 }];
        const grow: any = { get v() { if (list.length < 8) list.push({ v: 10 }); return 5; } };
        const shrink: any = { get v() { list.length = 2; return 7; } };
        function total(a: any): any { let t = 0; for (let i = 0; i < a.length; i++) { t += a[i].v; } return t; }
        console.log(total(list));
        list[1] = grow; console.log(total(list), list.length);
        list[2] = shrink; console.log(total(list), list.length);
        function twice(a: any, b: any): any { let t = 0; for (let i = 0; i < a.length; i++) { for (let j = 0; j < b.length; j++) { t += a[i].v * b[j].v; } } return t; }
        console.log(twice([{ v: 1 }, { v: 2 }], [{ v: 3 }, { v: 4 }]));
        function clear(a: any): any { a.length = 0; return 1; }
        function wiped(a: any): any { let t = 0; for (let i = 0; i < a.length; i++) { t += a[i].v; t += clear(a); } return t; }
        console.log(wiped([{ v: 1 }, { v: 2 }, { v: 3 }]));
        function names(a: any): any { let n = 0; for (let i = 0; i < 5; i++) { if (a[i] === undefined) n++; } return n; }
        console.log(names([1, "x", null]), names("abc"), names([1, 2, 3, 4, 5]));
    '''
    want = """\
10
23 5
13 2
21
2
2 2 0
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_text_literals():
    # Literals tested by if, && and switch, on text and on boxed values.
    source = r'''
        // Literals tested by if, && and switch, on text and on boxed values.
        function pick(s: string): number {
            if (s === "") return 1; if (s === "a") return 2; if (s === "abcd") return 3; if (s === "abce") return 4;
            if (s === "abcdefgh") return 5; if (s === "abcdefgi") return 6; if (s === "longer than eight") return 7;
            if (s === "longer than eighty") return 8; if (s === "é\u0000x") return 9; return 0;
        }
        for (const s of ["", "a", "b", "abcd", "abce", "abcdefgh", "abcdefgi", "abcdefg", "longer than eight", "longer than eighty", "é\u0000x", "é"]) console.log(pick(s));
        function both(a: string, b: string, n: number): number { if (n > 1 && a === "x" && b === "yy") return 1; if (!(a === "x")) return 2; return 3; }
        console.log(both("x", "yy", 2), both("x", "yy", 1), both("x", "y", 2), both("y", "yy", 2));
        function choose(e: any): any {
            switch (e.t) { case "up": return "U"; case "down": case "fall": return "D"; default: return "?"; case "a long name here": return "L"; }
        }
        const inputs: any[] = [{ t: "up" }, { t: "down" }, { t: "fall" }, { t: "a long name here" }, { t: 5 }, { t: null }, {}, { t: "uq" }, { get t() { return "do" + "wn"; } }, { t: ["up"] }];
        for (let r = 0; r < 3; r++) for (const e of inputs) console.log(choose(e));
        function run(v: any): any { let out = ""; switch (v) { case "a": out += "1"; case "b": out += "2"; break; case "c": out += "3"; } return out; }
        console.log(run("a"), run("b"), run("c"), run("d"), run(1), run(undefined));
        let loops = 0; while (true) { loops++; if (String(loops) === "12") break; } console.log(loops);
    '''
    want = """\
1
2
0
3
4
5
6
0
7
8
9
0
1 3 3 2
U
D
D
L
?
?
?
?
D
?
U
D
D
L
?
?
?
?
D
?
U
D
D
L
?
?
?
?
D
?
12 2 3   
12
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_number_slots():
    # Numbers stored in objects and arrays themselves, next to other values.
    source = r'''
        // Sums that end in their own variable, with values that are or are not numbers.
        class V { constructor(public x: number) {} valueOf() { return this.x * 10; } }
        function acc(list: any): any { let t = 1; for (let i = 0; i < list.length; i++) { t += list[i].x; t = t - list[i].x; t = list[i].x * t; } return t; }
        console.log(acc([{ x: 1.5 }, { x: 2 }, { x: -3 }]));
        function nested(o: any): any { let t = 2; const u = (t += o.x) + t; let w = 0; w = t = t * o.x; t = o.x - t; return [t, u, w].join(); }
        console.log(nested({ x: 3 }), nested({ x: 0.5 }));
        function twist(o: any): any { let t = 5; t = t + (t = o.x) - o.x; return t; }
        console.log(twist({ x: 7 }));
        const mixed: any = [1.5, "s", 2.5, null, true, { a: -0 }, 0 / 0, 1 / 0];
        console.log(JSON.stringify(mixed), Object.is(mixed[5].a, -0), mixed.indexOf(2.5), mixed.includes(0 / 0));
        function drop(o: any, k: any): void { delete o[k]; }
        let i = 1; const lit: any = { a: i, b: i++, c: i, d: "z", e: i * 0.25 }; console.log(JSON.stringify(lit));
        lit.a = "now text"; lit.d = 9.75; lit.a = 3; drop(lit, "b"); lit.f = 1; console.log(JSON.stringify(lit), lit.d + 1, lit.b, Object.keys(lit).join());
        const sorted = [3, "b", 1.5, "a"].sort(); console.log(JSON.stringify(sorted), JSON.stringify([5, null, 2].reverse()), JSON.stringify([1, "x", 2].splice(0, 2)));
        function get(o: any): any { return o.n; }
        const shapes: any[] = [{ n: 1 }, { m: 0, n: 2 }, { n: "t" }, { get n() { return 4; } }, {}, [1], "str", Object.freeze({ n: 5 })];
        for (let r = 0; r < 2; r++) for (const s of shapes) console.log(get(s));
        const gone: any = { n: 1, z: 2 }; console.log(get(gone)); drop(gone, "n"); console.log(get(gone)); drop(gone, "z"); console.log(get(gone)); gone.n = 8; console.log(get(gone));
        Object.defineProperty(gone, "n", { get() { return 6; }, configurable: true, enumerable: true }); console.log(get(gone)); gone.q = 1; console.log(get(gone), gone.q);
    '''
    want = """\
-9
-12,10,15 -0.75,5,1.25
5
[1.5,"s",2.5,null,true,{"a":0},null,null] true 2 true
{"a":1,"b":1,"c":2,"d":"z","e":0.5}
{"a":3,"c":2,"d":9.75,"e":0.5,"f":1} 10.75 undefined a,c,d,e,f
[1.5,3,"a","b"] [2,null,5] [1,"x"]
1
2
t
4
undefined
undefined
undefined
5
1
2
t
4
undefined
undefined
undefined
5
1
undefined
undefined
8
6
6 1
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_number_updates():
    # Updates of properties that hold numbers, other values, or change between them.
    source = r'''
        // Updates of properties that hold numbers, other values, or change between them.
        function drop(o: any, k: any): void { delete o[k]; }
        function bump(o: any, d: any): any { o.x += 1; o.x -= 0.5; o.x *= 2; o.x /= 4; o.x++; --o.x; o.x += d; return o.x; }
        for (const d of [1, 0.25, -0]) for (let k = 0; k < 3; k++) console.log(bump({ x: k }, d), bump({ y: 1, x: k * 1.5 }, d));
        function text(o: any, d: any): any { o.x += d; return o.x; }
        for (let k = 0; k < 2; k++) console.log(text({ x: "a" }, 1), text({ x: 1 }, "b"), text({ x: null }, 1), text({ x: true }, 1), text({ x: 1.5 }, null), text({}, "z"), text({ x: 2 }, 3));
        function big(o: any): any { o.x++; o.x += 2n; o.x *= 3n; return o.x; }
        for (let k = 0; k < 2; k++) console.log(String(big({ x: 5n })));
        function results(o: any): any { const a = o.x++, b = ++o.x, c = (o.x += 2), d = (o.x -= 1), e = o.x--; return [a, b, c, d, e, o.x].join(); }
        for (let k = 0; k < 2; k++) console.log(results({ x: 1 }), results({ x: 0.5, y: "" }));
        class P { constructor(public x: number, public n: any) {} step(): void { this.x += 1; this.n += this.x; } }
        const q = new P(1, 2), r = new P(3, "s"); for (let k = 0; k < 3; k++) { q.step(); r.step(); } console.log(q.x, q.n, r.x, r.n);
        function order(o: any): any { o.x += (o.x = 10, 5); o.x = o.x + (drop(o, "x"), 1); return o.x; }
        for (let k = 0; k < 2; k++) console.log(order({ x: 1, z: 3 }));
        const acc: any = { v: 1, get x() { return this.v; }, set x(n: any) { this.v = n * 2; } };
        for (let k = 0; k < 3; k++) { acc.x += 1; acc.x = 4; acc.x++; } console.log(acc.x, acc.v);
        const ro: any = {}; Object.defineProperty(ro, "x", { value: 3, writable: false, enumerable: true });
        function put(o: any, n: number): any { try { o.x = n; } catch (e) { return "error"; } return o.x; }
        const cold: any = Object.freeze({ x: 1 }); const warm: any = { x: 1 };
        for (let k = 0; k < 3; k++) console.log(put(warm, k), put({ x: "t" }, k), put({}, k + 0.5), cold.x, ro.x);
        const kid: any = Object.create({ x: 7 }); for (let k = 0; k < 2; k++) { kid.x += 1; console.log(kid.x, Object.keys(kid).join()); }
        const many: any = {}; for (let k = 0; k < 12; k++) { many["k" + k] = k; many.k3 += 1; many.sum = (many.sum || 0) + k; } console.log(JSON.stringify(many));
        drop(many, "k0"); drop(many, "k11"); many.k5 += 1; many.k0 = 2; console.log(JSON.stringify(many), many.k11);
        let held: any = { x: 1 }; for (let k = 0; k < 2; k++) { held.x += (held = { x: 5 }, 1); console.log(held.x); }
        const cells: any[] = [{ x: 1 }, { x: "s" }, { x: 2.5 }]; for (let k = 0; k < 4; k++) for (let i = 0; i < cells.length; i++) { cells[i].x += k; cells[i].y = i; } console.log(JSON.stringify(cells));
    '''
    want = """\
1.25 1.25
1.75 2
2.25 2.75
0.5 0.5
1 1.25
1.5 2
0.25 0.25
0.75 1
1.25 1.75
a1 1b 1 2 1.5 undefinedz 5
a1 1b 1 2 1.5 undefinedz 5
24
24
1,3,5,4,4,3 0.5,2.5,4.5,3.5,3.5,2.5
1,3,5,4,4,3 0.5,2.5,4.5,3.5,3.5,2.5
4 11 6 s456
7
7
18 18
0 0 0.5 1 3
1 1 1.5 1 3
2 2 2.5 1 3
8 x
9 x
{"k0":0,"k3":12,"sum":66,"k1":1,"k2":2,"k4":4,"k5":5,"k6":6,"k7":7,"k8":8,"k9":9,"k10":10,"k11":11}
{"k3":12,"sum":66,"k1":1,"k2":2,"k4":4,"k5":6,"k6":6,"k7":7,"k8":8,"k9":9,"k10":10,"k0":2} undefined
5
5
[{"x":7,"y":0},{"x":"s0123","y":1},{"x":8.5,"y":2}]
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_likely_numbers():
    # Operators on operands of unknown type, in chains and with changing types.
    source = r'''
        // Operators on operands of unknown type, in chains and with changing types.
        function ops(a: any, b: any): any { return [a.x + b.x, a.x - b.x, a.x * b.x + a.x, a.x + b.x + "|", a.x + (b.x + a.x) * 2, a.x / b.x - 1, a.x + b.x < a.x * 3, a.x > b.x, a.x <= b.x + 1].join(" "); }
        const xs: any[] = [{ x: 1 }, { x: 2.5 }, { x: -0 }, { x: 0 }, { x: 0 / 0 }, { x: 70000 }];
        for (const a of xs) for (const b of xs) console.log(ops(a, b));
        function add(a: any, b: any): any { const c = a.x + b.x; return c; }
        const ys: any[] = [{ x: 1 }, { x: "s" }, { x: null }, { x: true }, {}, { x: { y: 1 } }];
        for (const a of ys) for (const b of ys) console.log(add(a, b), a.x + b.x + 1, a.x + b.x + 2);
        function big(a: any, b: any): any { return String(a.x + b.x * b.x - a.x); } console.log(big({ x: 3n }, { x: 4n }), big({ x: 3 }, { x: 4 }));
        function chain(o: any): any { o.y = o.x + 1; o.z = o.y = o.x * o.y; o.w = o.z + "!"; o.v = o.name + o.x; return JSON.stringify(o); }
        for (let k = 0; k < 3; k++) console.log(chain({ x: k, name: "n" }));
        function deep(o: any): any { let s = 0; for (let i = 0; i < 3; i++) { s += o.a.b.c + o.a.d; s = s - o.a.b.c * o.a.b.c; if (o.a.b.c + i > o.a.d) s += 100; } return s; }
        console.log(deep({ a: { b: { c: 2 }, d: 3 } }), deep({ a: { b: { c: 1.5 }, d: -1 } }));
        function calls(o: any): any { let n = 0; const f = (): any => { n++; o.x = n * 10; return n; }; return [o.x + f(), f() + o.x, o.x * f() + o.x, o.x, n].join(); } console.log(calls({ x: 1 }));
        function el(v: any, w: any): any { let t: any = 0; for (let i = 0; i < v.length; i++) { t = t + v[i] * w[i]; if (v[i] < w[i]) t = t + v[i] + w[i]; } return t; }
        console.log(el([1, 2, 3], [4, 5, 6]), el([], []));
        function pick(o: any, c: boolean): any { return (c ? o.x + o.y : o.y) + (o.x && o.x + 1) + (o.none ?? o.x + 2); } console.log(pick({ x: 1, y: 2 }, true), pick({ x: 1, y: "b" }, false));
        let sum = 0; for (let i = 0; i < 5; i++) { const o: any = { a: i, b: i * 2, c: "x" }; sum += o.a + o.b; o.a + o.b; (o.a++, o.b--); sum += o.a * o.b; } console.log(sum);
    '''
    want = """\
2 0 2 2| 5 0 true false true
3.5 -1.5 3.5 3.5| 8 -0.6 false false true
1 1 1 1| 3 -Infinity true true true
1 1 1 1| 3 Infinity true true true
NaN NaN NaN NaN| NaN NaN false false false
70001 -69999 70001 70001| 140003 -0.9999857142857143 false false true
3.5 1.5 5 3.5| 9.5 1.5 true true false
5 0 8.75 5| 12.5 0 true false true
2.5 2.5 2.5 2.5| 7.5 -Infinity true true false
2.5 2.5 2.5 2.5| 7.5 Infinity true true false
NaN NaN NaN NaN| NaN NaN false false false
70002.5 -69997.5 175002.5 70002.5| 140007.5 -0.9999642857142857 false false true
1 -1 0 1| 2 -1 false false true
2.5 -2.5 0 2.5| 5 -1 false false true
0 0 0 0| 0 NaN false false true
0 0 0 0| 0 NaN false false true
NaN NaN NaN NaN| NaN NaN false false false
70000 -70000 0 70000| 140000 -1 false false true
1 -1 0 1| 2 -1 false false true
2.5 -2.5 0 2.5| 5 -1 false false true
0 0 0 0| 0 NaN false false true
0 0 0 0| 0 NaN false false true
NaN NaN NaN NaN| NaN NaN false false false
70000 -70000 0 70000| 140000 -1 false false true
NaN NaN NaN NaN| NaN NaN false false false
NaN NaN NaN NaN| NaN NaN false false false
NaN NaN NaN NaN| NaN NaN false false false
NaN NaN NaN NaN| NaN NaN false false false
NaN NaN NaN NaN| NaN NaN false false false
NaN NaN NaN NaN| NaN NaN false false false
70001 69999 140000 70001| 210002 69999 true true false
70002.5 69997.5 245000 70002.5| 210005 27999 true true false
70000 70000 70000 70000| 210000 -Infinity true true false
70000 70000 70000 70000| 210000 Infinity true true false
NaN NaN NaN NaN| NaN NaN false false false
140000 0 4900070000 140000| 350000 0 true false true
2 3 4
1s 1s1 1s2
1 2 3
2 3 4
NaN NaN NaN
1[object Object] 1[object Object]1 1[object Object]2
s1 s11 s12
ss ss1 ss2
snull snull1 snull2
strue strue1 strue2
sundefined sundefined1 sundefined2
s[object Object] s[object Object]1 s[object Object]2
1 2 3
nulls nulls1 nulls2
0 1 2
1 2 3
NaN NaN NaN
null[object Object] null[object Object]1 null[object Object]2
2 3 4
trues trues1 trues2
1 2 3
2 3 4
NaN NaN NaN
true[object Object] true[object Object]1 true[object Object]2
NaN NaN NaN
undefineds undefineds1 undefineds2
NaN NaN NaN
NaN NaN NaN
NaN NaN NaN
undefined[object Object] undefined[object Object]1 undefined[object Object]2
[object Object]1 [object Object]11 [object Object]12
[object Object]s [object Object]s1 [object Object]s2
[object Object]null [object Object]null1 [object Object]null2
[object Object]true [object Object]true1 [object Object]true2
[object Object]undefined [object Object]undefined1 [object Object]undefined2
[object Object][object Object] [object Object][object Object]1 [object Object][object Object]2
16 16
{"x":0,"name":"n","y":0,"z":0,"w":"0!","v":"n0"}
{"x":1,"name":"n","y":2,"z":2,"w":"2!","v":"n1"}
{"x":2,"name":"n","y":6,"z":6,"w":"6!","v":"n2"}
103 294.75
2,22,90,30,3
53 0
8 b23
95
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_object_shapes():
    # Property accesses that see objects of many shapes, and shapes that change under them.
    source = r'''
        // Property accesses that see objects of many shapes, and shapes that change under them.
        const many: any[] = []; for (let i = 0; i < 24; i++) { const o: any = i % 6 === 0 ? { x: i } : i % 6 === 1 ? { x: i, y: 1 } : i % 6 === 2 ? { z: 1, x: i } : i % 6 === 3 ? { a: 1, b: 2, c: 3, d: 4, e: 5, x: i } : i % 6 === 4 ? { x: "s" + i } : { y: i }; many.push(o); }
        let out = ""; for (let k = 0; k < 3; k++) for (let i = 0; i < many.length; i++) { out += many[i].x + ","; if (typeof many[i].x === "number") many[i].x += k; many[i].n = i; } console.log(out);
        function sum(l: any): number { let t = 0; for (let i = 0; i < l.length; i++) { const o = l[i]; t += o.a + o.b + o.c + o.d + o.e + o.f + o.g + o.h; t += o.i + o.j + o.k + o.l + o.m + o.n + o.o + o.p + o.q + o.r + o.s; o.a += 1; o.s = o.r; } return t; }
        const wide: any[] = []; for (let i = 0; i < 5; i++) wide.push({ a: i, b: 1, c: 2, d: 3, e: 4, f: 5, g: 6, h: 7, i: 8, j: 9, k: 10, l: 11, m: 12, n: 13, o: 14, p: 15, q: 16, r: 17, s: 18 }); console.log(sum(wide), sum(wide), wide[2].s);
        const f: any = { x: 1, y: 2 }; let fs = 0; for (let i = 0; i < 6; i++) { if (i === 3) Object.freeze(f); fs += f.x + f.y; if (i < 3) f.x += 1; } console.log(fs, f.x);
        const g: any = { x: 1 }; for (let i = 0; i < 8; i++) { if (i === 2) g.x = "t"; if (i === 4) g.x = 2.5; if (i === 5) g.y = 1; if (i === 6) Object.defineProperty(g, "x", { value: 9, enumerable: false, writable: true, configurable: true }); console.log(g.x, JSON.stringify(g), Object.keys(g).length); }
        const parsed: any = JSON.parse('[{"x":1,"y":"a"},{"x":2.5,"y":null},{"y":1,"x":"q"},{"x":true}]'); for (let k = 0; k < 2; k++) for (const o of parsed) { console.log(o.x, o.y); o.x = k; }
        let calls = 0; function inner(o: any): any { let r: any = 0; for (let i = 0; i < 2; i++) r = o.v; calls++; return r; } for (let i = 0; i < 4; i++) { const o: any = i % 2 ? { v: i } : { w: 0, v: "v" + i }; console.log(inner(o), o.v); [1, 2].forEach((n: number) => { for (let j = 0; j < n; j++) o.v = j; }); console.log(o.v); }
        const copy: any[] = []; for (let i = 0; i < 3; i++) { const base: any = { p: i, q: { r: i } }; const c: any = { ...base, s: 1 }; c.p += 5; c.q.r += 1; copy.push(c, base); } let cs = ""; for (let i = 0; i < copy.length; i++) cs += copy[i].p + ":" + copy[i].q.r + ":" + copy[i].s + " "; console.log(cs, calls);
    '''
    want = """\
0,1,2,3,s4,undefined,6,7,8,9,s10,undefined,12,13,14,15,s16,undefined,18,19,20,21,s22,undefined,0,1,2,3,s4,undefined,6,7,8,9,s10,undefined,12,13,14,15,s16,undefined,18,19,20,21,s22,undefined,1,2,3,4,s4,undefined,7,8,9,10,s10,undefined,13,14,15,16,s16,undefined,19,20,21,22,s22,undefined,
865 865 17
30 4
1 {"x":1} 1
1 {"x":1} 1
t {"x":"t"} 1
t {"x":"t"} 1
2.5 {"x":2.5} 1
2.5 {"x":2.5,"y":1} 2
9 {"y":1} 1
9 {"y":1} 1
1 a
2.5 null
q 1
true undefined
0 a
0 null
0 1
0 undefined
v0 v0
1
1 1
1
v2 v2
1
3 3
1
5:1:1 0:1:undefined 6:2:1 1:2:undefined 7:3:1 2:3:undefined  4
"""
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)


def test_node_url():
    source = """
        import {pathToFileURL, fileURLToPath} from 'node:url';
        import url from "url";
        import path from "node:path";
        const u = pathToFileURL("/tmp/./dir/../a b#?%🪐/");
        console.log(u.href);
        console.log(u.pathname, u.protocol);
        console.log(fileURLToPath(u));
        console.log(u.toString() === u.href);
        console.log(url.fileURLToPath("file://localhost/a%20b#frag"));
        console.log(fileURLToPath(pathToFileURL("./test")) === path.resolve("test"));
        try {fileURLToPath("file:///a%2fb");} catch(e){console.log(e.name);}
    """
    want = ("file:///tmp/a%20b%23%3F%25%F0%9F%AA%90/\n/tmp/a%20b%23%3F%25%F0%9F%AA%90/ file:\n"
            "/tmp/a b#?%🪐/\ntrue\n/a b\ntrue\nTypeError\n")
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "url"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_node_util():
    run("--lang=ts", "-e", r"""
        import {toUSVString} from "node:util";
        console.log(toUSVString("\ud800a\udc00🚀"), toUSVString(42), toUSVString("a\0b").length);
    """, stdout="�a�🚀 42 3\n")
    run("--lang=ts", "-e", """
        import {parseArgs} from "node:util";
        async function parse() { return parseArgs({options: {}, args: ["--bogus"]}); }
        parse().catch(e => console.log(e.code, e.message));
        console.log(new Error("failed"), new TypeError(), {name:"Error", message:"ordinary"});
    """, stdout="ERR_PARSE_ARGS_UNKNOWN_OPTION unknown option: --bogus\nError: failed TypeError [object Object]\n")
    source = """
        import {parseArgs} from "node:util";
        const options = {
            all: {type:"boolean", short:"a"},
            help: {type:"boolean", short:"h"},
            output: {type:"string", short:"o"},
            tag: {type:"string", short:"t", multiple:true},
            count: {type:"string", default:"1"}
        };
        const args = ["-aho🌐", "-ts", "--tag=two", "file", "-t", "3", "--", "-h"];
        const r = parseArgs({options, args, allowPositionals:true});
        console.log(JSON.stringify(r));
        console.log(JSON.stringify(parseArgs({options, args:["--output=", "--help"]})));
    """
    want = ('{"values":{"all":true,"help":true,"output":"🌐","tag":["s","two","3"],"count":"1"},'
            '"positionals":["file","-h"]}\n{"values":{"output":"","help":true,"count":"1"},"positionals":[]}\n')
    for no_opt in (False, True):
        run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "args"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", """
            const u = require("util");
            console.log(u.styleText("yellow", "hello"));
        """)
        for force, text in (("0", "hello\n"), ("1", "\x1b[33mhello\x1b[39m\n")):
            result = subprocess.check_output([exe], env=dict(os.environ, FORCE_COLOR=force), text=True, timeout=10)
            assert result == text, result
    for word, error in (("--foo", "unknown option"), ("-o", "missing option value"),
                        ("--help=x", "boolean option"), ("file", "unexpected positional")):
        bad = source.split("const args =")[0] + f'parseArgs({{options, args:["{word}"]}});'
        run("--lang=ts", "-e", bad, expected=1, error=error)


def test_node_crypto():
    import hashlib
    import uuid

    source = """
        import {createHash} from "node:crypto";
        const crypto = require("crypto");
        console.log(crypto.randomUUID());
        console.log(crypto.randomUUID());
        console.log(createHash("sha1").update("abc").digest("hex").toUpperCase());
        console.log(createHash("sha1").update("abc").digest()[0]);
        console.log(crypto.createHash("SHA1").update("🌐", "utf8").digest("hex"));
    """
    want = [hashlib.sha1(b"abc").hexdigest().upper(), "169", hashlib.sha1("🌐".encode()).hexdigest()]
    for length in (0, 1, 55, 56, 63, 64, 65, 119, 120, 128, 4097):
        source += f'console.log(createHash("sha1").update(Buffer.alloc({length}, 255)).digest("hex"));\n'
        want.append(hashlib.sha1(bytes([255]) * length).hexdigest())
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "crypto"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        for command in ([COMPILER, "--lang=ts", "-e", source], [exe]):
            for no_opt in ("0", "1"):
                lines = subprocess.check_output(command, text=True, timeout=10,
                                                env=dict(os.environ, CF_NO_OPT=no_opt)).splitlines()
                assert lines[2:] == want, (lines[2:], want)
                assert lines[0] != lines[1]
                for text in lines[:2]:
                    value = uuid.UUID(text)
                    assert value.version == 4 and str(value) == text
    run("--lang=ts", "-e", 'import {createHash} from "crypto"; createHash("md5");',
        expected=1, error="supports only sha1")


def test_node_os():
    if os.name != "posix":
        return
    import pwd
    source = """
        import {tmpdir as temp} from "node:os";
        import os from "os";
        console.log(temp());
        console.log(os.homedir());
    """
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "dirs"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        env = os.environ.copy()
        for key in ("TMPDIR", "TMP", "TEMP", "HOME"):
            env.pop(key, None)
        for changes, tmp, home in (
            ({}, "/tmp", pwd.getpwuid(os.getuid()).pw_dir),
            ({"TMPDIR": "/", "HOME": ""}, "/", ""),
            ({"TMPDIR": "", "TMP": "/tmp/å/", "TEMP": "unused", "HOME": "/user"}, "/tmp/å", "/user"),
            ({"TEMP": "/temp///", "HOME": "/🌐"}, "/temp//", "/🌐"),
        ):
            result = subprocess.run([exe], capture_output=True, text=True, timeout=10,
                                    env={**env, **changes}, check=True)
            assert result.stdout == f"{tmp}\n{home}\n", result


def test_node_path():
    run("--lang=ts", "-e", """
        import path, {posix as unix} from "node:path";
        import {join} from "node:path/posix";
        const {posix} = require("path");
        const p = require("path/posix");
        console.log(path.posix.join("x", "y"));
        console.log(join("a", "b"));
        console.log(unix.sep + posix.delimiter + p.sep);
    """, stdout="x/y\na/b\n/:/\n")
    src = r'''
        import path, { join as combine, sep } from "node:path";
        import * as p from "path";
        console.log(combine("Payload", "", ".//dir", "..", "🌐.app", "Info.plist"));
        console.log(path.sep + sep + p.delimiter);
        console.log(p.isAbsolute("/tmp"));
        console.log(p.isAbsolute("tmp"));
        console.log(path.normalize("a/../../b/./"));
        console.log(path.normalize("/../../a/b//.."));
        console.log(path.basename("/a/.name.ext/"));
        console.log(path.dirname("//file"));
        console.log(path.extname(".hidden"));
        console.log(path.resolve("ignored", "/a", "../b"));
        console.log(path.resolve() === path.resolve("."));
        console.log(path.relative(".", "./file"));
        console.log(path.relative("/a/first", "/a/file"));
        console.log(path.relative("/a/b", "/a"));
        console.log(path.relative("/", "/"));
        console.log(path.parse("/..").name);
        console.log(JSON.stringify(path.parse("/tmp/file.tar.gz")));
    '''
    want = ('Payload/🌐.app/Info.plist\n//:\ntrue\nfalse\n../b/\n/a\n.name.ext\n//\n\n/b\n'
            'true\nfile\n../file\n..\n\n.\n'
            '{"root":"/","dir":"/tmp","base":"file.tar.gz","ext":".gz","name":"file.tar"}\n')
    for no_opt in (False, True):
        run("--lang=ts", "-e", src, stdout=want, no_opt=no_opt)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "path"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", src)
        run(program=exe, stdout=want)
    run("--lang=ts", "-e", 'import {join} from "node:path"; console.log(join("a", 1));',
        expected=1, error="expected string")
    run("--lang=ts", "-e", 'import {win32} from "node:path";', expected=1, error="not exported")


def test_directory_entries():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        data = root / "ftest"
        data.mkdir()
        (data / "file").write_bytes(b"abc")
        (data / "folder").mkdir()
        (data / "link").symlink_to("file")
        source = """
            import fs from 'node:fs';
            const extra = "ok";
            class Entry extends fs.Dirent {
                [extra] = 77;
                constructor(){super("manual",1,".");}
            }
            const e = new Entry();
            console.log(e.name,e.isFile(),e.ok);
            console.log(fs.readdirSync("ftest").join());
            for (const d of fs.readdirSync("ftest",{withFileTypes:true})) console.log(d.name,d.parentPath,d.isFile(),d.isDirectory(),d.isSymbolicLink());
            console.log(fs.statSync("ftest/link").isFile(),fs.lstatSync("ftest/link").isSymbolicLink(),fs.statSync("ftest/file").size);
            console.log(fs.statSync("ftest/missing",{throwIfNoEntry:false}));
            try {fs.readdirSync("ftest/missing");} catch(err){console.log(err.code);}
        """.replace('"ftest', '"' + str(data))
        want = (f"manual true 77\nfile,folder,link\nfile {data} true false false\n"
                f"folder {data} false true false\nlink {data} false false true\ntrue true 3\nundefined\nENOENT\n")
        for no_opt in (False, True):
            run("--lang=ts", "-e", source, stdout=want, no_opt=no_opt)
        exe = root / "directories"
        run("--exe", "--gc-functions", "--lang=ts", "-o", exe, "-e", source)
        run(program=exe, stdout=want)


def test_field_expressions():
    run("--lang=ts", "-e", """
        import {EventEmitter} from "node:events";
        function twice(i) {return i * 2;}
        class Options {
            keys = new Set<number>([1]);
            bus = new EventEmitter();
            array = [1,2].map(twice);
            nested = {first:this.array[0]};
            apply = twice;
        }
        const a = new Options();
        const b = new Options();
        a.keys.add(3);
        a.bus.on("test", x => console.log(x));
        a.bus.emit("test",a.nested.first);
        console.log(a.keys.size,b.keys.size,a.array.join(),a.apply(4));
    """, stdout="2\n2 1 2,4 8\n")
    run("--lang=ts", "-e", """
        function pick(base: string, dir: string = base): string {return dir;}
        console.log(pick("a"));
        console.log(pick("foo",undefined));
        class Pick {
            value;
            constructor(base, val = base) {this.value = val;}
            show(a, b = a) {console.log(b);}
        }
        const p = new Pick(12);
        p.show(p.value);
        console.log(p.value);
    """, stdout="a\nfoo\n12\n12\n")


def test_promise_read():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        path, src, exe = root / "input", root / "read.ts", root / "read"
        path.write_text("é🚀", encoding="utf-8")
        src.write_text("""import {readFile, access, writeFile} from "node:fs/promises";
import {Buffer} from "node:buffer";
const path = process.argv[2];
const dest = path+".out";
await writeFile(dest, "é", {flag:"wx",mode:0o600});
try { await writeFile(dest, "overwrite", {flag:"wx"}); } catch(e) { console.log(e.code); }
await writeFile(dest, Buffer.from("🚀"), {flag:"a"});
console.log(await readFile(dest,"utf8"));
console.log(await access(path), await access(path, 4));
try { await access(path+".missing"); } catch (e) { console.log(e.code); }
console.log((await readFile(path)).length, await readFile(path, "utf8"), await readFile(path, {encoding:"utf-8"}));
try { await readFile(path+".missing"); } catch (e) { console.log(e.code); }
""")
        expected = "EEXIST\né🚀\nundefined undefined\nENOENT\n6 é🚀 é🚀\nENOENT\n"
        run(src, path, stdout=expected)
        dest = root / "input.out"
        assert dest.stat().st_mode & 0o777 == 0o600
        dest.unlink()
        run("--exe", "-o", exe, src)
        run(path, program=exe, stdout=expected)


def test_node_fs():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        raw, copy, text = (root / name for name in ("π ⚡", "copy", "text"))
        raw.write_bytes(bytes(range(256)) * 65)
        # A re-export keeps its builtin call target across file and name changes.
        (root / "file.ts").write_text('import { existsSync as check } from "fs"; export { check as has };')
        src = root / "fs.ts"
        src.write_text(f'''
            import fs, {{ readFileSync as read }} from "node:fs";
            import * as files from "fs";
            import {{ has as present }} from "./file.js";
            function main(): void {{
                const raw: Buffer = read("{raw}");
                console.log(raw.length);
                console.log(raw[255]);
                console.log(raw[16640]);
                files.writeFileSync("{copy}", raw);
                fs.writeFileSync("{text}", "🌐\\0家", "utf8");
                console.log(fs.readFileSync("{text}", "utf-8"));
                console.log(read("{text}").toString("utf8"));
                console.log(JSON.stringify(read("{text}")));
                fs.renameSync("{text}", "{text}.new");
                console.log(present("{text}.new"));
                files.unlinkSync("{text}.new");
                console.log(fs.existsSync("{text}.new"));
            }}
        ''')
        want = ('16640\n255\nundefined\n🌐\0家\n🌐\0家\n'
                '{"type":"Buffer","data":[240,159,140,144,0,229,174,182]}\ntrue\nfalse\n')
        for no_opt in (False, True):
            run(src, no_opt=no_opt, stdout=want)
            assert copy.read_bytes() == raw.read_bytes()
            copy.unlink()
        exe = root / "fs"
        run("--exe", "--gc-functions", "-o", exe, src)
        run(program=exe, stdout=want)
        assert copy.read_bytes() == raw.read_bytes()

        read = 'import fs from "node:fs"; console.log(fs.readFileSync("' + str(text) + '", "utf8"));'
        run("--lang=ts", "-e", read, expected=1, error="node:fs readFileSync failed")
        for payload in (b"", b"\xe2\x82!", b"\xed\xa0\x80", b"\xf0\x80\x80\x80", b"\xf4\x8f\xbf\xbf"):
            text.write_bytes(payload)
            run("--lang=ts", "-e", read, stdout=payload.decode("utf8", errors="replace") + "\n")
        run("--lang=ts", "-e", read.replace("utf8", "base64"), expected=1, error="encodings")
        run("--lang=ts", "-e", 'import { missing } from "node:fs";', expected=1, error="not exported")
        run("--lang=ts", "-e", f'import fs from "node:fs"; fs.writeFileSync("{text}\\0x", "bad");',
            expected=1, error="null byte")
        assert text.read_bytes() == payload


def test_rt_mode():
    """TypeScript has one runtime form now: the catalog's.

    The flag still selects it explicitly, and still refuses the form this build
    does not carry, so the diagnostic is part of the contract rather than an
    accident of a deleted archive.
    """
    run("--rt=synth", "--lang=ts", "-e", STRING_SOURCE, stdout=STRING_OUTPUT)
    run("--rt=synth", ROOT / "examples" / "ts" / "hello.ts", stdout="Hello, world!\n")
    run("--rt=embedded", "--lang=ts", "-e", STRING_SOURCE, expected=1,
        error="no embedded TypeScript runtime")
    run("--rt=synth-and-bogus", ROOT / "examples" / "ts" / "hello.ts", expected=1,
        error="--rt expects 'synth' or 'embedded'")

    # Every example through the default path and the explicit one: with a single
    # runtime they must agree byte for byte, including diagnostics.
    comparable = 0
    for program in sorted((ROOT / "examples" / "ts").glob("*.ts")):
        default = subprocess.run([str(COMPILER), str(program)], capture_output=True, text=True)
        synth = subprocess.run([str(COMPILER), "--rt=synth", str(program)],
                               capture_output=True, text=True)
        assert (synth.returncode, synth.stdout, synth.stderr) == \
               (default.returncode, default.stdout, default.stderr), \
            f"{program.name}: {(synth.returncode, synth.stdout)!r} != " \
            f"{(default.returncode, default.stdout)!r}"
        if default.stdout and default.returncode == 0:
            comparable += 1
    assert comparable >= 6, f"only {comparable} examples produced output; the run is weak"

    # The formatter has no library behind it in synth mode: the ported
    # cf_ts_format_number replaces ryu with a shortest-round-trip precision
    # loop, so pin the values where that decision is visible.
    fmt = """
        function main(): void {
            console.log(0.1);
            console.log(1 / 3);
            console.log(1.7976931348623157e308);
            console.log(123456789012345680000);
            console.log(1e21);
            console.log(2.220446049250313e-16);
            console.log("x" + 0.1 + "y");
        }
    """
    fmt_out = ("0.1\n0.3333333333333333\n1.7976931348623157e+308\n"
               "123456789012345680000\n1e+21\n2.220446049250313e-16\nx0.1y\n")
    run("--lang=ts", "-e", fmt, stdout=fmt_out)
    run("--rt=synth", "--lang=ts", "-e", fmt, stdout=fmt_out)

    # The typed boundary is the ported `expect_number`: same message, same status.
    run("--rt=synth", "--lang=ts", "-e", """
        function main(): void {
            const dynamic: any = "text";
            const number: number = dynamic;
        }
    """, expected=1, error="expected number at typed value boundary")


def test_parallel() -> None:
    loop_src = """
        function gridSum(width: number, height: number): number {
            let total = 0;
            for (let y = 0; y < height; y++) {
                const row = y * 3 + 1;
                for (let x = 0; x < width; x++) {
                    total += row + x;
                }
            }
            return total;
        }
        function fib(n: number): number {
            if (n < 2) return n;
            return fib(n - 1) + fib(n - 2);
        }
        console.log(gridSum(64, 48), fib(32));
    """
    expected = "316416 2178309\n"
    run("--lang=ts", "-e", loop_src, stdout=expected)
    run("--lang=ts", "--parallel", "-e", loop_src, stdout=expected)
    run("--lang=ts", "--parallel=2", "-e", loop_src, stdout=expected)
    with tempfile.TemporaryDirectory() as td:
        src_path = Path(td) / "par.ts"
        exe_path = Path(td) / "par"
        src_path.write_text(loop_src)
        run("--parallel", "--exe", "-o", str(exe_path), str(src_path), stdout="")
        out = subprocess.run([str(exe_path)], capture_output=True, text=True, check=True)
        assert out.stdout == expected, out


if __name__ == "__main__":
    if platform.machine().lower() in ("arm64", "aarch64", "x86_64", "amd64"):
        test_cli()
        test_dos32()
        test_scalar_object()
        test_executable_size()
        test_unused_call_results()
        test_size_report()
        test_strings()
        test_bigint_values()
        test_bigint_arithmetic()
        test_bigint_width()
        test_bigint_bits()
        test_compound_operators()
        test_exponentiation()
        test_bigint_exceptions()
        test_integer_guards_and_freeze()
        test_dynamic_values()
        test_json()
        test_concat_lowering()
        test_nested_blocks_are_not_closures()
        test_examples()
        test_switch()
        test_enums()
        test_call_statements()
        test_templates()
        test_exceptions()
        test_classes()
        test_counter_series()
        test_repeated_field_sum()
        test_scalar_objects()
        test_update_expressions()
        test_function_constructors()
        test_js_methods()
        test_inheritance()
        test_class_factories()
        test_prototype_data()
        test_index_of()
        test_conditional_expressions()
        test_native_property_keys()
        test_builtin_methods()
        test_simd_escape_loop()
        test_loops()
        test_default_parameters()
        test_rest_parameters()
        test_dynamic_method_string()
        test_missing_string_result()
        test_source_imports()
        test_default_imports()
        test_namespace_imports()
        test_star_exports()
        test_generator_syntax()
        test_native_generators()
        test_parse_only()
        test_native_imports()
        test_shared_lifetime()
        test_native_strings_and_handles()
        test_mixed_link()
        test_library()
        test_buffer_integers()
        test_node_buffer()
        test_child_process()
        test_directory_main()
        test_packages()
        test_settled_promises()
        test_namespace_cycle()
        test_commonjs_namespace_cycle()
        test_commonjs_placeholders()
        test_commonjs()
        test_wrapped_modules()
        test_scoped_var()
        test_declaration_lists()
        test_module_expressions()
        test_node_path()
        test_spread_and_destructure()
        test_named_expressions()
        test_native_callbacks()
        test_async_flows()
        test_deno_cli()
        test_process_args()
        test_js_file_modules()
        test_dynamic_classes()
        test_views_dates()
        test_mixed_comparisons()
        test_array_text()
        test_global_functions()
        test_nested_bindings()
        test_native_batches()
        test_compiled_regexp()
        test_regexp()
        test_js_descriptors()
        test_callback_receivers()
        test_collections()
        test_collection_helpers()
        test_node_util()
        test_string_words()
        test_borrowed_compares_and_remainders()
        test_borrowed_elements()
        test_module_variables()
        test_computed_property_sites()
        test_property_sites()
        test_integer_loops()
        test_array_views()
        test_text_literals()
        test_number_slots()
        test_number_updates()
        test_likely_numbers()
        test_object_shapes()
        test_node_url()
        test_node_crypto()
        test_node_os()
        test_promise_read()
        test_node_fs()
        test_parallel()
        test_directory_entries()
        test_field_expressions()
        test_rt_mode()
        print("TypeScript frontend tests passed")
    else:
        print("TypeScript frontend tests require an ARM64 or x86-64 host")
