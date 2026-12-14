#include "rt_caps.h"

#include <stdio.h>
#include <string.h>

/* ============================================================================
 * The catalog
 *
 * Adding a capability is three things: an id in rt_caps.h, an entry here, and
 * an emitter below. Nothing else in the compiler needs to know it exists: the C
 * frontend discovers the name in the token stream, registers the symbol from
 * the signature recorded here, and every backend consumes the nodes.
 * ============================================================================ */

typedef struct {
    const char *name;
    uint16_t    ret_base;
    uint16_t    param_base[CF_RT_MAX_PARAMS];
    uint8_t     nparams;
    /* One-line description for --rt-list. */
    const char *summary;
    bool        verilog_ok;   /* false = the capability has no RTL form */
} CfRtCapEntry;

static const CfRtCapEntry s_caps[CF_RT_CAP_COUNT] = {
    [CF_RT_CAP_NONE] = { .name = 0 },
    [CF_RT_CAP_CRC32] = {
        .name       = "cfrt_crc32",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .nparams    = 2,
        .summary    = "incremental CRC-32 over one byte (zlib-compatible)",
        .verilog_ok = true,
    },
    [CF_RT_CAP_SAT_ADD_I16] = {
        .name       = "cfrt_sat_add_i16",
        .ret_base   = TY_I32,
        .param_base = { TY_I32, TY_I32 },
        .nparams    = 2,
        .summary    = "saturating 16-bit add, clamped to [-32768, 32767]",
        .verilog_ok = true,
    },
};

const char *cf_rt_cap_name(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return NULL;
    return s_caps[cap].name;
}

CfRtCap cf_rt_cap_lookup(CfStr name) {
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        const char *n = s_caps[i].name;
        if (!n) continue;
        size_t len = strlen(n);
        if (name.len == len && memcmp(name.ptr, n, len) == 0) return (CfRtCap)i;
    }
    return CF_RT_CAP_NONE;
}

bool cf_rt_cap_signature(CfRtCap cap, CType *ret, CType *params, uint8_t *nparams) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return false;
    const CfRtCapEntry *e = &s_caps[cap];
    if (!e->name) return false;
    *ret = (CType){ .base = e->ret_base };
    for (uint8_t i = 0; i < e->nparams; i++)
        params[i] = (CType){ .base = e->param_base[i] };
    *nparams = e->nparams;
    return true;
}

/* --- netlist emission helpers ------------------------------------------- */

static uint16_t rt_node(uint8_t op, uint8_t flags, uint8_t aux,
                        uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "netlist node overflow while synthesizing a runtime capability");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t rt_param(uint8_t slot) {
    return rt_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

static uint16_t rt_const(int64_t value) {
    uint8_t flags = FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0);
    return rt_node(OP_CONST, flags, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)cf_add_const(value));
}

static uint16_t rt_bin(uint8_t op, uint16_t a, uint16_t b, uint8_t bits, bool uns) {
    uint16_t w = rt_node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

static uint16_t rt_and_imm(uint16_t a, int64_t mask, uint8_t bits, bool uns) {
    uint16_t w = rt_node(OP_AND_IMM, FLAG_PURE, 0, a, WIRE_NONE, WIRE_NONE,
                         (int32_t)cf_add_const(mask));
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

static uint16_t rt_lsr_imm(uint16_t a, uint8_t amount, uint8_t bits, bool uns) {
    uint16_t w = rt_node(OP_LSR_IMM, FLAG_PURE, amount, a, WIRE_NONE, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

/* --- capabilities -------------------------------------------------------- */

/* Incremental CRC-32 over one byte, zlib-compatible:
 *
 *   unsigned c = (crc ^ 0xFFFFFFFFu) ^ (word & 0xFFu);
 *   for (int i = 0; i < 8; i++)
 *       c = (c >> 1) ^ (0xEDB88320u & -(c & 1u));
 *   return c ^ 0xFFFFFFFFu;
 *
 * So `cfrt_crc32(0, 'a')` is 0xE8B7BE43 and the result chains, exactly like
 * zlib's crc32(). Eight iterations unrolled: no memory, no state, so it lowers
 * to a combinational XOR tree on FPGA and to straight-line code natively. */
static void emit_crc32(IPCore *core) {
    (void)core;
    uint16_t crc  = rt_param(0);
    uint16_t word = rt_param(1);
    /* Incoming arguments may carry junk above their declared width. */
    crc  = rt_and_imm(crc, 0xFFFFFFFF, 32, true);
    word = rt_and_imm(word, 0xFFFFFFFF, 32, true);

    uint16_t ones = rt_const(0xFFFFFFFF);
    uint16_t c = rt_bin(OP_XOR, rt_bin(OP_XOR, crc, ones, 32, true),
                        rt_and_imm(word, 0xFF, 32, true), 32, true);
    for (int i = 0; i < 8; i++) {
        uint16_t bit  = rt_and_imm(c, 1, 32, true);
        uint16_t mask = rt_bin(OP_SUB, rt_const(0), bit, 32, true);
        uint16_t poly = rt_bin(OP_AND, rt_const(0xEDB88320), mask, 32, true);
        c = rt_bin(OP_XOR, rt_lsr_imm(c, 1, 32, true), poly, 32, true);
    }
    uint16_t out = rt_bin(OP_XOR, c, ones, 32, true);
    rt_node(OP_RET, 0, 0, rt_and_imm(out, 0xFFFFFFFF, 32, true), WIRE_NONE, WIRE_NONE, 0);
}

/* Saturating 16-bit add:
 *
 *   long s = (long)a + (long)b;
 *   if (s > 32767)  s = 32767;
 *   if (s < -32768) s = -32768;
 *   return (int)s;
 *
 * The MUX form keeps it branch-free, which is what the HLS scheduler wants. */
static void emit_sat_add_i16(IPCore *core) {
    (void)core;
    uint16_t a = rt_param(0);
    uint16_t b = rt_param(1);
    uint16_t high = rt_const(32767);
    uint16_t low  = rt_const(-32768);

    uint16_t sum = rt_bin(OP_ADD, a, b, 32, false);
    /* Choose with OP_CMP against constant wires, not OP_CMP_IMM: negative
     * immediates are not encodable by every backend's cmp-immediate form. */
    uint16_t over  = rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sum, high, WIRE_NONE, 0);
    uint16_t under = rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, sum, low, WIRE_NONE, 0);
    uint16_t clamped_low = rt_node(OP_MUX, FLAG_PURE, 0, low, sum, under, 0);
    uint16_t clamped     = rt_node(OP_MUX, FLAG_PURE, 0, high, clamped_low, over, 0);
    cf_ir_set_node_bits(clamped, 32, false);

    rt_node(OP_RET, 0, 0, clamped, WIRE_NONE, WIRE_NONE, 0);
}

void cf_rt_cap_emit(IPCore *core, CfRtCap cap) {
    switch (cap) {
    case CF_RT_CAP_CRC32:       emit_crc32(core); break;
    case CF_RT_CAP_SAT_ADD_I16: emit_sat_add_i16(core); break;
    default:
        cf_die(0, "runtime capability '%s' has no emitter", cf_rt_cap_name(cap));
    }
}

/* --- listing ------------------------------------------------------------- */

static const char *ty_name(uint16_t base) {
    switch (base) {
    case TY_VOID: return "void";
    case TY_I8:   return "i8";
    case TY_U8:   return "u8";
    case TY_I16:  return "i16";
    case TY_U16:  return "u16";
    case TY_I32:  return "i32";
    case TY_U32:  return "u32";
    case TY_I64:  return "i64";
    case TY_U64:  return "u64";
    case TY_F32:  return "f32";
    case TY_F64:  return "f64";
    default:      return "?";
    }
}

void cf_rt_cap_list(FILE *out) {
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        const CfRtCapEntry *e = &s_caps[i];
        if (!e->name) continue;
        fprintf(out, "%-18s %s(", e->name, ty_name(e->ret_base));
        if (e->nparams == 0) {
            fprintf(out, "void");
        } else {
            for (uint8_t p = 0; p < e->nparams; p++)
                fprintf(out, "%s%s", p ? ", " : "", ty_name(e->param_base[p]));
        }
        fprintf(out, ")");
        if (!e->verilog_ok) fprintf(out, "  [native only]");
        if (e->summary) fprintf(out, "  -- %s", e->summary);
        fputc('\n', out);
    }
}
