#!/usr/bin/env python3
"""Verify src/arch/m68k_enc.c byte-for-byte against GNU m68k-elf-as."""
import os
import shutil
import subprocess
import sys
import tempfile

AS = shutil.which("m68k-elf-as")
OBJCOPY = shutil.which("m68k-elf-objcopy")
if not AS or not OBJCOPY:
    print("SKIP: m68k-elf-as / m68k-elf-objcopy not found", file=sys.stderr)
    sys.exit(77)

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))

ASM_LINES = [
    "move.l %d1, %d0",
    "move.l #0x12345678, %d2",
    "moveq #-5, %d3",
    "move.w #0x4C, -(%sp)",
    "move.l %d0, -(%sp)",
    "move.l (%sp)+, %d1",
    "move.l -12(%a6), %d0",
    "move.l %d0, -16(%a6)",
    "move.b (%a0), %d0",
    "move.w %d1, (%a0)",
    "movea.l %d0, %a0",
    "movea.l #0xDFF000, %a1",
    "move.l %a6, %d0",
    "lea -24(%a6), %a0",
    "lea 0x100(%pc), %a0",
    "lea 0x40000, %a1",
    "ext.w %d0",
    "ext.l %d0",
    "swap %d1",
    "add.l %d1, %d0",
    "addi.l #1000, %d0",
    "adda.l %d1, %a0",
    "adda.l #0x10000, %a0",
    "addq.l #8, %d0",
    "addq.l #4, %sp",
    "sub.l %d1, %d0",
    "subi.l #1000, %d0",
    "subq.l #1, %d2",
    "neg.l %d0",
    "not.l %d0",
    "and.l %d1, %d0",
    "andi.l #0xFF, %d0",
    "or.l %d1, %d0",
    "ori.l #0x8000, %d0",
    "eor.l %d1, %d0",
    "eori.l #1, %d0",
    "mulu.w %d1, %d0",
    "lsl.l #4, %d0",
    "lsl.l %d1, %d0",
    "lsr.l #8, %d0",
    "lsr.l %d1, %d0",
    "asr.l #3, %d0",
    "asr.l %d1, %d0",
    "roxl.l #1, %d2",
    "cmp.l %d1, %d0",
    "cmpi.l #42, %d0",
    "tst.l %d0",
    "slt %d0",
    "bra.w .+0x22",
    "bsr.w .+0x42",
    "bne.w .-0x10",
    "jsr (%a0)",
    "jsr 0x20000",
    "jmp (%a0)",
    "link %a6, #-32",
    "unlk %a6",
    "rts",
    "trap #1",
    "trap #14",
    "nop",
    "stop #0x2700",
]

C_HARNESS = r"""
#include <stdio.h>
#include "m68k_enc.h"

int main(void) {
    uint8_t buf[1024];
    M68kBuf b = {buf, 0, sizeof(buf), false};
    m68k_move_rr(&b, M68K_SZ_L, M68K_D1, M68K_D0);
    m68k_move_imm32_d(&b, 0x12345678u, M68K_D2);
    m68k_moveq(&b, -5, M68K_D3);
    m68k_move_imm16_pre_sp(&b, 0x4Cu);
    m68k_move_d_pre_sp(&b, M68K_SZ_L, M68K_D0);
    m68k_move_post_sp_d(&b, M68K_SZ_L, M68K_D1);
    m68k_move_disp_to_d(&b, M68K_SZ_L, M68K_FP, -12, M68K_D0);
    m68k_move_d_to_disp(&b, M68K_SZ_L, M68K_D0, M68K_FP, -16);
    m68k_move_ind_to_d(&b, M68K_SZ_B, M68K_A0, M68K_D0);
    m68k_move_d_to_ind(&b, M68K_SZ_W, M68K_D1, M68K_A0);
    m68k_movea_l_d(&b, M68K_D0, M68K_A0);
    m68k_movea_l_imm(&b, 0xDFF000u, M68K_A1);
    m68k_move_a_to_d(&b, M68K_FP, M68K_D0);
    m68k_lea_disp(&b, M68K_FP, -24, M68K_A0);
    m68k_lea_pc(&b, 0x100, M68K_A0);
    m68k_lea_abs(&b, 0x40000u, M68K_A1);
    m68k_ext_w(&b, M68K_D0);
    m68k_ext_l(&b, M68K_D0);
    m68k_swap(&b, M68K_D1);
    m68k_add_l_rr(&b, M68K_D1, M68K_D0);
    m68k_addi_l(&b, 1000u, M68K_D0);
    m68k_adda_l_d(&b, M68K_D1, M68K_A0);
    m68k_adda_l_imm(&b, 0x10000u, M68K_A0);
    m68k_addq_l_d(&b, 8, M68K_D0);
    m68k_addq_l_a(&b, 4, M68K_SP);
    m68k_sub_l_rr(&b, M68K_D1, M68K_D0);
    m68k_subi_l(&b, 1000u, M68K_D0);
    m68k_subq_l_d(&b, 1, M68K_D2);
    m68k_neg_l(&b, M68K_D0);
    m68k_not_l(&b, M68K_D0);
    m68k_and_l_rr(&b, M68K_D1, M68K_D0);
    m68k_andi_l(&b, 0xFFu, M68K_D0);
    m68k_or_l_rr(&b, M68K_D1, M68K_D0);
    m68k_ori_l(&b, 0x8000u, M68K_D0);
    m68k_eor_l_rr(&b, M68K_D1, M68K_D0);
    m68k_eori_l(&b, 1u, M68K_D0);
    m68k_mulu_w(&b, M68K_D1, M68K_D0);
    m68k_lsl_l_imm(&b, 4, M68K_D0);
    m68k_lsl_l_rr(&b, M68K_D1, M68K_D0);
    m68k_lsr_l_imm(&b, 8, M68K_D0);
    m68k_lsr_l_rr(&b, M68K_D1, M68K_D0);
    m68k_asr_l_imm(&b, 3, M68K_D0);
    m68k_asr_l_rr(&b, M68K_D1, M68K_D0);
    m68k_roxl_l_1(&b, M68K_D2);
    m68k_cmp_l_rr(&b, M68K_D1, M68K_D0);
    m68k_cmpi_l(&b, 42u, M68K_D0);
    m68k_tst_l(&b, M68K_D0);
    m68k_scc(&b, M68K_CC_LT, M68K_D0);
    m68k_bra_w(&b, 0x20);
    m68k_bsr_w(&b, 0x40);
    m68k_bcc_w(&b, M68K_CC_NE, -0x12);
    m68k_jsr_ind(&b, M68K_A0);
    m68k_jsr_abs(&b, 0x20000u);
    m68k_jmp_ind(&b, M68K_A0);
    m68k_link(&b, M68K_FP, -32);
    m68k_unlk(&b, M68K_FP);
    m68k_rts(&b);
    m68k_trap(&b, 1);
    m68k_trap(&b, 14);
    m68k_nop(&b);
    m68k_stop(&b, 0x2700u);
    fwrite(buf, 1, b.off, stdout);
    return 0;
}
"""

def main():
    with tempfile.TemporaryDirectory() as td:
        s_path = os.path.join(td, "ref.s")
        o_path = os.path.join(td, "ref.o")
        bin_path = os.path.join(td, "ref.bin")
        with open(s_path, "w") as f:
            f.write(".text\n")
            for line in ASM_LINES:
                f.write("    " + line + "\n")
        subprocess.run([AS, "-m68000", "-o", o_path, s_path], check=True)
        subprocess.run([OBJCOPY, "-O", "binary", o_path, bin_path], check=True)
        ref = open(bin_path, "rb").read()

        c_path = os.path.join(td, "test_enc.c")
        exe_path = os.path.join(td, "test_enc")
        with open(c_path, "w") as f:
            f.write(C_HARNESS)
        subprocess.run(
            ["cc", "-O2", "-std=c99", f"-I{ROOT}/src/arch",
             c_path, f"{ROOT}/src/arch/m68k_enc.c", "-o", exe_path],
            check=True,
        )
        got = subprocess.check_output([exe_path])

        if got != ref:
            print(f"FAIL: len got={len(got)} ref={len(ref)}", file=sys.stderr)
            for i in range(min(len(got), len(ref))):
                if got[i] != ref[i]:
                    print(f"First mismatch at byte {i}: got=0x{got[i]:02X} ref=0x{ref[i]:02X}", file=sys.stderr)
                    break
            sys.exit(1)
        print(f"OK: {len(ASM_LINES)}/{len(ASM_LINES)} 68000 instructions ({len(got)} bytes) matched m68k-elf-as")

if __name__ == "__main__":
    main()
