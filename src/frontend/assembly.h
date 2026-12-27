#ifndef CF_ASSEMBLY_H
#define CF_ASSEMBLY_H

#include "cf_str.h"

typedef struct {
    uint32_t bits;
    uint8_t size;
} AsmInsn;

typedef struct {
    CfStr mnemonic;
    uint32_t bits;
    bool unary;
} Arm64AsmOp;

/* One resolved IA-32 assembly operand. */
enum X86AsmArgKind { X86A_REG = 0, X86A_IMM, X86A_MEM, X86A_LABEL, X86A_IRLABEL };

typedef struct {
    uint8_t kind;      /* enum X86AsmArgKind */
    uint8_t reg;       /* REG / MEM base: 0..15 (r8-r15 need REX in 64-bit mode).
                          Segment registers use 16+segno (es=0,cs=1,ss=2,ds=3,fs=4,gs=5). */
    uint8_t size;      /* 0 = 32-bit, 1 = 8-bit, 2 = 16-bit, 3 = 64-bit (REX.W) */
    int64_t imm;       /* IMM value or MEM displacement */
    int64_t imm64;     /* full IMM value (movabs) */
    bool    cr;        /* `%cr0`..`%cr4` control register */
    bool    high_byte; /* %ah/%ch/%dh/%bh (REX would change encoding) */
    uint8_t crno;
    bool    xmm;       /* %xmm0..%xmm15 register operand */
    bool    dr;        /* `%dr0`..`%dr7` debug register */
    uint8_t drno;
    uint8_t seg;       /* segment prefix byte (0x64 fs, 0x65 gs, ...), or 0 */
    uint8_t idx;       /* MEM index register when has_index */
    uint8_t scale;     /* MEM index scale 1/2/4/8 */
    bool    has_index;
    bool    has_disp;
    uint8_t addr_size; /* MEM: 1 = 32-bit addressing (0x67 prefix in 64-bit mode), 3 = 64-bit, 0 = unspecified */
    uint8_t base_size; /* MEM base register size code (0=32, 1=8, 2=16, 3=64) */
    uint8_t idx_size;  /* MEM index register size code */
    bool    no_base;   /* MEM: baseless SIB form (disp32 + index*scale, no base) */
    bool    force_disp32; /* MEM: displacement written wide; keep mod=2 */
    bool    rip_rel;   /* MEM: disp32(%rip) form, imm is the displacement */
    bool    pc_disp;   /* MEM: displacement is a cross-section label diff
                          (PC32 reloc with field-offset-adjusted addend) */
    bool    abs_disp;  /* MEM: absolute disp32 (SIB 0x25), imm is the displacement */
    bool    indirect;  /* '*'/indirect form (jmp/call through operand) */
    CfStr   sym;       /* LABEL: symbol name (empty for numeric labels) */
} X86AsmArg;

#define X86_ASM_MAX_BYTES 32
enum X86RelocKind {
    X86_RELOC_NONE = 0, X86_RELOC_PC32, X86_RELOC_PLT32, X86_RELOC_ABS32, X86_RELOC_ABS64,
    X86_RELOC_PC16, X86_RELOC_ABS16, X86_RELOC_ABS8, X86_RELOC_PC8
};
typedef struct {
    uint8_t bytes[X86_ASM_MAX_BYTES];
    uint8_t len;
    /* Relocation descriptor for a label operand placeholder field
     * (branch disp32, mem disp32, imm32/imm64), if any.  reloc_off is
     * the field offset within bytes; reloc_sym names the target for
     * symbolic labels (empty for numeric/IR labels, whose id or the
     * addend lives in reloc_imm). */
    uint8_t reloc_off;
    uint8_t reloc_width;   /* placeholder field width in bytes (2 or 4) */
    uint8_t reloc_kind;    /* enum X86RelocKind */
    uint8_t reloc_irlabel; /* target is a numeric/IR label id */
    bool    reloc_pc_disp; /* PC32 mem-disp diff: addend needs field_off */
    int64_t reloc_imm;
    CfStr reloc_sym;
} X86AsmInsn;

/* Encode one AT&T-syntax IA-32 instruction with already-resolved operands.
 * Returns false when the mnemonic or operand shape is unsupported. */
bool cf_x86_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out);
/* Same in .code16 mode (16-bit operand/address defaults, rel16 branches). */
bool cf_x86_asm_encode16(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out);
/* Same, in 64-bit mode: size 3 operands get REX.W, registers 8..15 get
 * REX.R/B/X, and the 'q' suffix is accepted. */
bool cf_x64_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out);

AsmInsn cf_asm_file_insn(int arch, CfStr mnemonic, CfStr operands);
/* Patch deferred extern relocations from standalone x86 assembly;
 * called by cf_link_finalize.  Returns the unresolved count. */
int cf_asm_patch_extern_relocs(void);
AsmInsn cf_asm_fixed(int arch, CfStr mnemonic, CfStr operands);
const Arm64AsmOp *cf_arm64_asm_op(CfStr mnemonic);

static inline bool asm_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static inline void asm_skip_space(CfStr *text) {
    while (text->len && asm_space(*text->ptr)) {
        text->ptr++;
        text->len--;
    }
}

static inline bool asm_take(CfStr *text, CfStr prefix) {
    if (text->len < prefix.len || memcmp(text->ptr, prefix.ptr, prefix.len)) return false;
    text->ptr += prefix.len;
    text->len -= prefix.len;
    return true;
}

static inline CfStr asm_mnemonic(CfStr *statement) {
    size_t length = 0;
    while (length < statement->len && !asm_space(statement->ptr[length])) length++;
    CfStr mnemonic = cf_str(statement->ptr, length);
    statement->ptr += length;
    statement->len -= length;
    asm_skip_space(statement);
    return mnemonic;
}

static inline bool asm_digit(CfStr text) {
    return text.len && *text.ptr >= '0' && *text.ptr <= '9';
}

static inline CfStr asm_trim(CfStr text) {
    asm_skip_space(&text);
    while (text.len && asm_space(text.ptr[text.len - 1])) text.len--;
    return text;
}

static inline uint32_t cf_arm64_asm_regs(uint32_t bits, bool unary,
                                         unsigned dest, unsigned lhs, unsigned rhs) {
    return bits | dest | (unary ? lhs << 16 : (rhs << 16) | (lhs << 5));
}

#endif
