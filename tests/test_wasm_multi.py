#!/usr/bin/env python3
"""Cross-language WebAssembly verification suite (Python, C, TypeScript, --target=wasm, --wasm-js, --wasm-wasi)."""
import importlib.util
import json
import os
import shutil
import subprocess
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CF = os.path.join(REPO, "cfabric")
HAS_VALIDATE = shutil.which("wasm-validate") is not None
HAS_BUN = shutil.which("bun") is not None


def wasm_validate(path):
    if HAS_VALIDATE:
        r = subprocess.run(["wasm-validate", path], capture_output=True, text=True)
        assert r.returncode == 0, f"wasm-validate failed on {path}:\n{r.stderr}"


def test_python_wasm_all_10():
    names = (
        "collatz", "fib_rec", "gcd_sum", "harmonic", "mandelbrot",
        "pi_leibniz", "sieve_count", "sin_sum", "sqrt_sum", "sum_sq",
    )
    with tempfile.TemporaryDirectory() as td:
        for name in names:
            src = os.path.join(REPO, "bench", "python", f"{name}.py")
            out = os.path.join(td, f"{name}.wasm")
            mjs = os.path.join(td, f"{name}.mjs")
            # Build with --target=wasm and --wasm-js
            r = subprocess.run([CF, "--target=wasm", "--wasm-js", "-o", out, src], capture_output=True, text=True)
            assert r.returncode == 0, f"{name}: compile failed:\n{r.stderr}"
            assert os.path.getsize(out) < 1024, f"{name}: expected < 1 KB, got {os.path.getsize(out)} B"
            assert os.path.isfile(mjs), f"{name}: missing .mjs glue"
            wasm_validate(out)

            # Reference value from CPython
            sp = importlib.util.spec_from_file_location(f"py_{name}", src)
            mod = importlib.util.module_from_spec(sp)
            sp.loader.exec_module(mod)
            expected = mod.run()

            # Execute via generated .mjs glue in Node (clean exports.run!)
            driver = (
                f"import fs from 'fs';\n"
                f"import {{ instantiate }} from {mjs!r};\n"
                f"const {{ exports }} = await instantiate(fs.readFileSync({out!r}));\n"
                f"if (typeof exports.run !== 'function') throw new Error('missing clean export run');\n"
                f"const res = exports.run();\n"
                f"console.log(typeof res === 'bigint' ? res.toString() : String(res));\n"
            )
            nr = subprocess.run(["node", "--input-type=module", "-e", driver], capture_output=True, text=True)
            assert nr.returncode == 0, f"{name}: node failed:\n{nr.stderr}"
            got = int(nr.stdout.strip())
            assert got == expected, f"{name}: got {got}, expected {expected}"

            if HAS_BUN and name == "collatz":
                br = subprocess.run(["bun", "-e", driver], capture_output=True, text=True)
                assert br.returncode == 0 and int(br.stdout.strip()) == expected, f"bun failed: {br.stdout} {br.stderr}"


def test_c_wasm():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "calc.c")
        out = os.path.join(td, "calc.wasm")
        with open(src, "w") as f:
            f.write("""long long fact(long long n) {
    long long r = 1;
    for (long long i = 2; i <= n; i++) r *= i;
    return r;
}
int main(void) { return (int)fact(6); }
""")
        r = subprocess.run([CF, "--target=wasm", "--wasm-js", "-o", out, src], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        wasm_validate(out)
        mjs = os.path.join(td, "calc.mjs")
        driver = (
            f"import fs from 'fs';\n"
            f"import {{ instantiate }} from {mjs!r};\n"
            f"const {{ exports }} = await instantiate(fs.readFileSync({out!r}));\n"
            f"console.log(String(exports.fact(6n)));\n"
        )
        nr = subprocess.run(["node", "--input-type=module", "-e", driver], capture_output=True, text=True)
        assert nr.returncode == 0 and nr.stdout.strip() == "720", f"{nr.stdout} {nr.stderr}"


def test_ts_wasm():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "calc.ts")
        out = os.path.join(td, "calc.wasm")
        with open(src, "w") as f:
            f.write("""function sumTo(n: number): number {
    let s: number = 0;
    let i: number = 0;
    while (i <= n) {
        s = s + i;
        i = i + 1;
    }
    return s;
}
function main(): number {
    return sumTo(100);
}
""")
        r = subprocess.run([CF, "--target=wasm", "--wasm-js", "-o", out, src], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        wasm_validate(out)
        mjs = os.path.join(td, "calc.mjs")
        driver = (
            f"import fs from 'fs';\n"
            f"import {{ instantiate }} from {mjs!r};\n"
            f"const {{ exports }} = await instantiate(fs.readFileSync({out!r}));\n"
            f"console.log(String(exports.main()));\n"
        )
        nr = subprocess.run(["node", "--input-type=module", "-e", driver], capture_output=True, text=True)
        assert nr.returncode == 0 and nr.stdout.strip() in ("5050", "5050.0"), f"{nr.stdout} {nr.stderr}"


def test_wasm_wasi():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "w.c")
        out = os.path.join(td, "w.wasm")
        with open(src, "w") as f:
            f.write("int main(void) { return 42; }\n")
        r = subprocess.run([CF, "--target=wasm32-wasi", "-o", out, src], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        wasm_validate(out)
        js = (
            f"const fs = require('fs');\n"
            f"const mod = new WebAssembly.Module(fs.readFileSync({out!r}));\n"
            f"let code = -1;\n"
            f"const inst = new WebAssembly.Instance(mod, {{\n"
            f"  wasi_snapshot_preview1: {{ proc_exit: (c) => {{ code = c; }} }},\n"
            f"}});\n"
            f"inst.exports._start();\n"
            f"if (code !== 42) throw new Error('bad exit code ' + code);\n"
            f"console.log('OK_WASI');\n"
        )
        nr = subprocess.run(["node", "-e", js], capture_output=True, text=True)
        assert nr.returncode == 0 and "OK_WASI" in nr.stdout, f"{nr.stdout} {nr.stderr}"


if __name__ == "__main__":
    for fn in (test_python_wasm_all_10, test_c_wasm, test_ts_wasm, test_wasm_wasi):
        fn()
        print(f"PASS {fn.__name__}")
    print("PASS: all cross-language WASM tests passed")
