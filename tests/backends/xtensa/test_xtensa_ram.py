"""Check ESP RAM entry points and segment placement independently of QEMU sim."""
from pathlib import Path
import struct
import subprocess
import tempfile

cf = Path(__file__).resolve().parents[3] / "cfabric"
with tempfile.TemporaryDirectory() as td:
    src = Path(td) / "probe.c"
    out = src.with_suffix(".elf")
    src.write_text('int x; int main(void) { char *s = "probe"; x = s[0]; return x; }')
    for chip, entry, strings in [('esp32', 0x40081000, 0x3ffb2000),
                                  ('esp32s2', 0x40031000, 0x3ffd0000),
                                  ('esp32s3', 0x40381000, 0x3fcb0000)]:
        target = f'xtensa-{chip}-none-elf'
        subprocess.run([cf, '--target=' + target, src, '-o', out], check=True)
        data = out.read_bytes()
        assert struct.unpack_from('<HHII', data, 16) == (2, 94, 1, entry)
        count = struct.unpack_from('<H', data, 44)[0]
        segments = [struct.unpack_from('<8I', data, 52 + 32*i) for i in range(count)]
        assert segments[0][2] == entry
        assert segments[1][2] == strings
        assert data[segments[1][1]:].startswith(b'probe')
        for _, off, addr, _, size, mem, _, align in segments:
            assert off + size <= len(data) and size <= mem
            assert off % align == addr % align and addr < 0x50000000
