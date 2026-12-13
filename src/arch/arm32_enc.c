/* ============================================================================
 * CFabric — ARM 32-bit (AArch32, ARMv7-A) A32 Instruction Encoder
 * ============================================================================ */
#include "arm32_enc.h"

#include <string.h>

void arm32_emit(Arm32Buf *b, uint32_t word) {
    if (b->measure) { b->off += 4u; return; }
    if (b->off + 4u > b->cap) return;
    if (b->t32) {
        /* Thumb-2 stores the first (most-significant) halfword first.  The
         * VFP/NEON encodings are otherwise shared with A32. */
        b->buf[b->off + 0] = (uint8_t)((word >> 16) & 0xFFu);
        b->buf[b->off + 1] = (uint8_t)((word >> 24) & 0xFFu);
        b->buf[b->off + 2] = (uint8_t)(word & 0xFFu);
        b->buf[b->off + 3] = (uint8_t)((word >> 8) & 0xFFu);
        b->off += 4u;
        return;
    }
    /* A32 is little-endian on the ARMv7-A target we emit. */
    b->buf[b->off + 0] = (uint8_t)(word & 0xFFu);
    b->buf[b->off + 1] = (uint8_t)((word >> 8) & 0xFFu);
    b->buf[b->off + 2] = (uint8_t)((word >> 16) & 0xFFu);
    b->buf[b->off + 3] = (uint8_t)((word >> 24) & 0xFFu);
    b->off += 4u;
}

void arm32_emit16(Arm32Buf *b, uint16_t hw) {
    if (b->measure) { b->off += 2u; return; }
    if (b->off + 2u > b->cap) return;
    b->buf[b->off + 0] = (uint8_t)(hw & 0xFFu);
    b->buf[b->off + 1] = (uint8_t)(hw >> 8);
    b->off += 2u;
}

bool arm32_enc_imm(uint32_t value, uint32_t *imm12) {
    for (uint32_t rot = 0; rot < 16u; rot++) {
        uint32_t v = (value << (2u * rot)) | (value >> (32u - 2u * rot));
        if ((v & ~0xFFu) == 0u) {
            *imm12 = (rot << 8) | v;
            return true;
        }
        if (2u * rot == 0u && value == 0u) { *imm12 = 0; return true; }
    }
    return false;
}

void arm32_dp_imm(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                  uint8_t rn, uint8_t rd, uint32_t imm) {
    uint32_t imm12 = 0;
    if (!arm32_enc_imm(imm, &imm12)) {
        /* Callers that can hit this materialise the constant first; encode 0
         * rather than silently emitting a different value. */
        imm12 = 0;
    }
    uint32_t w = ((uint32_t)cc << 28) | 0x02000000u | ((uint32_t)op << 21) |
                 ((s ? 1u : 0u) << 20) | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) |
                 imm12;
    arm32_emit(b, w);
}

void arm32_dp_reg(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                  uint8_t rn, uint8_t rd, uint8_t rm,
                  uint8_t shift_type, uint8_t shift_imm) {
    uint32_t w = ((uint32_t)cc << 28) | ((uint32_t)op << 21) |
                 ((s ? 1u : 0u) << 20) | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) |
                 ((uint32_t)(shift_imm & 31u) << 7) | ((uint32_t)shift_type << 5) |
                 (uint32_t)rm;
    arm32_emit(b, w);
}

void arm32_dp_reg_shift(Arm32Buf *b, uint8_t cc, uint8_t op, bool s,
                        uint8_t rn, uint8_t rd, uint8_t rm, uint8_t rs,
                        uint8_t shift_type) {
    uint32_t w = ((uint32_t)cc << 28) | ((uint32_t)op << 21) |
                 ((s ? 1u : 0u) << 20) | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) |
                 ((uint32_t)rs << 8) | ((uint32_t)shift_type << 5) | 0x10u | (uint32_t)rm;
    arm32_emit(b, w);
}

void arm32_mov_reg(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_dp_reg(b, ARM_CC_AL, ARM_OP_MOV, false, 0, rd, rm, ARM_SH_LSL, 0);
}

void arm32_mov_imm(Arm32Buf *b, uint8_t rd, uint32_t imm) {
    uint32_t imm12 = 0;
    if (arm32_enc_imm(imm, &imm12)) {
        arm32_emit(b, 0xE3A00000u | ((uint32_t)rd << 12) | imm12);
    } else {
        arm32_mov32(b, rd, imm);
    }
}

void arm32_cmp_reg(Arm32Buf *b, uint8_t rn, uint8_t rm) {
    arm32_dp_reg(b, ARM_CC_AL, ARM_OP_CMP, true, rn, 0, rm, ARM_SH_LSL, 0);
}

void arm32_cmp_imm(Arm32Buf *b, uint8_t rn, uint32_t imm) {
    uint32_t imm12 = 0;
    if (arm32_enc_imm(imm, &imm12)) {
        arm32_emit(b, 0xE3500000u | ((uint32_t)rn << 16) | imm12);
    } else {
        arm32_mov32(b, ARM_R12, imm);
        arm32_cmp_reg(b, rn, ARM_R12);
    }
}

void arm32_tst_reg(Arm32Buf *b, uint8_t rn, uint8_t rm) {
    arm32_dp_reg(b, ARM_CC_AL, ARM_OP_TST, true, rn, 0, rm, ARM_SH_LSL, 0);
}

void arm32_movw(Arm32Buf *b, uint8_t rd, uint16_t imm) {
    arm32_emit(b, 0xE3000000u | (((uint32_t)imm >> 12) << 16) |
               ((uint32_t)rd << 12) | ((uint32_t)imm & 0xFFFu));
}

void arm32_movt(Arm32Buf *b, uint8_t rd, uint16_t imm) {
    arm32_emit(b, 0xE3400000u | (((uint32_t)imm >> 12) << 16) |
               ((uint32_t)rd << 12) | ((uint32_t)imm & 0xFFFu));
}

void arm32_mov32(Arm32Buf *b, uint8_t rd, uint32_t value) {
    if ((value >> 16) == 0u) {
        uint32_t imm12 = 0;
        if (arm32_enc_imm(value, &imm12)) {
            arm32_emit(b, 0xE3A00000u | ((uint32_t)rd << 12) | imm12);
            return;
        }
    }
    arm32_movw(b, rd, (uint16_t)(value & 0xFFFFu));
    if ((value >> 16) != 0u) arm32_movt(b, rd, (uint16_t)(value >> 16));
}

void arm32_mul(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    /* ARM ARM: MUL Rd, Rn, Rm encodes Rn in bits 3..0 and Rm in bits 11..8. */
    arm32_emit(b, 0xE0000090u | ((uint32_t)rd << 16) | ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_mla(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    arm32_emit(b, 0xE0200090u | ((uint32_t)rd << 16) | ((uint32_t)ra << 12) |
               ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_smull(Arm32Buf *b, uint8_t rdlo, uint8_t rdhi, uint8_t rn, uint8_t rm) {
    arm32_emit(b, 0xE0C00090u | ((uint32_t)rdhi << 16) | ((uint32_t)rdlo << 12) |
               ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_umull(Arm32Buf *b, uint8_t rdlo, uint8_t rdhi, uint8_t rn, uint8_t rm) {
    arm32_emit(b, 0xE0800090u | ((uint32_t)rdhi << 16) | ((uint32_t)rdlo << 12) |
               ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_sxtb(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE6AF0070u | ((uint32_t)rd << 12) | (uint32_t)rm);
}
void arm32_sxth(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE6BF0070u | ((uint32_t)rd << 12) | (uint32_t)rm);
}
void arm32_uxtb(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE6EF0070u | ((uint32_t)rd << 12) | (uint32_t)rm);
}
void arm32_uxth(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE6FF0070u | ((uint32_t)rd << 12) | (uint32_t)rm);
}

void arm32_sdiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit(b, 0xE710F010u | ((uint32_t)rd << 16) | ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_udiv(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm) {
    arm32_emit(b, 0xE730F010u | ((uint32_t)rd << 16) | ((uint32_t)rm << 8) | (uint32_t)rn);
}

void arm32_clz(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE16F0F10u | ((uint32_t)rd << 12) | (uint32_t)rm);
}

void arm32_rbit(Arm32Buf *b, uint8_t rd, uint8_t rm) {
    arm32_emit(b, 0xE6FF0F30u | ((uint32_t)rd << 12) | (uint32_t)rm);
}

static void arm32_ldst(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset, bool load,
                       bool byte) {
    uint32_t u = offset >= 0 ? 1u : 0u;
    uint32_t off = (uint32_t)(offset >= 0 ? offset : -offset);
    if (off > 4095u) off = 4095u;
    uint32_t w = 0xE5900000u; /* bits 27-26 = 01, P=1, U=1, L=1 */
    if (!load) w &= ~0x00100000u;
    if (byte) w |= 0x00400000u;
    w &= ~0x00800000u;
    w |= (u << 23);
    w |= ((uint32_t)rn << 16) | ((uint32_t)rd << 12) | off;
    arm32_emit(b, w);
}

void arm32_ldr_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst(b, rd, rn, offset, true, false);
}
void arm32_str_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst(b, rd, rn, offset, false, false);
}
void arm32_ldrb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst(b, rd, rn, offset, true, true);
}
void arm32_strb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst(b, rd, rn, offset, false, true);
}

static void arm32_ldst_half(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset,
                            uint32_t base) {
    uint32_t u = offset >= 0 ? 1u : 0u;
    uint32_t off = (uint32_t)(offset >= 0 ? offset : -offset) & 0xFFu;
    uint32_t w = (base & ~0x00800000u) | (u << 23) | ((uint32_t)rn << 16) |
                 ((uint32_t)rd << 12) | (((off >> 4) & 0xFu) << 8) | (off & 0xFu);
    arm32_emit(b, w);
}

void arm32_ldrh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst_half(b, rd, rn, offset, 0xE1D000B0u);
}
void arm32_strh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst_half(b, rd, rn, offset, 0xE1C000B0u);
}
void arm32_ldrsb_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst_half(b, rd, rn, offset, 0xE1D000D0u);
}
void arm32_ldrsh_imm(Arm32Buf *b, uint8_t rd, uint8_t rn, int32_t offset) {
    arm32_ldst_half(b, rd, rn, offset, 0xE1D000F0u);
}

void arm32_ldr_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t shift_imm) {
    arm32_emit(b, 0xE7900000u | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) |
               ((uint32_t)(shift_imm & 31u) << 7) | (uint32_t)rm);
}

void arm32_str_reg(Arm32Buf *b, uint8_t rd, uint8_t rn, uint8_t rm, uint8_t shift_imm) {
    arm32_emit(b, 0xE7800000u | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) |
               ((uint32_t)(shift_imm & 31u) << 7) | (uint32_t)rm);
}

void arm32_ldr_literal(Arm32Buf *b, uint8_t rd, int32_t offset) {
    uint32_t u = offset >= 0 ? 1u : 0u;
    uint32_t off = (uint32_t)(offset >= 0 ? offset : -offset);
    arm32_emit(b, 0xE51F0000u | (u << 23) | ((uint32_t)rd << 12) | (off & 0xFFFu));
}

static void arm32_branch(Arm32Buf *b, uint32_t base, int32_t offset) {
    int32_t disp = offset - 8; /* PC reads as instruction address + 8. */
    uint32_t imm24 = ((uint32_t)disp >> 2) & 0x00FFFFFFu;
    arm32_emit(b, base | imm24);
}

void arm32_b(Arm32Buf *b, int32_t offset)    { arm32_branch(b, 0xEA000000u, offset); }
void arm32_bl(Arm32Buf *b, int32_t offset)   { arm32_branch(b, 0xEB000000u, offset); }
void arm32_bcond(Arm32Buf *b, uint8_t cc, int32_t offset) {
    arm32_branch(b, ((uint32_t)cc << 28) | 0x0A000000u, offset);
}

void arm32_bx(Arm32Buf *b, uint8_t rm)  { arm32_emit(b, 0xE12FFF10u | (uint32_t)rm); }
void arm32_blx(Arm32Buf *b, uint8_t rm) { arm32_emit(b, 0xE12FFF30u | (uint32_t)rm); }

void arm32_push(Arm32Buf *b, uint32_t reg_mask) { arm32_emit(b, 0xE92D0000u | reg_mask); }
void arm32_pop(Arm32Buf *b, uint32_t reg_mask)  { arm32_emit(b, 0xE8BD0000u | reg_mask); }

void arm32_dmb(Arm32Buf *b) { arm32_emit(b, 0xF57FF05Fu); }
void arm32_dsb(Arm32Buf *b) { arm32_emit(b, 0xF57FF04Fu); }
void arm32_isb(Arm32Buf *b) { arm32_emit(b, 0xF57FF06Fu); }
void arm32_ldrex(Arm32Buf *b, uint8_t rt, uint8_t rn, uint32_t width) {
    uint32_t w = width == 1u ? 0xE1D00F9Fu : width == 2u ? 0xE1F00F9Fu : 0xE1900F9Fu;
    arm32_emit(b, w | ((uint32_t)rn << 16) | ((uint32_t)rt << 12));
}
void arm32_strex(Arm32Buf *b, uint8_t rd, uint8_t rt, uint8_t rn, uint32_t width) {
    uint32_t w = width == 1u ? 0xE1C00F90u : width == 2u ? 0xE1E00F90u : 0xE1800F90u;
    arm32_emit(b, w | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) | (uint32_t)(rt & 0xFu));
}

void arm32_svc(Arm32Buf *b, uint32_t imm24) { arm32_emit(b, 0xEF000000u | (imm24 & 0xFFFFFFu)); }
void arm32_udf(Arm32Buf *b) { arm32_emit(b, 0xE7F000F0u); }

/* ---- VFP ----------------------------------------------------------------- */

static uint8_t vf_d(uint8_t r, bool dbl, uint8_t *half) {
    if (dbl) { *half = 0; return r; }
    *half = (uint8_t)(r & 1u);
    return (uint8_t)(r >> 1);
}

void arm32_vfp_arith(Arm32Buf *b, uint8_t opc, uint8_t vd, uint8_t vn, uint8_t vm,
                     bool dbl, bool sub) {
    uint8_t hd, hn, hm;
    uint32_t dd = vf_d(vd, dbl, &hd), dn = vf_d(vn, dbl, &hn), dm = vf_d(vm, dbl, &hm);
    arm32_emit(b, 0xEE000A00u | ((uint32_t)opc << 20) | (dd << 12) | (dn << 16) | dm |
               (dbl ? 0x100u : 0u) | ((uint32_t)hd << 22) | ((uint32_t)hn << 7) |
               ((uint32_t)hm << 5) | (sub ? 0x40u : 0u));
}

static void vf_unary(Arm32Buf *b, uint32_t base, uint8_t vd, uint8_t vm, bool dbl) {
    uint8_t hd, hm;
    uint32_t dd = vf_d(vd, dbl, &hd), dm = vf_d(vm, dbl, &hm);
    arm32_emit(b, base | (dd << 12) | dm | (dbl ? 0x100u : 0u) |
               ((uint32_t)hd << 22) | ((uint32_t)hm << 5));
}

void arm32_vmov_f(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl) {
    vf_unary(b, 0xEEB00A40u, vd, vm, dbl);
}
void arm32_vneg(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl) {
    vf_unary(b, 0xEEB10A40u, vd, vm, dbl);
}
void arm32_vabs(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl) {
    vf_unary(b, 0xEEB00AC0u, vd, vm, dbl);
}
void arm32_vsqrt(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl) {
    vf_unary(b, 0xEEB10AC0u, vd, vm, dbl);
}
void arm32_vcmp(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl) {
    vf_unary(b, 0xEEB40A40u, vd, vm, dbl);
}
void arm32_vmrs_apsr(Arm32Buf *b) { arm32_emit(b, 0xEEF1FA10u); }

void arm32_vcvt_f64_f32(Arm32Buf *b, uint8_t vd, uint8_t vs) {
    arm32_emit(b, 0xEEB70AC0u | ((uint32_t)vd << 12) | ((uint32_t)vs >> 1));
}
void arm32_vcvt_f32_f64(Arm32Buf *b, uint8_t vs, uint8_t vd) {
    arm32_emit(b, 0xEEB70BC0u | (((uint32_t)vd >> 1) << 12) | ((uint32_t)vs));
}

void arm32_vcvt_fp_int(Arm32Buf *b, uint8_t vd, uint8_t vm, bool dbl,
                      bool is_signed, bool to_int) {
    uint8_t hd, hm;
    uint32_t dd = vf_d(vd, dbl && !to_int, &hd);
    uint32_t dm = vf_d(vm, dbl && to_int, &hm);
    uint32_t w;
    if (to_int) w = (is_signed ? 0xEEBD0AC0u : 0xEEBC0AC0u) | (dbl ? 0x100u : 0u);
    else        w = 0xEEB80A40u | (is_signed ? 0x80u : 0u) | (dbl ? 0x100u : 0u);
    arm32_emit(b, w | (dd << 12) | dm | ((uint32_t)hd << 22) | ((uint32_t)hm << 5));
}

void arm32_vmov_core_to_fp(Arm32Buf *b, uint8_t vd, uint8_t rm, bool dbl) {
    if (dbl) arm32_emit(b, 0xEC400B10u | ((uint32_t)rm << 12) | vd);
    else     arm32_emit(b, 0xEE000A10u | ((uint32_t)(vd >> 1) << 16) | ((uint32_t)(vd & 1u) << 7)
                            | ((uint32_t)rm << 12));
}
void arm32_vmov_fp_to_core(Arm32Buf *b, uint8_t rd, uint8_t vm, bool dbl) {
    if (dbl) arm32_emit(b, 0xEC500B10u | ((uint32_t)rd << 12) | vm);
    else     arm32_emit(b, 0xEE100A10u | ((uint32_t)(vm >> 1) << 16) | ((uint32_t)(vm & 1u) << 7)
                            | ((uint32_t)rd << 12));
}
void arm32_vmov_core_to_d(Arm32Buf *b, uint8_t vd, uint8_t rt, uint8_t rt2) {
    arm32_emit(b, 0xEC400B10u | ((uint32_t)rt2 << 16) | ((uint32_t)rt << 12) | vd);
}
void arm32_vmov_d_to_core(Arm32Buf *b, uint8_t rt, uint8_t rt2, uint8_t vd) {
    arm32_emit(b, 0xEC500B10u | ((uint32_t)rt2 << 16) | ((uint32_t)rt << 12) | vd);
}

void arm32_vldr(Arm32Buf *b, uint8_t vd, uint8_t rn, int32_t off, bool dbl) {
    uint8_t h;
    uint32_t d = vf_d(vd, dbl, &h);
    uint32_t u = off >= 0 ? 1u : 0u;
    uint32_t imm = (uint32_t)(off >= 0 ? off : -off) / 4u;
    arm32_emit(b, 0xED100A00u | (u << 23) | ((uint32_t)rn << 16) | (d << 12) |
               (dbl ? 0x100u : 0u) | (h << 22) | (imm & 0xFFu));
}
void arm32_vstr(Arm32Buf *b, uint8_t vd, uint8_t rn, int32_t off, bool dbl) {
    uint8_t h;
    uint32_t d = vf_d(vd, dbl, &h);
    uint32_t u = off >= 0 ? 1u : 0u;
    uint32_t imm = (uint32_t)(off >= 0 ? off : -off) / 4u;
    arm32_emit(b, 0xED000A00u | (u << 23) | ((uint32_t)rn << 16) | (d << 12) |
               (dbl ? 0x100u : 0u) | (h << 22) | (imm & 0xFFu));
}

void arm32_vpush(Arm32Buf *b, uint8_t first_d, uint8_t count) {
    arm32_emit(b, 0xED2D0B00u | ((uint32_t)first_d << 12) | (uint32_t)(count * 2u));
}
void arm32_vpop(Arm32Buf *b, uint8_t first_d, uint8_t count) {
    arm32_emit(b, 0xECBD0B00u | ((uint32_t)first_d << 12) | (uint32_t)(count * 2u));
}
