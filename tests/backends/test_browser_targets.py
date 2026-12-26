#!/usr/bin/env python3
"""Browser guest regressions. Cross builds cannot rely on system toolchains."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"
NODE = shutil.which("node")

V = """fn triangle(n int) int { return n * (n + 1) / 2 }
fn main() {
    $if wasm32 {
        println('target-wasm')
    } $else $if riscv64 {
        println('target-rv64')
    } $else $if rv32 {
        println('target-rv32')
    } $else {
        println('wrong-target')
    }
    println(triangle(12))
}
"""

ASM = """.arch armv8-a
.text
.global main
main:
    mov x2, #9
    mov x1, #5
    mul x0, x2, x1
    sub x0, x0, x1
    ret
"""

NODE_RUNNER = r"""
const mod = new WebAssembly.Module(require('fs').readFileSync(process.argv[1]));
const str = p => {
    const b = Buffer.from(instance.exports.memory.buffer);
    return b.toString('utf8', Number(p), b.indexOf(0,Number(p)));
};
const env = {
    printf: (p,...values) => {
        process.stdout.write(str(p).replace(/%l*[di]/g, () => String(values.shift())));
        return 0n;
    },
    puts: p => {console.log(str(p));return 0n;},
    fgets: (p,n,stream) => {
        if (stream !== 1n || n < 4n) throw Error('bad stdin');
        new Uint8Array(instance.exports.memory.buffer, Number(p), 4).set([67,70,10,0]);
        return p;
    }
};
const instance = new WebAssembly.Instance(mod,{env,wasi_snapshot_preview1:{proc_exit:process.exit}});
const rc=instance.exports.main();
if(Number(rc)!==Number(process.argv[2]))throw Error('wrong return value '+rc);
"""


def build(source, target, suffix, *args):
    dest = source.with_suffix("." + suffix)
    subprocess.run([CF, "--target=" + target, *args, "-o", dest, source],
                   env={**os.environ, "PATH": ""}, check=True, timeout=30)
    return dest


def check(source, text, expected, rc=0, flags=()):
    source.write_text(text)
    if expected is not None:
        for target in ("wasm", "wasm32-wasi"):
            path = build(source, target, target, "--wasm-names", *flags)
            assert path.read_bytes().startswith(b"\0asm"), source
            if NODE:
                output = subprocess.check_output([NODE, "-e", NODE_RUNNER, path, str(rc)], text=True)
                assert output == expected, (source, output)
    for arch, bits in (("rv32", 1), ("rv64", 2)):
        for mode, kind in (("-c", 1), ("--exe", 2)):
            path = build(source, arch + "-linux", arch, mode, *flags)
            data = path.read_bytes()
            assert data[:6] == b"\x7fELF" + bytes([bits, 1]), (source, arch)
            assert int.from_bytes(data[18:20], "little") == 243, (source, arch)
            assert int.from_bytes(data[16:18], "little") == kind, (source, arch, mode)
            if source.suffix == ".v":
                assert ("target-" + arch).encode() in data and b"wrong-target" not in data
            if mode == "--exe":
                # The guest libc lacks the macOS errno accessor and the newer
                # spawn extension from the unused TS subprocess implementation.
                for name in (b"__error\0", b"posix_spawn_file_actions_addchdir_np\0", b"__cf_ts_log_parts\0"):
                    assert name not in data, (source, arch, name)
    print("PASS", source.name)


def main():
    enabled = set(sys.argv[1:])
    if not NODE:
        print("SKIP Wasm execution (node not found)")
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        check(d / "leaf.s", ASM, "", 40)
        for bad in ("ret", "mov x0, #7", "mov x0, x1; ret", "wfe; ret"):
            path = d / "bad.s"
            path.write_text("main: " + bad + "\n")
            run = subprocess.run([CF, "--target=wasm", "-o", d / "bad.wasm", path], capture_output=True)
            assert run.returncode == 1, (bad, run)
        if not enabled or "v" in enabled:
            check(d / "triangle.v", V, "target-wasm\n78\n")
        if not enabled or "c" in enabled:
            check(d / "line.c", '#include <stdio.h>\nint main(void) { char line[8]; '
                  'if (!fgets(line, 8, stdin)) return 1; puts(line); return 0; }', "CF\n\n")
        if not enabled or "holyc" in enabled:
            check(d / "loop.hc", 'I32 n; for(n=1;n<3;n++) "%d * 3 = %d\\n", n, n*3;\n',
                  "1 * 3 = 3\n2 * 3 = 6\n")
        if not enabled or "python" in enabled:
            check(d / "product.py", "n = 1\nfor i in range(1,6):\n    n *= i\nprint(n)\n", "120\n")
            check(d / "scale.py", "@hw\ndef scale(x: int) -> int:\n    return x*3+2\nprint(scale(14))\n",
                  "44\n", flags=("--lang=micropython",))
        if not enabled or {"c", "ts"} <= enabled:
            check(d / "log.ts", 'let n = 12;\nconsole.log("result " + n);\n', None)
        if not enabled or "tforth" in enabled:
            check(d / "cube.tforth", ": cube ( i64 -- i64 ) dup dup * * ;\n: main ( -- i64 ) 5 cube . 0 ;\n",
                  "125\n")


if __name__ == "__main__":
    main()
