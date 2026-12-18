/* ============================================================================
 * CFabric — Intel 8086 MS-DOS .COM image writer
 *
 * A .COM file is a flat binary loaded at offset 0x0100 of a fresh segment,
 * with CS = DS = ES = SS.  The writer prepends a 14-byte startup stub:
 *
 *   0x0100  mov sp, 0xFFFE          ; explicit stack top (BC FE FF)
 *   0x0103  cld                     ; DOS does not promise DF = 0 (FC)
 *   0x0104  call init               ; global initializers, or NOPs
 *   0x0107  call main               ; entry point
 *   0x010A  mov ah, 4Ch             ; DOS terminate, returning AL
 *   0x010C  int 21h
 *
 * Compiled code starts at 0x010E, followed by the string pool and the global
 * data arena.  Offsets are patched before the file is written because both
 * bases depend on the final code size.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "i8086_enc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Leave room below SP for the program's stack.  A .COM has at most 64 KiB of
 * segment, so the data image must stop well before 0xFFFE. */
#define I8086_STACK_RESERVE 0x1000u

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

static bool write_zeros(FILE *f, uint32_t count) {
    static const uint8_t zeros[256];
    while (count) {
        size_t n = count < sizeof(zeros) ? count : sizeof(zeros);
        if (fwrite(zeros, 1, n, f) != n) return false;
        count -= (uint32_t)n;
    }
    return true;
}

static void put16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/* ---------------------------------------------------------------------------
 * Startup stub: derive segments, run global initializers, parse the PSP
 * command line into argv/argc, call main(argc, argv) and terminate through
 * INT 21h AH=4Ch.  Built from the in-tree 8086 encoder so it works on strict
 * 8086 as well as the 386 level.
 *
 * Memory: the argv pointer table and token strings live in a fixed 192-byte
 * area at DS:argv_off (after the globals for .COM; just above the initial SP
 * for .EXE, which is still inside the loader-allocated block).
 * ------------------------------------------------------------------------- */
#define I8086_ARGV_BYTES 192u
#define I8086_STUB_MAX   512u

enum { STUB_SEG_ES = 0, STUB_SEG_CS = 1, STUB_SEG_SS = 2, STUB_SEG_DS = 3 };
enum {
    STUB_L_SKIP = 0, STUB_L_PROC, STUB_L_SETQ, STUB_L_NOTQ, STUB_L_STORE,
    STUB_L_NEXT, STUB_L_TEND, STUB_L_DONE, STUB_L_COUNT
};

typedef struct {
    uint32_t at;
    uint8_t  kind;      /* 0 = local label, 1 = core call target */
    uint8_t  lbl;
    uint32_t core_off;
} StubFix;

static I8086Buf s_sb;
static uint32_t s_slbl[STUB_L_COUNT];
static StubFix s_sfix[40];
static uint32_t s_sfix_n;

static void stub_add_fix(uint8_t kind, uint8_t lbl, uint32_t core_off) {
    if (s_sfix_n >= sizeof(s_sfix) / sizeof(s_sfix[0])) cf_die(0, "8086: too many stub fixups");
    s_sfix[s_sfix_n++] = (StubFix){ s_sb.off - 2u, kind, lbl, core_off };
}
static void stub_label(uint8_t lbl) { s_slbl[lbl] = s_sb.off; }
static void stub_call_core(uint32_t core_off) {
    i8086_call_rel16(&s_sb, 0u);
    stub_add_fix(1, 0, core_off);
}
static void stub_jmp(uint8_t lbl) {
    i8086_jmp_rel16(&s_sb, 0u);
    stub_add_fix(0, lbl, 0);
}
static void stub_jcc(uint8_t cc, uint8_t lbl) {
    i8086_jcc8(&s_sb, (uint8_t)(cc ^ 1u), 3);
    i8086_jmp_rel16(&s_sb, 0u);
    stub_add_fix(0, lbl, 0);
}
static void stub_cmp_al(uint8_t v) {
    i8086_emit8(&s_sb, 0x3Cu);
    i8086_emit8(&s_sb, v);
}
static void stub_mov_from_seg(uint8_t dst, uint8_t sreg) {
    i8086_emit8(&s_sb, 0x8Cu);
    i8086_emit8(&s_sb, (uint8_t)(0xC0u | (sreg << 3) | (dst & 7u)));
}
static void stub_mov_to_seg(uint8_t sreg, uint8_t src) {
    i8086_emit8(&s_sb, 0x8Eu);
    i8086_emit8(&s_sb, (uint8_t)(0xC0u | (sreg << 3) | (src & 7u)));
}
static void stub_es_store8(uint8_t base, int16_t disp, uint8_t src8) {
    i8086_emit8(&s_sb, 0x26u);          /* ES segment override */
    i8086_mov_mr8(&s_sb, base, disp, src8);
}
static void stub_es_store16(uint8_t base, int16_t disp, uint8_t src) {
    i8086_emit8(&s_sb, 0x26u);
    i8086_mov_mr(&s_sb, base, disp, src);
}

static uint32_t build_8086_stub(uint8_t *out, bool is_exe, uint16_t code_paras, bool has_init,
                                uint32_t init_off, uint32_t entry_off, uint16_t argv_off,
                                uint32_t stub_len) {
    memset(out, 0x90, stub_len);
    s_sb.buf = out;
    s_sb.off = 0;
    s_sb.cap = stub_len;
    s_sfix_n = 0;
    memset(s_slbl, 0, sizeof(s_slbl));

    if (!is_exe) {
        i8086_mov_ri(&s_sb, I86_SP, 0xFFFEu);
        i8086_cld(&s_sb);
        if (has_init) stub_call_core(init_off);
        else { i8086_nop(&s_sb); i8086_nop(&s_sb); i8086_nop(&s_sb); }
        stub_mov_from_seg(I86_AX, STUB_SEG_DS);
        stub_mov_to_seg(STUB_SEG_ES, I86_AX);
    } else {
        stub_mov_from_seg(I86_AX, STUB_SEG_CS);
        i8086_alu_ri(&s_sb, I86_ALU_ADD, I86_AX, code_paras);
        stub_mov_to_seg(STUB_SEG_DS, I86_AX);
        stub_mov_to_seg(STUB_SEG_ES, I86_AX);
        i8086_cld(&s_sb);
        if (has_init) stub_call_core(init_off);
        else { i8086_nop(&s_sb); i8086_nop(&s_sb); i8086_nop(&s_sb); }
        /* ES = data segment, DS = PSP segment (load segment - 0x10). */
        stub_mov_from_seg(I86_AX, STUB_SEG_CS);
        i8086_alu_ri(&s_sb, I86_ALU_ADD, I86_AX, code_paras);
        stub_mov_to_seg(STUB_SEG_ES, I86_AX);
        stub_mov_from_seg(I86_AX, STUB_SEG_CS);
        i8086_alu_ri(&s_sb, I86_ALU_SUB, I86_AX, 0x10u);
        stub_mov_to_seg(STUB_SEG_DS, I86_AX);
    }

    /* Registers: SI = PSP command-line pointer (DS), CX = bytes left,
     * DI = argv table cursor (ES), BX = next string byte (ES), DX = argc,
     * BP = in_quote. */
    i8086_alu_rr(&s_sb, I86_ALU_XOR, I86_CX, I86_CX);
    i8086_mov_ri(&s_sb, I86_SI, 0x0080u);
    i8086_mov_rm8(&s_sb, I86_CL, I86_RM_SI, 0);
    i8086_inc(&s_sb, I86_SI);
    i8086_mov_ri(&s_sb, I86_DI, argv_off);
    i8086_mov_ri(&s_sb, I86_BX, (uint16_t)(argv_off + 32u));
    i8086_alu_rr(&s_sb, I86_ALU_XOR, I86_AX, I86_AX);
    /* argv[0] = "" */
    stub_es_store8(I86_RM_BX, 0, I86_AL);
    stub_es_store16(I86_RM_DI, 0, I86_BX);
    i8086_alu_ri(&s_sb, I86_ALU_ADD, I86_DI, 2u);
    i8086_inc(&s_sb, I86_BX);
    i8086_mov_ri(&s_sb, I86_DX, 1u);

    stub_label(STUB_L_SKIP);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_CX, 0u);
    stub_jcc(I86_CC_E, STUB_L_DONE);
    i8086_mov_rm8(&s_sb, I86_AL, I86_RM_SI, 0);
    i8086_inc(&s_sb, I86_SI);
    i8086_dec(&s_sb, I86_CX);
    stub_cmp_al(' ');
    stub_jcc(I86_CC_E, STUB_L_SKIP);
    stub_cmp_al('\t');
    stub_jcc(I86_CC_E, STUB_L_SKIP);
    stub_cmp_al('\r');
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_cmp_al('\n');
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_cmp_al(0);
    stub_jcc(I86_CC_E, STUB_L_DONE);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_DX, 15u);
    stub_jcc(I86_CC_AE, STUB_L_DONE);
    /* token start */
    stub_es_store16(I86_RM_DI, 0, I86_BX);
    i8086_alu_ri(&s_sb, I86_ALU_ADD, I86_DI, 2u);
    i8086_inc(&s_sb, I86_DX);
    i8086_alu_rr(&s_sb, I86_ALU_XOR, I86_BP, I86_BP);

    stub_label(STUB_L_PROC);
    stub_cmp_al('"');
    stub_jcc(I86_CC_NE, STUB_L_NOTQ);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_BP, 0u);
    stub_jcc(I86_CC_E, STUB_L_SETQ);
    i8086_alu_rr(&s_sb, I86_ALU_XOR, I86_BP, I86_BP);
    stub_jmp(STUB_L_NEXT);
    stub_label(STUB_L_SETQ);
    i8086_mov_ri(&s_sb, I86_BP, 1u);
    stub_jmp(STUB_L_NEXT);

    stub_label(STUB_L_NOTQ);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_BP, 0u);
    stub_jcc(I86_CC_NE, STUB_L_STORE);
    stub_cmp_al(' ');
    stub_jcc(I86_CC_E, STUB_L_TEND);
    stub_cmp_al('\t');
    stub_jcc(I86_CC_E, STUB_L_TEND);
    stub_cmp_al('\r');
    stub_jcc(I86_CC_E, STUB_L_TEND);
    stub_cmp_al('\n');
    stub_jcc(I86_CC_E, STUB_L_TEND);
    stub_cmp_al(0);
    stub_jcc(I86_CC_E, STUB_L_TEND);

    stub_label(STUB_L_STORE);
    stub_es_store8(I86_RM_BX, 0, I86_AL);
    i8086_inc(&s_sb, I86_BX);

    stub_label(STUB_L_NEXT);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_CX, 0u);
    stub_jcc(I86_CC_E, STUB_L_TEND);
    i8086_mov_rm8(&s_sb, I86_AL, I86_RM_SI, 0);
    i8086_inc(&s_sb, I86_SI);
    i8086_dec(&s_sb, I86_CX);
    stub_jmp(STUB_L_PROC);

    stub_label(STUB_L_TEND);
    i8086_mov_ri8(&s_sb, I86_AH, 0u);
    stub_es_store8(I86_RM_BX, 0, I86_AH);
    i8086_inc(&s_sb, I86_BX);
    i8086_alu_ri(&s_sb, I86_ALU_CMP, I86_CX, 0u);
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_cmp_al('\r');
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_cmp_al('\n');
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_cmp_al(0);
    stub_jcc(I86_CC_E, STUB_L_DONE);
    stub_jmp(STUB_L_SKIP);

    stub_label(STUB_L_DONE);
    i8086_alu_rr(&s_sb, I86_ALU_XOR, I86_AX, I86_AX);
    stub_es_store16(I86_RM_DI, 0, I86_AX);
    stub_mov_from_seg(I86_AX, STUB_SEG_ES);
    stub_mov_to_seg(STUB_SEG_DS, I86_AX);
    i8086_mov_ri(&s_sb, I86_AX, argv_off);
    i8086_push(&s_sb, I86_AX);
    i8086_push(&s_sb, I86_DX);
    stub_call_core(entry_off);
    i8086_add_sp(&s_sb, 4u);
    i8086_mov_ri8(&s_sb, I86_AH, 0x4Cu);
    i8086_int(&s_sb, 0x21u);

    /* Resolve local branches. */
    for (uint32_t i = 0; i < s_sfix_n; i++) {
        if (s_sfix[i].kind != 0) continue;
        uint32_t target = s_slbl[s_sfix[i].lbl];
        uint16_t rel = (uint16_t)((int32_t)target - (int32_t)(s_sfix[i].at + 2u));
        out[s_sfix[i].at] = (uint8_t)(rel & 0xFFu);
        out[s_sfix[i].at + 1u] = (uint8_t)(rel >> 8);
    }
    uint32_t len = s_sb.off;
    if (len > stub_len)
        cf_die(0, "8086: internal startup stub is %u bytes (capacity %u)", len, stub_len);
    /* Resolve calls into the compiled code; code starts at stub_len. */
    for (uint32_t i = 0; i < s_sfix_n; i++) {
        if (s_sfix[i].kind != 1) continue;
        uint32_t target = stub_len + s_sfix[i].core_off;
        uint16_t rel = (uint16_t)((int32_t)target - (int32_t)(s_sfix[i].at + 2u));
        out[s_sfix[i].at] = (uint8_t)(rel & 0xFFu);
        out[s_sfix[i].at + 1u] = (uint8_t)(rel >> 8);
    }
    return len;
}


/* Shared tail: copy the code and patch string/global references. */
static uint8_t *patched_image(const uint8_t *code, uint32_t code_len,
                              uint16_t str_base, uint16_t data_base) {
    if (!code_len) return NULL;
    uint8_t *image = (uint8_t *)malloc(code_len);
    if (!image) cf_die(0, "8086: out of memory for the program image");
    memcpy(image, code, code_len);
    cf_i8086_patch_data(image, str_base, data_base);
    return image;
}

void cf_bm_i8086_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (ends_with(out_path, ".exe") || ends_with(out_path, ".EXE"))
        cf_die(0, "8086: MZ .EXE output is not implemented yet; write a .COM image");

    const uint32_t code_base = I8086_COM_CODE_ORG;
    uint32_t str_base  = (code_base + code_len + 1u) & ~1u;
    uint32_t data_base = (str_base + str_len + 1u) & ~1u;
    uint32_t end       = data_base + data_used;
    uint32_t argv_off  = (end + 1u) & ~1u;
    uint32_t final_end = argv_off + I8086_ARGV_BYTES;

    if (final_end + I8086_STACK_RESERVE > 0x10000u)
        cf_die(0, "8086: image is %u bytes; it must fit below 0x%04x to leave a stack",
               final_end, 0x10000u - I8086_STACK_RESERVE);
    if (str_base > 0xFFFFu || data_base > 0xFFFFu || end > 0xFFFFu || argv_off > 0xFFFFu)
        cf_die(0, "8086: image does not fit in a 64 KiB DOS segment");

    uint8_t stub[I8086_COM_STUB_LEN];
    build_8086_stub(stub, false, 0u, has_init, init_off, entry_off,
                    (uint16_t)argv_off, I8086_COM_STUB_LEN);

    /* String and global references are absolute segment offsets whose bases
     * are only known now, after the final code size.  Patch a private copy:
     * by this point the JIT slab is no longer writable. */
    uint8_t *image = patched_image(code, code_len, (uint16_t)str_base, (uint16_t)data_base);

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok = fwrite(stub, 1, sizeof(stub), f) == sizeof(stub);
    if (ok && code_len) ok = fwrite(image, 1, code_len, f) == code_len;
    if (ok) ok = write_zeros(f, str_base - (code_base + code_len));
    if (ok && str_len) ok = fwrite(str_pool, 1, str_len, f) == str_len;
    if (ok) ok = write_zeros(f, data_base - (str_base + str_len));
    if (ok) ok = write_zeros(f, data_used);
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing 8086 .COM image '%s'", out_path);
}

/* ---------------------------------------------------------------------------
 * MZ .EXE writer (small model: separate code and data/stack segments)
 *
 * Code lives in segment 0 of the load module; the data segment starts at the
 * next paragraph and contains the string pool, globals, and the 8 KiB stack.
 * CS = 0 / IP = 0 and SS = DS = data segment, so near pointers are valid for
 * both globals and locals (the data and stack share one segment, as in the
 * classic small memory model).  The startup stub derives DS/ES from CS with
 * an immediate paragraph count, so no relocation entries are required.
 * ------------------------------------------------------------------------- */
#define I8086_MZ_HEADER_BYTES      32u
#define I8086_MZ_HEADER_PARAS      (I8086_MZ_HEADER_BYTES / 16u)

void cf_bm_i8086_write_exe(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const uint32_t code_base = I8086_EXE_CODE_ORG;
    uint32_t code_bytes = code_base + code_len;
    uint32_t code_paras = (code_bytes + 15u) / 16u;

    /* Data segment: a reserved null word at offset 0 (so no object has a NULL
     * address), strings above it, globals at the next even offset, then the
     * stack above the initialized image. */
    uint32_t str_base     = 2u;
    uint32_t data_base    = (str_base + str_len + 1u) & ~1u;
    uint32_t data_seg_size = data_base + data_used;
    uint32_t stack_base   = (data_seg_size + 1u) & ~1u;
    uint32_t sp           = stack_base + I8086_EXE_STACK_BYTES;

    if (code_bytes > 0xFFFFu)
        cf_die(0, "8086: EXE code is %u bytes; one code segment must fit in 64 KiB",
               code_bytes);
    if (data_seg_size > 0xFFFFu)
        cf_die(0, "8086: EXE data is %u bytes; one data segment must fit in 64 KiB",
               data_seg_size);
    if (sp + I8086_ARGV_BYTES > 0xFFFFu)
        cf_die(0, "8086: EXE data+stack is %u bytes; it must fit in 64 KiB", sp);

    uint32_t argv_off = sp;
    uint8_t stub[I8086_EXE_STUB_LEN];
    build_8086_stub(stub, true, (uint16_t)code_paras, has_init, init_off, entry_off,
                    (uint16_t)argv_off, I8086_EXE_STUB_LEN);

    uint8_t *image = patched_image(code, code_len, (uint16_t)str_base, (uint16_t)data_base);

    /* The stack starts just past the loaded image; argv sits just above SP.
     * minalloc covers both. */
    uint32_t min_alloc = (sp + I8086_ARGV_BYTES - data_seg_size + 15u) / 16u + 0x10u;
    uint32_t file_size = I8086_MZ_HEADER_BYTES + code_paras * 16u + data_seg_size;

    uint8_t hdr[I8086_MZ_HEADER_BYTES];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'M'; hdr[1] = 'Z';
    put16le(hdr + 2,  (uint16_t)(file_size % 512u));          /* bytes in last page */
    put16le(hdr + 4,  (uint16_t)((file_size + 511u) / 512u)); /* pages in file */
    put16le(hdr + 6,  0u);                                    /* relocation count */
    put16le(hdr + 8,  (uint16_t)I8086_MZ_HEADER_PARAS);       /* header paragraphs */
    put16le(hdr + 10, (uint16_t)min_alloc);                   /* min extra paragraphs */
    put16le(hdr + 12, 0xFFFFu);                               /* max extra paragraphs */
    put16le(hdr + 14, (uint16_t)code_paras);                  /* initial SS = data segment */
    put16le(hdr + 16, (uint16_t)sp);                          /* initial SP */
    put16le(hdr + 18, 0u);                                    /* checksum */
    put16le(hdr + 20, 0u);                                    /* initial IP */
    put16le(hdr + 22, 0u);                                    /* initial CS */
    put16le(hdr + 24, 0x1Cu);                                 /* relocation table offset */
    put16le(hdr + 26, 0u);                                    /* overlay number */

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(image);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }

    bool ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    ok = ok && fwrite(stub, 1, sizeof(stub), f) == sizeof(stub);
    if (ok && code_len) ok = fwrite(image, 1, code_len, f) == code_len;
    if (ok) ok = write_zeros(f, code_paras * 16u - code_bytes);
    if (ok) ok = write_zeros(f, str_base);
    if (ok && str_len) ok = fwrite(str_pool, 1, str_len, f) == str_len;
    if (ok) ok = write_zeros(f, data_base - (str_base + str_len));
    if (ok) ok = write_zeros(f, data_used);
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing 8086 .EXE image '%s'", out_path);
}
