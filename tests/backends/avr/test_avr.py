"""Compile flash images and check main's return value on QEMU's Arduino Uno."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
QEMU = shutil.which("qemu-system-avr")

CASES = {
    "types": ("""#include <stdint.h>
#if !defined(__AVR__) || !defined(__AVR_ATmega328P__) || __AVR_ARCH__ != 5
#error wrong target
#endif
int main(void) {
    return 1000*sizeof(int) + 100*sizeof(void*) + 10*sizeof(long) + sizeof(uint8_t);
}""", 2241),
    "call": ("""int f(int x, int y) { return x*y + 3; }
volatile int g = 7;
int main(void) { return f(g, 9); }""", 66),
    "recursion": ("""int fib(int n) { return n < 2 ? n : fib(n-1) + fib(n-2); }
int main(void) { return fib(9); }""", 34),
    "array": ("""int main(void) {
    volatile int a[45];
    int s = 0;
    for (int i = 0; i < 45; i++) a[i] = i * 7;
    for (int j = 0; j < 45; j++) s += a[j];
    return s;
}""", 6930),
    "strings": ("""volatile int i = 2;
int main(void) { const char *s = "Hello"; return s[i]; }""", 108),
    "signed": ("""volatile int a = -101, b = 7;
int main(void) { return (a/b)*10 + a%b; }""", -143),
    "unsigned": ("""volatile unsigned a = 60001, b = 301;
int main(void) { return a > b ? a/b + a%b : 0; }""", 301),
    "long": ("""volatile unsigned long a = 0x1234ffffUL;
volatile int n = 16;
int main(void) { return (a + 1UL) >> n; }""", 0x1235),
    "shift": ("""volatile int x = -2047, n = 3;
int main(void) { return ((x >> n) ^ (n << n)) & 511; }""", 280),
    "bytes": ("""volatile signed char s = -3;
volatile unsigned char u = 255;
int main(void) { return s + u; }""", 252),
    "indirect": ("""int inc(int x) { return x+1; }
int (*volatile fp)(int) = inc;
int main(void) { return fp(41); }""", 42),
}


def decode_hex(path):
    lines = path.read_text().splitlines()
    assert lines.pop() == ":00000001FF"
    image = bytearray()
    for line in lines:
        assert line.startswith(":")
        data = bytes.fromhex(line[1:])
        assert sum(data) % 256 == 0 and data[0] == len(data) - 5
        assert data[3] == 0 and int.from_bytes(data[1:3], "big") == len(image)
        image.extend(data[4:-1])
    return image


def run(image):
    cmd = [QEMU, "-M", "uno", "-bios", image, "-display", "none", "-monitor", "stdio"]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as proc:
        try:
            time.sleep(0.2)
            out, _ = proc.communicate("info registers\nquit\n", timeout=5)
        finally:
            if proc.poll() is None:
                proc.kill()
    assert proc.returncode == 0 and re.search(r"SP:\s+08ff", out), out
    pc = int(re.search(r"PC:\s+([0-9a-f]+)", out)[1], 16)
    assert image.read_bytes()[pc:pc+2] == b"\xff\xcf", out
    regs = dict(re.findall(r"R\[(\d+)\]:\s+([0-9a-f]+)", out))
    return int(regs["25"] + regs["24"], 16)


def check_images(directory):
    source = directory / "program.c"
    raw = directory / "flash.bin"
    for name, (code, expected) in CASES.items():
        source.write_text(code + "\n")
        for opt, extensions in [("-O0", (".hex", ".IHEX")), ("-O2", (".ihex", ".HEX"))]:
            subprocess.run([ROOT / "cfabric", opt, "--arch=avr", "-o", raw, source], check=True)
            for ext in extensions:
                ihex = raw.with_suffix(ext)
                subprocess.run([ROOT / "cfabric", opt, "--target=atmega328p",
                                "-o", ihex, source], check=True)
                assert decode_hex(ihex) == raw.read_bytes(), (name, opt, ext)
            if QEMU:
                result = run(raw)
                assert result == expected & 65535, (name, opt, result, expected)
        print("PASS", name)
    for code, error in [
        ("int f(void) { return 1; }", "main"),
        ("volatile char buf[2048]; int main(void) { return buf[0]; }", "SRAM"),
        ("volatile int x; int main(void) {" + "x++;" * 650 + "return x;}", "flash"),
        ("extern int foo(void); int main(void) { return foo(); }", "foo"),
    ]:
        source.write_text(code + "\n")
        p = subprocess.run([ROOT / "cfabric", "--arch=avr", "-o", raw, source],
                           capture_output=True, text=True)
        assert p.returncode and error in p.stderr, p
    if not QEMU:
        print("SKIP execution (qemu-system-avr unavailable)")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check_images(Path(tmp))
