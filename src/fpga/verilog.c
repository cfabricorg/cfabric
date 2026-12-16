/* ============================================================================
 * CFabric — Synthesizable 2-Process FSMD Verilog-2001 HLS Backend (--verilog)
 * Lowers CFabric's flat 16-byte Circuit Netlist directly into Verilator-clean
 * Verilog-2001 hardware modules (combinational LUT/DSP/MUX + clocked Flip-Flops).
 * ============================================================================ */
#include "cfabric_ir.h"
#include "rt_caps.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

static int  s_vfd;
static char s_vbuf[4096];
static int  s_vlen;

static void v_flush(void) {
    if (s_vlen > 0) {
        ssize_t r = write(s_vfd, s_vbuf, (size_t)s_vlen);
        (void)r;
        s_vlen = 0;
    }
}

static void v_printf(const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(tmp)) {
        v_flush();
        va_start(ap, fmt);
        vdprintf(s_vfd, fmt, ap);
        va_end(ap);
        return;
    }
    if (s_vlen + n >= (int)sizeof(s_vbuf)) v_flush();
    memcpy(s_vbuf + s_vlen, tmp, (size_t)n);
    s_vlen += n;
}

static const char *v_cc_op(uint8_t cc, bool *out_unsigned) {
    *out_unsigned = false;
    switch (cc) {
    case CC_EQ: return "==";
    case CC_NE: return "!=";
    case CC_LT: return "<";
    case CC_LE: return "<=";
    case CC_GT: return ">";
    case CC_GE: return ">=";
    case CC_LO: *out_unsigned = true; return "<";
    case CC_LS: *out_unsigned = true; return "<=";
    case CC_HI: *out_unsigned = true; return ">";
    case CC_HS: *out_unsigned = true; return ">=";
    default:    return "!=";
    }
}

static uint32_t s_bb_start[MAX_VERILOG_BLOCKS];
static uint32_t s_bb_end[MAX_VERILOG_BLOCKS];
static uint32_t s_lbl_to_bb[MAX_LABELS];
static uint8_t  s_cross_bb[MAX_NODES];
static uint32_t s_node_bb[MAX_NODES];
static uint8_t  s_v_bits[MAX_NODES];
static uint8_t  s_v_uns[MAX_NODES];
/* Channels: a FIFO capability is a global array referenced only through
 * cfrt_fifo_*, and each becomes one cf_fifo_<name> module instantiated by the
 * top-level design. Collected once per translation unit. */
#define VFIFO_MAX 16
/* Several kernels may push one channel: the write side arbitrates between them
 * and a producer that loses sees the channel as full, so its existing retry
 * loop backs off. Four is the emitted arbiter's limit. */
#define VFIFO_MAX_PRODUCERS 4
typedef struct {
    const char *name;
    uint32_t    depth;
    bool        producer, consumer;   /* sides actually used */
    uint32_t    producer_core[VFIFO_MAX_PRODUCERS];
    int         nproducers;
} VFifo;
static VFifo s_fifos[VFIFO_MAX];
static int   s_fifo_count;

/* This kernel's write-port index on a channel, or -1 when it does not push. */
static int vfifo_producer_index(int ch, uint32_t core_id) {
    for (int i = 0; i < s_fifos[ch].nproducers; i++)
        if (s_fifos[ch].producer_core[i] == core_id) return i;
    return -1;
}

static CfRtCap vfifo_cap_of(uint32_t core_id) {
    if (core_id >= g_cf.core_count) return CF_RT_CAP_NONE;
    return cf_rt_cap_lookup(cf_str_cstr(g_cf.cores[core_id].name));
}

static int vfifo_find(uint32_t gid) {
    for (int k = 0; k < s_fifo_count; k++)
        if (s_fifos[k].name && strcmp(s_fifos[k].name, g_cf.globals[gid].name) == 0) return k;
    return -1;
}

static int vfifo_intern(uint32_t gid) {
    int k = vfifo_find(gid);
    if (k >= 0) return k;
    if (s_fifo_count == VFIFO_MAX) cf_die(0, "--verilog: too many channels (max %d)", VFIFO_MAX);
    uint32_t bytes = g_cf.globals[gid].byte_size;
    if (bytes < 5u * 4u)
        cf_die(0, "--verilog: channel '%s' needs 4 header words plus at least one slot",
               g_cf.globals[gid].name);
    k = s_fifo_count++;
    s_fifos[k].name     = g_cf.globals[gid].name;
    s_fifos[k].depth    = bytes / 4u - 4u;
    s_fifos[k].producer = false;
    s_fifos[k].consumer = false;
    s_fifos[k].nproducers = 0;
    return k;
}

/* The channel a FIFO call names, or -1. The channel is the call's first
 * argument, which the frontend emits as OP_ARG slot 0 holding an OP_GLOB_ADDR
 * (possibly through copies). */
static int vfifo_call_chan(const IPCore *core, const Node *call) {
    CfRtCap cap = vfifo_cap_of((uint32_t)call->imm);
    if (cap == CF_RT_CAP_NONE || cf_rt_cap_kind(cap) != CF_RT_KIND_PORT) return -1;
    uint32_t ci = (uint32_t)(call - g_cf.nodes);
    for (uint32_t j = ci; j > core->start_node; j--) {
        const Node *an = &g_cf.nodes[j - 1];
        if (an->flags & FLAG_DEAD) continue;
        if (an->op == OP_CORE_CALL || an->op == OP_EXTERN_CALL || an->op == OP_LABEL) break;
        if (an->op != OP_ARG || (an->aux & 0x3Fu) != 0) continue;
        uint16_t w = an->in0;
        for (int hops = 0; w != WIRE_NONE && hops < 4 && g_cf.nodes[w].op == OP_COPY; hops++)
            w = g_cf.nodes[w].in0;
        if (w == WIRE_NONE || g_cf.nodes[w].op != OP_GLOB_ADDR) return -1;
        uint32_t off = (uint32_t)g_cf.nodes[w].imm;
        for (uint32_t gi = 0; gi < g_cf.global_count; gi++)
            if (g_cf.globals[gi].data_off == off) return vfifo_intern(gi);
        return -1;
    }
    return -1;
}

static void vfifo_discover(void) {
    s_fifo_count = 0;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || cf_core_has_body(core) == false) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op != OP_CORE_CALL) continue;
            int ch = vfifo_call_chan(core, n);
            if (ch < 0) continue;
            CfRtCap cap = vfifo_cap_of((uint32_t)n->imm);
            if (cap == CF_RT_CAP_FIFO_PUSH || cap == CF_RT_CAP_ACTOR_SEND) {
                if (vfifo_producer_index(ch, c) < 0) {
                    if (s_fifos[ch].nproducers == VFIFO_MAX_PRODUCERS)
                        cf_die(0, "--verilog: channel '%s' has more than %d producers",
                               s_fifos[ch].name, VFIFO_MAX_PRODUCERS);
                    s_fifos[ch].producer_core[s_fifos[ch].nproducers++] = c;
                }
                s_fifos[ch].producer = true;
            } else if (cap == CF_RT_CAP_FIFO_POP || cap == CF_RT_CAP_ACTOR_RECV) {
                s_fifos[ch].consumer = true;
            }
        }
    }
}

static void vfifo_usage(const IPCore *core, bool *push, bool *pop, bool *count, bool *init) {
    for (int k = 0; k < VFIFO_MAX; k++) push[k] = pop[k] = count[k] = init[k] = false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_CORE_CALL) continue;
        int ch = vfifo_call_chan(core, n);
        if (ch < 0) continue;
        switch (vfifo_cap_of((uint32_t)n->imm)) {
        case CF_RT_CAP_FIFO_PUSH:   case CF_RT_CAP_ACTOR_SEND:
            push[ch]  = true; break;
        case CF_RT_CAP_FIFO_POP:    case CF_RT_CAP_ACTOR_RECV:
            pop[ch]   = true; break;
        case CF_RT_CAP_FIFO_COUNT:  case CF_RT_CAP_ACTOR_READY:
            count[ch] = true; break;
        case CF_RT_CAP_FIFO_INIT:   case CF_RT_CAP_ACTOR_INIT:
            init[ch]  = true; break;
        default: break;
        }
    }
}

static uint16_t s_ff_fwd[MAX_NODES];   /* FFLOP_RD forwarded to this wire, or WIRE_NONE */
static uint8_t  s_ff_bits[MAX_LOCALS];
static uint8_t  s_ff_uns[MAX_LOCALS];

static void v_type_bits(CType t, uint8_t *bits, uint8_t *uns) {
    *uns = 0;
    if (t.ptr_depth > 0 || t.is_array) { *bits = 64; *uns = 1; return; }
    switch (t.base) {
    case TY_BOOL: *bits = 1;  *uns = 1; break;
    case TY_I8:   *bits = 8;  *uns = 0; break;
    case TY_U8:   *bits = 8;  *uns = 1; break;
    case TY_I16:  *bits = 16; *uns = 0; break;
    case TY_U16:  *bits = 16; *uns = 1; break;
    case TY_I32:  *bits = 32; *uns = 0; break;
    case TY_U32:  *bits = 32; *uns = 1; break;
    case TY_I64:  *bits = 64; *uns = 0; break;
    case TY_U64:  *bits = 64; *uns = 1; break;
    case TY_F32:  *bits = 32; *uns = 0; break;
    case TY_F64:  *bits = 64; *uns = 0; break;
    default:      *bits = 64; *uns = 0; break;
    }
}

static uint8_t v_const_bits(int64_t val) {
    if (val >= -128 && val <= 127) return 8;
    if (val >= -32768 && val <= 32767) return 16;
    if (val >= INT32_MIN && val <= INT32_MAX) return 32;
    return 64;
}

static void v_emit_decl_type(uint8_t bits, uint8_t is_uns) {
    if (bits <= 1) {
        v_printf("[0:0]");
    } else if (is_uns) {
        v_printf("[%u:0]", (unsigned)(bits - 1));
    } else {
        v_printf("signed [%u:0]", (unsigned)(bits - 1));
    }
}

static void v_emit_zero_lit(uint8_t bits, uint8_t is_uns) {
    if (bits == 0 || bits > 64) bits = 64;
    v_printf("%u'%sd0", (unsigned)bits, (is_uns || bits <= 1) ? "" : "s");
}

static void v_emit_const_lit(uint8_t bits, uint8_t is_uns, int64_t val) {
    if (bits == 0 || bits > 64) bits = 64;
    uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
    uint64_t uval = (uint64_t)val & mask;
    if (is_uns || bits <= 1) {
        v_printf("%u'h%llx", (unsigned)bits, (unsigned long long)uval);
    } else {
        v_printf("$signed(%u'h%llx)", (unsigned)bits, (unsigned long long)uval);
    }
}

static void compute_core_widths(const IPCore *core, uint8_t *param_bits, uint8_t *param_uns,
                                uint8_t *out_ret_bits, uint8_t *out_ret_uns) {
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;

    uint8_t rbits = 64, runs = 0;
    if (core->hls_ret_bits > 0) {
        rbits = core->hls_ret_bits;
        runs  = core->hls_ret_unsigned;
    } else if (core->ret_type.base != TY_VOID || core->ret_type.ptr_depth > 0) {
        v_type_bits(core->ret_type, &rbits, &runs);
    }
    *out_ret_bits = rbits;
    *out_ret_uns  = runs;

    for (uint16_t f = 0; f < core->num_locals; f++) {
        s_ff_bits[f] = 0;
        s_ff_uns[f]  = 0;
    }
    for (uint8_t p = 0; p < core->num_params; p++) {
        uint8_t pb = 64, pu = 0;
        if (p < 16 && core->hls_param_bits[p] > 0) {
            pb = core->hls_param_bits[p];
            pu = core->hls_param_unsigned[p];
        } else if (core->param_offset + p < MAX_CORES * 8) {
            v_type_bits(g_cf.param_types[core->param_offset + p], &pb, &pu);
        }
        param_bits[p] = pb;
        param_uns[p]  = pu;
        s_ff_bits[p] = pb;
        s_ff_uns[p]  = pu;
    }

    for (uint32_t i = start; i < end; i++) {
        s_v_bits[i] = 64;
        s_v_uns[i]  = 0;
    }

    /* Two-pass width inference across FFs and SSA wires */
    for (int pass = 0; pass < 3; pass++) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint8_t w = 64, u = 0;
            if (g_cf.node_bits[i] != 0) {
                w = cf_bits_width(g_cf.node_bits[i]);
                u = cf_bits_is_unsigned(g_cf.node_bits[i]) ? 1u : 0u;
            } else {
                switch (n->op) {
                case OP_SXTB: w = 8;  u = 0; break;
                case OP_UXTB: w = 8;  u = 1; break;
                case OP_SXTH: w = 16; u = 0; break;
                case OP_UXTH: w = 16; u = 1; break;
                case OP_SXTW: w = 32; u = 0; break;
                case OP_UXTW: w = 32; u = 1; break;
                case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
                    w = 1; u = 1; break;
                case OP_CONST:
                    w = v_const_bits(g_cf.consts[n->imm]);
                    u = (g_cf.consts[n->imm] >= 0) ? 0u : 0u;
                    break;
                case OP_FFLOP_RD:
                    if (n->imm >= 0 && (uint16_t)n->imm < core->num_locals && s_ff_bits[n->imm] > 0) {
                        w = s_ff_bits[n->imm];
                        u = s_ff_uns[n->imm];
                    }
                    break;
                case OP_COPY: case OP_NEG: case OP_BITNOT: case OP_ABS:
                case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM:
                case OP_LSR_IMM: case OP_AND_IMM:
                    if (n->in0 != WIRE_NONE) { w = s_v_bits[n->in0]; u = s_v_uns[n->in0]; }
                    if (n->op == OP_ADD_IMM || n->op == OP_SUB_IMM) {
                        uint8_t cb = v_const_bits(n->imm);
                        if (cb > w) w = cb;
                    }
                    break;
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_UDIV:
                case OP_SMOD: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
                case OP_SHL: case OP_LSR: case OP_ASR:
                    if (n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                        uint8_t a = s_v_bits[n->in0], b = s_v_bits[n->in1];
                        uint8_t m = a > b ? a : b;
                        /* The operands' width is *not* the result's: a product of
                         * two 8-bit values needs 16 bits even when it came out of
                         * two constants, and an 8-bit 140 reads back as -116.
                         * Widths used to be max(a, b), which is Verilog's truncating
                         * rule and not C's; the result is now the exact width for
                         * the operation, capped where C would truncate anyway --
                         * the operand type's natural size, wide types keeping
                         * their width. */
                        uint32_t exact = m;
                        if (n->op == OP_ADD || n->op == OP_SUB) exact = (uint32_t)m + 1u;
                        else if (n->op == OP_MUL) exact = (uint32_t)a + (uint32_t)b;
                        uint32_t cap = m > 32u ? 64u : 32u;
                        if (exact > cap) exact = cap;
                        if (exact < m) exact = m;
                        w = (uint8_t)exact;
                        u = (n->op == OP_UDIV || n->op == OP_UMOD || n->op == OP_LSR) ? 1u
                            : (s_v_uns[n->in0] && s_v_uns[n->in1]);
                    }
                    break;
                case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1:
                    if (n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                        w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                        u = s_v_uns[n->in0] && s_v_uns[n->in1];
                    }
                    break;
                case OP_DSP_MADD: case OP_DSP_MSUB: {
                    /* A fused multiply-add is a product, so its exact width is the
                     * sum of the factors' widths plus one for the addend -- not the
                     * widest operand, which truncated 14 * 10 + 2 into eight bits
                     * and produced -114 where C says 142. */
                    uint8_t a = s_v_bits[n->in0], b = s_v_bits[n->in1];
                    uint8_t c = n->in2 != WIRE_NONE ? s_v_bits[n->in2] : 0;
                    uint8_t m = a > b ? a : b;
                    if (c > m) m = c;
                    uint32_t exact = (uint32_t)a + (uint32_t)b + 1u;
                    uint32_t cap = m > 32u ? 64u : 32u;
                    if (exact > cap) exact = cap;
                    if (exact < m) exact = m;
                    w = (uint8_t)exact;
                    break;
                }
                case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
                    w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                    break;
                case OP_MEM_LD: {
                    uint8_t mk = MEM_AUX_KIND(n->aux);
                    if (mk == MEM_I8 || mk == MEM_U8) { w = 8; u = (mk == MEM_U8); }
                    else if (mk == MEM_I16 || mk == MEM_U16) { w = 16; u = (mk == MEM_U16); }
                    else if (mk == MEM_I32 || mk == MEM_U32) { w = 32; u = (mk == MEM_U32); }
                    break;
                }
                case OP_RET:
                    w = rbits; u = runs;
                    break;
                default:
                    break;
                }
            }
            s_v_bits[i] = w;
            s_v_uns[i]  = u;
            /* Widen loop-carried FFLOPs compared against wider wires or >8-bit immediates */
            if ((n->op == OP_CMP || n->op == OP_BR_CMP) &&
                n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                uint16_t ops[2] = { n->in0, n->in1 };
                for (int side = 0; side < 2; side++) {
                    uint16_t wself = ops[side], wother = ops[1 - side];
                    const Node *nself = &g_cf.nodes[wself];
                    if (nself->op == OP_FFLOP_RD && g_cf.node_bits[wself] == 0 &&
                        nself->imm >= 0 && (uint16_t)nself->imm < core->num_locals &&
                        s_v_bits[wother] > s_ff_bits[nself->imm]) {
                        s_ff_bits[nself->imm] = s_v_bits[wother];
                    }
                }
            } else if ((n->op == OP_CMP_IMM || n->op == OP_BR_CMP_IMM) && n->in0 != WIRE_NONE) {
                int64_t cmp_k = (n->op == OP_BR_CMP_IMM) ? (int64_t)n->next : (int64_t)n->imm;
                uint8_t cb = v_const_bits(cmp_k);
                if (cb > 8u) {
                    uint16_t cur = n->in0;
                    for (int hop = 0; hop < 16 && cur != WIRE_NONE && cur >= start; hop++) {
                        const Node *cn = &g_cf.nodes[cur];
                        if (cn->op == OP_FFLOP_RD && g_cf.node_bits[cur] == 0 &&
                            cn->imm >= 0 && (uint16_t)cn->imm < core->num_locals) {
                            uint8_t want = (cb < 32u) ? 32u : cb;
                            if (want > s_ff_bits[cn->imm]) s_ff_bits[cn->imm] = want;
                            break;
                        }
                        if (cn->op == OP_COPY || cn->op == OP_ADD_IMM || cn->op == OP_SUB_IMM) {
                            cur = cn->in0;
                        } else {
                            break;
                        }
                    }
                }
            }
            if (n->op == OP_FFLOP_WR && n->imm >= 0 && (uint16_t)n->imm < core->num_locals && n->in0 != WIRE_NONE) {
                uint8_t fw = s_v_bits[n->in0];
                if (fw > s_ff_bits[n->imm]) {
                    s_ff_bits[n->imm] = fw;
                    s_ff_uns[n->imm]  = s_v_uns[n->in0];
                }
            }
        }
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        if (s_ff_bits[f] == 0) s_ff_bits[f] = 64;
    }
}

static void emit_verilog_wire_ref(uint16_t w, uint32_t cur_bb) {
    if (s_cross_bb[w] && s_node_bb[w] != cur_bb) {
        v_printf("r_w%u", (unsigned)w);
    } else {
        v_printf("w%u", (unsigned)w);
    }
}

/* A core can keep its private stack frame in local BRAM while still reading
 * through pointer parameters or globals on the external memory port. That is
 * safe only when every OP_STACK_ADDR is used directly as the base of a local
 * load or store: if the address escapes (passed to a call, returned, stored),
 * the stack frame must stay in the shared memory so the other core sees it. */
static bool core_stack_localizable(const IPCore *core) {
    if (core->local_mem_bytes == 0) return false;
    bool has_stack = false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_STACK_ADDR) has_stack = true;
    }
    if (!has_stack) return false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ins[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ins[k];
            if (w == WIRE_NONE || w >= g_cf.node_count) continue;
            if (g_cf.nodes[w].op != OP_STACK_ADDR) continue;
            bool own_base = (k == 0) && (n->op == OP_MEM_LD || n->op == OP_MEM_ST);
            if (!own_base) return false;
        }
    }
    return true;
}

static bool core_mem_node_local(const IPCore *core, const Node *n,
                                bool pure_local, bool mixed_local) {
    (void)core;
    if (n->op != OP_MEM_LD && n->op != OP_MEM_ST) return false;
    if (pure_local) return true;
    if (!mixed_local) return false;
    return n->in0 != WIRE_NONE && n->in0 < g_cf.node_count &&
           g_cf.nodes[n->in0].op == OP_STACK_ADDR;
}

static bool core_uses_ext_mem_rec(uint32_t core_id, uint8_t *seen) {
    if (core_id >= g_cf.core_count) return false;
    if (seen[core_id]) return false;
    seen[core_id] = 1;
    const IPCore *c = &g_cf.cores[core_id];
    bool has_mem_op = false;
    bool has_stack_op = false;
    bool has_ext_base = false;
    for (uint8_t p = 0; p < c->num_params; p++) {
        if (g_cf.param_types[c->param_offset + p].ptr_depth > 0) has_ext_base = true;
    }
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_MEM_LD || n->op == OP_MEM_ST) has_mem_op = true;
        if (n->op == OP_STACK_ADDR) has_stack_op = true;
        if (n->op == OP_GLOB_ADDR || n->op == OP_STR_ADDR) has_ext_base = true;
        if (n->op == OP_CORE_CALL && (uint32_t)n->imm != core_id) {
            if (core_uses_ext_mem_rec((uint32_t)n->imm, seen)) return true;
        }
    }
    if (!has_mem_op) return false;
    bool pure_local = !has_ext_base && has_stack_op && c->local_mem_bytes > 0 &&
                      core_stack_localizable(c);
    if (pure_local) return false;
    bool mixed_local = core_stack_localizable(c);
    if (mixed_local) {
        for (uint32_t i = c->start_node; i < c->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                !core_mem_node_local(c, n, false, true))
                return true;
        }
        return false;
    }
    return true;
}

static bool core_uses_ext_mem(uint32_t core_id) {
    uint8_t seen[MAX_CORES];
    memset(seen, 0, sizeof(seen));
    return core_uses_ext_mem_rec(core_id, seen);
}

static bool core_reaches_core(uint32_t from, uint32_t target, uint8_t *seen) {
    if (from >= g_cf.core_count || seen[from]) return false;
    seen[from] = 1;
    const IPCore *c = &g_cf.cores[from];
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_CORE_CALL) continue;
        uint32_t cid = (uint32_t)n->imm;
        if (cid == target) return true;
        if (core_reaches_core(cid, target, seen)) return true;
    }
    return false;
}

static bool core_uses_mem(uint32_t core_id) {
    return core_uses_ext_mem(core_id);
}

/* Local frames live in the shared memory above the data segment. Every core's
 * frame layout starts at offset zero, so giving them all the same base would
 * put a callee's arrays on top of its caller's -- main's program buffer and the
 * VM's stack, for instance -- and the call would silently corrupt the caller.
 * Each core therefore gets a region of its own, sized by the frame the frontend
 * laid out for it. A core whose stack is localized to local BRAM is addressed
 * inside that memory (zero-based) and uses no shared-frame base; a core that
 * also has pointer/global accesses still uses the shared memory port for them. */
static uint32_t s_core_frame_base[MAX_CORES];
static uint32_t s_frame_end;
static bool     s_frame_ready;

/* Collect the latest OP_ARG for each parameter of a call in the same basic
 * block (the shape both the submodule-call path and the recursive stack path
 * consume). */
static void verilog_collect_call_args(const IPCore *core, uint32_t call_index,
                                      uint16_t *args, uint8_t nargs) {
    (void)core;
    for (uint8_t p = 0; p < nargs; p++) args[p] = WIRE_NONE;
    uint32_t bstart = s_bb_start[s_node_bb[call_index]];
    for (uint32_t j = call_index; j > bstart; j--) {
        const Node *an = &g_cf.nodes[j - 1];
        if (an->flags & FLAG_DEAD) continue;
        if (an->op == OP_CORE_CALL || an->op == OP_CORE_TAIL ||
            an->op == OP_EXTERN_CALL || an->op == OP_CALL_IND) break;
        if (an->op != OP_ARG || an->in0 == WIRE_NONE) continue;
        uint8_t slot = (uint8_t)(an->aux & 0x3Fu);
        if (slot >= nargs || args[slot] != WIRE_NONE) continue;
        args[slot] = an->in0;
    }
}

#define VERILOG_REC_FRAMES 32u

/* Verilog-2001 reserved words plus the SystemVerilog/config/synthesis words
 * that commonly collide with user function or global names. A module name is
 * emitted verbatim only when it is a legal identifier and not reserved;
 * otherwise it gets a stable, collision-free cf_* spelling. */
static bool v_is_verilog_keyword(const char *name) {
    static const char *const kw[] = {
        "always", "and", "assign", "automatic", "begin", "buf", "bufif0",
        "bufif1", "case", "casex", "casez", "cell", "cmos", "config",
        "deassign", "default", "defparam", "design", "disable", "edge",
        "else", "end", "endcase", "endconfig", "endfunction", "endgenerate",
        "endmodule", "endprimitive", "endspecify", "endtable", "endtask",
        "event", "for", "force", "forever", "fork", "function", "generate",
        "genvar", "highz0", "highz1", "if", "ifnone", "incdir", "include",
        "initial", "inout", "input", "instance", "integer", "join", "large",
        "liblist", "library", "localparam", "macromodule", "medium", "module",
        "nand", "negedge", "nmos", "nor", "noshowcancelled", "not", "notif0",
        "notif1", "or", "output", "parameter", "pmos", "posedge", "primitive",
        "pull0", "pull1", "pulldown", "pullup", "pulsestyle_onevent",
        "pulsestyle_ondetect", "rcmos", "real", "realtime", "reg", "release",
        "repeat", "rnmos", "rpmos", "rtran", "rtranif0", "rtranif1", "scalared",
        "showcancelled", "signed", "small", "specify", "specparam", "strong0",
        "strong1", "supply0", "supply1", "table", "task", "time", "tran",
        "tranif0", "tranif1", "tri", "tri0", "tri1", "triand", "trior",
        "trireg", "unsigned", "use", "uwire", "vectored", "wait", "wand",
        "weak0", "weak1", "while", "wire", "wor", "xnor", "xor", NULL
    };
    for (int i = 0; kw[i]; i++)
        if (strcmp(name, kw[i]) == 0) return true;
    return false;
}

static bool v_is_verilog_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

static char    s_vcore_mod[MAX_CORES][CF_IDENT_SIZE];
static uint8_t s_vcore_mod_ready[MAX_CORES];

static const char *v_core_module_name(uint32_t cid) {
    if (cid >= g_cf.core_count || cid >= MAX_CORES) return "cf_invalid";
    if (s_vcore_mod_ready[cid]) return s_vcore_mod[cid];
    const char *raw = g_cf.cores[cid].name;
    char clean[CF_IDENT_SIZE];
    size_t n = 0;
    for (size_t i = 0; raw[i] && n + 1u < sizeof(clean); i++) {
        char c = raw[i];
        if (v_is_verilog_ident_char(c)) clean[n++] = c;
        else clean[n++] = '_';
    }
    clean[n] = 0;
    if (n == 0 || (clean[0] >= '0' && clean[0] <= '9')) {
        char pref[CF_IDENT_SIZE];
        snprintf(pref, sizeof(pref), "cf_%s", clean);
        snprintf(clean, sizeof(clean), "%s", pref);
    }
    char candidate[CF_IDENT_SIZE];
    if (strcmp(clean, raw) != 0 || v_is_verilog_keyword(clean))
        snprintf(candidate, sizeof(candidate), "cf_%s", clean);
    else
        snprintf(candidate, sizeof(candidate), "%s", clean);
    for (uint32_t suffix = 0;; suffix++) {
        bool conflict = false;
        for (uint32_t j = 0; j < g_cf.core_count; j++) {
            if (j == cid) continue;
            const char *other = s_vcore_mod_ready[j] ? s_vcore_mod[j]
                                                       : g_cf.cores[j].name;
            if (strcmp(candidate, other) == 0) { conflict = true; break; }
        }
        if (!conflict) break;
        snprintf(candidate, sizeof(candidate), "cf_%s_%u", clean, (unsigned)suffix);
    }
    snprintf(s_vcore_mod[cid], sizeof(s_vcore_mod[cid]), "%s", candidate);
    s_vcore_mod_ready[cid] = 1;
    return s_vcore_mod[cid];
}

static void build_core_frame_bases(void) {
    if (s_frame_ready) return;
    uint32_t at = (g_cf.data_used + 15u) & ~15u;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        s_core_frame_base[c] = at;
        at += (g_cf.cores[c].local_mem_bytes + 15u) & ~15u;
    }
    s_frame_end = at;
    s_frame_ready = true;
}

static void emit_verilog_core(const IPCore *core) {
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;

    uint8_t param_bits[MAX_CALL_ARGS];
    uint8_t param_uns[MAX_CALL_ARGS];
    uint8_t ret_bits = 64, ret_uns = 0;
    compute_core_widths(core, param_bits, param_uns, &ret_bits, &ret_uns);

    double hls_fmax = 0.0;
    uint32_t hls_work = 0;
    uint32_t hls_crit = 0;
    bool use_seq_div = !(g_cf.cli_flags & CLI_VERILOG_COMB_DIV);
    if ((g_cf.cli_flags & CLI_TIMING) || core->hls_pipeline_ii > 0) {
        hls_crit = cf_timing_core_crit(core, &hls_fmax, &hls_work);
        /* Analytical HLS trade-off: when --timing is active and critical path
         * already clears 100 MHz with a narrow divider, combinational div avoids
         * multi-cycle ST_DIV stall without violating Fmax. */
        if ((g_cf.cli_flags & CLI_TIMING) && !(g_cf.cli_flags & CLI_VERILOG_COMB_DIV) &&
            hls_crit > 0 && hls_fmax >= 100.0 && ret_bits <= 16) {
            use_seq_div = false;
        }
    }
    bool use_stream  = core->hls_stream || (g_cf.cli_flags & CLI_VERILOG_STREAM);
    uint32_t div_nodes[64];
    uint32_t num_div_nodes = 0;
    uint8_t  max_div_bits = 8;

    /* Pass 1: Partition live nodes into FSM basic blocks (1..num_bb) */
    uint32_t num_bb = 0;
    bool cur_has_nodes = false;
    bool has_mem_op = false;
    bool has_callee_mem = false;
    bool has_stack_addr = false;
    bool has_ext_base = false;
    bool has_tail = false;
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (g_cf.param_types[core->param_offset + p].ptr_depth > 0) has_ext_base = true;
    }
    uint32_t call_cores[64];
    uint32_t num_call_cores = 0;
    uint32_t call_nodes[128];
    uint32_t call_node_bb[128];
    uint32_t num_call_nodes = 0;
    uint32_t self_call_nodes[128];
    uint32_t num_self_calls = 0;

    for (uint32_t i = start; i < end; i++) s_cross_bb[i] = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_EXTERN_CALL) {
            const char *ename = g_cf.externs[n->imm].name;
            /* printf is simulation-only output; putchar (S7b string output)
             * is simulation-only byte output and lowers to a no-op in RTL. */
            if (strcmp(ename, "printf") != 0 && strcmp(ename, "putchar") != 0) {
                cf_die(0, "--verilog: external call '%s' is not synthesizable RTL",
                       ename);
            }
        }
        if (n->op == OP_MEM_LD || n->op == OP_MEM_ST) has_mem_op = true;
        if (n->op == OP_STACK_ADDR) has_stack_addr = true;
        if (n->op == OP_GLOB_ADDR || n->op == OP_STR_ADDR) has_ext_base = true;
        if (n->op == OP_CORE_TAIL) has_tail = true;
        if (n->op == OP_CORE_CALL) {
            uint32_t cid = (uint32_t)n->imm;
            if (cid == (uint32_t)(core - g_cf.cores)) {
                /* A self-recursive call is lowered onto this core's explicit
                 * call stack instead of instantiating the module in itself. */
                if (num_self_calls == 128)
                    cf_die(0, "--verilog: too many recursive calls in '%s'", core->name);
                self_call_nodes[num_self_calls++] = i;
            } else {
                CfRtCap ccap = vfifo_cap_of(cid);
                bool is_port = (ccap != CF_RT_CAP_NONE && cf_rt_cap_kind(ccap) == CF_RT_KIND_PORT);
                /* A channel is a port drive: no submodule state to schedule. Note
                 * this must not `continue` -- the rest of the loop body assigns the
                 * node's block, and skipping it leaves a stale block id that makes
                 * the call's result look cross-block. */
                if (!is_port) {
                    if (core_uses_mem(cid)) has_callee_mem = true;
                    bool seen = false;
                    for (uint32_t k = 0; k < num_call_cores; k++) {
                        if (call_cores[k] == cid) { seen = true; break; }
                    }
                    if (!seen && num_call_cores < 64) call_cores[num_call_cores++] = cid;
                    if (num_call_nodes < 128) {
                        call_nodes[num_call_nodes] = i;
                        call_node_bb[num_call_nodes] = num_bb;
                        num_call_nodes++;
                    }
                }
            }
        }

        if (n->op == OP_LABEL) {
            if (cur_has_nodes) {
                s_bb_end[num_bb++] = i;
                cur_has_nodes = false;
            }
            s_lbl_to_bb[n->imm] = num_bb + 1; /* 1-based state index */
            continue;
        }
        if (!cur_has_nodes) {
            if (num_bb == MAX_VERILOG_BLOCKS)
                cf_die(0, "--verilog: too many states in '%s'", core->name);
            s_bb_start[num_bb] = i;
            cur_has_nodes = true;
        }
        s_node_bb[i] = num_bb;
        bool is_seq_div = use_seq_div &&
            (n->op == OP_SDIV || n->op == OP_UDIV || n->op == OP_SMOD || n->op == OP_UMOD);
        if (is_seq_div && num_div_nodes < 64) {
            div_nodes[num_div_nodes++] = i;
            if (s_v_bits[i] > max_div_bits) max_div_bits = s_v_bits[i];
        }
        /* A port capability has no state of its own: the drive and the value it
         * returns belong to the caller's state, so it must not end the block. A
         * call that did would leave the result wire "cross-block" and the
         * emitter would read its latch from the previous cycle. */
        bool port_call = false;
        if (n->op == OP_CORE_CALL) {
            CfRtCap ccap = vfifo_cap_of((uint32_t)n->imm);
            port_call = (ccap != CF_RT_CAP_NONE && cf_rt_cap_kind(ccap) == CF_RT_KIND_PORT);
        }
        if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_RET ||
            n->op == OP_CORE_TAIL || (n->op == OP_CORE_CALL && !port_call) ||
            n->op == OP_MEM_LD || n->op == OP_MEM_ST || is_seq_div) {
            s_bb_end[num_bb++] = i + 1;
            cur_has_nodes = false;
        }
    }
    if (cur_has_nodes) s_bb_end[num_bb++] = end;
    if (num_bb == 0) return;

    bool pure_local = has_mem_op && has_stack_addr && !has_ext_base &&
                      core->local_mem_bytes > 0 && core_stack_localizable(core);
    bool mixed_local = !pure_local && has_mem_op && core_stack_localizable(core);
    bool use_local_bram = pure_local || mixed_local;
    bool has_mem_port = has_callee_mem;
    if (has_mem_op && !pure_local) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                !core_mem_node_local(core, n, pure_local, mixed_local))
                has_mem_port = true;
        }
    }
    uint32_t frame_base = 0;
    if (!use_local_bram) {
        build_core_frame_bases();
        frame_base = s_core_frame_base[(uint32_t)(core - g_cf.cores)];
    }
    uint32_t lmem_words = 0, lmem_aw = 1;
    if (use_local_bram) {
        lmem_words = (core->local_mem_bytes + 7u) / 8u;
        if (lmem_words < 2u) lmem_words = 2u;
        while ((1u << lmem_aw) < lmem_words && lmem_aw < 16u) lmem_aw++;
    }
    /* Local memory is a synchronous single-port RAM, so every load or store
     * gets one wait state: the read state presents the address, the wait state
     * consumes the registered read data (and, for a sub-word store, writes back
     * the merged word). Each memory node already ends its basic block, so the
     * wait state is the only extra state per access. */
    uint32_t wait_nodes[MAX_VERILOG_BLOCKS];
    uint32_t num_wait_nodes = 0;
    if (use_local_bram) {
        for (uint32_t b = 0; b < num_bb; b++) {
            uint32_t i = s_bb_end[b];
            while (i > s_bb_start[b] && (g_cf.nodes[i - 1].flags & FLAG_DEAD)) i--;
            if (i > s_bb_start[b]) {
                const Node *last = &g_cf.nodes[i - 1];
                if (core_mem_node_local(core, last, pure_local, mixed_local))
                    wait_nodes[num_wait_nodes++] = i - 1;
            }
        }
    }

    /* Detect cross-block SSA wires */
    for (uint32_t b = 0; b < num_bb; b++) {
        for (uint32_t i = s_bb_start[b]; i < s_bb_end[b]; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint16_t ins[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                if (ins[k] != WIRE_NONE && s_node_bb[ins[k]] != b) {
                    s_cross_bb[ins[k]] = 1;
                }
            }
        }
    }
    for (uint32_t k = 0; k < num_div_nodes; k++) {
        s_cross_bb[div_nodes[k]] = 1;
    }

    /* Layout of the explicit recursive call stack. Each saved frame holds all
     * flop slots, all cross-block wire registers, and the return-call id. */
    uint32_t rec_cross[MAX_VERILOG_BLOCKS];
    uint32_t num_rec_cross = 0;
    uint32_t rec_saved_count = 0, rec_frame_words = 0, rec_frame_bytes = 0;
    uint32_t rec_aw = 1, rec_slots = 2;
    uint32_t rec_push_base = 0, rec_pop_base = 0, rec_dispatch_id = 0, rec_ret_base = 0;
    if (num_self_calls > 0) {
        for (uint32_t i = start; i < end; i++) {
            if (!s_cross_bb[i]) continue;
            if (num_rec_cross == MAX_VERILOG_BLOCKS)
                cf_die(0, "--verilog: too many live values across recursion in '%s'", core->name);
            rec_cross[num_rec_cross++] = i;
        }
        rec_saved_count = (uint32_t)core->num_locals + num_rec_cross + 1u;
        rec_frame_words = rec_saved_count;
        rec_frame_bytes = rec_frame_words * 8u;
        uint32_t words = VERILOG_REC_FRAMES * rec_frame_words;
        if (words < 2u) words = 2u;
        while ((1u << rec_aw) < words && rec_aw < 16u) rec_aw++;
        rec_slots = 1u << rec_aw;
        if (rec_slots < words) rec_slots = words;
        rec_push_base = num_bb + 2u + num_call_nodes + (num_div_nodes > 0 ? 1u : 0u) + num_wait_nodes;
        rec_pop_base = rec_push_base + num_self_calls * rec_saved_count;
        rec_dispatch_id = rec_pop_base + rec_saved_count;
        rec_ret_base = rec_dispatch_id + 1u;
    }

    /* Slot store-to-load forwarding, per state.
     *
     * FFLOP_WR becomes `next_ff_N`, which takes effect at the clock edge, so a
     * FFLOP_RD of the same slot later in the same state would read the previous
     * value. Native emitters execute the two in program order and need no such
     * rule; this is only a property of the FSMD split. An inlined call produces
     * exactly this shape: the caller stores an argument into the callee's
     * parameter slot and the body reads it immediately. */
    {
        uint16_t blk_val[MAX_LOCALS];
        for (int k = 0; k < MAX_LOCALS; k++) blk_val[k] = WIRE_NONE;
        uint32_t blk = UINT32_MAX;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) { s_ff_fwd[i] = WIRE_NONE; continue; }
            if (s_node_bb[i] != blk) {
                blk = s_node_bb[i];
                for (int k = 0; k < MAX_LOCALS; k++) blk_val[k] = WIRE_NONE;
            }
            if (n->op == OP_FFLOP_WR) {
                if (n->imm >= 0 && n->imm < MAX_LOCALS) blk_val[n->imm] = n->in0;
                s_ff_fwd[i] = WIRE_NONE;
            } else if (n->op == OP_FFLOP_RD) {
                s_ff_fwd[i] = (n->imm >= 0 && n->imm < MAX_LOCALS) ? blk_val[n->imm] : WIRE_NONE;
            } else {
                s_ff_fwd[i] = WIRE_NONE;
            }
        }
    }

    /* Module Header */
    if (core->hls_pipeline_ii > 0) {
        v_printf("// CFabric HLS: pipeline II=%u\n", (unsigned)core->hls_pipeline_ii);
    }
    if ((g_cf.cli_flags & CLI_TIMING) || core->hls_pipeline_ii > 0) {
        v_printf("// CFabric HLS schedule: states=%u crit=%u fmax=%.1fMHz work=%u div=%s\n",
                 (unsigned)(num_bb + 2 + num_call_nodes + (num_div_nodes > 0 ? 1u : 0u)),
                 (unsigned)hls_crit, hls_fmax, (unsigned)hls_work,
                 num_div_nodes > 0 ? "seq" : "comb");
    }
    v_printf("module %s (\n",
             v_core_module_name((uint32_t)(core - g_cf.cores)));
    v_printf("    input  wire        clk,\n");
    v_printf("    input  wire        rst_n,\n");
    if (use_stream) {
        v_printf("    input  wire        in_valid,\n");
        v_printf("    output wire        in_ready,\n");
    } else {
        v_printf("    input  wire        start,\n");
    }
    for (uint8_t p = 0; p < core->num_params; p++) {
        v_printf("    input  wire ");
        v_emit_decl_type(param_bits[p], param_uns[p]);
        v_printf(" arg%u,\n", (unsigned)p);
    }
    {
        bool f_push[VFIFO_MAX], f_pop[VFIFO_MAX], f_cnt[VFIFO_MAX], f_init[VFIFO_MAX];
        vfifo_usage(core, f_push, f_pop, f_cnt, f_init);
        for (int k = 0; k < s_fifo_count; k++) {
            const char *cn = s_fifos[k].name;
            int aw = 1;
            while ((1u << aw) < s_fifos[k].depth && aw < 16) aw++;
            if (f_push[k]) {
                if (f_pop[k] || f_cnt[k])
                    v_printf("    // channel %s is read and written by one kernel\n", cn);
                v_printf("    output reg         %s_we,\n", cn);
                v_printf("    output reg  [31:0] %s_wdata,\n", cn);
                v_printf("    input  wire        %s_full,\n", cn);
            }
            if (f_pop[k]) {
                v_printf("    output reg         %s_re,\n", cn);
                v_printf("    input  wire [31:0] %s_rdata,\n", cn);
            }
            if (f_pop[k] || f_cnt[k])
                v_printf("    input  wire [%d:0] %s_count,\n", aw, cn);
            (void)f_init;
            if (f_push[k] && f_pop[k])
                cf_die(0, "--verilog: kernel '%s' both pushes and pops channel '%s'; "
                          "a channel has one consumer and up to %d producers",
                       core->name, cn, VFIFO_MAX_PRODUCERS);
        }
    }
    if (has_mem_port) {
        v_printf("    output reg  [63:0] mem_addr,\n");
        v_printf("    output reg  [63:0] mem_wdata,\n");
        v_printf("    output reg         mem_we,\n");
        /* Byte width of the store: 0 = 8, 1 = 16, 2 = 32, 3 = 64. The testbench
         * needs it to write only the addressed bytes; without it a byte-
         * addressed model has no way to tell a u32 store from a u64 store. */
        v_printf("    output reg  [1:0]  mem_size,\n");
        v_printf("    input  wire [63:0] mem_rdata,\n");
    }
    v_printf("    output reg  ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" result,\n");
    if (use_stream) {
        v_printf("    output wire        out_valid,\n");
        v_printf("    input  wire        out_ready\n");
    } else {
        v_printf("    output reg         done\n");
    }
    v_printf(");\n\n");

    /* FSM State & Flip-Flop Bank Registers */
    v_printf("    localparam [15:0] ST_IDLE = 16'd0;\n");
    for (uint32_t b = 0; b < num_bb; b++) {
        v_printf("    localparam [15:0] ST_BB%u = 16'd%u;\n", b + 1, b + 1);
    }
    v_printf("    localparam [15:0] ST_DONE = 16'd%u;\n", num_bb + 1);
    for (uint32_t k = 0; k < num_call_nodes; k++) {
        v_printf("    localparam [15:0] ST_CALL_%u = 16'd%u;\n", call_nodes[k], num_bb + 2 + k);
    }
    if (num_div_nodes > 0) {
        v_printf("    localparam [15:0] ST_DIV = 16'd%u;\n", num_bb + 2 + num_call_nodes);
    }
    {
        uint32_t base = num_bb + 2 + num_call_nodes + (num_div_nodes > 0 ? 1u : 0u);
        for (uint32_t k = 0; k < num_wait_nodes; k++) {
            v_printf("    localparam [15:0] ST_LM_%u = 16'd%u;\n",
                     wait_nodes[k], base + k);
        }
    }
    if (num_self_calls > 0) {
        for (uint32_t c = 0; c < num_self_calls; c++) {
            uint32_t ci = self_call_nodes[c];
            for (uint32_t k = 0; k < rec_saved_count; k++)
                v_printf("    localparam [15:0] ST_REC_PUSH_%u_%u = 16'd%u;\n",
                         ci, k, rec_push_base + c * rec_saved_count + k);
        }
        for (uint32_t k = 0; k < rec_saved_count; k++)
            v_printf("    localparam [15:0] ST_REC_POP_%u = 16'd%u;\n",
                     k, rec_pop_base + k);
        v_printf("    localparam [15:0] ST_REC_DISPATCH = 16'd%u;\n", rec_dispatch_id);
        for (uint32_t c = 0; c < num_self_calls; c++)
            v_printf("    localparam [15:0] ST_REC_RET_%u = 16'd%u;\n",
                     self_call_nodes[c], rec_ret_base + c);
    }
    v_printf("\n");

    v_printf("    reg [15:0] state, next_state;\n");
    v_printf("    reg ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" next_result;\n");
    bool fast_stream = use_stream && core->hls_pipeline_ii == 1;
    if (use_stream) {
        if (fast_stream) {
            v_printf("    assign in_ready  = (state == ST_IDLE) || (state == ST_DONE && out_ready);\n");
        } else {
            v_printf("    assign in_ready  = (state == ST_IDLE);\n");
        }
        v_printf("    assign out_valid = (state == ST_DONE);\n");
    }
    if (use_local_bram) {
        uint32_t lmem_slots = (1u << lmem_aw);
        if (lmem_slots < lmem_words) lmem_slots = lmem_words;
        v_printf("    reg  [63:0] lmem [0:%u];\n", (unsigned)(lmem_slots - 1));
        v_printf("    reg  [63:0] lmem_addr;\n");
        v_printf("    reg  [63:0] lmem_wdata;\n");
        v_printf("    reg         lmem_we;\n");
        v_printf("    reg  [63:0] lmem_rdata;\n");
        v_printf("    reg  [63:0] lmem_addr_q, lmem_val_q;\n");
    }
    if (num_self_calls > 0) {
        v_printf("    reg  [63:0] rec_mem [0:%u];\n", (unsigned)(rec_slots - 1u));
        v_printf("    reg  [63:0] rec_addr, rec_wdata;\n");
        v_printf("    reg         rec_we;\n");
        v_printf("    reg  [63:0] rec_rdata;\n");
        v_printf("    reg  [31:0] rec_base, next_rec_base;\n");
        v_printf("    reg  [63:0] rec_retval, next_rec_retval;\n");
        v_printf("    reg  [15:0] rec_retid, next_rec_retid;\n");
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("    reg ");
            v_emit_decl_type(param_bits[p], param_uns[p]);
            v_printf(" rec_arg_%u;\n", (unsigned)p);
        }
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("    reg ");
        v_emit_decl_type(s_ff_bits[f], s_ff_uns[f]);
        v_printf(" ff_%u, next_ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (has_tail) {
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("    reg ");
            v_emit_decl_type(param_bits[p], param_uns[p]);
            v_printf(" tail_arg_%u;\n", (unsigned)p);
        }
    }
    if (num_div_nodes > 0) {
        v_printf("    reg [6:0] div_cnt, next_div_cnt;\n");
        v_printf("    reg [%u:0] div_q, next_div_q;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_rem, next_div_rem;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_divisor, next_div_divisor;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_trial;\n", (unsigned)max_div_bits);
        v_printf("    reg div_neg_q, next_div_neg_q;\n");
        v_printf("    reg div_neg_r, next_div_neg_r;\n");
        v_printf("    reg div_is_mod, next_div_is_mod;\n");
        v_printf("    reg [15:0] div_ret_state, next_div_ret_state;\n");
        v_printf("    reg [7:0] div_target, next_div_target;\n");
        v_printf("    reg [%u:0] div_abs_a, div_abs_b;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_final;\n", (unsigned)(max_div_bits - 1));
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_FFLOP_WR ||
            n->op == OP_MEM_ST || n->op == OP_ARG || n->op == OP_CORE_TAIL || n->op == OP_RET) {
            continue;
        }
        v_printf("    reg ");
        v_emit_decl_type(s_v_bits[i], s_v_uns[i]);
        v_printf(" w%u;\n", i);
        if (s_cross_bb[i]) {
            v_printf("    reg ");
            v_emit_decl_type(s_v_bits[i], s_v_uns[i]);
            v_printf(" r_w%u;\n", i);
        }
    }

    /* Submodule instantiations for OP_CORE_CALL */
    for (uint32_t k = 0; k < num_call_cores; k++) {
        uint32_t cid = call_cores[k];
        const IPCore *callee = &g_cf.cores[cid];
        bool c_mem = core_uses_mem(cid);
        v_printf("    reg call_%u_start;\n", cid);
        for (uint8_t p = 0; p < callee->num_params; p++) {
            uint8_t cpb = (p < 16 && callee->hls_param_bits[p] > 0) ? callee->hls_param_bits[p] : 64;
            uint8_t cpu = (p < 16) ? callee->hls_param_unsigned[p] : 0;
            v_printf("    reg "); v_emit_decl_type(cpb, cpu); v_printf(" call_%u_arg%u;\n", cid, (unsigned)p);
        }
        if (c_mem) {
            v_printf("    wire [63:0] call_%u_mem_addr, call_%u_mem_wdata;\n", cid, cid);
            v_printf("    wire call_%u_mem_we;\n", cid);
            v_printf("    wire [1:0]  call_%u_mem_size;\n", cid);
        }
        uint8_t crb = callee->hls_ret_bits > 0 ? callee->hls_ret_bits : 64;
        v_printf("    wire "); v_emit_decl_type(crb, callee->hls_ret_unsigned); v_printf(" call_%u_result;\n", cid);
        v_printf("    wire call_%u_done;\n", cid);
        v_printf("    %s u_call_%u (\n", v_core_module_name(cid), cid);
        v_printf("        .clk(clk), .rst_n(rst_n), .start(call_%u_start),\n", cid);
        for (uint8_t p = 0; p < callee->num_params; p++) {
            v_printf("        .arg%u(call_%u_arg%u),\n", (unsigned)p, cid, (unsigned)p);
        }
        if (c_mem) {
            v_printf("        .mem_addr(call_%u_mem_addr), .mem_wdata(call_%u_mem_wdata),\n", cid, cid);
            v_printf("        .mem_we(call_%u_mem_we), .mem_size(call_%u_mem_size), .mem_rdata(mem_rdata),\n", cid, cid);
        }
        v_printf("        .result(call_%u_result), .done(call_%u_done)\n", cid, cid);
        v_printf("    );\n");
    }

    /* Process 1: Combinational LUT / DSP / MUX Fabric */
    v_printf("\n    always @(*) begin\n");
    for (uint32_t k = 0; k < num_call_cores; k++) {
        uint32_t cid = call_cores[k];
        v_printf("        call_%u_start = 1'b0;\n", cid);
        for (uint8_t p = 0; p < g_cf.cores[cid].num_params; p++) {
            uint8_t cpb = (p < 16 && g_cf.cores[cid].hls_param_bits[p] > 0) ? g_cf.cores[cid].hls_param_bits[p] : 64;
            uint8_t cpu = (p < 16) ? g_cf.cores[cid].hls_param_unsigned[p] : 0;
            v_printf("        call_%u_arg%u = ", cid, (unsigned)p);
            v_emit_zero_lit(cpb, cpu);
            v_printf(";\n");
        }
    }
    v_printf("        next_state  = state;\n");
    v_printf("        next_result = result;\n");
    if (num_div_nodes > 0) {
        v_printf("        next_div_cnt       = div_cnt;\n");
        v_printf("        next_div_q         = div_q;\n");
        v_printf("        next_div_rem       = div_rem;\n");
        v_printf("        next_div_divisor   = div_divisor;\n");
        v_printf("        next_div_neg_q     = div_neg_q;\n");
        v_printf("        next_div_neg_r     = div_neg_r;\n");
        v_printf("        next_div_is_mod    = div_is_mod;\n");
        v_printf("        next_div_ret_state = div_ret_state;\n");
        v_printf("        next_div_target    = div_target;\n");
        v_printf("        div_abs_a          = %u'd0;\n", (unsigned)max_div_bits);
        v_printf("        div_abs_b          = %u'd0;\n", (unsigned)max_div_bits);
        v_printf("        div_trial          = %u'd0;\n", (unsigned)(max_div_bits + 1));
        v_printf("        div_final          = %u'd0;\n", (unsigned)max_div_bits);
    }
    {
        bool f_push[VFIFO_MAX], f_pop[VFIFO_MAX], f_cnt[VFIFO_MAX], f_init[VFIFO_MAX];
        vfifo_usage(core, f_push, f_pop, f_cnt, f_init);
        for (int k = 0; k < s_fifo_count; k++) {
            /* Drive every output in the combinational default: a signal assigned
             * only inside one state infers a latch, which Yosys rejects. */
            if (f_push[k]) {
                v_printf("        %s_we    = 1'b0;\n", s_fifos[k].name);
                v_printf("        %s_wdata = 32'd0;\n", s_fifos[k].name);
            }
            if (f_pop[k])  v_printf("        %s_re    = 1'b0;\n", s_fifos[k].name);
        }
    }
    if (has_mem_port) {
        v_printf("        mem_addr    = 64'd0;\n");
        v_printf("        mem_wdata   = 64'd0;\n");
        v_printf("        mem_we      = 1'b0;\n");
        v_printf("        mem_size    = 2'd3;\n");
    }
    if (use_local_bram) {
        v_printf("        lmem_addr   = 64'd0;\n");
        v_printf("        lmem_wdata  = 64'd0;\n");
        v_printf("        lmem_we     = 1'b0;\n");
    }
    if (num_self_calls > 0) {
        v_printf("        next_rec_base   = rec_base;\n");
        v_printf("        next_rec_retval = rec_retval;\n");
        v_printf("        next_rec_retid  = rec_retid;\n");
        v_printf("        rec_addr  = 64'd0;\n");
        v_printf("        rec_wdata = 64'd0;\n");
        v_printf("        rec_we    = 1'b0;\n");
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("        next_ff_%u = ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (has_tail) {
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("        tail_arg_%u = ff_%u;\n", (unsigned)p, (unsigned)p);
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_FFLOP_WR ||
            n->op == OP_MEM_ST || n->op == OP_ARG || n->op == OP_CORE_TAIL || n->op == OP_RET) {
            continue;
        }
        v_printf("        w%u = ", i);
        v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
        v_printf(";\n");
    }

    v_printf("        case (state)\n");
    v_printf("            ST_IDLE: begin\n");
    v_printf("                if (%s) begin\n", use_stream ? "in_valid" : "start");
    for (uint8_t p = 0; p < core->num_params; p++) {
        v_printf("                    next_ff_%u = arg%u;\n", (unsigned)p, (unsigned)p);
    }
    v_printf("                    next_state = ST_BB1;\n");
    v_printf("                end\n");
    v_printf("            end\n");

    for (uint32_t b = 0; b < num_bb; b++) {
        v_printf("            ST_BB%u: begin\n", b + 1);
        bool explicit_jump = false;
        for (uint32_t i = s_bb_start[b]; i < s_bb_end[b]; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            switch (n->op) {
            case OP_CONST:
                v_printf("                w%u = ", i);
                v_emit_const_lit(s_v_bits[i], s_v_uns[i], g_cf.consts[n->imm]);
                v_printf(";\n");
                break;
            case OP_COPY:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_FFLOP_RD:
                /* A write earlier in this state has not taken effect yet: the
                 * register only updates at the clock edge, so `slot = v; ...;
                 * slot` in one state would read the previous value. Forward the
                 * value that is being written. Native emitters execute the two
                 * in program order and need no such rule; an inlined call makes
                 * exactly this shape when it stores an argument into the
                 * callee's parameter slot and reads it back. */
                if (s_ff_fwd[i] != WIRE_NONE) {
                    v_printf("                w%u = ", i);
                    emit_verilog_wire_ref(s_ff_fwd[i], b);
                    v_printf(";\n");
                } else {
                    v_printf("                w%u = ff_%d;\n", i, n->imm);
                }
                break;
            case OP_FFLOP_WR:
                v_printf("                next_ff_%d = ", n->imm); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
                bool is_signed = (n->op == OP_SDIV || n->op == OP_SMOD);
                bool is_mod    = (n->op == OP_SMOD || n->op == OP_UMOD);
                if (!use_seq_div) {
                    const char *ops = is_mod ? "%" : "/";
                    v_printf("                w%u = (", i);
                    emit_verilog_wire_ref(n->in1, b);
                    v_printf(" != "); v_emit_zero_lit(s_v_bits[n->in1], s_v_uns[n->in1]);
                    if (is_signed) {
                        v_printf(") ? (");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(" %s ", ops);
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(") : ");
                    } else {
                        v_printf(") ? $signed($unsigned(");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(") %s $unsigned(", ops);
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(")) : ");
                    }
                    v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
                    v_printf(";\n");
                } else {
                    uint32_t d_idx = 0;
                    for (uint32_t k = 0; k < num_div_nodes; k++) {
                        if (div_nodes[k] == i) { d_idx = k; break; }
                    }
                    uint8_t dw = s_v_bits[i];
                    if (dw == 0 || dw > 64) dw = 64;
                    v_printf("                if (");
                    emit_verilog_wire_ref(n->in1, b);
                    v_printf(" == "); v_emit_zero_lit(s_v_bits[n->in1], s_v_uns[n->in1]);
                    v_printf(") begin\n");
                    v_printf("                    w%u = ", i);
                    v_emit_zero_lit(dw, s_v_uns[i]);
                    v_printf(";\n");
                    if (b + 1 < num_bb) v_printf("                    next_state = ST_BB%u;\n", b + 2);
                    else                v_printf("                    next_state = ST_DONE;\n");
                    v_printf("                end else begin\n");
                    if (is_signed && (!s_v_uns[n->in0] || !s_v_uns[n->in1])) {
                        bool a_sig = !s_v_uns[n->in0];
                        bool b_sig = !s_v_uns[n->in1];
                        if (a_sig) {
                            v_printf("                    div_abs_a = (");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0) ? (-");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(") : ");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(";\n");
                        } else {
                            v_printf("                    div_abs_a = ");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(";\n");
                        }
                        if (b_sig) {
                            v_printf("                    div_abs_b = (");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(" < 0) ? (-");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(") : ");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(";\n");
                        } else {
                            v_printf("                    div_abs_b = ");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(";\n");
                        }
                        v_printf("                    next_div_neg_q = ");
                        if (a_sig && b_sig) {
                            v_printf("("); emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0) ^ ("); emit_verilog_wire_ref(n->in1, b); v_printf(" < 0)");
                        } else if (a_sig) {
                            v_printf("("); emit_verilog_wire_ref(n->in0, b); v_printf(" < 0)");
                        } else {
                            v_printf("("); emit_verilog_wire_ref(n->in1, b); v_printf(" < 0)");
                        }
                        v_printf(";\n");
                        if (a_sig) {
                            v_printf("                    next_div_neg_r = (");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0);\n");
                        } else {
                            v_printf("                    next_div_neg_r = 1'b0;\n");
                        }
                    } else {
                        v_printf("                    div_abs_a = $unsigned(");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(");\n");
                        v_printf("                    div_abs_b = $unsigned(");
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(");\n");
                        v_printf("                    next_div_neg_q = 1'b0;\n");
                        v_printf("                    next_div_neg_r = 1'b0;\n");
                    }
                    v_printf("                    next_div_cnt       = 7'd%u;\n", (unsigned)max_div_bits);
                    v_printf("                    next_div_q         = div_abs_a;\n");
                    v_printf("                    next_div_rem       = %u'd0;\n", (unsigned)max_div_bits);
                    v_printf("                    next_div_divisor   = div_abs_b;\n");
                    v_printf("                    next_div_is_mod    = 1'b%u;\n", is_mod ? 1u : 0u);
                    if (b + 1 < num_bb) v_printf("                    next_div_ret_state = ST_BB%u;\n", b + 2);
                    else                v_printf("                    next_div_ret_state = ST_DONE;\n");
                    v_printf("                    next_div_target    = 8'd%u;\n", (unsigned)d_idx);
                    v_printf("                    next_state         = ST_DIV;\n");
                    v_printf("                end\n");
                    explicit_jump = true;
                }
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL:
            case OP_AND: case OP_OR: case OP_XOR: case OP_SHL: case OP_ASR: {
                const char *ops = (n->op==OP_ADD)?"+":(n->op==OP_SUB)?"-":(n->op==OP_MUL)?"*":
                                  (n->op==OP_AND)?"&":(n->op==OP_OR)?"|":(n->op==OP_XOR)?"^":
                                  (n->op==OP_SHL)?"<<":">>>";
                v_printf("                w%u = ", i);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(" %s ", ops);
                emit_verilog_wire_ref(n->in1, b);
                v_printf(";\n");
                break;
            }
            case OP_LSR: {
                v_printf("                w%u = $signed($unsigned(", i);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(") >> $unsigned(");
                emit_verilog_wire_ref(n->in1, b);
                v_printf("));\n");
                break;
            }
            case OP_NEG:
                v_printf("                w%u = -", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_BITNOT:
                v_printf("                w%u = ~", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_LNOT:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" == 0) ? 1'b1 : 1'b0;\n");
                break;
            case OP_ABS:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" < 0) ? -"); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_CLZ: {
                uint8_t cw = s_v_bits[n->in0 != WIRE_NONE ? n->in0 : i];
                if (cw == 0 || cw > 64) cw = 64;
                v_printf("                w%u =\n", i);
                for (unsigned bit = 0; bit < cw; bit++) {
                    v_printf("                    (");
                    emit_verilog_wire_ref(n->in0, b);
                    v_printf("[%u]) ? %u'd%u :\n", cw - 1u - bit, (unsigned)s_v_bits[i], bit);
                }
                v_printf("                    %u'd%u;\n", (unsigned)s_v_bits[i], (unsigned)cw);
                break;
            }
            case OP_ADD_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + 64'sd%d;\n", n->imm);
                break;
            case OP_SUB_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" - 64'sd%d;\n", n->imm);
                break;
            case OP_SHL_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" << %u;\n", (unsigned)n->aux);
                break;
            case OP_ASR_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" >>> %u;\n", (unsigned)n->aux);
                break;
            case OP_LSR_IMM:
                v_printf("                w%u = $signed($unsigned(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(") >> %u);\n", (unsigned)n->aux);
                break;
            case OP_AND_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" & 64'h%016llx;\n", (unsigned long long)g_cf.consts[n->imm]);
                break;
            case OP_DSP_MADD:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" * "); emit_verilog_wire_ref(n->in1, b);
                v_printf(") + "); emit_verilog_wire_ref(n->in2, b); v_printf(";\n");
                break;
            case OP_DSP_MSUB:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" - ("); emit_verilog_wire_ref(n->in0, b);
                v_printf(" * "); emit_verilog_wire_ref(n->in1, b); v_printf(");\n");
                break;
            case OP_DSP_ADD_SHL:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" << %u);\n", (unsigned)n->aux);
                break;
            case OP_DSP_ADD_ASR:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" >>> %u);\n", (unsigned)n->aux);
                break;
            case OP_MUX_TST1:
                v_printf("                w%u = ((", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" & 64'sd1) == 64'sd0) ? "); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" + 64'sd%u);\n", (unsigned)n->aux);
                break;
            case OP_MUX:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" != 64'sd0) ? "); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in1, b); v_printf(";\n");
                break;
            case OP_MUX_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                w%u = (%s(", i, uns ? "$unsigned" : "");
                emit_verilog_wire_ref(n->in2, b);
                v_printf(") %s %s%d) ? ", cc, uns ? "64'd" : "64'sd", n->imm);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in1, b); v_printf(";\n");
                break;
            }
            case OP_CMP: case OP_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                w%u = (", i);
                if (uns) v_printf("$unsigned(");
                emit_verilog_wire_ref(n->in0, b);
                if (uns) v_printf(")");
                v_printf(" %s ", cc);
                if (n->op == OP_CMP) {
                    if (uns) v_printf("$unsigned(");
                    emit_verilog_wire_ref(n->in1, b);
                    if (uns) v_printf(")");
                } else {
                    v_printf("%s%d", uns ? "64'd" : "64'sd", n->imm);
                }
                v_printf(") ? 1'b1 : 1'b0;\n");
                break;
            }
            case OP_SXTB:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 8 ? "[7:0]);\n" : ");\n");
                break;
            case OP_SXTH:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 16 ? "[15:0]);\n" : ");\n");
                break;
            case OP_SXTW:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 32 ? "[31:0]);\n" : ");\n");
                break;
            case OP_UXTB:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 8 ? "[7:0];\n" : ";\n");
                break;
            case OP_UXTH:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 16 ? "[15:0];\n" : ";\n");
                break;
            case OP_UXTW:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 32 ? "[31:0];\n" : ";\n");
                break;
            case OP_STACK_ADDR:
                v_printf("                w%u = 64'sd%d;\n", i,
                         (int)(n->imm + (int32_t)frame_base));
                break;
            case OP_MEM_LD: {
                bool local_mem = use_local_bram &&
                    core_mem_node_local(core, n, pure_local, mixed_local);
                const char *abus = local_mem ? "lmem_addr" : "mem_addr";
                const char *rbus = local_mem ? "lmem_rdata" : "mem_rdata";
                v_printf("                %s = ", abus); emit_verilog_wire_ref(n->in0, b);
                if (n->in1 != WIRE_NONE) {
                    v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                    v_printf(" << %u)", (unsigned)MEM_AUX_SCALE(n->aux));
                }
                if (n->imm != 0) v_printf(" + 64'sd%d", n->imm);
                v_printf(";\n");
                if (local_mem) {
                    v_printf("                next_state = ST_LM_%u;\n", i);
                    explicit_jump = true;
                    break;
                }
                v_printf("                w%u = $signed(%s);\n", i, rbus);
                break;
            }
            case OP_MEM_ST: {
                bool local_mem = use_local_bram &&
                    core_mem_node_local(core, n, pure_local, mixed_local);
                const char *abus = local_mem ? "lmem_addr" : "mem_addr";
                v_printf("                %s  = ", abus); emit_verilog_wire_ref(n->in0, b);
                if (n->in1 != WIRE_NONE) {
                    v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                    v_printf(" << %u)", (unsigned)MEM_AUX_SCALE(n->aux));
                }
                if (n->imm != 0) v_printf(" + 64'sd%d", n->imm);
                v_printf(";\n");
                if (local_mem) {
                    v_printf("                next_state = ST_LM_%u;\n", i);
                    explicit_jump = true;
                    break;
                }
                uint8_t mk = MEM_AUX_KIND(n->aux);
                v_printf("                mem_wdata = "); emit_verilog_wire_ref(n->in2, b); v_printf(";\n");
                v_printf("                mem_we    = 1'b1;\n");
                uint8_t sz = (mk == MEM_I8 || mk == MEM_U8) ? 0u
                           : (mk == MEM_I16 || mk == MEM_U16) ? 1u
                           : (mk == MEM_I32 || mk == MEM_U32) ? 2u : 3u;
                v_printf("                mem_size  = 2'd%u;\n", (unsigned)sz);
                break;
            }
            case OP_GLOB_ADDR:
            case OP_STR_ADDR:
                v_printf("                w%u = 64'sd%d;\n", i, n->imm);
                break;
            case OP_EXTERN_CALL:
                v_printf("                w%u = 64'sd0;\n", i);
                break;
            case OP_ARG:
                if (has_tail) {
                    v_printf("                tail_arg_%u = ", (unsigned)(n->aux & 0xF));
                    emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                }
                break;
            case OP_CORE_TAIL:
                for (uint8_t p = 0; p < core->num_params; p++) {
                    v_printf("                next_ff_%u = tail_arg_%u;\n", (unsigned)p, (unsigned)p);
                }
                v_printf("                next_state = ST_BB1;\n");
                explicit_jump = true;
                break;
            case OP_CORE_CALL: {
                if ((uint32_t)n->imm == (uint32_t)(core - g_cf.cores)) {
                    v_printf("                next_state = ST_REC_PUSH_%u_0;\n", i);
                    explicit_jump = true;
                    break;
                }
                /* A port capability is a handshake drive, not a submodule. */
                int ch = vfifo_call_chan(core, n);
                if (ch >= 0) {
                    const char *cn = s_fifos[ch].name;
                    CfRtCap cap = vfifo_cap_of((uint32_t)n->imm);
                    if (cap == CF_RT_CAP_FIFO_PUSH || cap == CF_RT_CAP_ACTOR_SEND) {
                        /* arg1 carries the value; find it like arg0. */
                        uint16_t val = WIRE_NONE;
                        for (uint32_t j = i; j > core->start_node; j--) {
                            const Node *an = &g_cf.nodes[j - 1];
                            if (an->flags & FLAG_DEAD) continue;
                            if (an->op == OP_CORE_CALL || an->op == OP_LABEL) break;
                            if (an->op == OP_ARG && (an->aux & 0x3Fu) == 1) { val = an->in0; break; }
                        }
                        v_printf("                %s_we    = 1'b1;\n", cn);
                        v_printf("                %s_wdata = ", cn);
                        if (val == WIRE_NONE) v_printf("32'd0"); else emit_verilog_wire_ref(val, b);
                        v_printf(";\n");
                        /* Logical not: `~` on a 1-bit wire inside a wide
                         * context yields 0xFFFFFFFE, which is truthy and made a
                         * full channel look writable. */
                        v_printf("                w%u = !%s_full;\n", i, cn);
                    } else if (cap == CF_RT_CAP_FIFO_POP || cap == CF_RT_CAP_ACTOR_RECV) {
                        v_printf("                %s_re = 1'b1;\n", cn);
                        v_printf("                w%u = %s_rdata;\n", i, cn);
                    } else if (cap == CF_RT_CAP_FIFO_COUNT) {
                        v_printf("                w%u = %s_count;\n", i, cn);
                    } else if (cap == CF_RT_CAP_ACTOR_READY) {
                        v_printf("                w%u = (%s_count != 0) ? 32'd1 : 32'd0;\n",
                                 i, cn);
                    } else if (cap == CF_RT_CAP_FIFO_INIT || cap == CF_RT_CAP_ACTOR_INIT) {
                        v_printf("                w%u = 32'd%u;\n", i, (unsigned)s_fifos[ch].depth);
                    }
                    break;
                }
                /* The arguments were emitted as OP_ARG nodes earlier in this
                 * block, in parameter order. The instance's ports have to be
                 * driven from them, or the callee runs on zeroes. */
                if ((uint32_t)n->imm < g_cf.core_count) {
                    const IPCore *callee = &g_cf.cores[n->imm];
                    uint32_t bstart = s_bb_start[s_node_bb[i]];
                    uint8_t seen[MAX_CALL_ARGS];
                    memset(seen, 0, sizeof seen);
                    for (uint32_t j = i; j > bstart; j--) {
                        const Node *an = &g_cf.nodes[j - 1];
                        if (an->flags & FLAG_DEAD) continue;
                        if (an->op == OP_CORE_CALL || an->op == OP_CORE_TAIL ||
                            an->op == OP_EXTERN_CALL || an->op == OP_CALL_IND) break;
                        if (an->op != OP_ARG || an->in0 == WIRE_NONE) continue;
                        uint8_t slot = (uint8_t)(an->aux & 0x3Fu);
                        if (slot >= callee->num_params || slot >= MAX_CALL_ARGS || seen[slot])
                            continue;
                        seen[slot] = 1;
                        v_printf("                call_%u_arg%u = ", (unsigned)n->imm,
                                 (unsigned)slot);
                        emit_verilog_wire_ref(an->in0, b);
                        v_printf(";\n");
                    }
                }
                v_printf("                call_%u_start = 1'b1;\n", (unsigned)n->imm);
                v_printf("                next_state = ST_CALL_%u;\n", i);
                explicit_jump = true;
                break;
            }
            case OP_JMP:
                v_printf("                next_state = ST_BB%u;\n", s_lbl_to_bb[n->imm]);
                explicit_jump = true;
                break;
            case OP_BRZ: case OP_BRNZ:
                v_printf("                if ("); emit_verilog_wire_ref(n->in0, b);
                v_printf(" %s 0) next_state = ST_BB%u;\n",
                         n->op == OP_BRZ ? "==" : "!=", s_lbl_to_bb[n->imm]);
                if (b + 1 < num_bb) v_printf("                else next_state = ST_BB%u;\n", b + 2);
                else                v_printf("                else next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            case OP_BR_CMP: case OP_BR_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                if (");
                if (uns) v_printf("$unsigned(");
                emit_verilog_wire_ref(n->in0, b);
                if (uns) v_printf(")");
                v_printf(" %s ", cc);
                if (n->op == OP_BR_CMP) {
                    if (uns) v_printf("$unsigned(");
                    emit_verilog_wire_ref(n->in1, b);
                    if (uns) v_printf(")");
                } else {
                    v_printf("%s%u", uns ? "64'd" : "64'sd", (unsigned)n->next);
                }
                v_printf(") next_state = ST_BB%u;\n", s_lbl_to_bb[n->imm]);
                if (b + 1 < num_bb) v_printf("                else next_state = ST_BB%u;\n", b + 2);
                else                v_printf("                else next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            }
            case OP_BREAKPOINT:
                v_printf("                next_result = -32'sd1;\n");
                v_printf("                next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            case OP_RET:
                if (num_self_calls > 0) {
                    v_printf("                if (rec_base == 32'd0) begin\n");
                    if (n->in0 != WIRE_NONE) {
                        v_printf("                    next_result = ");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(";\n");
                    }
                    v_printf("                    next_state = ST_DONE;\n");
                    v_printf("                end else begin\n");
                    v_printf("                    next_rec_retval = ");
                    if (n->in0 != WIRE_NONE) emit_verilog_wire_ref(n->in0, b);
                    else v_printf("64'd0");
                    v_printf(";\n");
                    v_printf("                    next_rec_base = rec_base - 32'd%u;\n",
                             rec_frame_bytes);
                    v_printf("                    rec_addr = rec_base - 32'd%u;\n",
                             rec_frame_bytes);
                    v_printf("                    next_state = ST_REC_POP_0;\n");
                    v_printf("                end\n");
                } else {
                    if (n->in0 != WIRE_NONE) {
                        v_printf("                next_result = "); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                    }
                    v_printf("                next_state = ST_DONE;\n");
                }
                explicit_jump = true;
                break;
            default:
                /* A design with a hole in it is worse than no design: the file
                 * would elaborate, simulate, and compute something else. This
                 * used to warn and leave an UNSUPPORTED marker in the RTL, and a
                 * kernel with a function pointer produced a plausible-looking
                 * wrong answer. Failing the compile is the only honest option
                 * until the mechanism exists. */
                cf_die(0, "verilog HLS: unsupported IR opcode %u in core '%s' (node %u)",
                       (unsigned)n->op, core->name, i);
            }
        }
        if (!explicit_jump) {
            if (b + 1 < num_bb) v_printf("                next_state = ST_BB%u;\n", b + 2);
            else                v_printf("                next_state = ST_DONE;\n");
        }
        v_printf("            end\n");
    }

    for (uint32_t k = 0; k < num_wait_nodes; k++) {
        uint32_t i = wait_nodes[k];
        const Node *n = &g_cf.nodes[i];
        uint32_t b = s_node_bb[i];
        uint8_t mk = MEM_AUX_KIND(n->aux);
        v_printf("            ST_LM_%u: begin\n", i);
        if (n->op == OP_MEM_LD) {
            if (mk == MEM_I32 || mk == MEM_U32) {
                v_printf("                w%u = %s(lmem_addr_q[2] ? lmem_rdata[63:32] : lmem_rdata[31:0]);\n",
                         i, mk == MEM_I32 ? "$signed" : "");
            } else if (mk == MEM_I16 || mk == MEM_U16) {
                v_printf("                w%u = %s((lmem_addr_q[2:1] == 2'd0) ? lmem_rdata[15:0] : (lmem_addr_q[2:1] == 2'd1) ? lmem_rdata[31:16] : (lmem_addr_q[2:1] == 2'd2) ? lmem_rdata[47:32] : lmem_rdata[63:48]);\n",
                         i, mk == MEM_I16 ? "$signed" : "");
            } else if (mk == MEM_I8 || mk == MEM_U8) {
                v_printf("                w%u = %s(lmem_rdata[(lmem_addr_q[2:0] * 8) +: 8]);\n",
                         i, mk == MEM_I8 ? "$signed" : "");
            } else {
                v_printf("                w%u = $signed(lmem_rdata);\n", i);
            }
        } else {
            v_printf("                lmem_addr = lmem_addr_q;\n");
            if (mk == MEM_I32 || mk == MEM_U32) {
                v_printf("                lmem_wdata = lmem_addr_q[2] ? {lmem_val_q[31:0], lmem_rdata[31:0]} : {lmem_rdata[63:32], lmem_val_q[31:0]};\n");
            } else if (mk == MEM_I16 || mk == MEM_U16) {
                v_printf("                lmem_wdata = (lmem_rdata & ~(64'hFFFF << (lmem_addr_q[2:1] * 16))) | ({48'd0, lmem_val_q[15:0]} << (lmem_addr_q[2:1] * 16));\n");
            } else if (mk == MEM_I8 || mk == MEM_U8) {
                v_printf("                lmem_wdata = (lmem_rdata & ~(64'hFF << (lmem_addr_q[2:0] * 8))) | ({56'd0, lmem_val_q[7:0]} << (lmem_addr_q[2:0] * 8));\n");
            } else {
                v_printf("                lmem_wdata = lmem_val_q;\n");
            }
            v_printf("                lmem_we    = 1'b1;\n");
        }
        if (b + 1 < num_bb) v_printf("                next_state = ST_BB%u;\n", b + 2);
        else                v_printf("                next_state = ST_DONE;\n");
        v_printf("            end\n");
    }

    for (uint32_t c = 0; c < num_self_calls; c++) {
        uint32_t ci = self_call_nodes[c];
        uint32_t cb = s_node_bb[ci];
        for (uint32_t k = 0; k < rec_saved_count; k++) {
            v_printf("            ST_REC_PUSH_%u_%u: begin\n", ci, k);
            v_printf("                rec_addr = rec_base + 64'd%u;\n", k * 8u);
            v_printf("                rec_wdata = ");
            if (k < core->num_locals) {
                v_printf("ff_%u", (unsigned)k);
            } else if (k < core->num_locals + num_rec_cross) {
                v_printf("r_w%u", rec_cross[k - core->num_locals]);
            } else {
                v_printf("64'd%u", (unsigned)c);
            }
            v_printf(";\n");
            v_printf("                rec_we = 1'b1;\n");
            if (k + 1 < rec_saved_count) {
                v_printf("                next_state = ST_REC_PUSH_%u_%u;\n", ci, k + 1);
            } else {
                v_printf("                next_rec_base = rec_base + 32'd%u;\n",
                         rec_frame_bytes);
                for (uint8_t p = 0; p < core->num_params; p++)
                    v_printf("                next_ff_%u = rec_arg_%u;\n",
                             (unsigned)p, (unsigned)p);
                v_printf("                next_state = ST_BB1;\n");
            }
            v_printf("            end\n");
        }
        (void)cb;
    }
    for (uint32_t k = 0; k < rec_saved_count; k++) {
        v_printf("            ST_REC_POP_%u: begin\n", k);
        if (k < core->num_locals) {
            v_printf("                next_ff_%u = rec_rdata;\n", (unsigned)k);
        } else if (k == rec_saved_count - 1) {
            v_printf("                next_rec_retid = rec_rdata[15:0];\n");
        }
        if (k + 1 < rec_saved_count) {
            v_printf("                rec_addr = rec_base + 64'd%u;\n", (k + 1) * 8u);
            v_printf("                next_state = ST_REC_POP_%u;\n", k + 1);
        } else {
            v_printf("                next_state = ST_REC_DISPATCH;\n");
        }
        v_printf("            end\n");
    }
    if (num_self_calls > 0) {
        v_printf("            ST_REC_DISPATCH: begin\n");
        for (uint32_t c = 0; c < num_self_calls; c++) {
            v_printf("                %sif (rec_retid == 16'd%u) next_state = ST_REC_RET_%u;\n",
                     c ? "else " : "", c, self_call_nodes[c]);
        }
        v_printf("                else next_state = ST_DONE;\n");
        v_printf("            end\n");
        for (uint32_t c = 0; c < num_self_calls; c++) {
            uint32_t ci = self_call_nodes[c];
            uint32_t cb = s_node_bb[ci];
            v_printf("            ST_REC_RET_%u: begin\n", ci);
            if (cb + 1 < num_bb)
                v_printf("                next_state = ST_BB%u;\n", cb + 2);
            else
                v_printf("                next_state = ST_DONE;\n");
            v_printf("            end\n");
        }
    }

    for (uint32_t k = 0; k < num_call_nodes; k++) {
        uint32_t ci = call_nodes[k];
        uint32_t cb = call_node_bb[k];
        uint32_t cid = (uint32_t)g_cf.nodes[ci].imm;
        v_printf("            ST_CALL_%u: begin\n", ci);
        if (core_uses_mem(cid)) {
            v_printf("                mem_addr  = call_%u_mem_addr;\n", cid);
            v_printf("                mem_wdata = call_%u_mem_wdata;\n", cid);
            v_printf("                mem_we    = call_%u_mem_we;\n", cid);
            v_printf("                mem_size  = call_%u_mem_size;\n", cid);
        }
        v_printf("                if (call_%u_done) begin\n", cid);
        v_printf("                    w%u = call_%u_result;\n", ci, cid);
        if (cb + 1 < num_bb) {
            v_printf("                    next_state = ST_BB%u;\n", cb + 2);
        } else {
            v_printf("                    next_state = ST_DONE;\n");
        }
        v_printf("                end\n");
        v_printf("            end\n");
    }
    if (num_div_nodes > 0) {
        uint8_t W = max_div_bits;
        v_printf("            ST_DIV: begin\n");
        v_printf("                div_trial = {1'b0, div_rem[%u:0], div_q[%u]} - {1'b0, div_divisor};\n",
                 (unsigned)(W - 2), (unsigned)(W - 1));
        v_printf("                if (!div_trial[%u]) begin\n", (unsigned)W);
        v_printf("                    next_div_rem = div_trial[%u:0];\n", (unsigned)(W - 1));
        v_printf("                    next_div_q   = {div_q[%u:0], 1'b1};\n", (unsigned)(W - 2));
        v_printf("                end else begin\n");
        v_printf("                    next_div_rem = {div_rem[%u:0], div_q[%u]};\n",
                 (unsigned)(W - 2), (unsigned)(W - 1));
        v_printf("                    next_div_q   = {div_q[%u:0], 1'b0};\n", (unsigned)(W - 2));
        v_printf("                end\n");
        v_printf("                if (div_cnt == 7'd1) begin\n");
        v_printf("                    div_final  = div_is_mod ? (div_neg_r ? -next_div_rem : next_div_rem)\n");
        v_printf("                                            : (div_neg_q ? -next_div_q : next_div_q);\n");
        v_printf("                    next_state = div_ret_state;\n");
        v_printf("                end else begin\n");
        v_printf("                    next_div_cnt = div_cnt - 7'd1;\n");
        v_printf("                end\n");
        v_printf("            end\n");
    }
    v_printf("            ST_DONE: begin\n");
    if (use_stream) {
        if (fast_stream) {
            v_printf("                if (out_ready) begin\n");
            v_printf("                    if (in_valid) begin\n");
            for (uint8_t p = 0; p < core->num_params; p++) {
                v_printf("                        next_ff_%u = arg%u;\n", (unsigned)p, (unsigned)p);
            }
            v_printf("                        next_state = ST_BB1;\n");
            v_printf("                    end else begin\n");
            v_printf("                        next_state = ST_IDLE;\n");
            v_printf("                    end\n");
            v_printf("                end\n");
        } else {
            v_printf("                if (out_ready) next_state = ST_IDLE;\n");
        }
    } else {
        v_printf("                if (!start) next_state = ST_IDLE;\n");
    }
    v_printf("            end\n");
    v_printf("            default: next_state = ST_IDLE;\n");
    v_printf("        endcase\n");
    v_printf("    end\n\n");

    /* Process 2: Clocked Flip-Flop Bank */
    v_printf("    always @(posedge clk or negedge rst_n) begin\n");
    v_printf("        if (!rst_n) begin\n");
    v_printf("            state  <= ST_IDLE;\n");
    v_printf("            result <= "); v_emit_zero_lit(ret_bits, ret_uns); v_printf(";\n");
    if (!use_stream) v_printf("            done   <= 1'b0;\n");
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("            ff_%u <= ", (unsigned)f);
        v_emit_zero_lit(s_ff_bits[f], s_ff_uns[f]);
        v_printf(";\n");
    }
    if (use_local_bram) {
        v_printf("            lmem_addr_q <= 64'd0;\n");
        v_printf("            lmem_val_q  <= 64'd0;\n");
    }
    if (num_self_calls > 0) {
        v_printf("            rec_base   <= 32'd0;\n");
        v_printf("            rec_retval <= 64'd0;\n");
        v_printf("            rec_retid  <= 16'd0;\n");
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("            rec_arg_%u <= ", (unsigned)p);
            v_emit_zero_lit(param_bits[p], param_uns[p]);
            v_printf(";\n");
        }
    }
    if (num_div_nodes > 0) {
        v_printf("            div_cnt       <= 7'd0;\n");
        v_printf("            div_q         <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_rem       <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_divisor   <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_neg_q     <= 1'b0;\n");
        v_printf("            div_neg_r     <= 1'b0;\n");
        v_printf("            div_is_mod    <= 1'b0;\n");
        v_printf("            div_ret_state <= ST_IDLE;\n");
        v_printf("            div_target    <= 8'd0;\n");
    }
    for (uint32_t i = start; i < end; i++) {
        if (s_cross_bb[i]) {
            v_printf("            r_w%u <= ", i);
            v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
            v_printf(";\n");
        }
    }
    v_printf("        end else begin\n");
    v_printf("            state  <= next_state;\n");
    v_printf("            result <= next_result;\n");
    if (!use_stream) v_printf("            done   <= (next_state == ST_DONE);\n");
    if (use_local_bram) {
        for (uint32_t k = 0; k < num_wait_nodes; k++) {
            uint32_t i = wait_nodes[k];
            const Node *n = &g_cf.nodes[i];
            uint32_t b = s_node_bb[i];
            v_printf("            if (state == ST_BB%u) begin\n", b + 1);
            v_printf("                lmem_addr_q <= lmem_addr;\n");
            if (n->op == OP_MEM_ST) {
                v_printf("                lmem_val_q <= ");
                emit_verilog_wire_ref(n->in2, b);
                v_printf(";\n");
            }
            v_printf("            end\n");
        }
    }
    if (num_self_calls > 0) {
        v_printf("            rec_base   <= next_rec_base;\n");
        v_printf("            rec_retval <= next_rec_retval;\n");
        v_printf("            rec_retid  <= next_rec_retid;\n");
        for (uint32_t c = 0; c < num_self_calls; c++) {
            uint32_t ci = self_call_nodes[c];
            uint32_t b = s_node_bb[ci];
            uint16_t args[MAX_CALL_ARGS];
            verilog_collect_call_args(core, ci, args, core->num_params);
            v_printf("            if (state == ST_BB%u) begin\n", b + 1);
            for (uint8_t p = 0; p < core->num_params; p++) {
                v_printf("                rec_arg_%u <= ", (unsigned)p);
                if (args[p] != WIRE_NONE) emit_verilog_wire_ref(args[p], b);
                else v_emit_zero_lit(param_bits[p], param_uns[p]);
                v_printf(";\n");
            }
            v_printf("            end\n");
        }
        for (uint32_t k = core->num_locals;
             k < core->num_locals + num_rec_cross; k++) {
            v_printf("            if (state == ST_REC_POP_%u) r_w%u <= rec_rdata;\n",
                     k, rec_cross[k - core->num_locals]);
        }
        for (uint32_t c = 0; c < num_self_calls; c++) {
            uint32_t ci = self_call_nodes[c];
            if (s_cross_bb[ci]) {
                v_printf("            if (state == ST_REC_RET_%u) r_w%u <= rec_retval;\n",
                         ci, ci);
            }
        }
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("            ff_%u <= next_ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (num_div_nodes > 0) {
        v_printf("            div_cnt       <= next_div_cnt;\n");
        v_printf("            div_q         <= next_div_q;\n");
        v_printf("            div_rem       <= next_div_rem;\n");
        v_printf("            div_divisor   <= next_div_divisor;\n");
        v_printf("            div_neg_q     <= next_div_neg_q;\n");
        v_printf("            div_neg_r     <= next_div_neg_r;\n");
        v_printf("            div_is_mod    <= next_div_is_mod;\n");
        v_printf("            div_ret_state <= next_div_ret_state;\n");
        v_printf("            div_target    <= next_div_target;\n");
        v_printf("            if (state == ST_DIV && div_cnt == 7'd1) begin\n");
        v_printf("                case (div_target)\n");
        for (uint32_t k = 0; k < num_div_nodes; k++) {
            uint32_t di = div_nodes[k];
            v_printf("                    8'd%u: r_w%u <= div_final[%u:0];\n",
                     k, di, (unsigned)(s_v_bits[di] - 1));
        }
        v_printf("                    default: ;\n");
        v_printf("                endcase\n");
        v_printf("            end\n");
    }
    for (uint32_t i = start; i < end; i++) {
        if (s_cross_bb[i]) {
            bool local_load = use_local_bram && g_cf.nodes[i].op == OP_MEM_LD &&
                core_mem_node_local(core, &g_cf.nodes[i], pure_local, mixed_local);
            if (local_load)
                v_printf("            if (state == ST_LM_%u) r_w%u <= w%u;\n", i, i, i);
            else
                v_printf("            if (state == ST_BB%u) r_w%u <= w%u;\n", s_node_bb[i] + 1, i, i);
        }
        const Node *pn = &g_cf.nodes[i];
        if (!(pn->flags & FLAG_DEAD) && pn->op == OP_EXTERN_CALL &&
            strcmp(g_cf.externs[pn->imm].name, "printf") == 0) {
            /* Simulation-only $display for every formatted argument, in call
             * order. aux is the argument's slot (0 is the format string), so a
             * printf with three values yields three PRINTF lines instead of one:
             * enough for a differential to compare each, and harmless for the
             * single-argument kernels the suites mostly use. */
            {
                uint32_t arg_at[16];
                uint8_t  arg_slot[16];
                int n_args = 0;
                uint32_t bstart = s_bb_start[s_node_bb[i]];
                for (uint32_t j = bstart; j < i; j++) {
                    const Node *an = &g_cf.nodes[j];
                    if (an->flags & FLAG_DEAD) continue;
                    if (an->op == OP_CORE_CALL || an->op == OP_CORE_TAIL ||
                        an->op == OP_EXTERN_CALL || an->op == OP_CALL_IND) {
                        n_args = 0;   /* arguments of a previous call */
                        continue;
                    }
                    if (an->op != OP_ARG) continue;
                    uint8_t slot = (uint8_t)(an->aux & 0x3Fu);
                    if (slot == 0 || n_args == 16) continue;
                    int k = n_args++;
                    while (k > 0 && arg_slot[k - 1] > slot) {
                        arg_slot[k] = arg_slot[k - 1];
                        arg_at[k]   = arg_at[k - 1];
                        k--;
                    }
                    arg_slot[k] = slot;
                    arg_at[k]   = j;
                }
                for (int a = 0; a < n_args; a++) {
                    v_printf("`ifndef SYNTHESIS\n");
                    v_printf("            // synthesis translate_off\n");
                    v_printf("            if (state == ST_BB%u) $display(\"PRINTF=%%0d\", ", s_node_bb[i] + 1);
                    emit_verilog_wire_ref(g_cf.nodes[arg_at[a]].in0, s_node_bb[i]);
                    v_printf(");\n");
                    v_printf("            // synthesis translate_on\n");
                    v_printf("`endif\n");
                }
            }
        }
        if (!(pn->flags & FLAG_DEAD) && pn->op == OP_EXTERN_CALL &&
            strcmp(g_cf.externs[pn->imm].name, "putchar") == 0) {
            /* S7b: one simulation-only character write per call. */
            uint32_t arg_at = UINT32_MAX;
            uint32_t bstart = s_bb_start[s_node_bb[i]];
            for (uint32_t j = bstart; j < i; j++) {
                const Node *an = &g_cf.nodes[j];
                if (an->flags & FLAG_DEAD) continue;
                if (an->op == OP_CORE_CALL || an->op == OP_CORE_TAIL ||
                    an->op == OP_EXTERN_CALL || an->op == OP_CALL_IND) {
                    arg_at = UINT32_MAX;
                    continue;
                }
                if (an->op == OP_ARG && (an->aux & 0x3Fu) == 0) arg_at = j;
            }
            if (arg_at != UINT32_MAX) {
                v_printf("`ifndef SYNTHESIS\n");
                v_printf("            // synthesis translate_off\n");
                v_printf("            if (state == ST_BB%u) $write(\"%%c\", ",
                         s_node_bb[i] + 1);
                emit_verilog_wire_ref(g_cf.nodes[arg_at].in0, s_node_bb[i]);
                v_printf(");\n");
                v_printf("            // synthesis translate_on\n");
                v_printf("`endif\n");
            }
        }
    }
    /* Call results are cross-block registers like any other value. Emit the
     * updates once, not once per node in the core. */
    for (uint32_t k = 0; k < num_call_nodes; k++) {
        uint32_t ci = call_nodes[k];
        uint32_t cid = (uint32_t)g_cf.nodes[ci].imm;
        if (s_cross_bb[ci]) {
            v_printf("            if (state == ST_CALL_%u && call_%u_done) r_w%u <= call_%u_result;\n",
                     ci, cid, ci, cid);
        }
    }
    v_printf("        end\n");
    v_printf("    end\n");
    if (use_local_bram) {
        v_printf("\n    // Synchronous single-port local memory (inferred as block RAM).\n");
        v_printf("    always @(posedge clk) begin\n");
        v_printf("        if (lmem_we) lmem[lmem_addr[%u:3]] <= lmem_wdata;\n",
                 (unsigned)(lmem_aw + 2));
        v_printf("        lmem_rdata <= lmem[lmem_addr[%u:3]];\n",
                 (unsigned)(lmem_aw + 2));
        v_printf("    end\n");
    }
    if (num_self_calls > 0) {
        v_printf("\n    // Explicit recursive call stack (synchronous single-port RAM).\n");
        v_printf("    always @(posedge clk) begin\n");
        v_printf("        if (rec_we) rec_mem[rec_addr[%u:3]] <= rec_wdata;\n",
                 (unsigned)(rec_aw + 2));
        v_printf("        rec_rdata <= rec_mem[rec_addr[%u:3]];\n",
                 (unsigned)(rec_aw + 2));
        v_printf("    end\n");
    }
    v_printf("endmodule\n\n");
}

/* One module per channel, with its depth baked in so the output stays
 * Verilog-2001 (no $clog2) and each instance is readable. */
static void emit_fifo_modules(void) {
    for (int k = 0; k < s_fifo_count; k++) {
        const char *cn = s_fifos[k].name;
        uint32_t depth = s_fifos[k].depth;
        int np = s_fifos[k].nproducers ? s_fifos[k].nproducers : 1;
        int aw = 1;
        while ((1u << aw) < depth && aw < 16) aw++;
        v_printf("// Channel '%s': depth %u, 32-bit words, %d producer%s\n",
                 cn, (unsigned)depth, np, np == 1 ? "" : "s");
        v_printf("module cf_fifo_%s (\n", cn);
        v_printf("    input  wire        clk,\n");
        v_printf("    input  wire        rst_n,\n");
        if (np == 1) {
            v_printf("    input  wire        we,\n");
            v_printf("    input  wire [31:0] wdata,\n");
            v_printf("    output wire        full,\n");
        } else {
            for (int p = 0; p < np; p++) {
                v_printf("    input  wire        we_%d,\n", p);
                v_printf("    input  wire [31:0] wdata_%d,\n", p);
                v_printf("    output wire        full_%d,\n", p);
            }
        }
        v_printf("    input  wire        re,\n");
        v_printf("    output wire [31:0] rdata,\n");
        v_printf("    output wire [%d:0] count\n", aw);
        v_printf(");\n");
        v_printf("    reg  [31:0] mem [0:%u];\n", (unsigned)(depth - 1u));
        v_printf("    reg  [%d:0] wptr, rptr;\n", aw - 1);
        v_printf("    reg  [%d:0] cnt;\n", aw);

        if (np == 1) {
            v_printf("    assign full  = (cnt == %u'd%u);\n", aw + 1, (unsigned)depth);
        } else {
            /* Fan-in: one writer per cycle, chosen by scanning one-hot masks from
             * the last winner, so the grants rotate. A producer that asked and
             * did not win sees `full` and retries -- the same contract a full
             * channel already has, which is why the kernels need no change. */
            v_printf("    reg  [%d:0] prio;\n", np - 1);
            for (int p = 0; p < np; p++)
                v_printf("    wire req_%d = we_%d & (cnt != %u'd%u);\n",
                         p, p, aw + 1, (unsigned)depth);
            v_printf("    wire [%d:0] reqv = {", np - 1);
            for (int p = np - 1; p >= 0; p--)
                v_printf("%sreq_%d", p == np - 1 ? "" : ", ", p);
            v_printf("};\n");
            v_printf("    wire [%d:0] m0 = prio;\n", np - 1);
            for (int p = 1; p < np; p++)
                v_printf("    wire [%d:0] m%d = {m%d[%d:0], m%d[%d]};\n",
                         np - 1, p, p - 1, np - 2, p - 1, np - 1);
            for (int p = 0; p < np; p++)
                v_printf("    wire [%d:0] hit_%d = reqv & m%d;\n", np - 1, p, p);
            v_printf("    wire [%d:0] pick_0 = hit_0;\n", np - 1);
            for (int p = 1; p < np; p++)
                v_printf("    wire [%d:0] pick_%d = (%s) ? 1'b0 : hit_%d;\n",
                         np - 1, p,
                         p == 1 ? "|hit_0" : "|{hit_0, hit_1}", p);
            v_printf("    wire [%d:0] grant = pick_0 | pick_1", np - 1);
            if (np > 2) v_printf(" | pick_2");
            if (np > 3) v_printf(" | pick_3");
            v_printf(";\n");
            for (int p = 0; p < np; p++)
                v_printf("    assign full_%d = (cnt == %u'd%u) | (we_%d & ~grant[%d]);\n",
                         p, aw + 1, (unsigned)depth, p, p);
            v_printf("    wire [31:0] wd = ");
            for (int p = 0; p < np; p++)
                v_printf("grant[%d] ? wdata_%d : ", p, p);
            v_printf("32'd0;\n");
        }

        v_printf("    assign rdata = mem[rptr];\n");
        v_printf("    assign count = cnt;\n");
        v_printf("    always @(posedge clk) begin\n");
        v_printf("        if (!rst_n) begin\n");
        v_printf("            wptr <= %d'd0; rptr <= %d'd0; cnt <= %d'd0;\n", aw, aw, aw + 1);
        if (np > 1) v_printf("            prio <= %d'd1;\n", np);
        v_printf("        end else begin\n");
        v_printf("            if (%s && cnt != %u'd%u) begin\n",
                 np == 1 ? "we" : "|grant", aw + 1, (unsigned)depth);
        v_printf("                mem[wptr] <= %s;\n", np == 1 ? "wdata" : "wd");
        v_printf("                wptr <= (wptr + 1 == %u) ? %d'd0 : wptr + 1;\n",
                 (unsigned)depth, aw);
        if (np > 1) v_printf("                prio <= {grant[%d:0], grant[%d]};\n",
                             np - 2, np - 1);
        v_printf("            end\n");
        v_printf("            if (re && cnt != %u'd0) begin\n", aw + 1);
        v_printf("                rptr <= (rptr + 1 == %u) ? %d'd0 : rptr + 1;\n",
                 (unsigned)depth, aw);
        v_printf("            end\n");
        v_printf("            if (%s && cnt != %u'd%u && !(re && cnt != %u'd0)) cnt <= cnt + 1;\n",
                 np == 1 ? "we" : "|grant", aw + 1, (unsigned)depth, aw + 1);
        v_printf("            else if (re && cnt != %u'd0 && !(%s && cnt != %u'd%u)) cnt <= cnt - 1;\n",
                 aw + 1, np == 1 ? "we" : "|grant", aw + 1, (unsigned)depth);
        v_printf("        end\n");
        v_printf("    end\n");
        v_printf("endmodule\n\n");
    }
}

/* The design top for a multi-kernel program.
 *
 * Every kernel that touches a channel is instantiated, one cf_fifo module is
 * instantiated per channel, and the sides are wired together. All kernels start
 * together and the top reports done when every one of them is done; `result` is
 * the sum of their return values, which is what a differential compares.
 *
 * A pipeline kernel may not use external memory: its interface is its ports, and
 * sharing one memory bus between concurrent machines has no defined arbitration.
 */
/* Memory use that matters for a pipeline kernel: its own loads and stores and
 * those of callees that are not ports. The channel argument is a GLOB_ADDR but
 * the storage lives in the module, so it does not count. */
static bool pipeline_kernel_uses_mem(const IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_MEM_LD || n->op == OP_MEM_ST) return true;
        if (n->op != OP_CORE_CALL) continue;
        CfRtCap cap = vfifo_cap_of((uint32_t)n->imm);
        if (cap != CF_RT_CAP_NONE && cf_rt_cap_kind(cap) == CF_RT_KIND_PORT) continue;
        if (core_uses_mem((uint32_t)n->imm)) return true;
    }
    return false;
}

static void emit_pipeline_top(void) {
    if (s_fifo_count == 0) return;
    uint32_t kernels[16];
    int nk = 0;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        if (!cf_core_has_body(core)) continue;
        CfRtCap cap = vfifo_cap_of(c);
        if (cap != CF_RT_CAP_NONE && cf_rt_cap_kind(cap) == CF_RT_KIND_PORT) continue;
        bool f_push[VFIFO_MAX], f_pop[VFIFO_MAX], f_cnt[VFIFO_MAX], f_init[VFIFO_MAX];
        vfifo_usage(core, f_push, f_pop, f_cnt, f_init);
        bool any = false;
        for (int k = 0; k < s_fifo_count; k++)
            any = any || f_push[k] || f_pop[k] || f_cnt[k] || f_init[k];
        if (!any) continue;
        if (core->num_params)
            cf_die(0, "--verilog: pipeline kernel '%s' takes parameters; a channel "
                      "kernel's interface is its ports", core->name);
        if (pipeline_kernel_uses_mem(core))
            cf_die(0, "--verilog: pipeline kernel '%s' uses external memory; "
                      "concurrent kernels share no memory bus", core->name);
        if (nk == 16) cf_die(0, "--verilog: too many pipeline kernels (max 16)");
        kernels[nk++] = c;
    }
    if (nk == 0) return;

    v_printf("// Pipeline top: %d kernel(s), %d channel(s)\n", nk, s_fifo_count);
    v_printf("module cf_top (\n");
    v_printf("    input  wire        clk,\n");
    v_printf("    input  wire        rst_n,\n");
    v_printf("    input  wire        start,\n");
    v_printf("    output wire        done,\n");
    v_printf("    output wire [31:0] result\n");
    v_printf(");\n");

    for (int k = 0; k < s_fifo_count; k++) {
        int aw = 1;
        while ((1u << aw) < s_fifos[k].depth && aw < 16) aw++;
        const char *cn = s_fifos[k].name;
        int np = s_fifos[k].nproducers ? s_fifos[k].nproducers : 1;
        if (np == 1) {
            v_printf("    wire        %s_we;\n", cn);
            v_printf("    wire [31:0] %s_wdata;\n", cn);
            v_printf("    wire        %s_full;\n", cn);
        } else {
            for (int p = 0; p < np; p++) {
                v_printf("    wire        %s_we_%d;\n", cn, p);
                v_printf("    wire [31:0] %s_wdata_%d;\n", cn, p);
                v_printf("    wire        %s_full_%d;\n", cn, p);
            }
        }
        v_printf("    wire        %s_re;\n", cn);
        v_printf("    wire [31:0] %s_rdata;\n", cn);
        v_printf("    wire [%d:0] %s_count;\n", aw, cn);
        v_printf("    cf_fifo_%s u_%s (\n", cn, cn);
        v_printf("        .clk(clk), .rst_n(rst_n),\n");
        if (np == 1) {
            v_printf("        .we(%s_we), .wdata(%s_wdata), .full(%s_full),\n", cn, cn, cn);
        } else {
            for (int p = 0; p < np; p++)
                v_printf("        .we_%d(%s_we_%d), .wdata_%d(%s_wdata_%d), .full_%d(%s_full_%d),\n",
                         p, cn, p, p, cn, p, p, cn, p);
        }
        v_printf("        .re(%s_re), .rdata(%s_rdata), .count(%s_count)\n", cn, cn, cn);
        v_printf("    );\n");
    }

    for (int i = 0; i < nk; i++) {
        const IPCore *core = &g_cf.cores[kernels[i]];
        bool f_push[VFIFO_MAX], f_pop[VFIFO_MAX], f_cnt[VFIFO_MAX], f_init[VFIFO_MAX];
        vfifo_usage(core, f_push, f_pop, f_cnt, f_init);
        v_printf("    wire        k%d_done;\n", i);
        v_printf("    wire [31:0] k%d_result;\n", i);
        v_printf("    %s u_k%d (\n", v_core_module_name(kernels[i]), i);
        v_printf("        .clk(clk), .rst_n(rst_n), .start(start),\n");
        for (int k = 0; k < s_fifo_count; k++) {
            const char *cn = s_fifos[k].name;
            if (f_push[k]) {
                int np = s_fifos[k].nproducers ? s_fifos[k].nproducers : 1;
                if (np == 1) {
                    v_printf("        .%s_we(%s_we), .%s_wdata(%s_wdata), .%s_full(%s_full),\n",
                             cn, cn, cn, cn, cn, cn);
                } else {
                    int pi = vfifo_producer_index(k, kernels[i]);
                    v_printf("        .%s_we(%s_we_%d), .%s_wdata(%s_wdata_%d), "
                             ".%s_full(%s_full_%d),\n",
                             cn, cn, pi, cn, cn, pi, cn, cn, pi);
                }
            }
            if (f_pop[k]) {
                v_printf("        .%s_re(%s_re), .%s_rdata(%s_rdata), .%s_count(%s_count),\n",
                         cn, cn, cn, cn, cn, cn);
            } else if (f_cnt[k]) {
                v_printf("        .%s_count(%s_count),\n", cn, cn);
            }
        }
        v_printf("        .done(k%d_done), .result(k%d_result)\n", i, i);
        v_printf("    );\n");
    }

    /* Each kernel's done is a one-cycle pulse (it returns to idle when start
     * drops), so the top latches completion per kernel and reports done when all
     * have been seen at least once. */
    v_printf("    reg [%d:0] seen;\n", nk - 1);
    v_printf("    always @(posedge clk) begin\n");
    v_printf("        if (!rst_n) seen <= %d'd0;\n", nk);
    v_printf("        else seen <= seen | {");
    for (int i = nk - 1; i >= 0; i--) v_printf("%sk%d_done", i != nk - 1 ? ", " : "", i);
    v_printf("};\n");
    v_printf("    end\n");
    v_printf("    assign done = &seen;\n");
    v_printf("    assign result = ");
    for (int i = 0; i < nk; i++) v_printf("%sk%d_result", i ? " + " : "", i);
    v_printf(";\n");
    v_printf("endmodule\n\n");
}

/* --- SCC-based mutual recursion lowering --------------------------------
 *
 * Mutual recursion cannot be module instantiations in both directions: the
 * Verilog module graph would have a cycle. Self recursion already lowers onto
 * a module-local explicit call stack. For a strongly connected component of
 * two or more cores, merge their bodies into one synthetic core with an entry
 * selector parameter (slot 0), rewrite calls inside the component to
 * self-calls on that core, and leave each original core id as a small wrapper
 * that forwards its invocation to the merged core with its member selector.
 * The backend's existing self-recursion stack then saves all member slots and
 * live wires per activation. This path is intentionally limited to scalar
 * 64-bit cores with no local-memory frames; anything else still gets the
 * mutual-recursion diagnostic rather than wrong hardware. */
static uint16_t s_scc_map[MAX_NODES];
static uint8_t  s_scc_argshift[MAX_NODES];
static uint32_t s_scc_lblmap[MAX_LABELS];
static int      s_scc_num[MAX_CORES];
static int      s_scc_low[MAX_CORES];
static int      s_scc_on[MAX_CORES];
static uint32_t s_scc_stack[MAX_CORES];
static uint8_t  s_scc_valid[MAX_CORES];
static uint32_t s_scc_members[MAX_CORES];
static int      s_scc_comp_start[MAX_CORES];
static int      s_scc_comp_size[MAX_CORES];
static uint32_t s_scc_bases[MAX_CORES];
static uint32_t s_scc_entry_lbl[MAX_CORES];
static int      s_scc_time, s_scc_top, s_scc_ncomp, s_scc_total;
static uint32_t s_scc_ncores;

static int scc_member_index(const uint32_t *members, int n, uint32_t cid) {
    for (int i = 0; i < n; i++)
        if (members[i] == cid) return i;
    return -1;
}

static void scc_tarjan(uint32_t v) {
    s_scc_num[v] = s_scc_low[v] = ++s_scc_time;
    s_scc_stack[s_scc_top++] = v;
    s_scc_on[v] = 1;
    const IPCore *c = &g_cf.cores[v];
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_CORE_CALL) continue;
        uint32_t cid = (uint32_t)n->imm;
        if (cid >= s_scc_ncores || !s_scc_valid[cid]) continue;
        if (s_scc_num[cid] == 0) {
            scc_tarjan(cid);
            if (s_scc_low[cid] < s_scc_low[v]) s_scc_low[v] = s_scc_low[cid];
        } else if (s_scc_on[cid] && s_scc_num[cid] < s_scc_low[v]) {
            s_scc_low[v] = s_scc_num[cid];
        }
    }
    if (s_scc_low[v] != s_scc_num[v]) return;
    int start = s_scc_total;
    uint32_t w;
    do {
        w = s_scc_stack[--s_scc_top];
        s_scc_on[w] = 0;
        s_scc_members[s_scc_total++] = w;
    } while (w != v);
    if (s_scc_total - start >= 2) {
        s_scc_comp_start[s_scc_ncomp] = start;
        s_scc_comp_size[s_scc_ncomp] = s_scc_total - start;
        s_scc_ncomp++;
    } else {
        s_scc_total = start;
    }
}

static bool scc_type_i64(CType t) {
    return t.base == TY_I64 && t.ptr_depth == 0 && !t.is_array;
}

static uint16_t scc_add_node(const Node *n, uint8_t bits) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "--verilog: netlist exhausted while merging a recursive component");
    uint16_t id = (uint16_t)g_cf.node_count++;
    g_cf.nodes[id] = *n;
    g_cf.node_bits[id] = bits;
    return id;
}

static uint16_t scc_emit(uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    Node n = {op, flags, REG_NONE, aux, a, b, c, 0, imm};
    return scc_add_node(&n, 0);
}

static uint16_t scc_remap_wire(uint16_t w, uint32_t start, uint32_t end,
                               const char *core_name) {
    if (w == WIRE_NONE) return w;
    if (w < start || w >= end)
        cf_die(0, "--verilog: internal wire crosses core range in '%s'", core_name);
    uint16_t m = s_scc_map[w];
    if (m == UINT16_MAX)
        cf_die(0, "--verilog: internal forward wire reference in '%s'", core_name);
    return m;
}

static bool scc_is_branch_imm(uint8_t op) {
    switch (op) {
    case OP_LABEL: case OP_JMP: case OP_BRZ: case OP_BRNZ:
    case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP: case OP_LABEL_ADDR:
        return true;
    default:
        return false;
    }
}

static void scc_prepare_member(const IPCore *core, const uint32_t *members, int n) {
    uint32_t start = core->start_node, end = core->end_node;
    for (uint32_t i = start; i < end; i++) {
        s_scc_map[i] = UINT16_MAX;
        s_scc_argshift[i] = 0;
    }
    /* Mark OP_ARG nodes that feed a call to another member of this component;
     * their slot indices need one added for the selector parameter. */
    uint32_t pending[MAX_CALL_ARGS];
    int np = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *nd = &g_cf.nodes[i];
        if (nd->flags & FLAG_DEAD) continue;
        switch (nd->op) {
        case OP_ARG:
            if (np < MAX_CALL_ARGS) pending[np++] = i;
            else np = 0;
            break;
        case OP_LABEL:
        case OP_JMP: case OP_BRZ: case OP_BRNZ:
        case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
        case OP_RET:
            np = 0;
            break;
        case OP_CORE_CALL: {
            int ti = scc_member_index(members, n, (uint32_t)nd->imm);
            if (ti >= 0)
                for (int k = 0; k < np; k++) s_scc_argshift[pending[k]] = 1;
            np = 0;
            break;
        }
        case OP_EXTERN_CALL:
        case OP_CORE_TAIL:
        case OP_CALL_IND:
            np = 0;
            break;
        default:
            break;
        }
    }
}

static bool scc_component_supported(const uint32_t *members, int n) {
    int maxP = 0;
    uint32_t total_locals = 0;
    for (int i = 0; i < n; i++) {
        const IPCore *c = &g_cf.cores[members[i]];
        if (!c->is_defined || c->state == CF_CORE_PRUNED || !cf_core_has_body(c))
            return false;
        if (c->local_mem_bytes != 0 || c->dynamic_stack || c->is_variadic ||
            c->has_tail_call || c->local_obj_count != 0)
            return false;
        if (!scc_type_i64(c->ret_type)) return false;
        if (c->hls_ret_bits != 0 &&
            (c->hls_ret_bits != 64 || c->hls_ret_unsigned != 0))
            return false;
        if (c->num_params > MAX_CALL_ARGS - 1) return false;
        if (c->num_locals < c->num_params) return false;
        for (uint8_t p = 0; p < c->num_params; p++) {
            if (!scc_type_i64(g_cf.param_types[c->param_offset + p])) return false;
            if (p < 16 && c->hls_param_bits[p] != 0 &&
                (c->hls_param_bits[p] != 64 || c->hls_param_unsigned[p] != 0))
                return false;
        }
        if (c->num_params > maxP) maxP = c->num_params;
        total_locals += (uint32_t)(c->num_locals - c->num_params);
        if (total_locals > MAX_LOCALS) return false;
        for (uint32_t j = c->start_node; j < c->end_node; j++) {
            const Node *nd = &g_cf.nodes[j];
            if (nd->flags & FLAG_DEAD) continue;
            if (nd->op == OP_CORE_TAIL || nd->op == OP_ALLOCA ||
                nd->op == OP_STACK_ADDR || nd->op == OP_CALL_IND ||
                nd->op == OP_JMP_IND || nd->op == OP_LABEL_ADDR)
                return false;
        }
    }
    if (1 + maxP > MAX_CALL_ARGS || 1 + (uint32_t)maxP + total_locals > MAX_LOCALS)
        return false;
    if (g_cf.core_count >= MAX_CORES) return false;
    return true;
}

static void scc_merge_component(const uint32_t *members, int n) {
    if (!scc_component_supported(members, n)) return;
    int maxP = 0;
    for (int i = 0; i < n; i++) {
        int p = g_cf.cores[members[i]].num_params;
        if (p > maxP) maxP = p;
    }
    int Psyn = 1 + maxP;
    uint32_t next_local = (uint32_t)Psyn;
    for (int i = 0; i < n; i++) {
        const IPCore *c = &g_cf.cores[members[i]];
        s_scc_bases[i] = next_local;
        next_local += (uint32_t)(c->num_locals - c->num_params);
    }
    uint32_t syn_id = g_cf.core_count++;
    IPCore *syn = &g_cf.cores[syn_id];
    cf_reset_core(syn);
    snprintf(syn->name, sizeof(syn->name), "__cf_scc_%u", (unsigned)syn_id);
    syn->is_defined = 1;
    syn->is_static = 1;
    syn->ret_type = (CType){.base = TY_I64};
    syn->num_params = (uint8_t)Psyn;
    syn->param_offset = cf_reserve_param_types((uint8_t)Psyn);
    for (int p = 0; p < Psyn; p++)
        g_cf.param_types[syn->param_offset + (uint32_t)p] = (CType){.base = TY_I64};
    for (uint32_t s = 0; s < next_local; s++) {
        cf_add_core_slot(syn, (FlopSlot){0});
        cf_flop_count(syn, 0);
    }
    syn->start_node = g_cf.node_count;

    /* Dispatch on selector slot 0: each member has selector index 0..n-1. */
    uint16_t sel = scc_emit(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                            WIRE_NONE, 0);
    for (int m = 0; m < n; m++) {
        if (m < n - 1) {
            uint16_t cv = scc_emit(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                   (int32_t)cf_add_const(m));
            uint16_t cmp = scc_emit(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    sel, cv, WIRE_NONE, 0);
            uint16_t lbl = (uint16_t)cf_new_label(0);
            s_scc_entry_lbl[m] = lbl;
            scc_emit(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl);
        } else {
            uint16_t lbl = (uint16_t)cf_new_label(0);
            s_scc_entry_lbl[m] = lbl;
            scc_emit(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl);
        }
    }
    for (int m = 0; m < n; m++) {
        const IPCore *c = &g_cf.cores[members[m]];
        int P_m = c->num_params;
        uint32_t base_m = s_scc_bases[m];
        scc_prepare_member(c, members, n);
        /* Allocate fresh labels for every original OP_LABEL in this member. */
        for (uint32_t i = c->start_node; i < c->end_node; i++) {
            const Node *nd = &g_cf.nodes[i];
            if (nd->op == OP_LABEL) {
                int32_t old = nd->imm;
                if (old < 0 || old >= (int32_t)MAX_LABELS)
                    cf_die(0, "--verilog: bad label in '%s'", c->name);
                if (s_scc_lblmap[old] == UINT32_MAX)
                    s_scc_lblmap[old] = cf_new_label(0);
            }
        }
        scc_emit(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                 (int32_t)s_scc_entry_lbl[m]);
        for (uint32_t i = c->start_node; i < c->end_node; i++) {
            const Node *oldn = &g_cf.nodes[i];
            Node cn = *oldn;
            if (cn.op == OP_CORE_CALL) {
                int ti = scc_member_index(members, n, (uint32_t)cn.imm);
                if (ti >= 0) {
                    uint16_t cv = scc_emit(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                           WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                           (int32_t)cf_add_const(ti));
                    scc_emit(OP_ARG, 0, 0, cv, WIRE_NONE, WIRE_NONE, 8);
                    cn.imm = (int32_t)syn_id;
                    if (cn.aux < 0xFF) cn.aux = (uint8_t)(cn.aux + 1);
                }
            }
            cn.in0 = scc_remap_wire(cn.in0, c->start_node, c->end_node, c->name);
            cn.in1 = scc_remap_wire(cn.in1, c->start_node, c->end_node, c->name);
            cn.in2 = scc_remap_wire(cn.in2, c->start_node, c->end_node, c->name);
            if (scc_is_branch_imm(cn.op)) {
                int32_t oldlbl = cn.imm;
                if (oldlbl < 0 || oldlbl >= (int32_t)MAX_LABELS ||
                    s_scc_lblmap[oldlbl] == UINT32_MAX)
                    cf_die(0, "--verilog: unresolved label in recursive component '%s'",
                           c->name);
                cn.imm = (int32_t)s_scc_lblmap[oldlbl];
            }
            if ((cn.op == OP_FFLOP_RD || cn.op == OP_FFLOP_WR)) {
                int oldslot = cn.imm;
                if (oldslot < 0 || oldslot >= c->num_locals)
                    cf_die(0, "--verilog: bad slot in '%s'", c->name);
                cn.imm = oldslot < P_m ? (1 + oldslot)
                                       : (int32_t)(base_m + (uint32_t)(oldslot - P_m));
            }
            if (cn.op == OP_ARG && s_scc_argshift[i]) {
                uint8_t slot = (uint8_t)(cn.aux & 0x3Fu);
                cn.aux = (uint8_t)((cn.aux & 0xC0u) | ((slot + 1u) & 0x3Fu));
            }
            uint16_t nid = scc_add_node(&cn, g_cf.node_bits[i]);
            s_scc_map[i] = nid;
        }
    }
    syn->end_node = g_cf.node_count;

    /* Replace every original member body with a wrapper that forwards to the
     * synthetic core. Callers keep referring to the original core id/name. */
    for (int m = 0; m < n; m++) {
        IPCore *c = &g_cf.cores[members[m]];
        IPCore old = *c;
        cf_reset_core(c);
        snprintf(c->name, sizeof(c->name), "%s", old.name);
        c->ret_type = old.ret_type;
        c->param_offset = old.param_offset;
        c->num_params = old.num_params;
        c->is_static = old.is_static;
        c->hls_kernel = old.hls_kernel;
        c->hls_stream = old.hls_stream;
        c->hls_pipeline_ii = old.hls_pipeline_ii;
        c->hls_ret_bits = old.hls_ret_bits;
        c->hls_ret_unsigned = old.hls_ret_unsigned;
        memcpy(c->hls_param_bits, old.hls_param_bits, sizeof(c->hls_param_bits));
        memcpy(c->hls_param_unsigned, old.hls_param_unsigned, sizeof(c->hls_param_unsigned));
        c->is_defined = 1;
        c->has_calls = 1;
        for (uint8_t p = 0; p < c->num_params; p++) {
            cf_add_core_slot(c, (FlopSlot){0});
            cf_flop_count(c, 0);
        }
        c->start_node = g_cf.node_count;
        uint16_t rw[MAX_CALL_ARGS];
        for (uint8_t p = 0; p < c->num_params; p++)
            rw[p] = scc_emit(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, p);
        uint16_t sel_c = scc_emit(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)cf_add_const(m));
        scc_emit(OP_ARG, 0, 0, sel_c, WIRE_NONE, WIRE_NONE, 8);
        for (uint8_t p = 0; p < c->num_params; p++)
            scc_emit(OP_ARG, 0, (uint8_t)(p + 1), rw[p], WIRE_NONE, WIRE_NONE, 8);
        uint16_t call = scc_emit(OP_CORE_CALL, 0,
                                 (uint8_t)(c->num_params + 1), WIRE_NONE,
                                 WIRE_NONE, WIRE_NONE, (int32_t)syn_id);
        scc_emit(OP_RET, 0, 0, call, WIRE_NONE, WIRE_NONE, 0);
        c->end_node = g_cf.node_count;
    }
}

static void verilog_merge_recursive_sccs(void) {
    s_scc_ncores = g_cf.core_count;
    uint32_t orig_nodes = g_cf.node_count;
    uint32_t orig_labels = g_cf.label_count;
    if (s_scc_ncores == 0) return;
    memset(s_scc_num, 0, sizeof(s_scc_num));
    memset(s_scc_low, 0, sizeof(s_scc_low));
    memset(s_scc_on, 0, sizeof(s_scc_on));
    memset(s_scc_valid, 0, sizeof(s_scc_valid));
    for (uint32_t l = 0; l < orig_labels && l < MAX_LABELS; l++)
        s_scc_lblmap[l] = UINT32_MAX;
    if (orig_nodes < MAX_NODES) memset(s_scc_argshift, 0, orig_nodes);
    for (uint32_t c = 0; c < s_scc_ncores; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED ||
            !cf_core_has_body(core))
            continue;
        if (vfifo_cap_of(c) != CF_RT_CAP_NONE) continue;
        s_scc_valid[c] = 1;
    }
    s_scc_time = s_scc_top = s_scc_ncomp = s_scc_total = 0;
    for (uint32_t c = 0; c < s_scc_ncores; c++)
        if (s_scc_valid[c] && s_scc_num[c] == 0) scc_tarjan(c);
    for (int k = 0; k < s_scc_ncomp; k++) {
        uint32_t *members = &s_scc_members[s_scc_comp_start[k]];
        int n = s_scc_comp_size[k];
        scc_merge_component(members, n);
    }
}

void cf_verilog_emit(int out_fd) {
    s_vfd  = out_fd;
    s_vlen = 0;
    s_frame_ready = false;      /* the layout is a property of this program */
    memset(s_vcore_mod_ready, 0, sizeof(s_vcore_mod_ready));
    v_printf("// Generated by CFabric HLS Verilog-2001 Backend\n");
    v_printf("// 2-Process Verilator-Clean FSMD (Combinational LUT/DSP/MUX + Clocked Flip-Flops)\n\n");

    verilog_merge_recursive_sccs();
    vfifo_discover();
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_CORE_CALL) continue;
            uint32_t cid = (uint32_t)n->imm;
            if (cid == c) continue;
            uint8_t seen[MAX_CORES];
            memset(seen, 0, sizeof(seen));
            if (core_reaches_core(cid, c, seen))
                cf_die(0, "--verilog: mutual recursion involving '%s' is not synthesizable "
                          "(SCC lowering supports scalar 64-bit cores without local-memory frames)",
                       core->name);
        }
    }
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        if (strcmp(core->name, "__cf_init_globals") == 0) continue;
        CfRtCap cap = vfifo_cap_of(c);
        if (cap != CF_RT_CAP_NONE && cf_rt_cap_kind(cap) == CF_RT_KIND_PORT) continue;
        emit_verilog_core(core);
        core->state = CF_CORE_EMITTED;
    }
    emit_fifo_modules();
    emit_pipeline_top();
    cf_unit_transition(CF_UNIT_EMITTED);
    v_flush();
}

/* Testbench for the generated pipeline top: start everything together and wait
 * for the last kernel. Kernels that consume must loop a known count (or poll a
 * flag), because a consumer that exits on an empty channel races its producer. */
static void emit_pipeline_tb(void) {
    v_printf("// Auto-generated Verilator-clean Testbench for cf_top\n");
    v_printf("module tb_cf_top;\n");
    v_printf("    reg  clk = 0;\n");
    v_printf("    reg  rst_n = 0;\n");
    v_printf("    reg  start = 0;\n");
    v_printf("    wire done;\n");
    v_printf("    wire [31:0] result;\n");
    v_printf("    always #5 clk = ~clk;\n");
    v_printf("    cf_top dut (.clk(clk), .rst_n(rst_n), .start(start),\n");
    v_printf("                .done(done), .result(result));\n");
    v_printf("    initial begin\n");
    v_printf("        #20000000 $display(\"TIMEOUT\"); $finish;\n");
    v_printf("    end\n");
    v_printf("    initial begin\n");
    v_printf("        $dumpfile(\"cf_top.vcd\");\n");
    v_printf("        $dumpvars(0, tb_cf_top);\n");
    v_printf("        #12 rst_n = 1; start = 1;\n");
    v_printf("        #10 start = 0;\n");
    v_printf("        wait(done);\n");
    v_printf("        #10 $display(\"RESULT=%%0d\", result);\n");
    v_printf("        $finish;\n");
    v_printf("    end\n");
    v_printf("endmodule\n");
}

void cf_verilog_emit_tb(int out_fd) {
    s_vfd  = out_fd;
    s_vlen = 0;
    s_frame_ready = false;
    memset(s_vcore_mod_ready, 0, sizeof(s_vcore_mod_ready));
    if (s_fifo_count > 0) { emit_pipeline_tb(); v_flush(); return; }
    const IPCore *top = NULL;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        if (strcmp(core->name, "__cf_init_globals") == 0) continue;
        if (core->hls_kernel) { top = core; break; }
        if (!top || strcmp(core->name, "main") == 0) top = core;
    }
    if (!top) return;

    uint8_t param_bits[MAX_CALL_ARGS];
    uint8_t param_uns[MAX_CALL_ARGS];
    uint8_t ret_bits = 64, ret_uns = 0;
    compute_core_widths(top, param_bits, param_uns, &ret_bits, &ret_uns);

    bool top_has_mem = core_uses_mem((uint32_t)(top - g_cf.cores));
    bool top_stream  = top->hls_stream || (g_cf.cli_flags & CLI_VERILOG_STREAM);
    const char *top_mod = v_core_module_name((uint32_t)(top - g_cf.cores));
    v_printf("// Auto-generated Verilator-clean Testbench for %s\n", top_mod);
    v_printf("module tb_%s;\n", top_mod);
    v_printf("    reg clk;\n");
    v_printf("    reg rst_n;\n");
    if (top_stream) {
        v_printf("    reg in_valid;\n");
        v_printf("    wire in_ready;\n");
    } else {
        v_printf("    reg start;\n");
    }
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("    reg ");
        v_emit_decl_type(param_bits[p], param_uns[p]);
        v_printf(" arg%u;\n", (unsigned)p);
    }
    uint32_t mem_bytes = 8192u;
    if (top_has_mem) {
        v_printf("    wire [63:0] mem_addr;\n");
        v_printf("    wire [63:0] mem_wdata;\n");
        v_printf("    wire        mem_we;\n");
        v_printf("    wire [1:0]  mem_size;\n");
        v_printf("    wire [63:0] mem_rdata;\n");
        /* Byte-addressed: a u32 array element and its neighbour must not alias,
         * and sub-word reads take the low bytes of an eight-byte little-endian
         * window, which is what the emitter expects. */
        build_core_frame_bases();
        mem_bytes = s_frame_end + 8u;
        if (mem_bytes < 8192u) mem_bytes = 8192u;
        mem_bytes = (mem_bytes + 15u) & ~15u;
        v_printf("    reg  [7:0] mem [0:%u];\n", (unsigned)(mem_bytes - 1u));
        v_printf("    assign mem_rdata = { mem[mem_addr + 7], mem[mem_addr + 6],\n");
        v_printf("                        mem[mem_addr + 5], mem[mem_addr + 4],\n");
        v_printf("                        mem[mem_addr + 3], mem[mem_addr + 2],\n");
        v_printf("                        mem[mem_addr + 1], mem[mem_addr] };\n");
        v_printf("    always @(posedge clk) if (mem_we) begin\n");
        v_printf("        mem[mem_addr] <= mem_wdata[7:0];\n");
        v_printf("        if (mem_size >= 2'd1) mem[mem_addr + 1] <= mem_wdata[15:8];\n");
        v_printf("        if (mem_size >= 2'd2) begin\n");
        v_printf("            mem[mem_addr + 2] <= mem_wdata[23:16];\n");
        v_printf("            mem[mem_addr + 3] <= mem_wdata[31:24];\n");
        v_printf("        end\n");
        v_printf("        if (mem_size >= 2'd3) begin\n");
        v_printf("            mem[mem_addr + 4] <= mem_wdata[39:32];\n");
        v_printf("            mem[mem_addr + 5] <= mem_wdata[47:40];\n");
        v_printf("            mem[mem_addr + 6] <= mem_wdata[55:48];\n");
        v_printf("            mem[mem_addr + 7] <= mem_wdata[63:56];\n");
        v_printf("        end\n");
        v_printf("    end\n");
    }
    if (top_stream) {
        v_printf("    wire out_valid;\n");
        v_printf("    reg  out_ready;\n");
    } else {
        v_printf("    wire done;\n");
    }
    v_printf("    wire ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" result;\n");
    v_printf("    always #5 clk = ~clk;\n\n");
    v_printf("    %s dut (\n", top_mod);
    v_printf("        .clk(clk),\n        .rst_n(rst_n),\n");
    if (top_stream) {
        v_printf("        .in_valid(in_valid),\n        .in_ready(in_ready),\n");
    } else {
        v_printf("        .start(start),\n");
    }
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("        .arg%u(arg%u),\n", (unsigned)p, (unsigned)p);
    }
    if (top_has_mem) {
        v_printf("        .mem_addr(mem_addr),\n        .mem_wdata(mem_wdata),\n");
        v_printf("        .mem_we(mem_we),\n        .mem_size(mem_size),\n");
        v_printf("        .mem_rdata(mem_rdata),\n");
    }
    if (top_stream) {
        v_printf("        .out_valid(out_valid),\n        .out_ready(out_ready),\n");
    } else {
        v_printf("        .done(done),\n");
    }
    v_printf("        .result(result)\n    );\n\n");
    v_printf("    initial begin\n");
    if (top_has_mem) {
        v_printf("        integer mi;\n");
        v_printf("        for (mi = 0; mi < %u; mi = mi + 1) mem[mi] = 8'd0;\n",
                 (unsigned)mem_bytes);
        for (uint32_t off = 0; off < g_cf.data_used && off < 8192; off++) {
            uint8_t byte = (uint8_t)g_cf.data_arena[off];
            if (byte) v_printf("        mem[%u] = 8'h%02x;\n", off, (unsigned)byte);
        }
    }
    v_printf("        clk = 0; rst_n = 0; %s = 0;%s\n",
             top_stream ? "in_valid" : "start",
             top_stream ? " out_ready = 1;" : "");
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("        arg%u = ", (unsigned)p);
        v_emit_zero_lit(param_bits[p], param_uns[p]);
        v_printf(";\n");
    }
    v_printf("        $dumpfile(\"%s.vcd\");\n", top_mod);
    v_printf("        $dumpvars(0, tb_%s);\n", top_mod);
    v_printf("        #12 rst_n = 1; %s = 1;\n", top_stream ? "in_valid" : "start");
    v_printf("        #10 %s = 0;\n", top_stream ? "in_valid" : "start");
    v_printf("        wait(%s);\n", top_stream ? "out_valid" : "done");
    v_printf("        #10 $display(\"RESULT=%%0d\", result);\n");
    v_printf("        $finish;\n");
    v_printf("    end\n");
    v_printf("endmodule\n");
    v_flush();
}
