/* ============================================================================
 * CFabric — WebAssembly (wasm32) Backend — scalar MVP
 *
 * Emits a freestanding .wasm module straight from the flat 16-byte netlist.
 * No LLVM, no Binaryen, no malloc.
 *
 * Design notes:
 *   - All C integers/pointers are 64-bit wires, as in the native backends, so
 *     they map to Wasm i64. Addresses are wrapped to i32 at memory accesses.
 *     The ABI exposed to the host is therefore i64 for int params/returns.
 *   - The IR is an unstructured CFG (labels + arbitrary jumps). Reducible
 *     functions are rebuilt as structured Wasm control flow by a
 *     Stackifier-style pass: reverse postorder, dominators, natural loops,
 *     a contiguous topological block order that keeps loop bodies together,
 *     `loop`/`block` scopes per loop / forward branch target, and `if` for
 *     two-way branches. Irreducible or unplaceable functions fall back to the
 *     Verilog-style dispatcher (a `loop`, one `block` per BB, `br_table` on a
 *     state local), so correctness never depends on the structurer.
 *   - PnR is skipped: flops and node results become Wasm locals and the engine
 *     does register allocation.
 *   - Data arena at WASM_DATA_BASE, strings after it, shadow stack at the top.
 *     Address-taken locals use the shadow stack (address-taken frames only).
 *
 * Scalar subset: integer/FP ops, direct and indirect calls, memory, function
 * pointers (funcref table + call_indirect). SIMD, extern calls and bare-metal
 * MMIO die with a clear message.
 * ========================================================================== */
#include "cfabric_ir.h"
#include "policy.h"
#include <stdio.h>
#include <stdlib.h>

#include <string.h>

#define WASM_PAGE            65536u
#define WASM_DATA_BASE       0x00001000u
#define WASM_STACK_SIZE      (1024u * 1024u)

#define WASM_SEC_SIZE        (4u * 1024u * 1024u)
#define WASM_FUNC_SIZE       (1024u * 1024u)

/* Wasm value types / block types */
#define WT_I32   0x7Fu
#define WT_I64   0x7Eu
#define WT_F32   0x7Du
#define WT_F64   0x7Cu
#define WT_V128  0x7Bu
#define WT_EMPTY 0x40u

/* Instructions */
#define W_UNREACHABLE 0x00u
#define W_NOP         0x01u
#define W_BLOCK       0x02u
#define W_LOOP        0x03u
#define W_IF          0x04u
#define W_ELSE        0x05u
#define W_END         0x0Bu
#define W_BR          0x0Cu
#define W_BR_IF       0x0Du
#define W_BR_TABLE    0x0Eu
#define W_RETURN      0x0Fu
#define W_CALL        0x10u
#define W_CALL_IND    0x11u
#define W_RETURN_CALL 0x12u
#define W_DROP        0x1Au
#define W_SELECT      0x1Bu
#define W_LOCAL_GET   0x20u
#define W_LOCAL_SET   0x21u
#define W_LOCAL_TEE   0x22u
#define W_GLOBAL_GET  0x23u
#define W_GLOBAL_SET  0x24u
#define W_I32_LOAD    0x28u
#define W_I64_LOAD    0x29u
#define W_F32_LOAD    0x2Au
#define W_F64_LOAD    0x2Bu
#define W_I32_LOAD8_S 0x2Cu
#define W_I32_LOAD8_U 0x2Du
#define W_I32_LOAD16_S 0x2Eu
#define W_I32_LOAD16_U 0x2Fu
#define W_I64_LOAD8_S 0x30u
#define W_I64_LOAD8_U 0x31u
#define W_I64_LOAD16_S 0x32u
#define W_I64_LOAD16_U 0x33u
#define W_I64_LOAD32_S 0x34u
#define W_I64_LOAD32_U 0x35u
#define W_I64_STORE   0x37u
#define W_F32_STORE   0x38u
#define W_F64_STORE   0x39u
#define W_I64_STORE8  0x3Cu
#define W_I64_STORE16 0x3Du
#define W_I64_STORE32 0x3Eu
#define W_I32_CONST   0x41u
#define W_I64_CONST   0x42u
#define W_F32_CONST   0x43u
#define W_F64_CONST   0x44u
#define W_I32_EQZ     0x45u
#define W_I32_EQ      0x46u
#define W_I64_EQZ     0x50u
#define W_I64_EQ      0x51u
#define W_I64_NE      0x52u
#define W_I64_LT_S    0x53u
#define W_I64_LT_U    0x54u
#define W_I64_GT_S    0x55u
#define W_I64_GT_U    0x56u
#define W_I64_LE_S    0x57u
#define W_I64_LE_U    0x58u
#define W_I64_GE_S    0x59u
#define W_I64_GE_U    0x5Au
#define W_F32_EQ      0x5Bu
#define W_F32_NE      0x5Cu
#define W_F32_LT      0x5Du
#define W_F32_GT      0x5Eu
#define W_F32_LE      0x5Fu
#define W_F32_GE      0x60u
#define W_F64_EQ      0x61u
#define W_F64_NE      0x62u
#define W_F64_LT      0x63u
#define W_F64_GT      0x64u
#define W_F64_LE      0x65u
#define W_F64_GE      0x66u
#define W_I64_CLZ     0x79u
#define W_I64_CTZ     0x7Au
#define W_I64_POPCNT  0x7Bu
#define W_I64_ADD     0x7Cu
#define W_I64_SUB     0x7Du
#define W_I64_MUL     0x7Eu
#define W_I64_DIV_S   0x7Fu
#define W_I64_DIV_U   0x80u
#define W_I64_REM_S   0x81u
#define W_I64_REM_U   0x82u
#define W_I64_AND     0x83u
#define W_I64_OR      0x84u
#define W_I64_XOR     0x85u
#define W_I64_SHL     0x86u
#define W_I64_SHR_S   0x87u
#define W_I64_SHR_U   0x88u
#define W_F32_ABS     0x8Bu
#define W_F32_NEG     0x8Cu
#define W_F32_CEIL    0x8Du
#define W_F32_FLOOR   0x8Eu
#define W_F32_SQRT    0x91u
#define W_F32_ADD     0x92u
#define W_F32_SUB     0x93u
#define W_F32_MUL     0x94u
#define W_F32_DIV     0x95u
#define W_F64_ABS     0x99u
#define W_F64_NEG     0x9Au
#define W_F64_CEIL    0x9Bu
#define W_F64_FLOOR   0x9Cu
#define W_F64_SQRT    0x9Fu
#define W_F64_ADD     0xA0u
#define W_F64_SUB     0xA1u
#define W_F64_MUL     0xA2u
#define W_F64_DIV     0xA3u
#define W_I32_WRAP_I64      0xA7u
#define W_I64_EXTEND_I32_S  0xACu
#define W_I64_EXTEND_I32_U  0xADu
#define W_I64_TRUNC_F32_S   0xAEu
#define W_I64_TRUNC_F32_U   0xAFu
#define W_I64_TRUNC_F64_S   0xB0u
#define W_I64_TRUNC_F64_U   0xB1u
#define W_F32_CONVERT_I64_S 0xB4u
#define W_F32_CONVERT_I64_U 0xB5u
#define W_F32_DEMOTE_F64    0xB6u
#define W_F64_CONVERT_I64_S 0xB9u
#define W_F64_CONVERT_I64_U 0xBAu
#define W_F64_PROMOTE_F32   0xBBu
#define W_I64_EXTEND8_S     0xC2u
#define W_I64_EXTEND16_S    0xC3u
#define W_I64_EXTEND32_S    0xC4u

/* ---- output buffers ---- */
static uint8_t *s_cur;
static uint32_t s_cur_len, s_cur_cap;
static uint8_t  s_sec[WASM_SEC_SIZE];
static uint8_t  s_func[WASM_FUNC_SIZE];

static __attribute__((noreturn)) void wasm_die(const char *msg) { cf_die(0, "wasm: %s", msg); }

static void set_buf(uint8_t *buf, uint32_t cap) {
    s_cur = buf; s_cur_len = 0; s_cur_cap = cap;
}
static void w8(uint8_t v) {
    if (s_cur_len >= s_cur_cap) wasm_die("buffer overflow");
    s_cur[s_cur_len++] = v;
}
static void wbytes(const void *p, uint32_t n) {
    if (s_cur_len + n > s_cur_cap) wasm_die("buffer overflow");
    memcpy(s_cur + s_cur_len, p, n);
    s_cur_len += n;
}
static void wu32le(uint32_t v) {
    w8((uint8_t)v); w8((uint8_t)(v >> 8)); w8((uint8_t)(v >> 16)); w8((uint8_t)(v >> 24));
}
static void wu64le(uint64_t v) {
    int i; for (i = 0; i < 8; i++) w8((uint8_t)(v >> (i * 8)));
}
static void wuleb(uint32_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) b |= 0x80u;
        w8(b);
    } while (v);
}
static void wsleb(int64_t v) {
    for (;;) {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if ((v == 0 && !(b & 0x40u)) || (v == -1 && (b & 0x40u))) {
            w8(b);
            break;
        }
        w8((uint8_t)(b | 0x80u));
    }
}
static void raw_uleb(uint8_t *buf, uint32_t *pos, uint32_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) b |= 0x80u;
        buf[(*pos)++] = b;
    } while (v);
}

static void wname(const char *s) {
    uint32_t n = (uint32_t)strlen(s);
    wuleb(n);
    wbytes(s, n);
}

/* Public output accumulation (the module body lives in s_sec/s_func until the
 * final assembly, so section builders can prepend canonical lengths). */
static uint8_t *s_out;
static uint32_t s_out_len, s_out_cap;
static void o8(uint8_t v) {
    if (s_out_len >= s_out_cap) wasm_die("module overflow");
    s_out[s_out_len++] = v;
}
static void obytes(const void *p, uint32_t n) {
    if (s_out_len + n > s_out_cap) wasm_die("module overflow");
    memcpy(s_out + s_out_len, p, n);
    s_out_len += n;
}
static void ouleb(uint32_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) b |= 0x80u;
        o8(b);
    } while (v);
}
static void section(uint8_t id, const uint8_t *payload, uint32_t len) {
    o8(id);
    ouleb(len);
    obytes(payload, len);
}

/* ---- per-function emitter state ---- */
static int      s_state_local;
static int      s_frame_local;
static uint32_t s_frame_size;
static int      s_nparams;
static int      s_need_frame;
static int      s_flop_local[MAX_LOCALS];
static int32_t  s_node_local[MAX_NODES];
static int32_t  s_node_slot[MAX_NODES];
static uint8_t  s_node_stype[MAX_NODES];
static int32_t  s_last_use[MAX_NODES];
static int32_t  s_freed_at[MAX_NODES];
static int      s_free_i64[MAX_NODES], s_nfree_i64, s_used_i64;
static int      s_free_f64[MAX_NODES], s_nfree_f64, s_used_f64;
static int      s_free_f32[MAX_NODES], s_nfree_f32, s_used_f32;
static int      s_base_i64, s_base_f64, s_base_f32;
static uint32_t s_bb_start[MAX_NODES];
static uint32_t s_bb_end[MAX_NODES];
static uint32_t s_node_bb[MAX_NODES];
static uint32_t s_lbl_bb[MAX_LABELS];
static uint32_t s_nbb;
static uint32_t s_br_depth;
static int32_t  s_succ[MAX_NODES][2];
static uint8_t  s_nsucc[MAX_NODES];
static uint8_t  s_term[MAX_NODES];      /* 0 fall, 1 jmp, 2 cond, 3 ret/tail */
static int32_t  s_term_node[MAX_NODES]; /* node index of the terminator, or -1 */
static int32_t  s_cond_node[MAX_NODES]; /* branch node for a conditional BB */
static uint16_t s_pargs[MAX_CALL_ARGS];
static int      s_npargs;
static uint8_t  s_caller_ret;
static uint32_t s_cur_core_id;
static int32_t  s_core_func[MAX_CORES];   /* function index (imports first) */
static int32_t  s_core_slot[MAX_CORES];   /* funcref table slot (= i) */
static int32_t  s_core_type[MAX_CORES];
static int32_t  s_init_type;

/* Function type table: one entry per defined core, the start trampoline, and
 * every distinct indirect-call signature. call_indirect needs a type index. */
#define MAX_WTYPE 1024
typedef struct { uint8_t np; uint8_t params[MAX_CALL_ARGS]; uint8_t ret; } WSig;
static WSig     s_wtypes[MAX_WTYPE];
static uint32_t s_nwtypes;
static int32_t  s_ind_type[MAX_NODES];   /* OP_CALL_IND node -> type index */

/* Host imports: one per distinct (extern name, signature). Variadic functions
 * such as printf get several imports with the same name and different types;
 * the host provides a single JS function per name. */
#define MAX_WIMPORT 128
typedef struct { char name[CF_IDENT_SIZE]; int32_t type; } WImport;
static WImport  s_wimports[MAX_WIMPORT];
static int      s_nwimports;
static int32_t  s_ext_import[MAX_NODES]; /* OP_EXTERN_CALL node -> import index */

static uint32_t align16(uint32_t v) { return (v + 15u) & ~15u; }

static uint8_t wasm_ctype(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return WT_I64;
    if (t.base == TY_VOID) return WT_EMPTY;
    if (t.base == TY_F32)  return WT_F32;
    if (t.base == TY_F64)  return WT_F64;
    return WT_I64;
}
static uint8_t wasm_nodetype(const Node *n) {
    if (n->flags & FLAG_FLOAT) return (n->flags & FLAG_F32) ? WT_F32 : WT_F64;
    return WT_I64;
}
static void local_get(int idx) { w8(W_LOCAL_GET); wuleb((uint32_t)idx); }
static void local_set(int idx) { w8(W_LOCAL_SET); wuleb((uint32_t)idx); }
static void global_get(int idx) { w8(W_GLOBAL_GET); wuleb((uint32_t)idx); }
static void global_set(int idx) { w8(W_GLOBAL_SET); wuleb((uint32_t)idx); }
static void i32_const(int32_t v) { w8(W_I32_CONST); wsleb(v); }
static void i64_const(int64_t v) { w8(W_I64_CONST); wsleb(v); }
static void f64_const(uint64_t bits) { w8(W_F64_CONST); wu64le(bits); }
static void f32_const(uint32_t bits) { w8(W_F32_CONST); wu32le(bits); }

static void get_wire(uint16_t w) {
    if (w == WIRE_NONE || w >= g_cf.node_count) wasm_die("bad wire operand");
    if (s_node_local[w] < 0) wasm_die("wire outside current core");
    local_get(s_node_local[w]);
}
static void set_node(uint16_t id) {
    if (id >= g_cf.node_count) wasm_die("result outside core");
    if (s_node_local[id] < 0) { w8(W_DROP); return; }  /* dead value */
    local_set(s_node_local[id]);
}

static uint8_t cc_cmp_op(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return W_I64_EQ;
    case CC_NE: return W_I64_NE;
    case CC_LT: return W_I64_LT_S;
    case CC_LE: return W_I64_LE_S;
    case CC_GT: return W_I64_GT_S;
    case CC_GE: return W_I64_GE_S;
    case CC_LO: return W_I64_LT_U;
    case CC_LS: return W_I64_LE_U;
    case CC_HI: return W_I64_GT_U;
    case CC_HS: return W_I64_GE_U;
    default:    return W_I64_NE;
    }
}
static uint8_t fcmp_op(uint8_t cc, int f32) {
    if (f32) {
        switch (cc) {
        case CC_EQ: return W_F32_EQ; case CC_NE: return W_F32_NE;
        case CC_LT: return W_F32_LT; case CC_LO: return W_F32_LT;
        case CC_LE: return W_F32_LE; case CC_LS: return W_F32_LE;
        case CC_GT: return W_F32_GT; case CC_HI: return W_F32_GT;
        case CC_GE: return W_F32_GE; case CC_HS: return W_F32_GE;
        default: return W_F32_NE;
        }
    }
    switch (cc) {
    case CC_EQ: return W_F64_EQ; case CC_NE: return W_F64_NE;
    case CC_LT: return W_F64_LT; case CC_LO: return W_F64_LT;
    case CC_LE: return W_F64_LE; case CC_LS: return W_F64_LE;
    case CC_GT: return W_F64_GT; case CC_HI: return W_F64_GT;
    case CC_GE: return W_F64_GE; case CC_HS: return W_F64_GE;
    default: return W_F64_NE;
    }
}

/* Push (base + (idx << scale) + off) as i32. */
static void emit_addr(const Node *n) {
    uint8_t scale = MEM_AUX_SCALE(n->aux);
    get_wire(n->in0);
    if (n->in1 != WIRE_NONE) {
        get_wire(n->in1);
        if (scale) { i64_const(scale); w8(W_I64_SHL); }
        w8(W_I64_ADD);
    }
    if (n->imm) { i64_const((int64_t)n->imm); w8(W_I64_ADD); }
    w8(W_I32_WRAP_I64);
}

/* Push a boolean i32 for wire != 0 / == 0. */
static void emit_cond_nonzero(uint16_t w) {
    get_wire(w);
    i64_const(0);
    w8(W_I64_NE);
}
static void emit_cond_zero(uint16_t w) {
    get_wire(w);
    w8(W_I64_EQZ);
}

static void emit_branch(uint32_t bb, uint32_t target, uint32_t next, uint8_t cond_kind,
                        uint16_t a, uint16_t b, int32_t imm, uint8_t cc) {
    (void)bb;
    /* state = cond ? target : next; br $dispatch */
    i32_const((int32_t)target);
    i32_const((int32_t)next);
    if (cond_kind == 0)      emit_cond_zero(a);
    else if (cond_kind == 1) emit_cond_nonzero(a);
    else if (cond_kind == 2) {
        get_wire(a); get_wire(b); w8(cc_cmp_op(cc));
    } else if (cond_kind == 3) {
        get_wire(a); i64_const(imm); w8(cc_cmp_op(cc));
    } else {
        int f32 = (g_cf.nodes[a].flags & FLAG_F32) != 0;
        get_wire(a); get_wire(b); w8(fcmp_op(cc, f32));
    }
    w8(W_SELECT);
    local_set(s_state_local);
    w8(W_BR); wuleb(s_br_depth);
}
static void emit_jump(uint32_t bb, uint32_t target) {
    (void)bb;
    i32_const((int32_t)target);
    local_set(s_state_local);
    w8(W_BR); wuleb(s_br_depth);
}
static void restore_frame(void) {
    /* The frame occupies [$sp - size, $sp) (see the prologue), so returning
     * to the caller means restoring $sp to the frame's top: base + size. */
    if (s_need_frame) {
        local_get(s_frame_local);
        i32_const((int32_t)s_frame_size);
        w8(0x6A); /* i32.add */
        global_set(0);
    }
}

static int32_t arg_of(uint16_t w) {
    if (w == WIRE_NONE || s_node_local[w] < 0) wasm_die("bad call argument");
    return s_node_local[w];
}

static void emit_call(const Node *n) {
    int i;
    int callee = -1;
    int32_t ind_type = -1;
    uint32_t ret_ty = WT_EMPTY;
    if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) {
        callee = s_core_func[n->imm];
        if (callee < 0) wasm_die("call to undefined core");
        ret_ty = wasm_ctype(g_cf.cores[n->imm].ret_type);
    } else if (n->op == OP_CALL_IND) {
        if (n->next != 0)
            wasm_die("variadic indirect calls are not supported in the Wasm backend yet");
        if (n->in0 == WIRE_NONE) wasm_die("indirect call without a target");
        ind_type = s_ind_type[n - g_cf.nodes];
        if (ind_type < 0) wasm_die("unsupported indirect call signature");
        ret_ty = (n->imm == 0) ? WT_EMPTY : (n->imm == 2) ? WT_F64
               : (n->imm == 3) ? WT_F32 : WT_I64;
    } else if (n->op == OP_EXTERN_CALL) {
        ind_type = s_ext_import[n - g_cf.nodes];
        if (ind_type < 0) wasm_die("unresolved extern call");
        ret_ty = wasm_ctype(g_cf.externs[n->imm].ret_type);
    } else {
        wasm_die("internal: bad call op");
    }
    if (s_npargs != n->aux)
        wasm_die("argument count mismatch at call");
    for (i = 0; i < s_npargs; i++) local_get(arg_of(s_pargs[i]));
    if (n->op == OP_CORE_TAIL) {
        restore_frame();
        if (ret_ty == s_caller_ret) {
            w8(W_RETURN_CALL); wuleb((uint32_t)callee);
        } else {
            /* Signature mismatch (e.g. a C-level conversion around the call):
             * fall back to a plain call + return. */
            w8(W_CALL); wuleb((uint32_t)callee);
            w8(W_RETURN);
        }
        s_npargs = 0;
        return;
    }
    if (n->op == OP_CALL_IND) {
        /* Function pointer values are table slots + 1, so NULL stays 0. */
        get_wire(n->in0);
        i64_const(1); w8(W_I64_SUB);
        w8(W_I32_WRAP_I64);
        w8(W_CALL_IND); wuleb((uint32_t)ind_type); wuleb(0);
    } else if (n->op == OP_EXTERN_CALL) {
        w8(W_CALL); wuleb((uint32_t)ind_type);
    } else {
        w8(W_CALL); wuleb((uint32_t)callee);
    }
    s_npargs = 0;
    if (ret_ty != WT_EMPTY)
        set_node((uint16_t)(n - g_cf.nodes));
}


/* High 64 bits of a signed 64x64 product. Wasm has no SMULH, so build the
 * unsigned high from 32-bit limbs and correct for the two sign bits:
 *   smulh(a,b) = umulh(a,b) - (a<0 ? b : 0) - (b<0 ? a : 0)   (mod 2^64). */
static void emit_smulh(uint16_t a, uint16_t b) {
    /* p3 = a1*b1 */
    get_wire(a); i64_const(32); w8(W_I64_SHR_U);
    get_wire(b); i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_MUL);
    /* + (p1 >> 32) */
    get_wire(a); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    get_wire(b); i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_MUL); i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_ADD);
    /* + (p2 >> 32) */
    get_wire(a); i64_const(32); w8(W_I64_SHR_U);
    get_wire(b); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    w8(W_I64_MUL); i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_ADD);
    /* + ((p0 >> 32) + (p1 & 0xffffffff) + (p2 & 0xffffffff)) >> 32 */
    get_wire(a); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    get_wire(b); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    w8(W_I64_MUL); i64_const(32); w8(W_I64_SHR_U);
    get_wire(a); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    get_wire(b); i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_MUL); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    w8(W_I64_ADD);
    get_wire(a); i64_const(32); w8(W_I64_SHR_U);
    get_wire(b); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    w8(W_I64_MUL); i64_const(0xFFFFFFFFLL); w8(W_I64_AND);
    w8(W_I64_ADD);
    i64_const(32); w8(W_I64_SHR_U);
    w8(W_I64_ADD);
    /* - (a < 0 ? b : 0) */
    get_wire(b); i64_const(0);
    get_wire(a); i64_const(0); w8(W_I64_LT_S);
    w8(W_SELECT); w8(W_I64_SUB);
    /* - (b < 0 ? a : 0) */
    get_wire(a); i64_const(0);
    get_wire(b); i64_const(0); w8(W_I64_LT_S);
    w8(W_SELECT); w8(W_I64_SUB);
}

/* Emit one non-control-flow node. */
static void emit_value_node(const Node *n) {
    uint16_t id = (uint16_t)(n - g_cf.nodes);
    uint8_t op = n->op;
    int f32 = (n->flags & FLAG_F32) != 0;
    if ((op == OP_FTOI || op == OP_FTOU || op == OP_FCMP) && n->in0 != WIRE_NONE)
        f32 = (g_cf.nodes[n->in0].flags & FLAG_F32) != 0;
    switch (op) {
    case OP_NOP: case OP_COMPILER_BARRIER: break;
    case OP_CONST: {
        uint64_t v = (uint64_t)g_cf.consts[n->imm];
        if (n->flags & FLAG_FLOAT) {
            if (f32) f32_const((uint32_t)v); else f64_const(v);
        } else i64_const((int64_t)v);
        set_node(id);
        break;
    }
    case OP_COPY: get_wire(n->in0); set_node(id); break;
    case OP_ADD: get_wire(n->in0); get_wire(n->in1); w8(W_I64_ADD); set_node(id); break;
    case OP_SUB: get_wire(n->in0); get_wire(n->in1); w8(W_I64_SUB); set_node(id); break;
    case OP_MUL: get_wire(n->in0); get_wire(n->in1); w8(W_I64_MUL); set_node(id); break;
    case OP_SDIV: get_wire(n->in0); get_wire(n->in1); w8(W_I64_DIV_S); set_node(id); break;
    case OP_SMOD: get_wire(n->in0); get_wire(n->in1); w8(W_I64_REM_S); set_node(id); break;
    case OP_UDIV: get_wire(n->in0); get_wire(n->in1); w8(W_I64_DIV_U); set_node(id); break;
    case OP_UMOD: get_wire(n->in0); get_wire(n->in1); w8(W_I64_REM_U); set_node(id); break;
    case OP_AND: get_wire(n->in0); get_wire(n->in1); w8(W_I64_AND); set_node(id); break;
    case OP_OR:  get_wire(n->in0); get_wire(n->in1); w8(W_I64_OR);  set_node(id); break;
    case OP_XOR: get_wire(n->in0); get_wire(n->in1); w8(W_I64_XOR); set_node(id); break;
    case OP_SHL: get_wire(n->in0); get_wire(n->in1); w8(W_I64_SHL); set_node(id); break;
    case OP_ASR: get_wire(n->in0); get_wire(n->in1); w8(W_I64_SHR_S); set_node(id); break;
    case OP_LSR: get_wire(n->in0); get_wire(n->in1); w8(W_I64_SHR_U); set_node(id); break;
    case OP_NEG: i64_const(0); get_wire(n->in0); w8(W_I64_SUB); set_node(id); break;
    case OP_BITNOT: get_wire(n->in0); i64_const(-1); w8(W_I64_XOR); set_node(id); break;
    case OP_LNOT: get_wire(n->in0); w8(W_I64_EQZ); w8(W_I64_EXTEND_I32_U); set_node(id); break;
    case OP_ABS:
        i64_const(0); get_wire(n->in0); w8(W_I64_SUB);
        get_wire(n->in0);
        get_wire(n->in0); i64_const(0); w8(W_I64_LT_S);
        w8(W_SELECT); set_node(id);
        break;
    case OP_POPCNT: get_wire(n->in0); w8(W_I64_POPCNT); set_node(id); break;
    case OP_CLZ:    get_wire(n->in0); w8(W_I64_CLZ);    set_node(id); break;
    case OP_CTZ:    get_wire(n->in0); w8(W_I64_CTZ);    set_node(id); break;
    case OP_SMULH:  emit_smulh(n->in0, n->in1); set_node(id); break;
    case OP_SXTB: get_wire(n->in0); w8(W_I64_EXTEND8_S);  set_node(id); break;
    case OP_SXTH: get_wire(n->in0); w8(W_I64_EXTEND16_S); set_node(id); break;
    case OP_SXTW: get_wire(n->in0); w8(W_I64_EXTEND32_S); set_node(id); break;
    case OP_UXTB: get_wire(n->in0); i64_const(0xFF);        w8(W_I64_AND); set_node(id); break;
    case OP_UXTH: get_wire(n->in0); i64_const(0xFFFF);      w8(W_I64_AND); set_node(id); break;
    case OP_UXTW: get_wire(n->in0); i64_const(0xFFFFFFFF);  w8(W_I64_AND); set_node(id); break;
    case OP_CMP: get_wire(n->in0); get_wire(n->in1); w8(cc_cmp_op(n->aux));
                 w8(W_I64_EXTEND_I32_U); set_node(id); break;
    case OP_CMP_IMM: get_wire(n->in0); i64_const((int32_t)n->imm);
                     w8(cc_cmp_op(n->aux)); w8(W_I64_EXTEND_I32_U); set_node(id); break;
    case OP_MUX:
        get_wire(n->in0); get_wire(n->in1);
        get_wire(n->in2); i64_const(0); w8(W_I64_NE); w8(W_SELECT); set_node(id);
        break;
    case OP_MUX_CMP_IMM:
        get_wire(n->in0); get_wire(n->in1);
        get_wire(n->in2); i64_const((int32_t)n->imm); w8(cc_cmp_op(n->aux));
        w8(W_SELECT); set_node(id);
        break;
    case OP_MUX_TST1:
        get_wire(n->in0);
        get_wire(n->in1); i64_const((int32_t)n->aux); w8(W_I64_ADD);
        get_wire(n->in2); i64_const(1); w8(W_I64_AND); w8(W_I64_EQZ);
        w8(W_SELECT); set_node(id);
        break;
    case OP_DSP_MADD: get_wire(n->in0); get_wire(n->in1); w8(W_I64_MUL);
                      get_wire(n->in2); w8(W_I64_ADD); set_node(id); break;
    case OP_DSP_MSUB: get_wire(n->in2); get_wire(n->in0); get_wire(n->in1);
                      w8(W_I64_MUL); w8(W_I64_SUB); set_node(id); break;
    case OP_DSP_ADD_SHL: get_wire(n->in0); get_wire(n->in1); i64_const((int32_t)n->aux);
                         w8(W_I64_SHL); w8(W_I64_ADD); set_node(id); break;
    case OP_DSP_ADD_ASR: get_wire(n->in0); get_wire(n->in1); i64_const((int32_t)n->aux);
                         w8(W_I64_SHR_S); w8(W_I64_ADD); set_node(id); break;
    case OP_SHL_IMM: get_wire(n->in0); i64_const((int32_t)n->aux); w8(W_I64_SHL); set_node(id); break;
    case OP_ASR_IMM: get_wire(n->in0); i64_const((int32_t)n->aux); w8(W_I64_SHR_S); set_node(id); break;
    case OP_LSR_IMM: get_wire(n->in0); i64_const((int32_t)n->aux); w8(W_I64_SHR_U); set_node(id); break;
    case OP_AND_IMM: get_wire(n->in0); i64_const(g_cf.consts[n->imm]); w8(W_I64_AND); set_node(id); break;
    case OP_ADD_IMM: get_wire(n->in0); i64_const((int32_t)n->imm); w8(W_I64_ADD); set_node(id); break;
    case OP_SUB_IMM: get_wire(n->in0); i64_const((int32_t)n->imm); w8(W_I64_SUB); set_node(id); break;

    /* FP */
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR:
    case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU:
        get_wire(n->in0);
        if (op == OP_FADD || op == OP_FSUB || op == OP_FMUL || op == OP_FDIV)
            get_wire(n->in1);
        if (op == OP_FADD) w8(f32 ? W_F32_ADD : W_F64_ADD);
        else if (op == OP_FSUB) w8(f32 ? W_F32_SUB : W_F64_SUB);
        else if (op == OP_FMUL) w8(f32 ? W_F32_MUL : W_F64_MUL);
        else if (op == OP_FDIV) w8(f32 ? W_F32_DIV : W_F64_DIV);
        else if (op == OP_FNEG) w8(f32 ? W_F32_NEG : W_F64_NEG);
        else if (op == OP_FABS) w8(f32 ? W_F32_ABS : W_F64_ABS);
        else if (op == OP_FSQRT) w8(f32 ? W_F32_SQRT : W_F64_SQRT);
        else if (op == OP_FFLOOR) w8(f32 ? W_F32_FLOOR : W_F64_FLOOR);
        else if (op == OP_F32_TO_F64) w8(W_F64_PROMOTE_F32);
        else if (op == OP_F64_TO_F32) w8(W_F32_DEMOTE_F64);
        else if (op == OP_ITOF) w8(f32 ? W_F32_CONVERT_I64_S : W_F64_CONVERT_I64_S);
        else if (op == OP_UTOF) w8(f32 ? W_F32_CONVERT_I64_U : W_F64_CONVERT_I64_U);
        else if (op == OP_FTOI) w8(f32 ? W_I64_TRUNC_F32_S : W_I64_TRUNC_F64_S);
        else w8(f32 ? W_I64_TRUNC_F32_U : W_I64_TRUNC_F64_U);
        set_node(id);
        break;
    case OP_FCMP:
        get_wire(n->in0); get_wire(n->in1); w8(fcmp_op(n->aux, f32));
        w8(W_I64_EXTEND_I32_U); set_node(id);
        break;
    case OP_FMIN:
        get_wire(n->in0); get_wire(n->in1);
        get_wire(n->in0); get_wire(n->in1);
        w8(f32 ? W_F32_LT : W_F64_LT); w8(W_SELECT); set_node(id);
        break;
    case OP_FMAX:
        get_wire(n->in0); get_wire(n->in1);
        get_wire(n->in0); get_wire(n->in1);
        w8(f32 ? W_F32_GT : W_F64_GT); w8(W_SELECT); set_node(id);
        break;
    case OP_DSP_FMADD:
        get_wire(n->in0); get_wire(n->in1); w8(f32 ? W_F32_MUL : W_F64_MUL);
        get_wire(n->in2); w8(f32 ? W_F32_ADD : W_F64_ADD); set_node(id);
        break;
    case OP_DSP_FMSUB:
        get_wire(n->in2); get_wire(n->in0); get_wire(n->in1);
        w8(f32 ? W_F32_MUL : W_F64_MUL);
        w8(f32 ? W_F32_SUB : W_F64_SUB); set_node(id);
        break;

    /* Addresses */
    case OP_VA_BASE:
        wasm_die("variadic function definitions are not supported in the Wasm backend yet");
        set_node(id);
        break;
    case OP_STACK_ADDR:
        if (!s_need_frame) wasm_die("stack address without frame");
        local_get(s_frame_local);
        if (n->imm) { i32_const((int32_t)n->imm); w8(0x6A); } /* i32.add */
        w8(W_I64_EXTEND_I32_U); set_node(id);
        break;
    case OP_GLOB_ADDR:
        i64_const((int64_t)(WASM_DATA_BASE + (uint32_t)n->imm)); set_node(id);
        break;
    case OP_STR_ADDR:
        i64_const((int64_t)(align16(WASM_DATA_BASE + g_cf.data_used) + (uint32_t)n->imm));
        set_node(id);
        break;
    case OP_CORE_ADDR: {
        int cid;
        if (n->aux == 1)
            wasm_die("function pointers to externs are not supported in the Wasm backend yet");
        cid = n->imm;
        if (cid < 0 || cid >= (int)g_cf.core_count) wasm_die("bad core address");
        if (s_core_slot[cid] < 0) wasm_die("address of an undefined core");
        i64_const((int64_t)s_core_slot[cid] + 1);   /* 0 stays NULL */
        set_node(id);
        break;
    }

    /* Memory */
    case OP_MEM_LD: {
        uint8_t mk = MEM_AUX_KIND(n->aux);
        uint8_t scale = MEM_AUX_SCALE(n->aux);
        (void)scale;
        emit_addr(n);
        switch (mk) {
        case MEM_I8:  w8(W_I64_LOAD8_S);  break;
        case MEM_U8:  w8(W_I64_LOAD8_U);  break;
        case MEM_I16: w8(W_I64_LOAD16_S); break;
        case MEM_U16: w8(W_I64_LOAD16_U); break;
        case MEM_I32: w8(W_I64_LOAD32_S); break;
        case MEM_U32: w8(W_I64_LOAD32_U); break;
        case MEM_I64: w8(W_I64_LOAD);     break;
        case MEM_F32: w8(W_F32_LOAD);     break;
        case MEM_F64: w8(W_F64_LOAD);     break;
        default: wasm_die("bad memory load kind");
        }
        wuleb(0); /* align: byte-aligned, safe for any C pointer */
        wuleb(0); /* offset: folded into the computed address */
        set_node(id);
        break;
    }
    case OP_MEM_ST: {
        uint8_t mk = MEM_AUX_KIND(n->aux);
        emit_addr(n);
        get_wire(n->in2);
        switch (mk) {
        case MEM_I8: case MEM_U8:   w8(W_I64_STORE8);  break;
        case MEM_I16: case MEM_U16: w8(W_I64_STORE16); break;
        case MEM_I32: case MEM_U32: w8(W_I64_STORE32); break;
        case MEM_I64: w8(W_I64_STORE); break;
        case MEM_F32: w8(W_F32_STORE); break;
        case MEM_F64: w8(W_F64_STORE); break;
        default: wasm_die("bad memory store kind");
        }
        wuleb(0); /* align */
        wuleb(0); /* offset */
        break;
    }

    case OP_FFLOP_RD:
        local_get(s_flop_local[n->imm]);
        set_node(id);
        break;
    case OP_FFLOP_WR:
        get_wire(n->in0);
        local_set(s_flop_local[n->imm]);
        break;

    case OP_ARG:
        if (s_npargs >= MAX_CALL_ARGS) wasm_die("too many arguments");
        s_pargs[s_npargs++] = n->in0;
        break;
    case OP_CORE_CALL:   emit_call(n); break;
    case OP_CALL_IND:    emit_call(n); break;
    case OP_EXTERN_CALL: emit_call(n); break;
    case OP_CORE_TAIL: emit_call(n); break;   /* emit_call emits return_call */
    case OP_RET:
        if (n->in0 != WIRE_NONE) { get_wire(n->in0); restore_frame(); w8(W_RETURN); }
        else { restore_frame(); w8(W_RETURN); }
        break;

    case OP_LABEL: break;
    case OP_JMP: wasm_die("internal: JMP in value emitter");
    case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
        wasm_die("internal: branch in value emitter");
    case OP_BREAKPOINT:
        /* The trap used by --overflow-checks and the checked frontend. */
        w8(W_UNREACHABLE);
        break;

    default:
        cf_die(0, "wasm: unsupported op %u", (unsigned)op);
    }
}

static int is_terminator(uint8_t op) {
    return op == OP_JMP || op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
           op == OP_BR_CMP_IMM || op == OP_BR_FCMP || op == OP_RET || op == OP_CORE_TAIL;
}

static void build_bbs(uint32_t start, uint32_t end) {
    uint32_t i;
    int open = 0, has_code = 0;
    uint32_t cur = 0;
    s_nbb = 0;
    memset(s_lbl_bb, 0, g_cf.label_count * sizeof(*s_lbl_bb));
    for (i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            if (open && has_code) { s_bb_end[cur] = i; open = 0; }
            if (!open) {
                if (s_nbb >= MAX_NODES) wasm_die("too many basic blocks");
                cur = s_nbb++;
                s_bb_start[cur] = i;
                s_bb_end[cur] = i;
                open = 1; has_code = 0;
            }
            if (n->imm >= 0 && n->imm < MAX_LABELS) s_lbl_bb[n->imm] = cur;
            continue;
        }
        if (!open) {
            if (s_nbb >= MAX_NODES) wasm_die("too many basic blocks");
            cur = s_nbb++;
            s_bb_start[cur] = i;
            s_bb_end[cur] = i;
            open = 1; has_code = 0;
        }
        has_code = 1;
        s_node_bb[i] = cur;
        if (is_terminator(n->op)) {
            s_bb_end[cur] = i + 1;
            open = 0;
            has_code = 0;
        }
    }
    if (open) s_bb_end[cur] = end;
}

static void emit_bb(uint32_t bb);

static void emit_branch_node(const Node *n, uint32_t bb) {
    uint32_t next = (bb + 1 < s_nbb) ? bb + 1 : 0;
    if (n->op == OP_JMP) {
        if (n->imm < 0 || n->imm >= MAX_LABELS) wasm_die("bad jump label");
        emit_jump(bb, s_lbl_bb[n->imm]);
        return;
    }
    if (n->op == OP_BRZ)
        emit_branch(bb, s_lbl_bb[n->imm], next, 0, n->in0, 0, 0, 0);
    else if (n->op == OP_BRNZ)
        emit_branch(bb, s_lbl_bb[n->imm], next, 1, n->in0, 0, 0, 0);
    else if (n->op == OP_BR_CMP)
        emit_branch(bb, s_lbl_bb[n->imm], next, 2, n->in0, n->in1, 0, n->aux);
    else if (n->op == OP_BR_CMP_IMM)
        emit_branch(bb, s_lbl_bb[n->imm], next, 3, n->in0, 0, (int32_t)(uint16_t)n->next, n->aux);
    else
        emit_branch(bb, s_lbl_bb[n->imm], next, 4, n->in0, n->in1, 0, n->aux);
}

static void emit_bb(uint32_t bb) {
    uint32_t i;
    int term = 0;
    for (i = s_bb_start[bb]; i < s_bb_end[bb]; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_LABEL) continue;
        if (is_terminator(n->op)) {
            if (n->op == OP_RET || n->op == OP_CORE_TAIL) {
                emit_value_node(n);
            } else {
                emit_branch_node(n, bb);
            }
            term = 1;
            break;
        }
        emit_value_node(n);
    }
    if (!term) {
        uint32_t next = (bb + 1 < s_nbb) ? bb + 1 : 0;
        emit_jump(bb, next);
    }
}


static void analyze_bbs(void) {
    uint32_t b;
    for (b = 0; b < s_nbb; b++) {
        uint32_t i, last = 0xFFFFFFFFu;
        Node *n = NULL;
        int32_t next = (b + 1 < s_nbb) ? (int32_t)(b + 1) : -1;
        s_nsucc[b] = 0; s_term[b] = 0; s_term_node[b] = -1; s_cond_node[b] = -1;
        s_succ[b][0] = next; s_succ[b][1] = -1;
        for (i = s_bb_start[b]; i < s_bb_end[b]; i++) {
            if ((g_cf.nodes[i].flags & FLAG_DEAD) || g_cf.nodes[i].op == OP_LABEL) continue;
            last = i;
        }
        if (last == 0xFFFFFFFFu) { s_nsucc[b] = 0; continue; }
        n = &g_cf.nodes[last];
        s_term_node[b] = (int32_t)last;
        if (n->op == OP_JMP) {
            s_term[b] = 1; s_nsucc[b] = 1;
            s_succ[b][0] = (int32_t)s_lbl_bb[n->imm];
        } else if (n->op == OP_RET || n->op == OP_CORE_TAIL) {
            s_term[b] = 3; s_nsucc[b] = 0;
        } else if (n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP ||
                   n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
            s_term[b] = 2; s_nsucc[b] = 2;
            s_succ[b][0] = (int32_t)s_lbl_bb[n->imm];
            s_succ[b][1] = next;
            s_cond_node[b] = (int32_t)last;
        } else {
            s_term[b] = 0; s_nsucc[b] = 1;
            s_succ[b][0] = next;
            s_term_node[b] = -1;                    /* fallthrough: emit all nodes */
        }
    }
}

static void emit_bb_body(uint32_t bb) {
    uint32_t i;
    int32_t stop = s_term_node[bb];
    for (i = s_bb_start[bb]; i < s_bb_end[bb]; i++) {
        if ((int32_t)i == stop) {
            if (g_cf.nodes[i].op == OP_CORE_TAIL)
                emit_value_node(&g_cf.nodes[i]);    /* call + return */
            break;
        }
        if ((g_cf.nodes[i].flags & FLAG_DEAD) || g_cf.nodes[i].op == OP_LABEL) continue;
        emit_value_node(&g_cf.nodes[i]);
    }
}

static void emit_cond_i32(const Node *n) {
    switch (n->op) {
    case OP_BRZ:
        get_wire(n->in0); w8(W_I64_EQZ); break;
    case OP_BRNZ:
        get_wire(n->in0); i64_const(0); w8(W_I64_NE); break;
    case OP_BR_CMP:
        get_wire(n->in0); get_wire(n->in1); w8(cc_cmp_op(n->aux)); break;
    case OP_BR_CMP_IMM:
        get_wire(n->in0); i64_const((int64_t)(uint16_t)n->next); w8(cc_cmp_op(n->aux)); break;
    case OP_BR_FCMP: {
        int f32 = (g_cf.nodes[n->in0].flags & FLAG_F32) != 0;
        get_wire(n->in0); get_wire(n->in1); w8(fcmp_op(n->aux, f32)); break;
    }
    default: w8(W_I32_CONST); wuleb(0); break;
    }
}

static void emit_ret_node(const Node *n) {
    if (n->in0 != WIRE_NONE) get_wire(n->in0);
    restore_frame();
    w8(W_RETURN);
}

/* Pattern: one natural loop whose header condition picks either a linear body
 * chain that back-edges to the header, or a returning exit. Emits
 *   loop
 *     <header>; if (cond) { <body>; br 1 } else { <exit>; return }
 *   end
 * Returns 1 on success; otherwise the caller uses the generic dispatcher. */
static int emit_simple_loop(void) {
    uint32_t H;
    if (s_nbb < 3) return 0;
    for (H = 0; H < s_nbb; H++) {
        int32_t s0, s1, body_entry, exit_bb, T = -1;
        uint32_t chain[MAX_NODES], nchain = 0;
        uint32_t k;
        int32_t cur;
        int swapped, body_first;
        if (s_term[H] != 2) continue;
        s0 = s_succ[H][0]; s1 = s_succ[H][1];
        if (s0 < 0 || s1 < 0 || s0 == s1) continue;

        for (swapped = 0; swapped < 2; swapped++) {
            body_entry = swapped ? s1 : s0;
            exit_bb    = swapped ? s0 : s1;
            T = -1; nchain = 0; cur = body_entry;
            while (cur >= 0) {
                if ((uint32_t)cur == H) break;                 /* direct back edge */
                if (cur == exit_bb) { nchain = 0; break; }     /* path hit the exit */
                if ((uint32_t)cur >= s_nbb || nchain >= MAX_NODES) { nchain = 0; break; }
                if (s_term[cur] == 3) { nchain = 0; break; }   /* body returns */
                if (s_term[cur] == 2) { nchain = 0; break; }   /* nested branch */
                chain[nchain++] = (uint32_t)cur;
                if (s_succ[cur][0] == (int32_t)H) { T = cur; break; }
                if (s_nsucc[cur] != 1) { nchain = 0; break; }
                cur = s_succ[cur][0];
            }
            if (T < 0 || nchain == 0) continue;
            if (s_term[(uint32_t)T] != 1) continue;            /* must jmp back */
            body_first = (s0 == body_entry);
            if (exit_bb < 0 || (uint32_t)exit_bb >= s_nbb) continue;
            if (s_term[exit_bb] != 3) continue;                /* exit must return */
            /* Prefix blocks must be a linear chain before H. */
            {
                int ok = 1;
                for (k = 0; k < H; k++) {
                    if ((int32_t)k == exit_bb) { ok = 0; break; }
                    if ((int32_t)k == body_entry) { ok = 0; break; }
                    if (s_term[k] == 2 || s_term[k] == 3) { ok = 0; break; }
                    if (s_succ[k][0] != (int32_t)(k + 1)) { ok = 0; break; }
                    { uint32_t j; for (j = 0; j < nchain; j++) if (chain[j] == k) { ok = 0; break; } }
                    if (!ok) break;
                }
                /* Every block must be prefix, header, body, or exit. */
                for (k = H + 1; k < s_nbb && ok; k++) {
                    uint32_t j; int found = ((int32_t)k == exit_bb);
                    for (j = 0; j < nchain; j++) if (chain[j] == k) found = 1;
                    if (!found) ok = 0;
                }
                if (!ok) continue;
            }

            /* Emit. */
            for (k = 0; k < H; k++) emit_bb_body(k);
            w8(W_LOOP); w8(WT_EMPTY);
            emit_bb_body(H);
            emit_cond_i32(&g_cf.nodes[s_cond_node[H]]);
            w8(W_IF); w8(WT_EMPTY);
            if (body_first) {
                for (k = 0; k < nchain; k++) emit_bb_body(chain[k]);
                w8(W_BR); wuleb(1);                             /* loop */
                w8(W_ELSE);
                emit_bb_body((uint32_t)exit_bb);
                emit_ret_node(&g_cf.nodes[s_term_node[exit_bb]]);
            } else {
                emit_bb_body((uint32_t)exit_bb);
                if (g_cf.nodes[s_term_node[exit_bb]].op == OP_RET)
                    emit_ret_node(&g_cf.nodes[s_term_node[exit_bb]]);
                w8(W_ELSE);
                for (k = 0; k < nchain; k++) emit_bb_body(chain[k]);
                w8(W_BR); wuleb(1);                             /* loop */
            }
            w8(W_END);                                          /* if */
            w8(W_END);                                          /* loop */
            w8(W_UNREACHABLE);
            return 1;
        }
    }
    return 0;
}


/* ============================================================================
 * General structured-control-flow emitter (Stackifier-style)
 *
 * Reducible CFGs only: forward edges form a DAG, every back edge targets a
 * dominator. Blocks are topologically ordered with loop bodies kept
 * contiguous; each loop gets a `loop` scope, each non-fallthrough forward
 * target gets a `block` scope ending at that block, and back edges branch to
 * the loop. If anything is irreducible/unsupported we restore the output and
 * let the generic dispatcher handle it.
 * ========================================================================== */
#define MAX_WBB     2048
#define MAX_WLOOP   128
#define MAX_WPRED   8

static uint8_t  s_wreach[MAX_WBB];
static int      s_wpost[MAX_WBB], s_wpost_n;
static int      s_wrpo[MAX_WBB], s_wrpo_n, s_wrpo_idx[MAX_WBB];
static int      s_widom[MAX_WBB];
static int      s_wpred[MAX_WBB][MAX_WPRED], s_wnpred[MAX_WBB];
static int      s_wloop_hdr[MAX_WLOOP], s_wloop_parent[MAX_WLOOP], s_wloop_depth[MAX_WLOOP];
static uint64_t s_wloop_bits[MAX_WLOOP][MAX_WBB / 64];
static int      s_wnloop;
static int      s_worder[MAX_WBB], s_wpos[MAX_WBB];
static int      s_wneed_block[MAX_WBB], s_wblock_start[MAX_WBB];
static int      s_wloop_start[MAX_WLOOP], s_wloop_end[MAX_WLOOP];
static int      s_windeg[MAX_WBB];
static int      s_wordered;
static int      s_wactive[MAX_WLOOP], s_wnactive;

enum { WSC_LOOP = 1, WSC_BLOCK = 2, WSC_IF = 3 };
typedef struct { uint8_t kind; int32_t id; int32_t end; } WScope;
static WScope s_wscopes[MAX_WBB * 2];
static int    s_wnscope;
static uint8_t s_wloop_open[MAX_WLOOP];
static uint8_t s_wscope_open[MAX_WBB];

static int w_in_loop(int l, int b) {
    return (s_wloop_bits[l][b >> 6] >> (b & 63)) & 1u;
}
static int w_loop_of_header(int h) {
    int l;
    for (l = 0; l < s_wnloop; l++) if (s_wloop_hdr[l] == h) return l;
    return -1;
}
static int w_is_loop_header(int b) { return w_loop_of_header(b) >= 0; }

static int w_dominates(int a, int b) {
    int x = b, guard = 0;
    while (x >= 0 && guard++ < MAX_WBB * 4) {
        if (x == a) return 1;
        if (s_widom[x] == x || s_widom[x] < 0) break;
        x = s_widom[x];
    }
    return 0;
}
static int w_back_edge(int u, int v) {
    return v >= 0 && v < (int)s_nbb && w_dominates(v, u);
}
static int w_intersect(int a, int b) {
    int guard = 0;
    while (a != b && guard++ < MAX_WBB * 4) {
        while (s_wrpo_idx[a] > s_wrpo_idx[b]) a = s_widom[a];
        while (s_wrpo_idx[b] > s_wrpo_idx[a]) b = s_widom[b];
    }
    return a;
}

static void w_rpo_dfs(int b) {
    int k;
    if (b < 0 || b >= (int)s_nbb || s_wreach[b]) return;
    s_wreach[b] = 1;
    for (k = 0; k < (int)s_nsucc[b]; k++) w_rpo_dfs(s_succ[b][k]);
    s_wpost[s_wpost_n++] = b;
}

static int w_innermost_loop(int b) {
    int l, best = -1, bd = -1;
    for (l = 0; l < s_wnloop; l++) {
        if (w_in_loop(l, b) && s_wloop_depth[l] > bd) { bd = s_wloop_depth[l]; best = l; }
    }
    return best;
}

static int w_emit_br_scope(uint8_t kind, int id) {
    int i;
    for (i = s_wnscope - 1; i >= 0; i--) {
        if (s_wscopes[i].kind == kind && s_wscopes[i].id == id) {
            w8(W_BR); wuleb((uint32_t)(s_wnscope - 1 - i));
            return 1;
        }
    }
    return 0;
}

/* Emit a branch to target t, or nothing if t is the next block. */
static int w_emit_target(int cur_bb, int cur_pos, int t) {
    if (t < 0 || t >= (int)s_nbb) return 0;
    if (s_wpos[t] == cur_pos + 1) return 1;              /* fall through */
    if (w_back_edge(cur_bb, t) && w_is_loop_header(t))
        return w_emit_br_scope(WSC_LOOP, t);
    return w_emit_br_scope(WSC_BLOCK, t);
}

static const char *s_wfail = "";
#define WFAIL(m) do { s_wfail = (m); goto done; } while (0)

static int w_try_structured(void) {
    uint32_t save = s_cur_len;
    int i, k, l, b;
    int nreach = 0;
    int ok = 0;

    if (s_nbb > MAX_WBB) return 0;
    for (i = 0; i < (int)s_nbb; i++) { s_wreach[i] = 0; s_widom[i] = -1; s_wnpred[i] = 0; s_wpos[i] = -1; s_wneed_block[i] = 0; s_wblock_start[i] = -1; s_wloop_start[i] = -1; s_wloop_end[i] = -1; s_wscope_open[i] = 0; }
    for (l = 0; l < MAX_WLOOP; l++) { s_wloop_hdr[l] = -1; s_wloop_parent[l] = -1; s_wloop_depth[l] = 0; memset(s_wloop_bits[l], 0, sizeof(s_wloop_bits[l])); }
    s_wnloop = 0; s_wnscope = 0; s_wordered = 0;
    for (l = 0; l < MAX_WLOOP; l++) s_wloop_open[l] = 0;

    /* reachable set + reverse postorder */
    s_wpost_n = 0;
    w_rpo_dfs(0);
    s_wrpo_n = 0;
    for (i = s_wpost_n - 1; i >= 0; i--) {
        s_wrpo[s_wrpo_n] = s_wpost[i];
        s_wrpo_idx[s_wpost[i]] = s_wrpo_n;
        s_wrpo_n++;
    }
    nreach = s_wrpo_n;
    if (nreach == 0 || s_wrpo[0] != 0) WFAIL("entry not rpo0");

    /* predecessors */
    for (i = 0; i < (int)s_nbb; i++) {
        if (!s_wreach[i]) continue;
        for (k = 0; k < (int)s_nsucc[i]; k++) {
            int t = s_succ[i][k];
            if (t < 0 || t >= (int)s_nbb || !s_wreach[t]) continue;
            if (s_wnpred[t] >= MAX_WPRED) WFAIL("too many preds");
            s_wpred[t][s_wnpred[t]++] = i;
        }
    }

    /* dominators (Cooper/Harvey/Kennedy) */
    s_widom[0] = 0;
    {
        int changed = 1, guard = 0;
        while (changed && guard++ < 1000) {
            changed = 0;
            for (i = 1; i < s_wrpo_n; i++) {
                int bb = s_wrpo[i], new_idom = -1;
                for (k = 0; k < s_wnpred[bb]; k++) {
                    int p = s_wpred[bb][k];
                    if (s_widom[p] < 0) continue;
                    new_idom = (new_idom < 0) ? p : w_intersect(p, new_idom);
                }
                if (new_idom >= 0 && s_widom[bb] != new_idom) { s_widom[bb] = new_idom; changed = 1; }
            }
        }
        for (i = 1; i < s_wrpo_n; i++) if (s_widom[s_wrpo[i]] < 0) WFAIL("no idom");
    }

    /* natural loops from back edges */
    for (i = 0; i < s_wrpo_n; i++) {
        int u = s_wrpo[i];
        for (k = 0; k < (int)s_nsucc[u]; k++) {
            int v = s_succ[u][k];
            if (v < 0 || v >= (int)s_nbb || !s_wreach[v]) continue;
            if (!w_dominates(v, u)) continue;           /* forward edge */
            l = w_loop_of_header(v);
            if (l < 0) {
                if (s_wnloop >= MAX_WLOOP) WFAIL("too many loops");
                l = s_wnloop++;
                s_wloop_hdr[l] = v;
                s_wloop_bits[l][v >> 6] |= 1ull << (v & 63);
            }
            s_wloop_bits[l][u >> 6] |= 1ull << (u & 63);
        }
    }
    /* backward closure of each loop body */
    for (l = 0; l < s_wnloop; l++) {
        int changed = 1, guard = 0;
        while (changed && guard++ < 1000) {
            changed = 0;
            for (b = 0; b < (int)s_nbb; b++) {
                if (!w_in_loop(l, b)) continue;
                if (b == s_wloop_hdr[l]) continue;      /* header entry is not loop-internal */
                for (k = 0; k < s_wnpred[b]; k++) {
                    int p = s_wpred[b][k];
                    if (p == s_wloop_hdr[l] || w_in_loop(l, p)) continue;
                    s_wloop_bits[l][p >> 6] |= 1ull << (p & 63);
                    changed = 1;
                }
            }
        }
    }
    /* Every loop member must be dominated by its header (reducible CFG),
     * otherwise the natural-loop closure over-approximated and we bail out. */
    for (l = 0; l < s_wnloop; l++) {
        for (b = 0; b < (int)s_nbb; b++) {
            if (!w_in_loop(l, b)) continue;
            if (!w_dominates(s_wloop_hdr[l], b)) WFAIL("irreducible loop");
        }
    }
    /* loop parent: innermost containing loop (smallest member count) */
    {
        int sz[MAX_WLOOP];
        for (l = 0; l < s_wnloop; l++) {
            int c2 = 0;
            for (b = 0; b < (int)s_nbb; b++) if (w_in_loop(l, b)) c2++;
            sz[l] = c2;
        }
        for (l = 0; l < s_wnloop; l++) {
            int h = s_wloop_hdr[l], best = -1, m;
            for (m = 0; m < s_wnloop; m++) {
                if (m == l) continue;
                if (!w_in_loop(m, h)) continue;
                if (best < 0 || sz[m] < sz[best]) best = m;
            }
            s_wloop_parent[l] = best;
        }
    }
    for (l = 0; l < s_wnloop; l++) {
        int d = 0, p = s_wloop_parent[l], guard = 0;
        while (p >= 0 && guard++ < MAX_WLOOP) { d++; p = s_wloop_parent[p]; }
        s_wloop_depth[l] = d;
    }

    /* forward-edge indegrees; the forward graph must be acyclic */
    for (i = 0; i < (int)s_nbb; i++) s_windeg[i] = 0;
    for (i = 0; i < s_wrpo_n; i++) {
        int u = s_wrpo[i];
        for (k = 0; k < (int)s_nsucc[u]; k++) {
            int v = s_succ[u][k];
            if (v < 0 || v >= (int)s_nbb || !s_wreach[v]) continue;
            if (w_back_edge(u, v)) continue;
            s_windeg[v]++;
        }
    }
    {
        int guard = 0;
        s_wnactive = 0;
        while (s_wordered < nreach) {
            int pick = -1, b2;
            if (guard++ > (int)s_nbb * 4) WFAIL("order guard");
            /* Pop any completed active loops. */
            while (s_wnactive > 0) {
                int l2 = s_wactive[s_wnactive - 1], done = 1;
                for (b2 = 0; b2 < (int)s_nbb; b2++)
                    if (w_in_loop(l2, b2) && s_wpos[b2] < 0) { done = 0; break; }
                if (!done) break;
                s_wnactive--;
            }
            for (b2 = 0; b2 < (int)s_nbb; b2++) {
                if (!s_wreach[b2] || s_wpos[b2] >= 0 || s_windeg[b2] != 0) continue;
                if (s_wnactive > 0 &&
                    !w_in_loop(s_wactive[s_wnactive - 1], b2)) continue;
                pick = b2;
                break;
            }
            if (pick < 0) WFAIL("no pick");
            {
                int l2 = w_loop_of_header(pick);
                if (l2 >= 0 && (s_wnactive == 0 || s_wactive[s_wnactive - 1] != l2)) {
                    int a;
                    for (a = 0; a < s_wnactive; a++) if (s_wactive[a] == l2) break;
                    if (a < s_wnactive) WFAIL("loop already active");
                    if (s_wnactive >= MAX_WLOOP) WFAIL("active stack full");
                    s_wactive[s_wnactive++] = l2;
                }
            }
            s_wpos[pick] = s_wordered;
            s_worder[s_wordered++] = pick;
            for (k = 0; k < (int)s_nsucc[pick]; k++) {
                int t = s_succ[pick][k];
                if (t < 0 || t >= (int)s_nbb || !s_wreach[t]) continue;
                if (w_back_edge(pick, t)) continue;
                if (s_windeg[t] > 0) s_windeg[t]--;
            }
        }
        /* pop the rest */
        while (s_wnactive > 0) s_wnactive--;
    }
    if (s_wordered != nreach) WFAIL("order incomplete");

    /* loop ranges */
    for (l = 0; l < s_wnloop; l++) {
        int st = s_wpos[s_wloop_hdr[l]], en = st + 1;
        if (st < 0) WFAIL("loop hdr unplaced");
        for (b = 0; b < (int)s_nbb; b++) if (w_in_loop(l, b)) {
            if (s_wpos[b] < 0) WFAIL("loop block unplaced");
            if (s_wpos[b] < st) WFAIL("loop block before hdr");
            if (s_wpos[b] + 1 > en) en = s_wpos[b] + 1;
        }
        for (i = st; i < en; i++) if (!w_in_loop(l, s_worder[i])) WFAIL("loop range not contiguous");
        s_wloop_start[l] = st; s_wloop_end[l] = en;
    }

    /* block scopes for non-fallthrough forward targets */
    for (i = 0; i < s_wordered; i++) {
        int u = s_worder[i];
        for (k = 0; k < (int)s_nsucc[u]; k++) {
            int t = s_succ[u][k], st, li;
            if (t < 0 || t >= (int)s_nbb || !s_wreach[t]) continue;
            if (w_back_edge(u, t)) continue;
            if (s_wpos[t] == i + 1) continue;
            li = w_loop_of_header(t);
            if (li >= 0) {
                int par = s_wloop_parent[li];
                st = par >= 0 ? s_wpos[s_wloop_hdr[par]] : 0;
            } else {
                int inner = w_innermost_loop(t);
                st = inner >= 0 ? s_wpos[s_wloop_hdr[inner]] : 0;
            }
            if (st < 0 || st > i) WFAIL("block start bad");
            if (s_wneed_block[t] && s_wblock_start[t] != st) WFAIL("block start conflict");
            s_wneed_block[t] = 1; s_wblock_start[t] = st;
        }
    }

    /* render */
    s_wnscope = 0;
    for (i = 0; i < s_wordered; i++) {
        int u = s_worder[i];
        int pos = i;
        /* close scopes ending here */
        while (s_wnscope > 0 && s_wscopes[s_wnscope - 1].end == pos) {
            w8(W_END); s_wnscope--;
        }
        if (s_wnscope > 0 && s_wscopes[s_wnscope - 1].end < pos) goto render_fail;
        /* open loops starting here, outermost (longest range) first */
        for (;;) {
            int best = -1, best_end = -1;
            for (l = 0; l < s_wnloop; l++) {
                if (s_wloop_start[l] != pos || s_wloop_open[l]) continue;
                if (s_wloop_end[l] > best_end) { best_end = s_wloop_end[l]; best = l; }
            }
            if (best < 0) break;
            if (best_end > s_wordered) goto render_fail;
            w8(W_LOOP); w8(WT_EMPTY);
            s_wscopes[s_wnscope].kind = WSC_LOOP;
            s_wscopes[s_wnscope].id = s_wloop_hdr[best];
            s_wscopes[s_wnscope].end = best_end;
            s_wnscope++;
            s_wloop_open[best] = 1;
        }
        /* open block scopes starting here (outermost end first) */
        for (;;) {
            int best = -1, best_end = -1;
            for (b = 0; b < (int)s_nbb; b++) {
                if (!s_wneed_block[b] || s_wblock_start[b] != pos) continue;
                if (s_wpos[b] <= pos) continue;
                if (s_wscope_open[b]) continue;
                if (s_wpos[b] > best_end) { best_end = s_wpos[b]; best = b; }
            }
            if (best < 0) break;
            w8(W_BLOCK); w8(WT_EMPTY);
            s_wscopes[s_wnscope].kind = WSC_BLOCK;
            s_wscopes[s_wnscope].id = best;
            s_wscopes[s_wnscope].end = s_wpos[best];
            s_wnscope++;
            s_wscope_open[best] = 1;
        }

        emit_bb_body(u);
        /* terminator */
        {
            int tn = s_term_node[u];
            Node *t = (tn >= 0) ? &g_cf.nodes[tn] : NULL;
            if (t == NULL) {
                /* fallthrough */
                if (s_nsucc[u] == 0) goto render_fail;
                if (!w_emit_target(u, pos, s_succ[u][0])) goto render_fail;
            } else if (t->op == OP_CORE_TAIL) {
                /* emit_bb_body already emitted the call + return */
            } else if (t->op == OP_RET) {
                emit_ret_node(t);
            } else if (t->op == OP_JMP) {
                if (!w_emit_target(u, pos, s_succ[u][0])) goto render_fail;
            } else if (t->op == OP_BRZ || t->op == OP_BRNZ || t->op == OP_BR_CMP ||
                       t->op == OP_BR_CMP_IMM || t->op == OP_BR_FCMP) {
                emit_cond_i32(t);
                w8(W_IF); w8(WT_EMPTY);
                s_wscopes[s_wnscope].kind = WSC_IF;
                s_wscopes[s_wnscope].id = -1;
                s_wscopes[s_wnscope].end = 0;
                s_wnscope++;
                if (!w_emit_target(u, pos, s_succ[u][0])) goto render_fail;
                w8(W_ELSE);
                if (!w_emit_target(u, pos, s_succ[u][1])) goto render_fail;
                w8(W_END);
                s_wnscope--;
            } else {
                if (s_nsucc[u] == 0) goto render_fail;
                if (!w_emit_target(u, pos, s_succ[u][0])) goto render_fail;
            }
        }
    }
    while (s_wnscope > 0) {
        if (s_wscopes[s_wnscope - 1].end > s_wordered) goto render_fail;
        w8(W_END); s_wnscope--;
    }
    w8(W_UNREACHABLE);
    ok = 1;
    goto done;

render_fail:
    s_cur_len = save;
    ok = 0;
done:
    return ok;
}

/* Emit the block dispatcher and all BB bodies. */
static void emit_dispatch(void) {
    uint32_t k;
    if (s_nbb == 0) { w8(W_UNREACHABLE); return; }
    if (s_nbb >= 2 && s_nbb <= 6) {
        /* Small state machines are cheaper with structured ifs than br_table;
         * the BB code is one level inside the loop, so br $L has depth 1. */
        i32_const(0); local_set(s_state_local);
        w8(W_LOOP); w8(WT_EMPTY);
        for (k = 0; k < s_nbb; k++) {
            local_get(s_state_local); i32_const((int32_t)k); w8(W_I32_EQ);
            w8(W_IF); w8(WT_EMPTY);
            s_br_depth = 1;
            emit_bb(k);
            w8(W_END);
        }
        w8(W_END);
        w8(W_UNREACHABLE);
        return;
    }
    if (s_nbb == 1) {
        /* Straight-line function: skip the FSM entirely (and let V8 inline). */
        uint32_t i;
        int can_inline = 1;
        for (i = s_bb_start[0]; i < s_bb_end[0]; i++) {
            uint8_t op = g_cf.nodes[i].op;
            if (op == OP_LABEL) continue;
            if (op == OP_JMP || op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
                op == OP_BR_CMP_IMM || op == OP_BR_FCMP) { can_inline = 0; break; }
        }
        if (can_inline) {
            emit_bb(0);
            return;
        }
    }
    i32_const(0);
    local_set(s_state_local);
    w8(W_LOOP); w8(WT_EMPTY);
    for (k = 0; k < s_nbb; k++) { w8(W_BLOCK); w8(WT_EMPTY); }
    local_get(s_state_local);
    w8(W_BR_TABLE);
    wuleb(s_nbb);
    for (k = 0; k < s_nbb; k++) wuleb(s_nbb - 1u - k);
    wuleb(s_nbb - 1u);
    /* Each br_table target jumps to the end of its block, so emit the block
     * ends first (innermost to outermost), then that BB's code, then loop. */
    for (k = s_nbb; k-- > 0; ) {
        w8(W_END);
        s_br_depth = k;
        emit_bb(k);
    }
    w8(W_END);
    w8(W_UNREACHABLE);
}

static int wasm_value_op(uint8_t op) {
    switch (op) {
    case OP_LABEL: case OP_JMP: case OP_BRZ: case OP_BRNZ: case OP_BR_CMP:
    case OP_BR_CMP_IMM: case OP_BR_FCMP: case OP_RET: case OP_CORE_TAIL:
    case OP_ARG: case OP_FFLOP_WR: case OP_MEM_ST: case OP_NOP: case OP_COMPILER_BARRIER:
        return 0;
    default:
        return 1;
    }
}
static int slot_alloc(uint8_t t, int *freel, int *nfree, int *used) {
    (void)t;
    if (*nfree) return freel[--(*nfree)];
    return (*used)++;
}
static void slot_free(uint8_t t, int slot, int *freel, int *nfree) {
    (void)t;
    if (slot >= 0) freel[(*nfree)++] = slot;
}

static int32_t w_type_intern(uint8_t np, const uint8_t *params, uint8_t ret) {
    uint32_t i;
    for (i = 0; i < s_nwtypes; i++) {
        WSig *t = &s_wtypes[i];
        if (t->np != np || t->ret != ret) continue;
        if (np && memcmp(t->params, params, np) != 0) continue;
        return (int32_t)i;
    }
    if (s_nwtypes >= MAX_WTYPE) wasm_die("too many wasm function types");
    s_wtypes[s_nwtypes].np = np;
    s_wtypes[s_nwtypes].ret = ret;
    if (np) memcpy(s_wtypes[s_nwtypes].params, params, np);
    return (int32_t)s_nwtypes++;
}

/* Recover a call signature from the OP_ARG nodes emitted immediately before
 * it (source order) and a return type. Shared by call_indirect and host
 * imports, which both need an exact wasm function type. */
static int32_t w_call_sig_ret(const IPCore *core, uint32_t idx, uint8_t ret) {
    const Node *cn = &g_cf.nodes[idx];
    int nargs = cn->aux;
    uint8_t ps[MAX_CALL_ARGS];
    int k;
    if (idx < core->start_node + (uint32_t)nargs) return -1;
    for (k = 0; k < nargs; k++) {
        const Node *a = &g_cf.nodes[idx - (uint32_t)nargs + (uint32_t)k];
        uint8_t f;
        if (a->op != OP_ARG) return -1;
        f = a->flags;
        ps[k] = (f & FLAG_FLOAT) ? ((f & FLAG_F32) ? WT_F32 : WT_F64) : WT_I64;
    }
    return w_type_intern((uint8_t)nargs, ps, ret);
}

/* Indirect calls: the declared return kind is recorded in `imm` by c_synth. */
static int32_t w_call_sig(const IPCore *core, uint32_t idx) {
    uint8_t ret;
    switch (g_cf.nodes[idx].imm) {
    case 0:  ret = WT_EMPTY; break;
    case 2:  ret = WT_F64;   break;
    case 3:  ret = WT_F32;   break;
    default: ret = WT_I64;   break;
    }
    return w_call_sig_ret(core, idx, ret);
}

static int32_t w_import_intern(const char *name, int32_t type) {
    int i;
    for (i = 0; i < s_nwimports; i++)
        if (s_wimports[i].type == type && strcmp(s_wimports[i].name, name) == 0)
            return i;
    if (s_nwimports >= MAX_WIMPORT) wasm_die("too many host imports");
    strncpy(s_wimports[s_nwimports].name, name, sizeof(s_wimports[0].name) - 1);
    s_wimports[s_nwimports].name[sizeof(s_wimports[0].name) - 1] = '\0';
    s_wimports[s_nwimports].type = type;
    return s_nwimports++;
}

static void emit_function(const IPCore *core, int func_index) {
    uint32_t i;
    int idx;
    uint32_t start = core->start_node, end = core->end_node;
    int nparams = core->num_params;
    (void)func_index;

    set_buf(s_func, WASM_FUNC_SIZE);
    s_cur_core_id = (uint32_t)(core - g_cf.cores);
    s_caller_ret = wasm_ctype(core->ret_type);
    s_nparams = nparams;
    s_need_frame = core->local_mem_bytes > 0;
    s_frame_size = align16(core->local_mem_bytes);
    s_npargs = 0;
    for (i = 0; i < MAX_LOCALS; i++) s_flop_local[i] = -1;
    for (i = 0; i < g_cf.node_count; i++) s_node_local[i] = -1;

    idx = nparams;
    s_state_local = idx++;
    s_frame_local = s_need_frame ? idx++ : -1;
    for (i = 0; i < core->num_locals && i < MAX_LOCALS; i++) {
        s_flop_local[i] = idx++;
    }

    build_bbs(start, end);
    analyze_bbs();

    /* Last-use pool for SSA wires. Loop-carried values are flops, so a raw wire
     * is never live across a back edge. The structured emitter may place basic
     * blocks in a different textual order than the node list, so a slot is only
     * recycled when the definition and its last use are in the same block;
     * otherwise it stays allocated for the whole function. Reusing locals here
     * is what lets V8 keep them in registers. */
    for (i = 0; i < g_cf.node_count; i++) { s_last_use[i] = -1; s_freed_at[i] = -1; }
    for (i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t in[3]; int k;
        in[0] = n->in0; in[1] = n->in1; in[2] = n->in2;
        for (k = 0; k < 3; k++)
            if (in[k] != WIRE_NONE) s_last_use[in[k]] = (int32_t)i;
    }
    s_nfree_i64 = s_nfree_f64 = s_nfree_f32 = 0;
    s_used_i64 = s_used_f64 = s_used_f32 = 0;
    for (i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        uint16_t in[3]; int k;
        s_node_slot[i] = -1;
        if (n->flags & FLAG_DEAD) continue;
        if (wasm_value_op(n->op)) {
            uint8_t t = wasm_nodetype(n);
            int slot;
            if (t == WT_F32) slot = slot_alloc(t, s_free_f32, &s_nfree_f32, &s_used_f32);
            else if (t == WT_F64) slot = slot_alloc(t, s_free_f64, &s_nfree_f64, &s_used_f64);
            else slot = slot_alloc(t, s_free_i64, &s_nfree_i64, &s_used_i64);
            s_node_slot[i] = slot;
            s_node_stype[i] = t;
        }
        in[0] = n->in0; in[1] = n->in1; in[2] = n->in2;
        for (k = 0; k < 3; k++) {
            uint16_t w = in[k];
            if (w == WIRE_NONE || w >= g_cf.node_count) continue;
            if (s_last_use[w] == (int32_t)i && s_freed_at[w] != (int32_t)i) {
                int slot;
                if (s_node_bb[w] != s_node_bb[i]) continue;   /* live across blocks */
                slot = s_node_slot[w];
                if (slot >= 0) {
                    uint8_t t = s_node_stype[w];
                    if (t == WT_F32) slot_free(t, slot, s_free_f32, &s_nfree_f32);
                    else if (t == WT_F64) slot_free(t, slot, s_free_f64, &s_nfree_f64);
                    else slot_free(t, slot, s_free_i64, &s_nfree_i64);
                    s_freed_at[w] = (int32_t)i;
                }
            }
        }
        if (wasm_value_op(n->op) && s_last_use[i] < 0) {
            int slot = s_node_slot[i];
            uint8_t t = s_node_stype[i];
            if (slot >= 0) {
                if (t == WT_F32) slot_free(t, slot, s_free_f32, &s_nfree_f32);
                else if (t == WT_F64) slot_free(t, slot, s_free_f64, &s_nfree_f64);
                else slot_free(t, slot, s_free_i64, &s_nfree_i64);
                s_node_slot[i] = -1;
            }
        }
    }
    s_base_i64 = idx; idx += s_used_i64;
    s_base_f64 = idx; idx += s_used_f64;
    s_base_f32 = idx; idx += s_used_f32;
    for (i = start; i < end; i++) {
        int slot = s_node_slot[i];
        if (slot < 0) { s_node_local[i] = -1; continue; }
        switch (s_node_stype[i]) {
        case WT_F32: s_node_local[i] = s_base_f32 + slot; break;
        case WT_F64: s_node_local[i] = s_base_f64 + slot; break;
        default:     s_node_local[i] = s_base_i64 + slot; break;
        }
    }

    /* Locals declaration: vec of (count=1, type) entries. */
    wuleb((uint32_t)(idx - nparams));
    wuleb(1); w8(WT_I32);                         /* state */
    if (s_need_frame) { wuleb(1); w8(WT_I32); }   /* frame */
    for (i = 0; i < core->num_locals && i < MAX_LOCALS; i++) {
        uint8_t t = WT_I64;
        if (core->slots[i].is_fp) t = core->slots[i].is_f32 ? WT_F32 : WT_F64;
        wuleb(1); w8(t);
    }
    for (i = 0; i < (uint32_t)s_used_i64; i++) { wuleb(1); w8(WT_I64); }
    for (i = 0; i < (uint32_t)s_used_f64; i++) { wuleb(1); w8(WT_F64); }
    for (i = 0; i < (uint32_t)s_used_f32; i++) { wuleb(1); w8(WT_F32); }

    /* Params -> flop slots. */
    for (i = 0; i < (uint32_t)nparams; i++) {
        local_get((int)i);
        local_set(s_flop_local[i]);
    }
    if (s_need_frame) {
        /* The frame occupies [$sp - size, $sp): capture the DECREMENTED stack
         * pointer, not the entry value.  Capturing the entry value made every
         * frame's local memory start at the caller's frame base and poke
         * upward past the top of the shadow stack -- the topmost frame then
         * relied on the page-rounding slack above stack_top and trapped
         * ("memory access out of bounds") once its locals exceeded that
         * slack, ~61 KB here. */
        global_get(0); i32_const((int32_t)s_frame_size); w8(0x6B); /* i32.sub */
        w8(W_LOCAL_TEE); wuleb((uint32_t)s_frame_local);
        global_set(0);
    }

    {
        int path = 0;
        if (emit_simple_loop()) path = 1;
        else if (w_try_structured()) path = 2;
        else { emit_dispatch(); path = 3; }
        if (cf_safe_getenv("CF_WASM_TRACE"))
            fprintf(stderr, "wasm: %-24s bb=%u path=%s%s%s\n", core->name, s_nbb,
                    path == 1 ? "loop" : path == 2 ? "structured" : "fsm",
                    path == 3 ? ": " : "", path == 3 ? s_wfail : "");
    }
    w8(W_END);
}

/* Exported WASI mode flag (enabled via --wasm-wasi or --target=wasm32-wasi). */
int g_wasm_wasi = 0;

static const char *wasm_export_name(const char *core_name) {
    if (core_name && strncmp(core_name, "__cf_py_", 8) == 0 && core_name[8])
        return core_name + 8;
    return core_name;
}

/* ---- module assembly ---- */
void cf_bitstream_emit_wasm(void) {
    uint32_t i, ndef = 0, nfunc;
    int32_t def_ids[MAX_CORES];
    uint32_t str_base, stack_top, pages;
    int has_init;

    for (i = 0; i < g_cf.core_count; i++) {
        s_core_func[i] = -1;
        s_core_slot[i] = -1;
        if (g_cf.cores[i].is_defined) def_ids[ndef++] = (int32_t)i;
    }
    has_init = (g_cf.init_core_id >= 0 && g_cf.cores[g_cf.init_core_id].is_defined);

    str_base = align16(WASM_DATA_BASE + g_cf.data_used);
    stack_top = align16(str_base + g_cf.str_used) + WASM_STACK_SIZE;
    pages = (stack_top + WASM_PAGE - 1u) / WASM_PAGE;
    if (pages == 0) pages = 1;

    s_out = g_cf.jit_buf;
    s_out_len = 0;
    s_out_cap = cf_jit_capacity();   /* not JIT_BUF_SIZE: in library mode
                                      * jit_buf is an advanced cursor */

    /* header */
    o8(0x00); o8(0x61); o8(0x73); o8(0x6D);
    o8(0x01); o8(0x00); o8(0x00); o8(0x00);

    /* Function type table: one entry per core, the start trampoline, every
     * indirect-call signature, and every host-import signature. */
    s_nwtypes = 0;
    for (i = 0; i < ndef; i++) {
        const IPCore *c = &g_cf.cores[def_ids[i]];
        uint8_t ps[MAX_CALL_ARGS];
        uint32_t p, np = c->num_params;
        for (p = 0; p < np; p++) ps[p] = wasm_ctype(g_cf.param_types[c->param_offset + p]);
        s_core_type[i] = w_type_intern((uint8_t)np, ps, wasm_ctype(c->ret_type));
    }
    s_init_type = has_init ? w_type_intern(0, NULL, WT_EMPTY) : -1;

    /* Host imports: extern calls become "env" function imports. Their
     * function indices occupy 0..nimports-1, so defined cores shift by that
     * amount (see s_core_func below). */
    s_nwimports = 0;
    int32_t wasi_exit_fn = -1;
    int32_t wasi_exit_type = -1;
    int32_t start_type = -1;
    int emit_wasi_start = (g_wasm_wasi && g_cf.main_core_id >= 0 && g_cf.cores[g_cf.main_core_id].is_defined);
    for (i = 0; i < g_cf.node_count; i++) s_ext_import[i] = -1;
    for (i = 0; i < ndef; i++) {
        const IPCore *c = &g_cf.cores[def_ids[i]];
        uint32_t n;
        for (n = c->start_node; n < c->end_node && n < g_cf.node_count; n++) {
            const ExternFn *ef;
            int32_t ti;
            if (g_cf.nodes[n].op != OP_EXTERN_CALL) continue;
            ef = &g_cf.externs[g_cf.nodes[n].imm];
            ti = w_call_sig_ret(c, n, wasm_ctype(ef->ret_type));
            if (ti < 0)
                cf_die(0, "wasm: cannot recover the signature of the call to "
                          "'%s' in core '%s'", ef->name, c->name);
            s_ext_import[n] = w_import_intern(ef->name, ti);
        }
    }
    if (emit_wasi_start) {
        uint8_t ps1[1] = { WT_I32 };
        wasi_exit_type = w_type_intern(1, ps1, WT_EMPTY);
        start_type = w_type_intern(0, NULL, WT_EMPTY);
        wasi_exit_fn = (int32_t)s_nwimports;
    }
    uint32_t nimports_total = (uint32_t)s_nwimports + (emit_wasi_start ? 1u : 0u);
    for (i = 0; i < ndef; i++) {
        s_core_func[def_ids[i]] = (int32_t)(nimports_total + i);
        s_core_slot[def_ids[i]] = (int32_t)i;
    }
    int32_t wasi_start_func_idx = emit_wasi_start ? (int32_t)(nimports_total + ndef + (has_init ? 1u : 0u)) : -1;
    nfunc = ndef + (has_init ? 1u : 0u) + (emit_wasi_start ? 1u : 0u);

    /* Indirect-call signatures (call_indirect needs an exact type index). */
    for (i = 0; i < g_cf.node_count; i++) s_ind_type[i] = -1;
    for (i = 0; i < ndef; i++) {
        const IPCore *c = &g_cf.cores[def_ids[i]];
        uint32_t n;
        for (n = c->start_node; n < c->end_node && n < g_cf.node_count; n++) {
            if (g_cf.nodes[n].op != OP_CALL_IND) continue;
            s_ind_type[n] = w_call_sig(c, n);
            if (s_ind_type[n] < 0)
                cf_die(0, "wasm: cannot recover the signature of an indirect call "
                          "in core '%s' (line %u)", c->name, g_cf.nodes[n].imm);
        }
    }

    /* type section */
    set_buf(s_sec, WASM_SEC_SIZE);
    wuleb(s_nwtypes);
    for (i = 0; i < s_nwtypes; i++) {
        uint32_t p;
        w8(0x60);
        wuleb(s_wtypes[i].np);
        for (p = 0; p < s_wtypes[i].np; p++) w8(s_wtypes[i].params[p]);
        if (s_wtypes[i].ret == WT_EMPTY) wuleb(0);
        else { wuleb(1); w8(s_wtypes[i].ret); }
    }
    section(1, s_sec, s_cur_len);

    /* import section: every referenced extern as an "env" function import */
    if (nimports_total > 0) {
        int k;
        set_buf(s_sec, WASM_SEC_SIZE);
        wuleb(nimports_total);
        for (k = 0; k < s_nwimports; k++) {
            wname("env");
            wname(s_wimports[k].name);
            w8(0x00);                       /* import kind: function */
            wuleb((uint32_t)s_wimports[k].type);
        }
        if (emit_wasi_start) {
            wname("wasi_snapshot_preview1");
            wname("proc_exit");
            w8(0x00);
            wuleb((uint32_t)wasi_exit_type);
        }
        section(2, s_sec, s_cur_len);
    }

    /* function section */
    set_buf(s_sec, WASM_SEC_SIZE);
    wuleb(nfunc);
    for (i = 0; i < ndef; i++) wuleb((uint32_t)s_core_type[i]);
    if (has_init) wuleb((uint32_t)s_init_type);
    if (emit_wasi_start) wuleb((uint32_t)start_type);
    section(3, s_sec, s_cur_len);

    /* table section: table[i] = function i; pointers hold i + 1 so 0 is NULL */
    if (ndef > 0) {
        set_buf(s_sec, WASM_SEC_SIZE);
        wuleb(1);                    /* one table */
        w8(0x70);                    /* funcref */
        w8(0x00); wuleb(ndef);       /* limits: min */
        section(4, s_sec, s_cur_len);
    }

    /* memory section */
    set_buf(s_sec, WASM_SEC_SIZE);
    wuleb(1); w8(0x00); wuleb(pages);
    section(5, s_sec, s_cur_len);

    /* global section: $sp */
    set_buf(s_sec, WASM_SEC_SIZE);
    wuleb(1); w8(WT_I32); w8(1); w8(W_I32_CONST); wsleb((int64_t)stack_top); w8(W_END);
    section(6, s_sec, s_cur_len);

    /* export section: the table is exported so host callbacks (qsort) can
     * invoke C comparators through call_indirect. */
    set_buf(s_sec, WASM_SEC_SIZE);
    uint32_t exports = ndef ? 2u : 1u;
    if (emit_wasi_start) exports++;
    for (i = 0; i < ndef; i++)
        if (!(g_cf.cli_flags & CLI_GC_FUNCTIONS) || !g_cf.cores[def_ids[i]].is_static) exports++;
    wuleb(exports);
    for (i = 0; i < ndef; i++) {
        if ((g_cf.cli_flags & CLI_GC_FUNCTIONS) && g_cf.cores[def_ids[i]].is_static) continue;
        wname(wasm_export_name(g_cf.cores[def_ids[i]].name));
        w8(0x00);
        wuleb((uint32_t)s_core_func[def_ids[i]]);
    }
    if (emit_wasi_start) {
        wname("_start");
        w8(0x00);
        wuleb((uint32_t)wasi_start_func_idx);
    }
    wname("memory"); w8(0x02); wuleb(0);
    if (ndef) { wname("table"); w8(0x01); wuleb(0); }
    section(7, s_sec, s_cur_len);

    /* start section */
    if (has_init) {
        set_buf(s_sec, WASM_SEC_SIZE);
        wuleb((uint32_t)s_core_func[g_cf.init_core_id]);
        section(8, s_sec, s_cur_len);
    }

    /* element section: table[i] = function i */
    if (ndef > 0) {
        set_buf(s_sec, WASM_SEC_SIZE);
        wuleb(1);                    /* one active segment */
        w8(0x00);                    /* table 0, offset below */
        w8(W_I32_CONST); wsleb(0); w8(W_END);
        wuleb(ndef);
        for (i = 0; i < ndef; i++) wuleb((uint32_t)s_core_func[def_ids[i]]);
        section(9, s_sec, s_cur_len);
    }

    /* code section */
    set_buf(s_sec, WASM_SEC_SIZE);
    wuleb(nfunc);
    {
        uint32_t sec_len = s_cur_len;
        for (i = 0; i < ndef; i++) {
            emit_function(&g_cf.cores[def_ids[i]], (int)i);
            raw_uleb(s_sec, &sec_len, s_cur_len);
            memcpy(s_sec + sec_len, s_func, s_cur_len);
            sec_len += s_cur_len;
        }
        if (has_init) {
            /* start function: call the init core, end */
            set_buf(s_func, WASM_FUNC_SIZE);
            wuleb(0);                       /* no locals */
            w8(W_CALL); wuleb((uint32_t)s_core_func[g_cf.init_core_id]);
            w8(W_END);
            raw_uleb(s_sec, &sec_len, s_cur_len);
            memcpy(s_sec + sec_len, s_func, s_cur_len);
            sec_len += s_cur_len;
        }
        if (emit_wasi_start) {
            const IPCore *mc = &g_cf.cores[g_cf.main_core_id];
            uint8_t mret = wasm_ctype(mc->ret_type);
            set_buf(s_func, WASM_FUNC_SIZE);
            wuleb(0);                       /* no locals */
            w8(W_CALL); wuleb((uint32_t)s_core_func[g_cf.main_core_id]);
            if (mret == WT_EMPTY) {
                w8(W_I32_CONST); wsleb(0);
            } else if (mret == WT_I64) {
                w8(0xA7); /* i32.wrap_i64 */
            }
            w8(W_CALL); wuleb((uint32_t)wasi_exit_fn);
            w8(W_END);
            raw_uleb(s_sec, &sec_len, s_cur_len);
            memcpy(s_sec + sec_len, s_func, s_cur_len);
            sec_len += s_cur_len;
        }
        section(10, s_sec, sec_len);
    }

    /* data section: strings */
    if (g_cf.str_used) {
        set_buf(s_sec, WASM_SEC_SIZE);
        wuleb(1);
        w8(0x00);                       /* active, memory 0 */
        w8(W_I32_CONST); wsleb((int64_t)str_base); w8(W_END);
        wuleb(g_cf.str_used);
        wbytes(g_cf.str_pool, g_cf.str_used);
        section(11, s_sec, s_cur_len);
    }

    /* Optional "name" custom section: function names for stack traces and
     * DevTools. Off by default so release modules stay small. */
    if (g_cf.cli_flags & CLI_WASM_NAMES) {
        uint32_t sub_len;
        set_buf(s_func, WASM_FUNC_SIZE);
        wuleb((uint32_t)(s_nwimports + ndef));   /* init core is a defined core */
        for (i = 0; i < (uint32_t)s_nwimports; i++) {
            wuleb(i);
            wname(s_wimports[i].name);
        }
        for (i = 0; i < ndef; i++) {
            wuleb((uint32_t)s_core_func[def_ids[i]]);
            wname(g_cf.cores[def_ids[i]].name);
        }
        sub_len = s_cur_len;
        set_buf(s_sec, WASM_SEC_SIZE);
        wname("name");
        w8(1);                          /* subsection 1: function names */
        wuleb(sub_len);
        wbytes(s_func, sub_len);
        section(0, s_sec, s_cur_len);
    }

    g_cf.jit_len = s_out_len;
}
