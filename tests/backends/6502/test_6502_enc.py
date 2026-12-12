#!/usr/bin/env python3
"""Verify CFabric's MOS 6502 encoder against ca65."""
import os
import subprocess
import tempfile
import shutil

CASES = [
    ("lda #$42",            "m6502_lda_imm(&b, 0x42u);"),
    ("lda $02",             "m6502_lda_zp(&b, 0x02u);"),
    ("lda $1234",           "m6502_lda_abs(&b, 0x1234u);"),
    ("lda ($08),y",         "m6502_lda_indy(&b, 0x08u);"),
    ("sta ($08),y",         "m6502_sta_indy(&b, 0x08u);"),
    ("ldy #$10",            "m6502_ldy_imm(&b, 0x10u);"),
    ("clc",                 "m6502_clc(&b);"),
    ("adc $04",             "m6502_adc_zp(&b, 0x04u);"),
    ("sec",                 "m6502_sec(&b);"),
    ("sbc $04",             "m6502_sbc_zp(&b, 0x04u);"),
    ("eor #$80",            "m6502_eor_imm(&b, 0x80u);"),
    ("asl $02",             "m6502_asl_zp(&b, 0x02u);"),
    ("rol $03",             "m6502_rol_zp(&b, 0x03u);"),
    ("bne *+5",             "m6502_bne(&b, 3);"),
    ("jsr $ffd2",           "m6502_jsr(&b, 0xffd2u);"),
    ("jmp $080d",           "m6502_jmp(&b, 0x080du);"),
    ("rts",                 "m6502_rts(&b);"),
]

def main():
    ca65 = shutil.which("ca65")
    ld65 = shutil.which("ld65")
    if not ca65 or not ld65:
        print("ca65/ld65 not found")
        return 1

    with tempfile.TemporaryDirectory() as td:
        asm_path = os.path.join(td, "ref.s")
        obj_path = os.path.join(td, "ref.o")
        bin_path = os.path.join(td, "ref.bin")
        cfg_path = os.path.join(td, "raw.cfg")
        with open(cfg_path, "w") as f:
            f.write("MEMORY { RAM: start = $0800, size = $1000, file = %O; }\n"
                    "SEGMENTS { CODE: load = RAM, type = ro; }\n")
        with open(asm_path, "w") as f:
            f.write('.segment "CODE"\n')
            for insn, _ in CASES:
                f.write(f"    {insn}\n")
        subprocess.check_call([ca65, asm_path, "-o", obj_path])
        subprocess.check_call([ld65, "-C", cfg_path, obj_path, "-o", bin_path])
        ref_bytes = open(bin_path, "rb").read()

        c_path = os.path.join(td, "probe.c")
        exe_path = os.path.join(td, "probe")
        calls = "\n    ".join(c for _, c in CASES)
        with open(c_path, "w") as f:
            f.write(f"""#include <stdio.h>
#include "src/arch/m6502_enc.h"
int main(void) {{
    uint8_t buf[256];
    M6502Buf b = {{ buf, 0, sizeof(buf) }};
    {calls}
    for (uint32_t i = 0; i < b.off; i++) printf("%02x", buf[i]);
    return 0;
}}
""")
        subprocess.check_call(["cc", "-I.", c_path, "src/arch/m6502_enc.c", "-o", exe_path])
        got_hex = subprocess.check_output([exe_path], text=True).strip()
        got_bytes = bytes.fromhex(got_hex)
        if got_bytes != ref_bytes:
            print(f"MISMATCH:\n  got: {got_bytes.hex()}\n  ref: {ref_bytes.hex()}")
            return 1
        print(f"OK: {len(CASES)}/{len(CASES)} instructions ({len(ref_bytes)} bytes) matched ca65")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
