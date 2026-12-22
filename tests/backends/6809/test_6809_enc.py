#!/usr/bin/env python3
"""Golden-vector tests for src/arch/m6809_enc.c.

The expected bytes come from the Motorola 6809 opcode map (cross-checked with
MAME's m6809 disassembler table).  tests/backends/6809/m6809_enc_probe.c encodes one
instruction per line and this script compares the resulting bytes.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
PROBE = os.path.join(ROOT, "tests", "backends", "6809", "m6809_enc_probe.c")
ENC = os.path.join(ROOT, "src", "arch", "m6809_enc.c")
ARCH = os.path.join(ROOT, "src", "arch")

EXPECTED = {
    "lda_imm":     "86 12",
    "lda_ext":     "b6 12 34",
    "lda_idx0":    "a6 84",
    "lda_idx5":    "a6 05",
    "lda_idxm100": "a6 88 9c",
    "lda_idx500":  "a6 89 01 f4",
    "lda_ind_x":   "a6 94",
    "ldb_imm":     "c6 34",
    "ldx_imm":     "8e 12 34",
    "ldd_imm":     "cc 12 34",
    "ldy_imm":     "10 8e 12 34",
    "ldy_4s":      "10 ae 64",
    "std_x":       "ed 84",
    "addd_imm1":   "c3 00 01",
    "subd_m2u":    "a3 5e",
    "cmpd_imm5":   "10 83 00 05",
    "cmpd_s":      "10 a3 e4",
    "jsr_bios":    "bd f1 92",
    "jsr_x":       "ad 84",
    "pshs_d":      "34 06",
    "puls_u":      "35 40",
    "pshu_y":      "36 20",
    "tfr_s_u":     "1f 43",
    "tfr_u_d":     "1f 30",
    "tfr_b_a":     "1f 98",
    "leas_m4s":    "32 7c",
    "leax_4x":     "30 04",
    "leax_d_y":    "30 ab",
    "leax_b_x":    "30 85",
    "leax_a_x":    "30 86",
    "rts":         "39",
    "swi":         "3f",
    "nop":         "12",
    "mul":         "3d",
    "sex":         "1d",
    "bra_2":       "20 02",
    "bne_m3":      "26 fd",
    "lbra":        "16 00 00",
    "lbsr":        "17 00 00",
    "coma":        "43",
    "comb":        "53",
    "aslb":        "58",
    "rola":        "49",
    "lsra":        "44",
    "rorb":        "56",
    "asra":        "47",
    "neg_x":       "60 84",
    "inc_3s":      "6c 63",
    "asl_5s":      "68 65",
    "rol_4s":      "69 64",
    "clr_c823":    "7f c8 23",
}


def main():
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "m6809_enc_probe")
        r = subprocess.run(
            ["cc", "-O2", "-std=c99", "-Wall", "-Wextra", f"-I{ARCH}", PROBE, ENC, "-o", exe],
            capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
            return 1
        out = subprocess.run([exe], capture_output=True, text=True, check=True).stdout

    failures = []
    seen = 0
    for line in out.splitlines():
        if ":" not in line:
            continue
        name, rest = line.split(":", 1)
        got = rest.strip()
        want = EXPECTED.get(name)
        seen += 1
        if want is None:
            print(f"test_6809_enc [{name}]: no expectation", file=sys.stderr)
            failures.append(name)
        elif got != want:
            print(f"FAIL {name}: got [{got}] want [{want}]", file=sys.stderr)
            failures.append(name)
        else:
            print(f"test_6809_enc [{name}]: PASS")

    missing = set(EXPECTED) - {l.split(":", 1)[0] for l in out.splitlines() if ":" in l}
    for name in sorted(missing):
        print(f"FAIL {name}: probe did not emit a case", file=sys.stderr)
        failures.append(name)

    if failures:
        print(f"test_6809_enc: {len(failures)} failure(s): {', '.join(failures)}")
        return 1
    print(f"test_6809_enc: {seen}/{seen} cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
