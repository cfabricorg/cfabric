/* ============================================================================
 * CFabric - Universal linker: per-target relocation appliers
 *
 * Each applier patches one relocated field.  The driver supplies S (resolved
 * symbol address), A (addend) and P (address of the field).
 * ========================================================================== */
#include "link_private.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* --- IA-32 (ELF32) --------------------------------------------------------- */
static unsigned x86_field_size(uint32_t type) {
    return type == 22 ? 1 : type == 20 ? 2 : 4;
}

static unsigned arm64_field_size(uint32_t type) {
    return type == 259 ? 2 : type == 257 || type == 260 ? 8 : 4;
}

static unsigned rv64_field_size(uint32_t type) {
    return type == 2 || type == 18 || type == 19 ? 8 : 4;
}

static bool apply_x86(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P) {
    switch (type) {
    case 0:  return true;                                     /* R_386_NONE */
    case 1:  wr32(loc, (uint32_t)(S + (uint64_t)A)); return true;   /* R_386_32 */
    case 2:  wr32(loc, (uint32_t)(S + (uint64_t)A - P)); return true; /* R_386_PC32 */
    case 4:  wr32(loc, (uint32_t)(S + (uint64_t)A - P)); return true; /* R_386_PLT32 */
    case 20: wr16(loc, (uint16_t)(S + (uint64_t)A)); return true;   /* R_386_16 */
    case 22: loc[0] = (uint8_t)(S + (uint64_t)A); return true;      /* R_386_8  */
    default: return false;
    }
}

/* --- AArch64 (ELF64) ------------------------------------------------------- */
static bool apply_arm64(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P) {
    uint64_t val = S + (uint64_t)A;
    switch (type) {
    case 0:   return true;                                        /* NONE */
    case 257: wr64(loc, val); return true;                         /* ABS64 */
    case 258: wr32(loc, (uint32_t)val); return true;               /* ABS32 */
    case 259: wr16(loc, (uint16_t)val); return true;               /* ABS16 */
    case 260: wr64(loc, val - P); return true;                     /* PREL64 */
    case 261: wr32(loc, (uint32_t)(val - P)); return true;         /* PREL32 */
    case 275: {                                                   /* ADR_PREL_PG_HI21 */
        int64_t off = (int64_t)((val & ~0xfffULL) - (P & ~0xfffULL));
        uint32_t insn = rd32(loc);
        insn &= ~((3u << 29) | (0x7ffffu << 5));
        insn |= (uint32_t)((uint64_t)off & 3u) << 29;
        insn |= (uint32_t)(((uint64_t)off >> 12) & 0x7ffffu) << 5;
        wr32(loc, insn);
        return true;
    }
    case 277: {                                                   /* ADD_ABS_LO12_NC */
        uint32_t insn = rd32(loc);
        insn |= ((uint32_t)val & 0xfffu) << 10;
        wr32(loc, insn);
        return true;
    }
    case 278: case 284: case 285: case 286: {                      /* LDST{8,16,32,64}_ABS_LO12_NC */
        unsigned scale = type == 278 ? 0u : type == 284 ? 1u : type == 285 ? 2u : 3u;
        uint32_t insn = rd32(loc);
        insn |= (((uint32_t)val & 0xfffu) >> scale) << 10;
        wr32(loc, insn);
        return true;
    }
    case 282: case 283: {                                         /* JUMP26 / CALL26 */
        int64_t off = (int64_t)(val - P);
        if (off & 3) return false;
        uint32_t insn = rd32(loc);
        insn = (insn & 0xfc000000u) | ((uint32_t)(off >> 2) & 0x3ffffffu);
        wr32(loc, insn);
        return true;
    }
    default: return false;
    }
}

/* --- RISC-V 64 (ELF64) ----------------------------------------------------- */
static void rv_encode_b(uint8_t *loc, int64_t imm) {
    uint32_t insn = rd32(loc);
    insn &= ~((1u << 31) | (0x3fu << 25) | (0xfu << 8) | (1u << 7));
    insn |= (uint32_t)((imm >> 12) & 1) << 31;
    insn |= (uint32_t)((imm >> 5) & 0x3f) << 25;
    insn |= (uint32_t)((imm >> 1) & 0xf) << 8;
    insn |= (uint32_t)((imm >> 11) & 1) << 7;
    wr32(loc, insn);
}
static void rv_encode_j(uint8_t *loc, int64_t imm) {
    uint32_t insn = rd32(loc);
    insn &= 0xfffu;   /* keep rd */
    insn |= (uint32_t)((imm >> 20) & 1) << 31;
    insn |= (uint32_t)((imm >> 1) & 0x3ff) << 21;
    insn |= (uint32_t)((imm >> 11) & 1) << 20;
    insn |= (uint32_t)((imm >> 12) & 0xff) << 12;
    wr32(loc, insn);
}
static void rv_encode_i(uint8_t *loc, int64_t imm) {
    uint32_t insn = rd32(loc);
    insn &= ~(0xfffu << 20);
    insn |= (uint32_t)(imm & 0xfff) << 20;
    wr32(loc, insn);
}
static void rv_encode_s(uint8_t *loc, int64_t imm) {
    uint32_t insn = rd32(loc);
    insn &= ~((0x7fu << 25) | (0x1fu << 7));
    insn |= (uint32_t)((imm >> 5) & 0x7f) << 25;
    insn |= (uint32_t)(imm & 0x1f) << 7;
    wr32(loc, insn);
}
static void rv_encode_hi20(uint8_t *loc, int64_t imm) {
    uint32_t insn = rd32(loc);
    insn &= 0xfffu;
    insn |= (uint32_t)((imm + 0x800) >> 12) << 12;
    wr32(loc, insn);
}

static bool apply_rv64(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P) {
    switch (type) {
    case 0:  return true;                                          /* NONE */
    case 1:  wr32(loc, (uint32_t)(S + (uint64_t)A)); return true;   /* R_RISCV_32 */
    case 2:  wr64(loc, S + (uint64_t)A); return true;               /* R_RISCV_64 */
    case 16: rv_encode_b(loc, (int64_t)(S + (uint64_t)A - P)); return true;  /* BRANCH */
    case 17: rv_encode_j(loc, (int64_t)(S + (uint64_t)A - P)); return true;  /* JAL */
    case 18: case 19: {                                            /* CALL / CALL_PLT */
        int64_t off = (int64_t)(S + (uint64_t)A - P);
        rv_encode_hi20(loc, off);
        rv_encode_i(loc + 4, off);
        return true;
    }
    case 23: rv_encode_hi20(loc, (int64_t)(S + (uint64_t)A - P)); return true; /* PCREL_HI20 */
    case 24: rv_encode_i(loc, (int64_t)(S + (uint64_t)A - P)); return true;    /* PCREL_LO12_I */
    case 25: rv_encode_s(loc, (int64_t)(S + (uint64_t)A - P)); return true;    /* PCREL_LO12_S */
    case 26: rv_encode_hi20(loc, (int64_t)(S + (uint64_t)A)); return true;     /* HI20 */
    case 27: rv_encode_i(loc, (int64_t)(S + (uint64_t)A)); return true;        /* LO12_I */
    case 28: rv_encode_s(loc, (int64_t)(S + (uint64_t)A)); return true;        /* LO12_S */
    case 43: return true;                                          /* ALIGN (padding kept) */
    case 51: return true;                                          /* RELAX */
    default: return false;
    }
}

/* --- ARM (ELF32) ----------------------------------------------------------- */
static bool apply_arm(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P) {
    (void)A;
    switch (type) {
    case 0:  return true;                                            /* R_ARM_NONE */
    case 2:  wr32(loc, (uint32_t)(S + (uint64_t)A)); return true;     /* R_ARM_ABS32 */
    case 3:  wr32(loc, (uint32_t)(S + (uint64_t)A - P)); return true; /* R_ARM_REL32 */
    case 28: case 29: {                                              /* R_ARM_CALL / JUMP24 */
        uint32_t insn = rd32(loc);
        int64_t addend = (int64_t)((int32_t)(insn << 8) >> 6); /* sign-extended imm24 << 2 */
        int64_t off = (int64_t)S + addend - (int64_t)P;
        insn = (insn & 0xFF000000u) | (((uint32_t)(off >> 2)) & 0x00FFFFFFu);
        wr32(loc, insn);
        return true;
    }
    case 43: {                                                      /* R_ARM_MOVW_ABS_NC */
        uint32_t insn = rd32(loc);
        uint32_t imm = ((insn >> 4) & 0xF000u) | (insn & 0xFFFu);
        uint32_t v = (uint32_t)(S + imm);
        insn = (insn & ~0x000F0FFFu) | ((v & 0xF000u) << 4) | (v & 0xFFFu);
        wr32(loc, insn);
        return true;
    }
    case 44: {                                                      /* R_ARM_MOVT_ABS */
        uint32_t insn = rd32(loc);
        uint32_t imm = (((insn >> 4) & 0xF000u) | (insn & 0xFFFu)) << 16;
        uint32_t v = (uint32_t)(S + imm);
        insn = (insn & ~0x000F0FFFu) | (((v >> 16) & 0xF000u) << 4) | ((v >> 16) & 0xFFFu);
        wr32(loc, insn);
        return true;
    }
    case 40: return true;                                           /* R_ARM_V4BX */
    default: return false;
    }
}

/* --- s390x (big-endian ELF64, explicit addends) ---------------------------- */
static unsigned s390x_field_size(uint32_t type) {
    switch (type) {
    case 1: return 1;                           /* R_390_8 */
    case 3: case 16: case 17: case 18: return 2;
    case 4: case 5: case 8: case 19: case 20: return 4;
    case 10: case 11: case 12: case 22: case 23: case 25: return 8;
    default: return 0;
    }
}

static bool apply_s390x(uint8_t *loc, uint32_t type, uint64_t S, int64_t A, uint64_t P) {
    unsigned size = s390x_field_size(type);
    uint64_t value = S + (uint64_t)A;
    switch (type) {
    case 0: return true;
    case 1: case 3: case 4:                 /* R_390_8/16/32 */
        if (value >= (UINT64_C(1) << (8 * size))) return false;
        break;
    case 10: case 11:                       /* GLOB_DAT, JMP_SLOT (static binding) */
    case 12:                                /* RELATIVE: driver supplies B as S */
    case 22:                                /* R_390_64 */
        break;
    case 5: case 8: case 16:                /* PC32, PLT32, PC16 */
    case 17: case 18: case 19: case 20:     /* PC/PLT16DBL, PC/PLT32DBL */
    case 23: case 25: {                     /* PC64, PLT64 */
        /* P is the address of the displacement. The instruction's +2
         * correction is already present in A for BRASL, BRCL and LARL. */
        int64_t delta = (int64_t)(value - P);
        if (type >= 17 && type <= 20) {
            if (delta % 2) return false;
            delta /= 2;
        }
        if ((size == 4 && (delta < INT32_MIN || delta > INT32_MAX)) ||
            (size == 2 && (delta < INT16_MIN || delta > INT16_MAX))) return false;
        value = (uint64_t)delta;
        break;
    }
    default: return false;
    }
    link_store(loc, value, size, true);
    return true;
}

/* --- Target table ---------------------------------------------------------- */
static const CfLinkTarget s_targets[] = {
    { "i386",     3,               false, false, apply_x86, x86_field_size },
    { "arm",      40,              false, false, apply_arm,   NULL },
    { "aarch64",  183,             true,  false, apply_arm64, arm64_field_size },
    { "riscv64",  243,             true,  false, apply_rv64, rv64_field_size },
    { "s390x",    CF_LINK_EM_S390, true,  true,  apply_s390x, s390x_field_size },
};

const CfLinkTarget *cf_link_target_for_machine(uint16_t machine) {
    for (size_t i = 0; i < sizeof(s_targets) / sizeof(s_targets[0]); i++)
        if (s_targets[i].machine == machine) return &s_targets[i];
    return NULL;
}
