"""Rust/C RV32 integer profiles, object ABI and optional QEMU execution."""
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[1] / 'cfabric'
with tempfile.TemporaryDirectory() as td:
    root = Path(td)
    for isa in ('imc', 'imac'):
        target = f'riscv32{isa}-unknown-none-elf'
        cmd = [CF, '--target=' + target]
        assert subprocess.check_output(cmd + ['--print-target'], text=True).strip() == 'target=' + target
        src = root / 'main.rs'
        atom = 'target_has_atomic="32"' if isa == 'imac' else 'not(target_has_atomic="32")'
        src.write_text(f'''#[cfg(all(target_os="none", target_arch="riscv32", not(unix),
              target_pointer_width="32", target_feature="m", target_feature="c", {atom}))]
fn main() -> i32 {{ 42 }}
''')
        for obj in (True, False):
            out = root / ('test.o' if obj else 'test.elf')
            subprocess.run(cmd + (['-c'] if obj else []) + [src, '-o', out], check=True)
            data = out.read_bytes()
            assert data[:6] == b'\x7fELF\x01\x01'
            assert struct.unpack_from('<HH', data, 16) == (1 if obj else 2, 243)
            assert struct.unpack_from('<I', data, 36)[0] & 6 == 0
            if not obj and shutil.which('qemu-system-riscv32'):
                cpu = 'rv32,d=false,f=false,zfa=false' + (',a=false,zawrs=false' if isa == 'imc' else '')
                subprocess.run(['qemu-system-riscv32', '-machine', 'virt', '-cpu', cpu,
                                '-nographic', '-bios', 'none', '-kernel', out], timeout=6, check=True)
        c = root / 'test.c'
        c.write_text('#if __riscv_xlen != 32 || !defined(__riscv_float_abi_soft)\n#error bad ABI\n#endif\nint main(void) { return 0; }\n')
        subprocess.run(cmd + ['-c', c, '-o', root / 'c.o'], check=True)
        c.write_text('double scale(double x) { return x * 2.0; }\n')
        result = subprocess.run(cmd + ['-c', c, '-o', root / 'fp.o'], capture_output=True)
        assert result.returncode and b'floating-point' in result.stderr, result.stderr

    # Decode the BSS clear address from the startup LUI/ADDI. C2/C3
    # access data through a different alias from the ELF load address.
    c.write_text('int n; int main(void) { n=9; return n; }\n')
    for chip, entry, dram in [('esp32c2', 0x40380000, 0x3fca0000),
                              ('esp32c3', 0x40380000, 0x3fc80000),
                              ('esp32c5', 0x40800000, 0x40800000),
                              ('esp32c6', 0x40800000, 0x40800000),
                              ('esp32c61', 0x40800000, 0x40800000),
                              ('bl616', 0x62fc1000, 0x62fc1000)]:
        subprocess.run([CF, '--target=' + chip, c, '-o', out], check=True)
        data = out.read_bytes()
        assert struct.unpack_from('<I', data, 24)[0] == entry
        _, off, addr, _, filesz, memsz, _, _ = struct.unpack_from('<8I', data, 52)
        assert addr == entry and memsz > filesz
        hi, lo = struct.unpack_from('<Ii', data, off + 24)
        assert (hi & ~4095) + (lo >> 20) == dram + ((filesz + 7) & ~7)
