#!/usr/bin/env python3
"""Regression tests for Tier-0 assembly audit fixes (ASM-01..ASM-17, ASM-19)."""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def assemble_obj(src, arch="x64"):
    with tempfile.TemporaryDirectory() as td:
        s_path = os.path.join(td, "t.s")
        o_path = os.path.join(td, "t.o")
        with open(s_path, "w") as f:
            f.write(src)
        r = subprocess.run([CF, f"--arch={arch}", "-c", s_path, "-o", o_path],
                           capture_output=True, text=True, timeout=20)
        if r.returncode != 0:
            return r, b"", b""
        with open(o_path, "rb") as f:
            obj = f.read()
        # Extract .text section bytes from ELF64/ELF32
        text = extract_elf_section(obj, b".text")
        return r, obj, text


def extract_elf_section(obj, target_name):
    ei_class = obj[4]
    if ei_class == 2:  # ELF64
        e_shoff = struct.unpack_from("<Q", obj, 40)[0]
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", obj, 58)
        shstr_off = struct.unpack_from("<Q", obj, e_shoff + e_shstrndx * e_shentsize + 24)[0]
        for i in range(e_shnum):
            base = e_shoff + i * e_shentsize
            sh_name = struct.unpack_from("<I", obj, base)[0]
            end = obj.index(b"\x00", shstr_off + sh_name)
            name = obj[shstr_off + sh_name:end]
            if name == target_name:
                off, sz = struct.unpack_from("<QQ", obj, base + 24)
                return obj[off:off + sz]
    elif ei_class == 1:  # ELF32
        e_shoff = struct.unpack_from("<I", obj, 32)[0]
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", obj, 46)
        shstr_off = struct.unpack_from("<I", obj, e_shoff + e_shstrndx * e_shentsize + 16)[0]
        for i in range(e_shnum):
            base = e_shoff + i * e_shentsize
            sh_name = struct.unpack_from("<I", obj, base)[0]
            end = obj.index(b"\x00", shstr_off + sh_name)
            name = obj[shstr_off + sh_name:end]
            if name == target_name:
                off, sz = struct.unpack_from("<II", obj, base + 16)
                return obj[off:off + sz]
    return b""


class TestAssemblyAuditFixes(unittest.TestCase):
    def test_asm01_arpl_encoding(self):
        r, _, text = assemble_obj(".text\narpl %bx, (%eax)\n", arch="i386")
        self.assertEqual(r.returncode, 0, r.stderr)
        # ARPL r/m16, r16 -> 63 18 (mod=00, reg=3(%bx), rm=0(%eax))
        self.assertEqual(text, bytes([0x63, 0x18]))

    def test_asm02_movq_xmm_gp_and_sse_mem_dst(self):
        r, _, text = assemble_obj(".text\nmovq %xmm3, %rax\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        # 66 48 0F 7E D8 (reg=xmm3, rm=rax)
        self.assertEqual(text, bytes([0x66, 0x48, 0x0F, 0x7E, 0xD8]))

        r2, _, _ = assemble_obj(".text\npxor %xmm1, (%rax)\n")
        self.assertNotEqual(r2.returncode, 0)

        r3, _, text3 = assemble_obj(".text\nmovlps %xmm1, (%rax)\n")
        self.assertEqual(r3.returncode, 0, r3.stderr)
        self.assertEqual(text3, bytes([0x0F, 0x13, 0x08]))

    def test_asm03_pshufhw_pshuflw_prefixes(self):
        r, _, text = assemble_obj(
            ".text\npshufhw $0x1b, %xmm0, %xmm1\npshuflw $0x1b, %xmm0, %xmm1\n"
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(text, bytes([0xF3, 0x0F, 0x70, 0xC8, 0x1B,
                                      0xF2, 0x0F, 0x70, 0xC8, 0x1B]))

    def test_asm04_scasb_scasl_opcodes(self):
        r, _, text = assemble_obj(".text\nscasb\nscasl\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(text, bytes([0xAE, 0xAF]))

    def test_asm05_alu_reg_mem_segment_prefix(self):
        r, _, text = assemble_obj(".text\naddq %rax, %gs:0x10\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(text[0], 0x65)

    def test_asm06_imul_3op_rex_b(self):
        r, _, text = assemble_obj(".text\nimulq $5, %r8, %rax\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        # 49 6B C0 05 (REX.W | REX.B = 0x49)
        self.assertEqual(text, bytes([0x49, 0x6B, 0xC0, 0x05]))

    def test_asm07_invpcid_opcode(self):
        r, _, text = assemble_obj(".text\ninvpcid (%rdi), %rax\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(text, bytes([0x66, 0x0F, 0x38, 0x82, 0x07]))

    def test_asm08_invept_rex_r(self):
        r, _, text = assemble_obj(".text\ninvept (%rdi), %r8\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        # 66 44 0F 38 80 07 (REX.R = 0x44)
        self.assertEqual(text, bytes([0x66, 0x44, 0x0F, 0x38, 0x80, 0x07]))

    def test_asm09_multiline_block_comment(self):
        r, _, text = assemble_obj(".text\n/* line 1\n   line 2 */\nret\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(text, bytes([0xC3]))

    def test_asm12_elf32_plt32_reloc_type(self):
        r, obj, _ = assemble_obj(".text\ncall ext_fn\n", arch="i386")
        self.assertEqual(r.returncode, 0, r.stderr)
        rel = extract_elf_section(obj, b".rel.text")
        self.assertGreaterEqual(len(rel), 8)
        r_info = struct.unpack_from("<I", rel, 4)[0]
        r_type = r_info & 0xFF
        self.assertEqual(r_type, 4)  # R_386_PLT32

    def test_asm14_bad_mem_disp_rejected(self):
        r, _, _ = assemble_obj(".text\nmov (bogus @@@ expr)(%rax), %ebx\n")
        self.assertNotEqual(r.returncode, 0)

    def test_asm15_set_redefinition_and_expr(self):
        r, _, text = assemble_obj(".set X, 1\n.set X, 1 + 2\n.text\nmov $X, %eax\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        # B8 03 00 00 00
        self.assertEqual(text, bytes([0xB8, 0x03, 0x00, 0x00, 0x00]))

    def test_asm16_intel_syntax_rejected(self):
        r, _, _ = assemble_obj(".intel_syntax noprefix\n.text\nmov eax, 1\n")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("Intel syntax", r.stderr)

    def test_asm17_weak_symbol_binding(self):
        r, obj, _ = assemble_obj(".text\n.weak wfn\nwfn:\nret\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        symtab = extract_elf_section(obj, b".symtab")
        strtab = extract_elf_section(obj, b".strtab")
        found_weak = False
        for off in range(0, len(symtab), 24):
            st_name, st_info = struct.unpack_from("<IB", symtab, off)
            end = strtab.index(b"\x00", st_name)
            if strtab[st_name:end] == b"wfn":
                self.assertEqual(st_info >> 4, 2)  # STB_WEAK
                found_weak = True
        self.assertTrue(found_weak)

    def test_asm19_div_by_zero_rejected(self):
        r, _, _ = assemble_obj(".data\n.long 1 / 0\n")
        self.assertNotEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
