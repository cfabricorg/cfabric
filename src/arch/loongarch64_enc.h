#ifndef CF_LOONGARCH64_ENC_H
#define CF_LOONGARCH64_ENC_H
#include <stdint.h>

/* LoongArch fixed-width opcodes with the operand fields cleared. */
enum {
    LA_DBAR = 0x38720000,
    LA_LL_W = 0x20000000,
    LA_SC_W = 0x21000000,
    LA_LL_D = 0x22000000,
    LA_SC_D = 0x23000000,
    LA_ADD_D = 0x00108000,
    LA_SUB_D = 0x00118000,
    LA_MUL_D = 0x001d8000,
    LA_MULH_D = 0x001e0000,
    LA_DIV_D = 0x00220000,
    LA_DIV_DU = 0x00230000,
    LA_MOD_D = 0x00228000,
    LA_MOD_DU = 0x00238000,
    LA_AND = 0x00148000,
    LA_OR = 0x00150000,
    LA_XOR = 0x00158000,
    LA_NOR = 0x00140000,
    LA_SLL_D = 0x00188000,
    LA_SRL_D = 0x00190000,
    LA_SRA_D = 0x00198000,
    LA_SLT = 0x00120000,
    LA_SLTU = 0x00128000,
    LA_MASKEQZ = 0x00130000,
    LA_MASKNEZ = 0x00138000,
    LA_CLZ_D = 0x00002400,
    LA_CTZ_D = 0x00002c00,
    LA_SLLI_D = 0x00410000,
    LA_SRLI_D = 0x00450000,
    LA_SRAI_D = 0x00490000,
    LA_ADDI_D = 0x02c00000,
    LA_ORI = 0x03800000,
    LA_XORI = 0x03c00000,
    LA_ANDI = 0x03400000,
    LA_SLTUI = 0x02400000,
    LA_LU52I_D = 0x03000000,
    LA_LD_B = 0x28000000,
    LA_LD_BU = 0x2a000000,
    LA_LD_H = 0x28400000,
    LA_LD_HU = 0x2a400000,
    LA_LD_W = 0x28800000,
    LA_LD_WU = 0x2a800000,
    LA_LD_D = 0x28c00000,
    LA_ST_B = 0x29000000,
    LA_ST_H = 0x29400000,
    LA_ST_W = 0x29800000,
    LA_ST_D = 0x29c00000,
    LA_JIRL = 0x4c000000,
    LA_BEQ = 0x58000000,
    LA_BNE = 0x5c000000,
    LA_BLT = 0x60000000,
    LA_BGE = 0x64000000,
    LA_BLTU = 0x68000000,
    LA_BGEU = 0x6c000000,
    LA_LU12I_W = 0x14000000,
    LA_LU32I_D = 0x16000000,
    LA_PCADDU12I = 0x1c000000,
    LA_PCALAU12I = 0x1a000000,
    LA_B = 0x50000000,
    LA_BL = 0x54000000,
    LA_SYSCALL = 0x002b0000,
    LA_FADD_S = 0x01008000,
    LA_FADD_D = 0x01010000,
    LA_FSUB_S = 0x01028000,
    LA_FSUB_D = 0x01030000,
    LA_FMUL_S = 0x01048000,
    LA_FMUL_D = 0x01050000,
    LA_FDIV_S = 0x01068000,
    LA_FDIV_D = 0x01070000,
    LA_FMIN_S = 0x010a8000,
    LA_FMIN_D = 0x010b0000,
    LA_FMAX_S = 0x01088000,
    LA_FMAX_D = 0x01090000,
    LA_FSQRT_S = 0x01144400,
    LA_FSQRT_D = 0x01144800,
    LA_FABS_S = 0x01140400,
    LA_FABS_D = 0x01140800,
    LA_FNEG_S = 0x01141400,
    LA_FNEG_D = 0x01141800,
    LA_FCVT_D_S = 0x01192400,
    LA_FCVT_S_D = 0x01191800,
    LA_FTINTRZ_L_S = 0x011aa400,
    LA_FTINTRZ_L_D = 0x011aa800,
    LA_FFINT_S_L = 0x011d1800,
    LA_FFINT_D_L = 0x011d2800,
    LA_MOVGR2FR_D = 0x0114a800,
    LA_MOVFR2GR_D = 0x0114b800,
    LA_FCMP_CEQ_S = 0x0c120000,
    LA_FCMP_CEQ_D = 0x0c220000,
    LA_FCMP_CLT_S = 0x0c110000,
    LA_FCMP_CLT_D = 0x0c210000,
    LA_FCMP_CLE_S = 0x0c130000,
    LA_FCMP_CLE_D = 0x0c230000,
    LA_MOVCF2GR = 0x0114dc00,
};

/* The third field can be a register, shift count or 12-bit immediate. */
static inline uint32_t la_ins(uint32_t op, unsigned rd, unsigned rj, int32_t k) {
    return op | rd | (rj << 5) | (((uint32_t)k & 4095) << 10);
}

static inline uint32_t la_hi(uint32_t op, unsigned rd, uint32_t k) {
    return op | rd | ((k & 0xfffff) << 5);
}

/* Branch offsets count instructions from the current PC. */
static inline uint32_t la_branch(uint32_t op, unsigned rj, unsigned rd, int32_t words) {
    return op | rd | (rj << 5) | (((uint32_t)words & 65535) << 10);
}

static inline uint32_t la_jump(uint32_t op, int32_t words) {
    return op | (((uint32_t)words & 65535) << 10) | (((uint32_t)words >> 16) & 1023);
}
#endif
