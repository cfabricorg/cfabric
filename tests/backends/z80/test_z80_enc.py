#!/usr/bin/env python3
"""Verify CFabric's Z80 encoder against sjasmplus."""
import ctypes
import os
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
ENC_C = os.path.join(ROOT, "src", "arch", "z80_enc.c")
ENC_H = os.path.join(ROOT, "src", "arch", "z80_enc.h")

def main():
    with tempfile.TemporaryDirectory() as td:
        so_path = os.path.join(td, "z80_enc.so")
        subprocess.check_call([
            "cc", "-shared", "-fPIC", "-O2", "-I", os.path.dirname(ENC_H),
            ENC_C, "-o", so_path
        ])
        lib = ctypes.CDLL(so_path)

        class Z80Buf(ctypes.Structure):
            _fields_ = [
                ("buf", ctypes.POINTER(ctypes.c_uint8)),
                ("off", ctypes.c_uint32),
                ("cap", ctypes.c_uint32),
            ]

        buf = (ctypes.c_uint8 * 64)()
        zb = Z80Buf(buf, 0, 64)

        cases = [
            ("nop", lambda: lib.z80_nop(ctypes.byref(zb))),
            ("halt", lambda: lib.z80_halt(ctypes.byref(zb))),
            ("ld hl, 0x1234", lambda: lib.z80_ld_rr_nn(ctypes.byref(zb), 2, 0x1234)),
            ("ld de, 0x5678", lambda: lib.z80_ld_rr_nn(ctypes.byref(zb), 1, 0x5678)),
            ("add hl, de", lambda: lib.z80_add_hl_rr(ctypes.byref(zb), 1)),
            ("sbc hl, de", lambda: lib.z80_sbc_hl_rr(ctypes.byref(zb), 1)),
            ("push ix", lambda: lib.z80_push_ix(ctypes.byref(zb))),
            ("pop ix", lambda: lib.z80_pop_ix(ctypes.byref(zb))),
            ("ld l, (ix-2)", lambda: lib.z80_ld_r_ixd(ctypes.byref(zb), 5, ctypes.c_int8(-2))),
            ("ld (ix-2), l", lambda: lib.z80_ld_ixd_r(ctypes.byref(zb), ctypes.c_int8(-2), 5)),
            ("jp 0x0100", lambda: lib.z80_jp(ctypes.byref(zb), 0x0100)),
            ("call 0x0005", lambda: lib.z80_call(ctypes.byref(zb), 0x0005)),
            ("ret", lambda: lib.z80_ret(ctypes.byref(zb))),
        ]

        asm_path = os.path.join(td, "ref.asm")
        bin_path = os.path.join(td, "ref.bin")

        for asm, fn in cases:
            zb.off = 0
            fn()
            got = bytes(buf[:zb.off])

            with open(asm_path, "w") as f:
                f.write(f"    org 0\n    {asm}\n")
            subprocess.check_call(
                ["sjasmplus", "--raw=" + bin_path, asm_path],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )
            with open(bin_path, "rb") as f:
                exp = f.read()

            assert got == exp, f"Mismatch for '{asm}': got {got.hex()} != exp {exp.hex()}"

        print(f"test_z80_enc: {len(cases)}/{len(cases)} instructions matched sjasmplus")

if __name__ == "__main__":
    main()
