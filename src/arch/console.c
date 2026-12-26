/* Leaf DOS and CP/M programs. Recognize effects in the live IR, never in the
 * source. A computed argument, use of a call result, branch, memory access
 * or initializer leaves the whole program to the regular target backend. */
#include "cfabric_ir.h"
#include "i8086_enc.h"
#include "z80_enc.h"

#include <errno.h>
#include <string.h>

static bool console_signature(const ExternFn *fn, const char *name) {
    return !strcmp(fn->name, name) && fn->num_params == 1 && !fn->is_variadic &&
           !fn->ret_type.ptr_depth && fn->ret_type.base == (cf_target_8086() ? TY_I16 : TY_I32);
}

bool cf_console_puts(const ExternFn *fn) {
    if (!console_signature(fn, "puts")) return false;
    CType t = g_cf.param_types[fn->param_offset];
    return t.ptr_depth == 1 && (t.base == TY_I8 || t.base == TY_U8);
}

bool cf_console_putchar(const ExternFn *fn) {
    if (!console_signature(fn, "putchar")) return false;
    CType t = g_cf.param_types[fn->param_offset];
    return !t.ptr_depth && t.base == fn->ret_type.base;
}

static bool integer(const Node *n) {
    return n->op == OP_CONST && !(n->flags & FLAG_FLOAT);
}

static bool collect_output(const IPCore *main, uint8_t *text, uint32_t cap,
                           uint32_t *len, uint16_t *status) {
    const Node *arg = NULL;
    bool returned = false;
    for (uint32_t i = main->start_node; i < main->end_node; ++i) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (returned) return false;
        switch (n->op) {
        case OP_CONST: case OP_STR_ADDR:
            break;
        case OP_ARG:
            if (arg || n->aux || n->in0 == WIRE_NONE) return false;
            arg = &g_cf.nodes[n->in0];
            break;
        case OP_EXTERN_CALL: {
            if (!arg) return false;
            const ExternFn *fn = &g_cf.externs[n->imm];
            if (cf_console_puts(fn) && arg->op == OP_STR_ADDR) {
                uint32_t off = (uint32_t)arg->imm;
                if (off >= g_cf.str_used) return false;
                const char *s = g_cf.str_pool + off;
                const char *end = memchr(s, 0, g_cf.str_used - off);
                if (!end || (size_t)(end - s) + 2 > cap - *len) return false;
                memcpy(text + *len, s, end - s);
                *len += (uint32_t)(end - s);
                text[(*len)++] = '\r';
                text[(*len)++] = '\n';
            } else if (cf_console_putchar(fn) && integer(arg) && *len < cap) {
                text[(*len)++] = (uint8_t)g_cf.consts[arg->imm];
            } else return false;
            arg = NULL;
            break;
        }
        case OP_RET:
            if (arg) return false;
            if (n->in0 != WIRE_NONE) {
                const Node *result = &g_cf.nodes[n->in0];
                if (!integer(result)) return false;
                *status = (uint16_t)g_cf.consts[result->imm];
            }
            returned = true;
            break;
        default: return false;
        }
    }
    return returned;
}

/* DOS starts .COM with DS = CS. MZ starts with DS pointing at the PSP.
 * AH=09h is shortest for ordinary text. AH=40h takes a byte count and
 * handles embedded '$' bytes and NULs without escaping. */
static uint32_t emit_dos(bool exe, uint8_t *text, uint32_t len, uint16_t status) {
    I8086Buf b = {g_cf.jit_buf, 0, cf_jit_capacity()};
    uint32_t address = 0;
    if (len == 1) {
        i8086_mov_ri8(&b, I86_DL, text[0]);
        i8086_mov_ri8(&b, I86_AH, 2);
        i8086_int(&b, 0x21);
        len = 0;
    } else if (len) {
        if (exe) {
            i8086_emit8(&b, 0x0e); /* push cs */
            i8086_emit8(&b, 0x1f); /* pop ds */
        }
        i8086_mov_ri(&b, I86_DX, 0);
        address = b.off - 2;
        if (memchr(text, '$', len) || memchr(text, 0, len)) {
            i8086_mov_ri(&b, I86_BX, 1);
            i8086_mov_ri(&b, I86_CX, (uint16_t)len);
            i8086_mov_ri8(&b, I86_AH, 0x40);
        } else {
            text[len++] = '$';
            i8086_mov_ri8(&b, I86_AH, 9);
        }
        i8086_int(&b, 0x21);
    }
    i8086_mov_ri(&b, I86_AX, 0x4c00 | (status & 255));
    i8086_int(&b, 0x21);
    if (address) {
        uint16_t dx = (uint16_t)(b.off + (exe ? 0 : I8086_COM_ORG));
        b.buf[address] = (uint8_t)dx;
        b.buf[address + 1] = (uint8_t)(dx >> 8);
    }
    memmove(b.buf + b.off, text, len);
    g_cf.console_code_len = (uint8_t)b.off;
    return b.off + len;
}

/* CP/M enters a transient program with a return address on the stack.
 * BDOS function 9 accepts DE pointing at a '$'-terminated byte string. */
static uint32_t emit_cpm(uint8_t *text, uint32_t len, uint16_t status) {
    Z80Buf b = {g_cf.jit_buf, 0, cf_jit_capacity()};
    if (len == 1) {
        z80_ld_r_n(&b, Z80_R_E, text[0]);
        z80_ld_r_n(&b, Z80_R_C, 2);
        z80_call(&b, 5);
        len = 0;
    } else if (memchr(text, '$', len)) {
        /* BDOS has no counted console write. Preserve the cursor and
         * remaining count across each call to function 2. */
        z80_ld_rr_nn(&b, Z80_RP_HL, 0);
        z80_ld_rr_nn(&b, Z80_RP_BC, (uint16_t)len);
        uint32_t loop = b.off;
        z80_ld_r_r(&b, Z80_R_E, Z80_R_HL_IND);
        z80_inc_rr(&b, Z80_RP_HL);
        z80_push(&b, Z80_QQ_HL);
        z80_push(&b, Z80_QQ_BC);
        z80_ld_r_n(&b, Z80_R_C, 2);
        z80_call(&b, 5);
        z80_pop(&b, Z80_QQ_BC);
        z80_pop(&b, Z80_QQ_HL);
        z80_dec_rr(&b, Z80_RP_BC);
        z80_ld_r_r(&b, Z80_R_A, Z80_R_B);
        z80_or_r(&b, Z80_R_C);
        z80_jr_cc(&b, Z80_CC_NZ, (int8_t)(loop - b.off - 2));
    } else if (len) {
        text[len++] = '$';
        z80_ld_rr_nn(&b, Z80_RP_DE, 0);
        z80_ld_r_n(&b, Z80_R_C, 9);
        z80_call(&b, 5);
    }
    z80_ld_rr_nn(&b, Z80_RP_HL, status);
    z80_ret(&b);
    if (len) {
        uint16_t addr = (uint16_t)(0x100 + b.off);
        b.buf[1] = (uint8_t)addr;
        b.buf[2] = (uint8_t)(addr >> 8);
        memmove(b.buf + b.off, text, len);
    }
    g_cf.console_code_len = (uint8_t)b.off;
    return b.off + len;
}

bool cf_emit_console_program(void) {
    g_cf.console_code_len = 0;
    if (!(g_cf.cli_flags & CLI_BARE_METAL) || CF_DEBUG || cf_link_active() ||
        !(cf_target_dos32() || cf_target_8086() || cf_target_cpm()) ||
        g_cf.main_core_id < 0 || g_cf.init_core_id >= 0 || g_cf.dos_vga13 ||
        g_cf.dos_preload[0]) return false;
    /* Stage text after the longest instruction sequence. Leave one byte
     * for the terminator and space for the loader's stack in .COM files. */
    bool exe = cf_target_dos32() || g_cf.i8086_exe;
    uint32_t cap = exe ? 0x10000u : 0xef00u;
    if (cf_jit_capacity() < cap) cap = cf_jit_capacity();
    if (cap <= 33) return false;
    uint8_t *text = g_cf.jit_buf + 32;
    uint32_t len = 0;
    uint16_t status = 0;
    if (!collect_output(&g_cf.cores[g_cf.main_core_id], text, cap - 33, &len, &status))
        return false;
    g_cf.jit_len = cf_target_cpm() ? emit_cpm(text, len, status) : emit_dos(exe, text, len, status);
    return true;
}

void cf_write_console_program(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) cf_die(0, "cannot open '%s': %s", path, strerror(errno));
    bool ok = true;
    uint8_t zeros[512] = {0};
    uint32_t padding = 0;
    if (cf_target_dos32() || g_cf.i8086_exe) {
        padding = (512u - (32u + g_cf.jit_len) % 512u) % 512u;
        uint32_t module = g_cf.jit_len + padding;
        ok = cf_write_mz_header(f, module, 32, module / 16, 512);
    }
    if (ok) ok = fwrite(g_cf.jit_buf, 1, g_cf.jit_len, f) == g_cf.jit_len;
    if (ok && padding) ok = fwrite(zeros, 1, padding, f) == padding;
    if (fclose(f) != 0 || !ok) cf_die(0, "failed writing '%s'", path);
}
