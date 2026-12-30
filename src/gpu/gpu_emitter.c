/* ============================================================================
 * CFabric — GPU kernel source emitter (PTX for CUDA, HIP C for ROCm)
 *
 * FIRST-STAGE BACKEND. Lowers a documented subset of the flat netlist into one
 * kernel per defined IP core. Anything outside that subset is diagnosed, never
 * silently miscompiled. Output goes into a static text buffer, so the compiler
 * itself stays zero-malloc.
 *
 * Execution needs a GPU and the vendor runtime; see docs/gpu-targets.md.
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>

#define CF_GPU_RET_SLOT  255u
#define CF_GPU_FRAME_STRIDE 65536u /* per-thread private frame + call stack */
#define CF_GPU_CALL_STACK_OFF 32768u /* call frames within the private frame */
#define CF_GPU_MAX_DEPTH 64u   /* args[255] receives the return value */

static char   s_gpu_src[GPU_SRC_CAPACITY];
static size_t s_gpu_len;
static bool   s_ptx;
static bool   s_msl;
static bool   s_hip;
static uint32_t s_entry_core;   /* emitted kernel id, shared with the runtime */
/* Both MSL and HIP C use the structured-C lowering (switch dispatcher, frames,
 * CfVec). Syntax that differs stays behind s_msl / s_hip. */
#define s_c (!s_ptx)
static bool   s_persistent;
static uint32_t s_pers_end;
static uint32_t s_begin_node;
static uint8_t s_num_params;   /* parameter slots of the core being emitted */
static char s_kernel_filter[64];
static bool   s_used[MAX_NODES];
static bool   s_printf_arg[MAX_NODES];
static bool   s_local_slot[MAX_LOCALS];
static bool   s_vec_slot[MAX_LOCALS];    /* flip-flop holds a 128-bit vector */
static bool   s_emit_core[MAX_CORES];    /* entry core + transitive callees */
static uint16_t s_vec_slots[MAX_LOCALS]; /* slots holding vectors, in order */
static uint16_t s_vec_count;
static uint32_t s_frame_size;
static uint32_t s_frame_stride = CF_GPU_FRAME_STRIDE;
static uint32_t s_call_stack_off = CF_GPU_CALL_STACK_OFF;
static uint32_t s_local_frame_stride = 64u;
static uint32_t s_max_slot;
static uint16_t s_call_wires[MAX_NODES];
static uint16_t s_call_wire_count;
static uint8_t s_core_nint[MAX_CORES];
static uint8_t s_core_nfp[MAX_CORES];
static bool s_core_is_callee[MAX_CORES];
static uint32_t s_cur_core;
static uint16_t s_used_wires[MAX_NODES];
static uint16_t s_used_count;
static int32_t s_label_node[MAX_LABELS];  /* label id -> node index, for MSL pc */
static bool   s_case_target[MAX_NODES];   /* node indices a branch can jump to */

static void gpu_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_gpu_src + s_gpu_len, GPU_SRC_CAPACITY - s_gpu_len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= GPU_SRC_CAPACITY - s_gpu_len)
        cf_die(0, "GPU kernel source exceeds the 4 MiB static buffer");
    s_gpu_len += (size_t)n;
}

const char *cf_gpu_source(void) { return s_gpu_src; }
uint32_t cf_gpu_source_len(void) { return (uint32_t)s_gpu_len; }

/* For source-only emission. Launch and persistent-kernel state still
 * require a full compilation. */
bool cf_gpu_restore_source(const char *text, size_t length) {
    if (!length || length >= sizeof(s_gpu_src)) return false;
    memcpy(s_gpu_src, text, length);
    s_gpu_src[length] = 0;
    s_gpu_len = length;
    return true;
}

static bool is_fp(uint16_t wire) { return (g_cf.nodes[wire].flags & FLAG_FLOAT) != 0; }
static bool is_f32(uint16_t wire) { return (g_cf.nodes[wire].flags & FLAG_F32) != 0; }
static bool is_metal_f64(uint16_t wire) {
    return s_msl && wire != WIRE_NONE && is_fp(wire) && !is_f32(wire);
}

/* MSL uses device-qualified pointers; HIP C uses plain ones. */
static const char *dev_qual(void) { return "CF_DEVICE "; }

/* Expression that packs an FP wire value into its 64-bit register slot. */
static void fp_bits_expr(uint16_t wire, const char *expr, char *out, size_t cap) {
    if (!is_fp(wire) || is_metal_f64(wire))
        snprintf(out, cap, "(uint64_t)(%s)", expr);
    else if (is_f32(wire))
        snprintf(out, cap, "(uint64_t)cf_bits_u32((float)(%s))", expr);
    else
        snprintf(out, cap, "cf_bits_u64((double)(%s))", expr);
}

/* Expression that recovers a typed FP value from a 64-bit register slot. */
static void fp_value_expr(uint16_t wire, const char *expr, char *out, size_t cap) {
    if (is_metal_f64(wire))
        snprintf(out, cap, "%s", expr);
    else if (is_f32(wire))
        snprintf(out, cap, "cf_bits_f32((uint32_t)(%s))", expr);
    else
        snprintf(out, cap, "cf_bits_f64(%s)", expr);
}


static bool is_vec_producer(uint8_t op) {
    return op == OP_VLOAD || op == OP_VSPLAT || op == OP_VADD || op == OP_VSUB ||
           op == OP_VMUL || op == OP_VFMA || op == OP_VBIT || op == OP_VCMPEQZ;
}
static bool is_vec_wire(uint16_t wire) {
    const Node *n = &g_cf.nodes[wire];
    if (is_vec_producer(n->op)) return true;
    return n->op == OP_FFLOP_RD && n->imm < MAX_LOCALS && s_vec_slot[n->imm];
}
static const char *c_type(uint16_t wire) {
    if (s_c && is_vec_wire(wire)) return "CfVec";
    if (is_metal_f64(wire)) return "uint64_t";
    if (is_fp(wire) && !is_f32(wire)) return "double";
    return is_fp(wire) ? "float" : "uint64_t";
}

static void reg(char *out, size_t cap, uint16_t wire) {
    if (wire == WIRE_NONE) snprintf(out, cap, "0");
    else snprintf(out, cap, s_ptx ? "%%r%u" : "r%u", wire);
}
static void label(char *out, size_t cap, int32_t id) {
    snprintf(out, cap, s_ptx ? "$L%u" : "L%u", (unsigned)id);
}
static const char *cc_ptx(uint8_t cc) {
    static const char *const n[] = {"eq","ne","lt","le","gt","ge","lo","ls","hi","hs"};
    return cc <= CC_HS ? n[cc] : "eq";
}
static const char *cc_c(uint8_t cc) {
    static const char *const n[] = {"==","!=","<","<=",">",">=","<","<=",">",">="};
    return cc <= CC_HS ? n[cc] : "==";
}
static const char *signed_compare_cast(uint8_t cc) {
    return cc >= CC_LT && cc <= CC_GE ? "(int64_t)" : "";
}
static const char *f64_predicate(uint8_t cc) {
    static const char *const pred[] = {
        "order == 0", "order != 0", "order < 0", "order <= 0", "order == 1", "order == 0 || order == 1",
    };
    return cc <= CC_GE ? pred[cc] : pred[CC_EQ];
}
static void reject(uint8_t op, uint32_t node, const char *core, const Node *n) {
    if (op == OP_EXTERN_CALL && n && n->imm >= 0 && n->imm < (int32_t)g_cf.extern_count)
        cf_die(0, "GPU backend: extern call '%s' (node %u) in core '%s' has no device equivalent",
               g_cf.externs[n->imm].name, node, core);
    cf_die(0, "GPU backend: op %s (node %u) in core '%s' is not supported yet",
           cf_op_name(op), node, core);
}

static bool is_printf_call(const Node *n) {
    return n->op == OP_EXTERN_CALL && strcmp(g_cf.externs[n->imm].name, "printf") == 0;
}

static bool is_puts_call(const Node *n) {
    return n->op == OP_EXTERN_CALL && strcmp(g_cf.externs[n->imm].name, "puts") == 0;
}

static bool emit_device_math(uint32_t idx, const Node *n, const char *name) {
    static const char *const unary[] = {
        "acos", "asin", "atan", "ceil", "cos", "cosh", "exp", "exp2", "floor",
        "log", "log2", "log10", "round", "sin", "sinh", "sqrt", "tan", "tanh", "trunc",
    };
    static const char *const binary[] = { "atan2", "fmax", "fmin", "fmod", "pow" };
    if (n->aux == 3 && is_metal_f64((uint16_t)idx) && strcmp(name, "fma") == 0) {
        gpu_printf("  r%u = cf_f64_fma(cf_call_args[0], cf_call_args[1], cf_call_args[2]);\n", idx);
        return true;
    }
    if (n->aux == 3 && is_f32((uint16_t)idx) && strcmp(name, "fmaf") == 0) {
        gpu_printf("  r%u = %s(cf_bits_f32((uint)cf_call_args[0]), "
                   "cf_bits_f32((uint)cf_call_args[1]), cf_bits_f32((uint)cf_call_args[2]));\n",
                   idx, s_hip ? "fmaf" : "metal::fma");
        return true;
    }
    size_t len = strlen(name);
    if (len < 2 || name[len - 1] != 'f' || !is_f32((uint16_t)idx)) return false;
    const char *const *names;
    size_t count;
    if (n->aux == 1) {
        names = unary;
        count = sizeof(unary) / sizeof(*unary);
    } else if (n->aux == 2) {
        names = binary;
        count = sizeof(binary) / sizeof(*binary);
    } else return false;

    for (size_t i = 0; i < count; i++) {
        const char *fn = names[i];
        if (strlen(fn) != len - 1 || strncmp(name, fn, len - 1) != 0) continue;
        gpu_printf("  r%u = %s%s(cf_bits_f32((uint)cf_call_args[0])",
                   idx, s_hip ? "" : "metal::", s_hip ? name : fn);
        if (n->aux == 2) gpu_printf(", cf_bits_f32((uint)cf_call_args[1])");
        gpu_printf(");\n");
        return true;
    }
    return false;
}

/* Preserve the address space of literals through C pointer arithmetic and calls. */
static void emit_metal_string_pool(void) {
    if (g_cf.str_used) {
        gpu_printf("#define CF_STRING_TAG (1UL << 63)\n"
                   "alignas(8) constant uchar cf_strings[] = {\n");
        for (uint32_t i = 0; i < g_cf.str_used; i++)
            gpu_printf("%u,%s", (unsigned char)g_cf.str_pool[i], i % 32u == 31u ? "\n" : "");
        gpu_printf("};\n");
    }
    gpu_printf("template <typename T> static inline T cf_load_at(uint64_t a) {\n");
    if (g_cf.str_used)
        gpu_printf("  if (a & CF_STRING_TAG) return *(constant T *)(cf_strings + (a & ~CF_STRING_TAG));\n");
    gpu_printf("  return *(CF_DEVICE volatile T *)a;\n}\n\n"
               "template <typename T> static inline T cf_load(uint64_t a) {\n");
    if (g_cf.str_used)
        gpu_printf("  if (a & CF_STRING_TAG) return *(constant T *)(cf_strings + (a & ~CF_STRING_TAG));\n");
    gpu_printf("  return *(CF_DEVICE T *)a;\n}\n\n");
}

static void mark_printf_args(uint32_t idx, uint32_t begin, const char *core) {
    const Node *call = &g_cf.nodes[idx];
    const char *backend = s_ptx ? "CUDA" : "Metal";
    if (!call->aux || call->aux > idx - begin)
        cf_die(0, "GPU/%s: invalid printf arguments in core '%s'", backend, core);
    if (s_ptx && call->aux > 33)
        cf_die(0, "GPU/CUDA: printf takes at most 32 arguments after the format");
    for (uint32_t i = idx - call->aux; i < idx; i++) {
        const Node *arg = &g_cf.nodes[i];
        if (arg->op != OP_ARG || arg->in0 == WIRE_NONE || (arg->flags & FLAG_DEAD))
            cf_die(0, "GPU/%s: invalid printf arguments in core '%s'", backend, core);
        if (s_ptx && arg->imm != 4 && arg->imm != 8)
            cf_die(0, "GPU/CUDA: unsupported printf argument size in core '%s'", core);
        s_printf_arg[i] = true;
    }
}

static void emit_ptx_printf_call(uint32_t idx, unsigned nargs) {
    uint32_t first = idx - nargs;
    gpu_printf("  {\n"
               "    .reg .b32 %%cf_print_tmp;\n"
               "    .param .b64 cf_format, cf_argv;\n"
               "    .param .b32 cf_print_result;\n");
    if (nargs > 1) {
        gpu_printf("    .local .align 8 .b8 cf_valist[%u];\n"
                   "    .reg .b64 %%cf_va;\n", (nargs - 1u) * 8u);
        unsigned off = 0;
        /* CUDA vprintf reads a packed list of naturally aligned values. */
        for (uint32_t i = first + 1; i < idx; i++) {
            const Node *arg = &g_cf.nodes[i];
            unsigned size = (unsigned)arg->imm;
            off = (off + size - 1u) & ~(size - 1u);
            if (size == 4) {
                gpu_printf("    cvt.u32.u64 %%cf_print_tmp, %%r%u;\n"
                           "    st.local.b32 [cf_valist + %u], %%cf_print_tmp;\n", arg->in0, off);
            } else {
                gpu_printf("    st.local.b64 [cf_valist + %u], %%r%u;\n", off, arg->in0);
            }
            off += size;
        }
        gpu_printf("    mov.u64 %%cf_va, cf_valist;\n"
                   "    cvta.local.u64 %%cf_va, %%cf_va;\n"
                   "    st.param.b64 [cf_argv], %%cf_va;\n");
    } else {
        gpu_printf("    st.param.b64 [cf_argv], 0;\n");
    }
    gpu_printf("    st.param.b64 [cf_format], %%r%u;\n"
               "    call (cf_print_result), vprintf, (cf_format, cf_argv);\n"
               "    ld.param.b32 %%cf_print_tmp, [cf_print_result];\n"
               "    cvt.s64.s32 %%r%u, %%cf_print_tmp;\n"
               "  }\n", g_cf.nodes[first].in0, idx);
}

static void emit_printf_call(uint32_t idx, unsigned nargs) {
    uint32_t first = idx - nargs;
    gpu_printf("  { uint64_t argv[%u] = {", nargs);
    for (uint32_t i = first + 1; i < idx; i++) {
        uint16_t wire = g_cf.nodes[i].in0;
        char arg[32], bits[128];
        reg(arg, sizeof(arg), wire);
        fp_bits_expr(wire, arg, bits, sizeof(bits));
        gpu_printf("%s,", bits);
    }
    if (nargs == 1) gpu_printf("0");
    gpu_printf("};\n    r%u = (uint64_t)cf_printf(cf_stdout, r%u, argv, %uu); }\n",
               idx, g_cf.nodes[first].in0, nargs - 1u);
}

static void emit_stdout_helper(void) {
    gpu_printf("#define CF_STDOUT_CAPACITY %uu\n"
               "static inline device uchar *cf_stdout_reserve(device atomic_uint *output, uint size) {\n"
               "  uint offset = atomic_load_explicit(output, memory_order_relaxed);\n"
               "  do {\n"
               "    if (size > CF_STDOUT_CAPACITY - offset) return nullptr;\n"
               "  } while (!atomic_compare_exchange_weak_explicit(output, &offset, offset + size,\n"
               "                                                 memory_order_relaxed, memory_order_relaxed));\n"
               "  return (device uchar *)(output + 1) + offset;\n"
               "}\n"
               "static inline int cf_puts(device atomic_uint *output, uint64_t text) {\n"
               "  uint size = 0;\n"
               "  while (size < CF_STDOUT_CAPACITY && cf_load_at<uchar>(text + size)) size++;\n"
               "  device uchar *bytes = cf_stdout_reserve(output, size + 1u);\n"
               "  if (!bytes) return -1;\n"
               "  for (uint i = 0; i < size; i++) bytes[i] = cf_load_at<uchar>(text + i);\n"
               "  bytes[size] = '\\n';\n"
               "  return (int)(size + 1u);\n"
               "}\n\n", CF_METAL_STDOUT_CAPACITY);
    gpu_printf("%s",
#include "gpu_metal_printf.inc"
    );
}

static const char *mem_ctype(uint8_t mk) {
    switch (mk) {
    case MEM_I8:  return "int8_t";
    case MEM_U8:  return "uint8_t";
    case MEM_I16: return "int16_t";
    case MEM_U16: return "uint16_t";
    case MEM_I32: return "int32_t";
    case MEM_U32: return "uint32_t";
    case MEM_I64: return "uint64_t";
    case MEM_F32: return "float";
    case MEM_F64: return "double";
    default:      return "uint64_t";
    }
}

static void emit_const(uint32_t idx, const Node *n) {
    char d[32]; reg(d, sizeof(d), (uint16_t)idx);
    int64_t v = g_cf.consts[n->imm];
    if (s_ptx) gpu_printf("  mov.u64 %s, %lld;\n", d, (long long)v);
    else if (is_fp((uint16_t)idx) && !is_metal_f64((uint16_t)idx)) {
        /* FP constants live in the pool as bit patterns; convert them back to
         * float/double rather than assigning the integer value. */
        if (is_f32((uint16_t)idx)) {
            gpu_printf("  r%u = cf_bits_f32(0x%08xU);\n", idx, (uint32_t)v);
        } else {
            gpu_printf("  r%u = cf_bits_f64(0x%016llxULL);\n", idx,
                       (unsigned long long)v);
        }
    } else gpu_printf("  r%u = 0x%llxULL;\n", idx, (unsigned long long)v);
}

static void emit_alu(uint32_t idx, const Node *n) {
    char d[32], a[32], b[32];
    reg(d, sizeof(d), (uint16_t)idx); reg(a, sizeof(a), n->in0); reg(b, sizeof(b), n->in1);
    if (s_ptx) {
        const char *op = n->op == OP_ADD ? "add.u64" : n->op == OP_SUB ? "sub.u64" :
                         n->op == OP_MUL ? "mul.lo.u64" : n->op == OP_AND ? "and.b64" :
                         n->op == OP_OR ? "or.b64" : "xor.b64";
        gpu_printf("  %s %s, %s, %s;\n", op, d, a, b);
    } else {
        /* Strength reduction can leave dead shifts on FP-typed wires; MSL has
         * no float shift, so emit a harmless float expression for those. */
        const char *op = (n->op == OP_ADD || n->op == OP_FADD) ? "+" :
                         (n->op == OP_SUB || n->op == OP_FSUB) ? "-" :
                         (n->op == OP_MUL || n->op == OP_FMUL) ? "*" :
                         n->op == OP_FDIV ? "/" : n->op == OP_AND ? "&" :
                         n->op == OP_OR ? "|" : n->op == OP_XOR ? "^" : "<<";
        if (strcmp(op, "<<") == 0 &&
            (is_fp((uint16_t)idx) || is_fp(n->in0) || is_fp(n->in1))) {
            gpu_printf("  r%u = cf_bits_f32(cf_bits_u32((float)%s) << (uint32_t)%s);\n",
                       idx, a, b);
            return;
        }
        gpu_printf("  r%u = %s %s %s;\n", idx, a, op, b);
    }
}

static void emit_cmp(uint32_t idx, const Node *n) {
    char d[32], a[32], b[32], p[32];
    reg(d, sizeof(d), (uint16_t)idx); reg(a, sizeof(a), n->in0); reg(b, sizeof(b), n->in1);
    if (s_ptx) {
        snprintf(p, sizeof(p), "%%p%u", idx);
        gpu_printf("  setp.%s.%s %s, %s, %s;\n", cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", p, a, b);
        gpu_printf("  selp.u64 %s, 1, 0, %s;\n", d, p);
    } else {
        const char *cast = n->op == OP_CMP ? signed_compare_cast(n->aux) : "";
        gpu_printf("  r%u = (uint64_t)(%s%s %s %s%s);\n", idx, cast, a, cc_c(n->aux), cast, b);
    }
}

/* Device calls use an explicit frame stack in the per-thread private region:
 * [0] saved pc, [8] return wire, then scalar locals, vector locals, call args. */
static void emit_frame_push(uint32_t ret_pc, uint32_t ret_wire) {
    uint32_t voff = 16u + (s_max_slot + 1u) * 8u;
    uint32_t aoff = voff + s_vec_count * 16u;
    gpu_printf("  if (cf_sp >= %uu) { pc = 0xFFFFFFFFu; break; }\n", CF_GPU_MAX_DEPTH);
    gpu_printf("  { %suchar *fr = cf_frame(cf_globals, cf_tid, cf_sp, %u, %uu, %uu);\n",
               dev_qual(),
               s_frame_size, s_frame_stride, s_call_stack_off);
    gpu_printf("    *(CF_DEVICE uint64_t *)(fr + 0) = %uu;\n", ret_pc);
    gpu_printf("    *(CF_DEVICE uint64_t *)(fr + 8) = %uu;\n", ret_wire);
    for (uint32_t i = 0; i <= s_max_slot; i++)
        gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = cf_locals[%u];\n",
                   16u + i * 8u, i);
    for (uint32_t v = 0; v < s_vec_count; v++) {
        uint32_t slot = s_vec_slots[v];
        gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = cf_vec_locals[%u].u[0];\n",
                   voff + v * 16u, slot);
        gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = cf_vec_locals[%u].u[1];\n",
                   voff + v * 16u + 8u, slot);
    }
    for (uint32_t i = 0; i < 16u; i++)
        gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = cf_call_args[%u];\n",
                   aoff + i * 8u, i);
    for (uint32_t k = 0; k < s_used_count; k++) {
        uint32_t w = s_used_wires[k];
        uint32_t off = aoff + 16u * 8u + k * 8u;
        if (s_c && is_vec_wire((uint16_t)w)) {
            gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = r%u.u[0];\n", off, w);
            gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = r%u.u[1];\n", off + 8u, w);
        } else if (s_c && is_fp((uint16_t)w)) {
            char expr[64], packed[128];
            snprintf(expr, sizeof(expr), "r%u", w);
            fp_bits_expr((uint16_t)w, expr, packed, sizeof(packed));
            gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = %s;\n", off, packed);
        } else
            gpu_printf("    *(CF_DEVICE uint64_t *)(fr + %u) = r%u;\n", off, w);
    }
    gpu_printf("    cf_sp++;\n  }\n");
}

static void emit_frame_restore(void) {
    uint32_t voff = 16u + (s_max_slot + 1u) * 8u;
    uint32_t aoff = voff + s_vec_count * 16u;
    gpu_printf("  cf_sp--;\n");
    gpu_printf("  { %suchar *fr = cf_frame(cf_globals, cf_tid, cf_sp, %u, %uu, %uu);\n",
               dev_qual(),
               s_frame_size, s_frame_stride, s_call_stack_off);
    for (uint32_t i = 0; i <= s_max_slot; i++)
        gpu_printf("    cf_locals[%u] = *(CF_DEVICE uint64_t *)(fr + %u);\n",
                   i, 16u + i * 8u);
    for (uint32_t v = 0; v < s_vec_count; v++) {
        uint32_t slot = s_vec_slots[v];
        gpu_printf("    cf_vec_locals[%u].u[0] = *(CF_DEVICE uint64_t *)(fr + %u);\n",
                   slot, voff + v * 16u);
        gpu_printf("    cf_vec_locals[%u].u[1] = *(CF_DEVICE uint64_t *)(fr + %u);\n",
                   slot, voff + v * 16u + 8u);
    }
    for (uint32_t i = 0; i < 16u; i++)
        gpu_printf("    cf_call_args[%u] = *(CF_DEVICE uint64_t *)(fr + %u);\n",
                   i, aoff + i * 8u);
    for (uint32_t k = 0; k < s_used_count; k++) {
        uint32_t w = s_used_wires[k];
        uint32_t off = aoff + 16u * 8u + k * 8u;
        if (s_c && is_vec_wire((uint16_t)w)) {
            gpu_printf("    r%u.u[0] = *(CF_DEVICE uint64_t *)(fr + %u);\n", w, off);
            gpu_printf("    r%u.u[1] = *(CF_DEVICE uint64_t *)(fr + %u);\n", w, off + 8u);
        } else if (s_c && is_fp((uint16_t)w)) {
            char raw[96], val[160];
            snprintf(raw, sizeof(raw), "*(CF_DEVICE uint64_t *)(fr + %u)", off);
            fp_value_expr((uint16_t)w, raw, val, sizeof(val));
            gpu_printf("    r%u = %s;\n", w, val);
        } else
            gpu_printf("    r%u = *(CF_DEVICE uint64_t *)(fr + %u);\n", w, off);
    }
    gpu_printf("    pc = (uint)*(CF_DEVICE uint64_t *)(fr + 0);\n  }\n");
}

/* Address expression shared by the structured-C load/store emitters. */
static void mem_addr_expr(const Node *n, char *out, size_t cap) {
    char a[32], idxr[32];
    reg(a, sizeof(a), n->in0);
    if (n->in1 == WIRE_NONE)
        snprintf(out, cap, "(%s + %d)", a, n->imm);
    else {
        reg(idxr, sizeof(idxr), n->in1);
        snprintf(out, cap, "(%s + %s * %u + %d)", a, idxr,
                 1u << MEM_AUX_SCALE(n->aux), n->imm);
    }
}

static void emit_call_args(uint32_t callee, uint8_t aux) {
    uint32_t nfp = (aux >> 4) & 0x0Fu, nint = aux & 0x0Fu;
    for (uint32_t i = 0; i < nfp; i++)
        gpu_printf("  cf_locals[%u] = cf_call_args[%u];\n", i, i);
    for (uint32_t i = 0; i < nint; i++)
        gpu_printf("  cf_locals[%u] = cf_call_args[%u];\n", nfp + i, 8u + i);
    (void)callee;
}

static unsigned atomic_order(const Node *n) {
    return (unsigned)n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
}

static const char *metal_order(unsigned order) {
    static const char *const orders[] = {
        [ATOMIC_RELAXED] = "memory_order_relaxed", [ATOMIC_CONSUME] = "memory_order_acquire",
        [ATOMIC_ACQUIRE] = "memory_order_acquire", [ATOMIC_RELEASE] = "memory_order_release",
        [ATOMIC_ACQ_REL] = "memory_order_acq_rel", [ATOMIC_SEQ_CST] = "memory_order_seq_cst",
    };
    return orders[order];
}

static bool ordered_atomic(const Node *n) {
    return atomic_order(n) != ATOMIC_RELAXED ||
           (n->op == OP_ATOMIC_CAS && ((unsigned)n->imm >> ATOMIC_ORDER_BITS) != ATOMIC_RELAXED);
}

static void emit_metal_atomic(uint32_t idx, const Node *n, const char *core) {
    static const char *const rmw[] = {
        [ATOMIC_RMW_AND] = "fetch_and", [ATOMIC_RMW_OR] = "fetch_or",
        [ATOMIC_RMW_XOR] = "fetch_xor", [ATOMIC_RMW_EXCHANGE] = "exchange",
    };
    const char *order = metal_order(atomic_order(n));
    unsigned extra = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    if (n->op == OP_ATOMIC_FENCE) {
        gpu_printf("  atomic_thread_fence(mem_flags::mem_device, %s);\n", order);
        return;
    }
    if (n->aux != MEM_I32 && n->aux != MEM_U32)
        cf_die(0, "GPU/Metal: %s in core '%s' requires a 32-bit atomic object", cf_op_name(n->op), core);

    char addr[32], val[32];
    reg(addr, sizeof(addr), n->in0);
    reg(val, sizeof(val), n->in1);
    const char *scope = ordered_atomic(n) ? ", mem_flags::mem_device" : "";
    switch (n->op) {
    case OP_ATOMIC_LD:
        gpu_printf("  r%u = atomic_load_explicit((CF_DEVICE atomic_uint *)%s, %s%s);\n", idx, addr, order, scope);
        break;
    case OP_ATOMIC_ST:
        gpu_printf("  atomic_store_explicit((CF_DEVICE atomic_uint *)%s, (uint)%s, %s%s);\n",
                   addr, val, order, scope);
        break;
    case OP_ATOMIC_CAS: {
        char desired[32]; reg(desired, sizeof(desired), n->in2);
        gpu_printf("  { CF_DEVICE uint *expected = (CF_DEVICE uint *)%s;\n"
                   "    uint old = *expected, observed = old;\n"
                   "    bool ok;\n"
                   "    do { ok = atomic_compare_exchange_weak_explicit((CF_DEVICE atomic_uint *)%s,\n"
                   "             &observed, (uint)%s, %s, %s%s);\n"
                   "    } while (!ok && observed == old);\n"
                   "    if (!ok) *expected = observed;\n"
                   "    r%u = ok; }\n", val, addr, desired, order, metal_order(extra), scope, idx);
        break;
    }
    default: {
        const char *fn = n->op == OP_ATOMIC_ADD ? "fetch_add" :
                         extra < sizeof(rmw) / sizeof(*rmw) ? rmw[extra] : NULL;
        if (!fn) reject(n->op, idx, core, n);
        gpu_printf("  r%u = atomic_%s_explicit((CF_DEVICE atomic_uint *)%s, (uint)%s, %s%s);\n",
                   idx, fn, addr, val, order, scope);
        break;
    }
    }
}

#include "gpu_ptx.inc"
#include "gpu_ptx_vec.inc"

static void emit_node(uint32_t idx, const Node *n, const char *core, const uint8_t *ptx_origins) {
    char d[32], a[32];
    if ((s_msl || s_ptx) && (n->flags & FLAG_DEAD)) return;
    if (s_ptx && n->op >= OP_VLOAD && n->op <= OP_VANY) {
        emit_ptx_vector(idx, n, core);
        return;
    }
    if (s_ptx && emit_ptx_node(idx, n)) return;
    switch (n->op) {
    case OP_NOP: return;
    case OP_STR_ADDR:
        if (s_ptx) {
            gpu_printf("  mov.u64 %%r%u, cf_strings;\n"
                       "  cvta.global.u64 %%r%u, %%r%u;\n", idx, idx, idx);
            if (n->imm) gpu_printf("  add.u64 %%r%u, %%r%u, %d;\n", idx, idx, n->imm);
        } else if (s_msl) {
            gpu_printf("  r%u = CF_STRING_TAG | %du;\n", idx, n->imm);
        } else {
            reject(n->op, idx, core, n);
        }
        return;
    case OP_CONST: emit_const(idx, n); return;
    case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD: case OP_ATOMIC_RMW:
    case OP_ATOMIC_CAS: case OP_ATOMIC_FENCE:
        if (s_ptx) {
            emit_ptx_atomic(idx, n, core);
            return;
        }
        if (!s_msl) reject(n->op, idx, core, n);
        emit_metal_atomic(idx, n, core);
        return;
    case OP_COPY:
        reg(d, sizeof(d), (uint16_t)idx); reg(a, sizeof(a), n->in0);
        if (s_ptx) gpu_printf("  mov.u64 %s, %s;\n", d, a);
        else       gpu_printf("  r%u = %s;\n", idx, a);
        return;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR: case OP_SHL:
        emit_alu(idx, n); return;
    case OP_ASR: case OP_LSR: {
        char b[32]; reg(b, sizeof(b), n->in1);
        reg(a, sizeof(a), n->in0);
        if (s_ptx) reject(n->op, idx, core, n);
        gpu_printf("  r%u = %s%s >> (uint)(%s & 63u);\n", idx,
                   n->op == OP_ASR ? "(int64_t)" : "", a, b);
        return;
    }
    case OP_POPCNT: case OP_CTZ: case OP_CLZ: {
        if (s_ptx) reject(n->op, idx, core, n);
        char aa[32]; reg(aa, sizeof(aa), n->in0);
        const char *pop = s_hip ? "__builtin_popcountll" : "popcount";
        const char *count = n->op == OP_CLZ ? (s_hip ? "__builtin_clzll" : "clz") :
                                            (s_hip ? "__builtin_ctzll" : "ctz");
        if (n->op == OP_POPCNT)
            gpu_printf("  r%u = (uint64_t)%s(%s);\n", idx, pop, aa);
        else
            gpu_printf("  r%u = (%s == 0) ? 64u : (uint64_t)%s(%s);\n",
                       idx, aa, count, aa);
        return;
    }
    case OP_NEG: case OP_BITNOT: case OP_LNOT: {
        if (s_ptx) reject(n->op, idx, core, n);
        char dd[32], aa[32];
        reg(dd, sizeof(dd), (uint16_t)idx); reg(aa, sizeof(aa), n->in0);
        const char *op = n->op == OP_NEG ? "-" : n->op == OP_BITNOT ? "~" : "!";
        gpu_printf("  r%u = %s%s;\n", idx, op, aa);
        return;
    }
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        if (is_metal_f64((uint16_t)idx)) {
            const char *fn = n->op == OP_FADD ? "add" : n->op == OP_FSUB ? "sub" :
                             n->op == OP_FMUL ? "mul" : "div";
            gpu_printf("  r%u = cf_f64_%s(r%u, r%u);\n", idx, fn, n->in0, n->in1);
            return;
        }
        emit_alu(idx, n); return;
    case OP_SDIV: case OP_UDIV: case OP_SMOD: case OP_UMOD: {
        if (s_ptx) reject(n->op, idx, core, n);
        char dd[32], aa[32], bb[32];
        reg(dd, sizeof(dd), (uint16_t)idx); reg(aa, sizeof(aa), n->in0); reg(bb, sizeof(bb), n->in1);
        const char *cast = n->op == OP_SDIV || n->op == OP_SMOD ? "(int64_t)" : "";
        gpu_printf("  r%u = %s%s %s %s%s;\n", idx, cast, aa,
                   (n->op == OP_SDIV || n->op == OP_UDIV) ? "/" : "%", cast, bb);
        return;
    }
    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        if (is_metal_f64((uint16_t)idx)) {
            if (n->op == OP_FNEG || n->op == OP_FABS) {
                const char *op = n->op == OP_FNEG ? "^ CF_F64_SIGN" : "& ~CF_F64_SIGN";
                gpu_printf("  r%u = r%u %s;\n", idx, n->in0, op);
            } else gpu_printf("  r%u = cf_f64_%s(r%u);\n", idx,
                              n->op == OP_FSQRT ? "sqrt" : "floor", n->in0);
            return;
        }
        char dd[32], aa[32];
        reg(dd, sizeof(dd), (uint16_t)idx); reg(aa, sizeof(aa), n->in0);
        const char *fn = n->op == OP_FNEG ? "-" : n->op == OP_FABS ? "fabs" :
                         n->op == OP_FSQRT ? "sqrt" : "floor";
        if (n->op == OP_FNEG) gpu_printf("  r%u = -%s;\n", idx, aa);
        else gpu_printf("  r%u = %s(%s);\n", idx, fn, aa);
        return;
    }
    case OP_FCMP: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        if (is_metal_f64(n->in0)) {
            gpu_printf("  { int order = cf_f64_order(r%u, r%u); r%u = %s; }\n",
                       n->in0, n->in1, idx, f64_predicate(n->aux));
            return;
        }
        emit_cmp(idx, n);
        return;
    }
    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
    case OP_DSP_MADD: case OP_DSP_MSUB: {
        if (s_ptx) reject(n->op, idx, core, n);
        char dd[32], aa[32], bb[32], cc[32];
        reg(dd, sizeof(dd), (uint16_t)idx); reg(aa, sizeof(aa), n->in0);
        reg(bb, sizeof(bb), n->in1); reg(cc, sizeof(cc), n->in2);
        if (n->op == OP_DSP_ADD_SHL)
            gpu_printf("  r%u = %s + (%s << %u);\n", idx, aa, bb, (unsigned)n->aux);
        else if (n->op == OP_DSP_ADD_ASR)
            gpu_printf("  r%u = %s + ((int64_t)%s >> %u);\n", idx, aa, bb, (unsigned)n->aux);
        else if (n->op == OP_DSP_MADD)
            gpu_printf("  r%u = %s * %s + %s;\n", idx, aa, bb, cc);
        else
            gpu_printf("  r%u = %s - %s * %s;\n", idx, cc, aa, bb);
        return;
    }
    case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: case OP_ADD_IMM:
    case OP_SUB_IMM: case OP_AND_IMM: {
        char d[32], aa[32];
        reg(d, sizeof(d), (uint16_t)idx); reg(aa, sizeof(aa), n->in0);
        const char *op = n->op == OP_SHL_IMM ? "shl" : n->op == OP_ASR_IMM ? "shr" :
                         n->op == OP_LSR_IMM ? "shr" : n->op == OP_ADD_IMM ? "add" :
                         n->op == OP_SUB_IMM ? "sub" : "and";
        const char *cop = n->op == OP_SHL_IMM ? "<<" : n->op == OP_ASR_IMM ? ">>" :
                          n->op == OP_LSR_IMM ? ">>" : n->op == OP_ADD_IMM ? "+" :
                          n->op == OP_SUB_IMM ? "-" : "&";
        /* Shift amounts live in aux; add/sub immediates in imm; AND_IMM names
         * a constant-pool entry. Match what the native emitters do. */
        if (n->op == OP_AND_IMM) {
            unsigned long long mask = (unsigned long long)g_cf.consts[n->imm];
            if (s_ptx) gpu_printf("  and.b64 %s, %s, %llu;\n", d, aa, mask);
            else       gpu_printf("  r%u = %s & 0x%llxULL;\n", idx, aa, mask);
        } else if (n->op == OP_SHL_IMM || n->op == OP_ASR_IMM || n->op == OP_LSR_IMM) {
            unsigned k = (unsigned)n->aux & 63u;
            if (s_ptx) gpu_printf("  %s.%s %s, %s, %u;\n", op,
                                  n->op == OP_SHL_IMM ? "b64" : n->op == OP_ASR_IMM ? "s64" : "u64", d, aa, k);
            else       gpu_printf("  r%u = %s%s %s %u;\n", idx,
                                  n->op == OP_ASR_IMM ? "(int64_t)" : "", aa, cop, k);
        } else {
            if (s_ptx) gpu_printf("  %s.u64 %s, %s, %d;\n", op, d, aa, n->imm);
            else       gpu_printf("  r%u = %s %s %d;\n", idx, aa, cop, n->imm);
        }
        return;
    }
    case OP_FFLOP_RD: case OP_FFLOP_WR: {
        char d[32], aa[32];
        reg(d, sizeof(d), (uint16_t)idx);
        unsigned slot = (unsigned)n->imm;
        if (slot >= MAX_LOCALS) reject(n->op, idx, core, n);
        if (s_ptx && g_cf.cores[s_cur_core].slots[slot].is_vec) {
            if (n->op == OP_FFLOP_RD)
                gpu_printf("  mov.b64 %%h%u, %%hi_slot%u;\n", idx, slot);
            else gpu_printf("  mov.b64 %%hi_slot%u, %%h%u;\n", slot, n->in0);
        }
        if (n->op == OP_FFLOP_RD) {
            if (s_c && s_vec_slot[slot]) {
                gpu_printf("  r%u = cf_vec_locals[%u];\n", idx, slot);
                return;
            }
            /* Locals are seeded from the argument slots at kernel entry, so a
             * parameter that is also assigned later still reads its initial
             * value first (the old "slot is written => never an arg" rule was
             * wrong for bk_pop64 and broke device-side calls). */
            if (s_ptx)
                gpu_printf("  mov.b64 %s, %%slot%u;\n", d, slot);
            else if (is_fp((uint16_t)idx)) {
                char src[64], val[160];
                snprintf(src, sizeof(src), "cf_locals[%u]", slot);
                /* A function parameter arrives as a numeric uint64 in cf_args;
                 * the native ABI reads it into an FP register, so convert it
                 * to the FP type here (the probes pass 2, 3, ...). */
                bool numeric = slot < s_num_params && !s_local_slot[slot] &&
                               !(s_core_is_callee[s_cur_core] &&
                                 slot < s_core_nfp[s_cur_core]);
                if (numeric) {
                    if (is_metal_f64((uint16_t)idx))
                        snprintf(val, sizeof(val), "cf_f64_from_u64(%s)", src);
                    else if (is_f32((uint16_t)idx))
                        snprintf(val, sizeof(val), "(float)(%s)", src);
                    else
                        snprintf(val, sizeof(val), "(double)(%s)", src);
                } else {
                    fp_value_expr((uint16_t)idx, src, val, sizeof(val));
                }
                gpu_printf("  r%u = %s;\n", idx, val);
            } else gpu_printf("  r%u = cf_locals[%u];\n", idx, slot);
        } else {
            reg(aa, sizeof(aa), n->in0);
            if (s_c && s_vec_slot[slot]) {
                gpu_printf("  cf_vec_locals[%u] = %s;\n", slot, aa);
                return;
            }
            if (s_ptx) gpu_printf("  mov.b64 %%slot%u, %s;\n", slot, aa);
            else if (is_fp(n->in0)) {
                char packed[160];
                fp_bits_expr(n->in0, aa, packed, sizeof(packed));
                gpu_printf("  cf_locals[%u] = %s;\n", slot, packed);
            } else gpu_printf("  cf_locals[%u] = %s;\n", slot, aa);
        }
        return;
    }
    case OP_CMP: emit_cmp(idx, n); return;
    case OP_CMP_IMM:
        reg(d, sizeof(d), (uint16_t)idx); reg(a, sizeof(a), n->in0);
        if (s_ptx) {
            char p[32]; snprintf(p, sizeof(p), "%%p%u", idx);
            gpu_printf("  setp.%s.%s %s, %s, %d;\n", cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", p, a, n->imm);
            gpu_printf("  selp.u64 %s, 1, 0, %s;\n", d, p);
        } else {
            gpu_printf("  r%u = (uint64_t)(%s%s %s %d);\n", idx,
                       signed_compare_cast(n->aux), a, cc_c(n->aux), n->imm);
        }
        return;
    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW: {
        char dd[32], aa[32];
        reg(dd, sizeof(dd), (uint16_t)idx); reg(aa, sizeof(aa), n->in0);
        if (s_ptx) {
            unsigned bits = (n->op == OP_SXTB || n->op == OP_UXTB) ? 8u :
                            (n->op == OP_SXTH || n->op == OP_UXTH) ? 16u : 32u;
            char sign = n->op == OP_SXTB || n->op == OP_SXTH || n->op == OP_SXTW ? 's' : 'u';
            gpu_printf("  cvt.%c64.%c%u %s, %s;\n", sign, sign, bits, dd, aa);
            return;
        }
        const char *t = n->op == OP_SXTB ? "int64_t)(int8_t" :
                        n->op == OP_SXTH ? "int64_t)(int16_t" :
                        n->op == OP_SXTW ? "int64_t)(int32_t" :
                        n->op == OP_UXTB ? "uint64_t)(uint8_t" :
                        n->op == OP_UXTH ? "uint64_t)(uint16_t" : "uint64_t)(uint32_t";
        gpu_printf("  r%u = (%s)%s;\n", idx, t, aa);
        return;
    }
    case OP_MUX_CMP_IMM: case OP_MUX_TST1: {
        if (s_ptx) reject(n->op, idx, core, n);
        char t[32], f[32], c[32];
        reg(t, sizeof(t), (uint16_t)idx);
        reg(f, sizeof(f), n->in0);
        reg(c, sizeof(c), n->in2);
        char b[32];
        if (n->op == OP_MUX_CMP_IMM) {
            reg(b, sizeof(b), n->in1);
            gpu_printf("  r%u = (%s%s %s %d) ? %s : %s;\n", idx,
                       signed_compare_cast(n->aux), c, cc_c(n->aux),
                       n->imm, f, b);
        } else {
            reg(b, sizeof(b), n->in1);
            gpu_printf("  r%u = ((%s & 1) == 0) ? %s : (%s + %u);\n",
                       idx, c, f, b, (unsigned)n->aux);
        }
        return;
    }
    case OP_FMIN: case OP_FMAX: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        char aa[32], bb[32];
        reg(aa, sizeof(aa), n->in0); reg(bb, sizeof(bb), n->in1);
        if (is_metal_f64((uint16_t)idx))
            gpu_printf("  r%u = cf_f64_minmax(%s, %s, %s);\n", idx, aa, bb,
                       n->op == OP_FMAX ? "true" : "false");
        else gpu_printf("  r%u = %s(%s, %s);\n", idx,
                        n->op == OP_FMIN ? "fmin" : "fmax", aa, bb);
        return;
    }
    case OP_DSP_FMADD: case OP_DSP_FMSUB: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        char aa[32], bb[32], cc[32];
        reg(aa, sizeof(aa), n->in0); reg(bb, sizeof(bb), n->in1); reg(cc, sizeof(cc), n->in2);
        if (is_metal_f64((uint16_t)idx)) {
            gpu_printf("  r%u = cf_f64_fma(%s%s, %s, %s);\n", idx, aa,
                       n->op == OP_DSP_FMSUB ? " ^ CF_F64_SIGN" : "", bb, cc);
        } else if (n->op == OP_DSP_FMADD) gpu_printf("  r%u = %s * %s + %s;\n", idx, aa, bb, cc);
        else gpu_printf("  r%u = %s - %s * %s;\n", idx, cc, aa, bb);
        return;
    }
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU:
    case OP_F32_TO_F64: case OP_F64_TO_F32: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        char aa[32]; reg(aa, sizeof(aa), n->in0);
        if (s_msl && n->op == OP_F32_TO_F64)
            gpu_printf("  r%u = cf_f32_to_d64(cf_bits_u32(%s));\n", idx, aa);
        else if (s_msl && n->op == OP_F64_TO_F32)
            gpu_printf("  r%u = cf_bits_f32(cf_d64_to_f32(%s));\n", idx, aa);
        else if (is_metal_f64((uint16_t)idx))
            gpu_printf("  r%u = %s(%s%s);\n", idx, n->op == OP_ITOF ? "cf_f64_from_i64" : "cf_f64_from_u64",
                       n->op == OP_ITOF ? "(int64_t)" : "", aa);
        else if (is_metal_f64(n->in0))
            gpu_printf("  r%u = cf_f64_to_int(%s);\n", idx, aa);
        else gpu_printf("  r%u = (%s)%s%s;\n", idx, n->op == OP_FTOI ? "int64_t" : c_type((uint16_t)idx),
                        n->op == OP_ITOF ? "(int64_t)" : "", aa);
        return;
    }
    case OP_MUX: {
        char t[32], f[32], c[32], p[32];
        reg(d, sizeof(d), (uint16_t)idx); reg(t, sizeof(t), n->in0);
        reg(f, sizeof(f), n->in1); reg(c, sizeof(c), n->in2);
        if (s_ptx) {
            snprintf(p, sizeof(p), "%%p%u", idx);
            gpu_printf("  setp.ne.u64 %s, %s, 0;\n", p, c);
            gpu_printf("  selp.u64 %s, %s, %s, %s;\n", d, t, f, p);
        } else {
            gpu_printf("  r%u = %s ? %s : %s;\n", idx, c, t, f);
        }
        return;
    }
    case OP_GLOB_ADDR:
        reg(d, sizeof(d), (uint16_t)idx);
        if (s_ptx) gpu_printf("  add.u64 %s, %%cf_globals, %d;\n", d, n->imm);
        else       gpu_printf("  r%u = (uint64_t)(cf_globals + %d);\n", idx, n->imm);
        return;
    case OP_MEM_BLOCK: {
        if (!s_msl) reject(n->op, idx, core, n);
        reg(a, sizeof(a), n->in0);
        if (n->in1 == WIRE_NONE) {
            gpu_printf("  for (uint j = 0; j < %du; j++) ((CF_DEVICE uchar *)%s)[j] = 0;\n", n->imm, a);
        } else {
            char b[32]; reg(b, sizeof(b), n->in1);
            gpu_printf("  for (uint j = 0; j < %du; j++) ((CF_DEVICE uchar *)%s)[j] = cf_load_at<uchar>(%s + j);\n",
                       n->imm, a, b);
        }
        return;
    }
    case OP_MEM_LD: {
        uint8_t mk = MEM_AUX_KIND(n->aux);
        if (s_ptx) {
            emit_ptx_memory(idx, n, core, ptx_origins);
            return;
        }
        {
            char addr[160];
            mem_addr_expr(n, addr, sizeof(addr));
            if (s_hip) {
                /* HIP has native FP64: load the actual FP value and keep its
                 * IEEE bits in the 64-bit register (no precision downcast). */
                char raw[224];
                if (mk == MEM_F64)
                    snprintf(raw, sizeof(raw), is_fp((uint16_t)idx)
                             ? "*(double *)(%s)" : "cf_bits_u64(*(double *)(%s))", addr);
                else if (mk == MEM_F32)
                    snprintf(raw, sizeof(raw), is_fp((uint16_t)idx)
                             ? "*(float *)(%s)" : "cf_bits_u32(*(float *)(%s))", addr);
                else
                    snprintf(raw, sizeof(raw), "(uint64_t)*(%s *)(%s)", mem_ctype(mk), addr);
                gpu_printf("  r%u = %s;\n", idx, raw);
            } else {
                const char *ct = mk == MEM_F64 ? "uint64_t" : mk == MEM_F32 && !is_fp((uint16_t)idx)
                                 ? "uint32_t" : mem_ctype(mk);
                gpu_printf("  r%u = %s<%s>(%s);\n", idx,
                           cf_mem_is_volatile(n) ? "cf_load_at" : "cf_load", ct, addr);
            }
        }
        return;
    }
    case OP_MEM_ST: {
        uint8_t mk = MEM_AUX_KIND(n->aux);
        if (s_ptx) {
            emit_ptx_memory(idx, n, core, ptx_origins);
            return;
        }
        char v[32]; reg(v, sizeof(v), n->in2);
        {
            char addr[160];
            mem_addr_expr(n, addr, sizeof(addr));
            if (s_hip) {
                char val[192];
                if (mk == MEM_F64)
                    snprintf(val, sizeof(val), is_fp(n->in2) ? "%s" : "cf_bits_f64(%s)", v);
                else if (mk == MEM_F32)
                    snprintf(val, sizeof(val), is_fp(n->in2)
                             ? "%s" : "cf_bits_f32((uint32_t)%s)", v);
                else
                    snprintf(val, sizeof(val), "(%s)%s", mem_ctype(mk), v);
                gpu_printf("  *(%s *)(%s) = %s;\n", mem_ctype(mk), addr, val);
            } else {
                const char *ct = mk == MEM_F64 ? "uint64_t" : mk == MEM_F32 && !is_fp(n->in2)
                                 ? "uint32_t" : mem_ctype(mk);
                gpu_printf("  *(CF_DEVICE %s%s *)%s = (%s)%s;\n",
                           cf_mem_is_volatile(n) ? "volatile " : "", ct, addr, ct, v);
            }
        }
        return;
    }
    case OP_VSPLAT: {
        if (s_ptx) reject(n->op, idx, core, n);
        char aa[32]; reg(aa, sizeof(aa), n->in0);
        const char *fn = n->aux == 0 ? "cf_vspl_i8" :
                         n->aux == 1 ? "cf_vspl_i32" :
                         n->aux == 2 ? "cf_vspl_f32" :
                         n->aux == 3 ? "cf_vspl_f64" : "cf_vspl_i64";
        gpu_printf("  r%u = %s(%s);\n", idx, fn, aa);
        return;
    }
    case OP_VLOAD: case OP_VSTORE: {
        if (s_ptx) reject(n->op, idx, core, n);
        char a[32], idxr[32], addr[256];
        reg(a, sizeof(a), n->in0);
        if (n->in1 == WIRE_NONE)
            snprintf(addr, sizeof(addr), "%s + %d", a, n->imm);
        else {
            reg(idxr, sizeof(idxr), n->in1);
            snprintf(addr, sizeof(addr), "%s + %s * 16 + %d", a, idxr, n->imm);
        }
        if (n->op == OP_VLOAD)
            gpu_printf("  r%u = cf_vld((CF_DEVICE uchar *)(%s));\n", idx, addr);
        else
            gpu_printf("  cf_vst((CF_DEVICE uchar *)(%s), r%u);\n", addr,
                       (unsigned)n->in2);
        return;
    }
    case OP_VADD: case OP_VSUB: case OP_VMUL: case OP_VFMA: case OP_VBIT: {
        if (s_ptx) reject(n->op, idx, core, n);
        char bb[32], cc[32];
        reg(bb, sizeof(bb), n->in1);
        reg(cc, sizeof(cc), n->op == OP_VFMA ? n->in2 : n->in0);
        unsigned op = n->op == OP_VADD ? 0u : n->op == OP_VSUB ? 1u :
                      n->op == OP_VMUL ? 2u : n->op == OP_VFMA ? 3u : 4u;
        gpu_printf("  r%u = cf_vop(%u, %u, r%u, %s, %s);\n", idx,
                   (unsigned)n->aux, op, (unsigned)n->in0, bb, cc);
        return;
    }
    case OP_VCMPEQZ: {
        /* Only the CPU SIMD blit template emits this; no GPU lowering yet. */
        reject(n->op, idx, core, n);
        return;
    }
    case OP_VHSUM: {
        if (s_ptx) reject(n->op, idx, core, n);
        if (is_metal_f64((uint16_t)idx))
            gpu_printf("  r%u = cf_vhsum(%u, r%u);\n", idx, (unsigned)n->aux, (unsigned)n->in0);
        else if (is_fp((uint16_t)idx) && s_hip && !is_f32((uint16_t)idx))
            gpu_printf("  r%u = cf_bits_f64(cf_vhsum(%u, r%u));\n",
                       idx, (unsigned)n->aux, (unsigned)n->in0);
        else if (is_fp((uint16_t)idx))
            gpu_printf("  r%u = cf_bits_f32((uint32_t)cf_vhsum(%u, r%u));\n",
                       idx, (unsigned)n->aux, (unsigned)n->in0);
        else
            gpu_printf("  r%u = cf_vhsum(%u, r%u);\n", idx,
                       (unsigned)n->aux, (unsigned)n->in0);
        return;
    }
    case OP_EXTERN_CALL: {
        const ExternFn *ef = &g_cf.externs[n->imm];
        if (s_ptx && emit_ptx_libcall(idx, n, ef->name)) return;
        if (s_ptx && emit_ptx_builtin(idx, n, ef->name)) return;
        if (s_ptx && is_printf_call(n)) {
            emit_ptx_printf_call(idx, n->aux);
            return;
        }
        if (s_hip && !strcmp(ef->name, "cf_hip_from_f16")) {
            gpu_printf("  r%u = (float)__builtin_bit_cast(_Float16, (unsigned short)cf_call_args[8]);\n", idx);
            return;
        }
        if (s_msl && !strcmp(ef->name, "cf_metal_from_f16")) {
            gpu_printf("  r%u = float(as_type<half>(ushort(cf_call_args[8])));\n", idx);
            return;
        }
        if (s_c && emit_device_math(idx, n, ef->name)) return;
        if (s_msl && !s_persistent && is_puts_call(n)) {
            gpu_printf("  r%u = (uint64_t)cf_puts(cf_stdout, cf_call_args[8]);\n", idx);
            return;
        }
        if (s_msl && !s_persistent && is_printf_call(n)) {
            emit_printf_call(idx, n->aux);
            return;
        }
        if (strcmp(ef->name, "__cf_grid_threads") == 0) {
            if (s_persistent) cf_die(0, "GPU: grid stride requires a regular kernel");
            if (s_ptx)
                gpu_printf("  mov.u32 %%t0, %%nctaid.x;\n  mov.u32 %%t1, %%ntid.x;\n"
                           "  mul.wide.u32 %%r%u, %%t0, %%t1;\n", idx);
            else if (s_msl) gpu_printf("  r%u = (uint64_t)cf_grid_threads;\n", idx);
            else gpu_printf("  r%u = (uint64_t)gridDim.x * blockDim.x;\n", idx);
            return;
        }
        if (strcmp(ef->name, "__cf_tid") == 0) {
            reg(d, sizeof(d), (uint16_t)idx);
            if (s_ptx) gpu_printf("  mov.u64 %s, %%global_id;\n", d);
            else       gpu_printf("  r%u = (uint64_t)cf_tid;\n", idx);
            return;
        }
        if (s_ptx) reject(n->op, idx, core, n);
        if (strcmp(ef->name, "free") == 0) return;  /* static heap: no reclaim */
        if (strcmp(ef->name, "malloc") == 0) {
            /* Size reaches the call through the nearest preceding ARG node. */
            uint16_t size_wire = WIRE_NONE;
            for (uint32_t j = idx; j > s_begin_node; j--) {
                if (g_cf.nodes[j - 1].op == OP_ARG) {
                    size_wire = g_cf.nodes[j - 1].in0;
                    break;
                }
            }
            if (size_wire == WIRE_NONE) reject(n->op, idx, core, n);
            char sz[32]; reg(sz, sizeof(sz), size_wire);
            uint32_t counter = (g_cf.data_used + 7u) & ~7u;
            uint32_t heap = counter + 8u;
            if (s_hip)
                gpu_printf("  r%u = (uint64_t)(cf_globals + %u + "
                           "atomicAdd((unsigned int *)(cf_globals + %u), "
                           "(unsigned int)(%s)));\n", idx, heap, counter, sz);
            else
                gpu_printf("  r%u = (uint64_t)(cf_globals + %u + "
                           "atomic_fetch_add_explicit((CF_DEVICE atomic_uint *)(cf_globals + %u), "
                           "(uint)%s, memory_order_relaxed));\n",
                           idx, heap, counter, sz);
            return;
        }
        reject(n->op, idx, core, n);
        return;
    }
    case OP_STACK_ADDR: {
        if (s_ptx) reject(n->op, idx, core, n);
        uint32_t base = ((g_cf.data_used + 7u) & ~7u) + 8u + (1024u * 1024u);
        reg(d, sizeof(d), (uint16_t)idx);
        gpu_printf("  r%u = (uint64_t)(cf_globals + %u + (uint64_t)cf_tid * %u + "
                   "(uint64_t)cf_sp * %u + %d);\n",
                   idx, base, s_frame_stride, s_local_frame_stride, n->imm);
        return;
    }
    case OP_ARG: {
        if (s_printf_arg[idx]) return;
        if (s_c) {
            char aa[32]; reg(aa, sizeof(aa), n->in0);
            if (is_fp(n->in0)) {
                char packed[160];
                fp_bits_expr(n->in0, aa, packed, sizeof(packed));
                gpu_printf("  cf_call_args[%u] = %s;\n", (unsigned)n->aux, packed);
            } else gpu_printf("  cf_call_args[%u] = %s;\n", 8u + (unsigned)n->aux, aa);
            return;
        }
        /* PTX intrinsics consume argument wires directly at the call. */
        return;
    }
    case OP_LABEL: {
        if (s_c) return;  /* the switch case itself is the label */
        char l[32]; label(l, sizeof(l), n->imm);
        gpu_printf("%s:\n", l);
        return;
    }
    case OP_JMP: {
        if (s_c) {
            gpu_printf("    pc = %d;\n", s_label_node[n->imm] >= 0 ? s_label_node[n->imm] : (int32_t)idx);
            return;
        }
        char l[32]; label(l, sizeof(l), n->imm);
        gpu_printf(s_ptx ? "  bra %s;\n" : "  goto %s;\n", l);
        return;
    }
    case OP_BRZ: case OP_BRNZ: {
        char l[32], p[32]; label(l, sizeof(l), n->imm); reg(a, sizeof(a), n->in0);
        if (s_c) {
            gpu_printf("    if (%s %s 0) pc = %d;\n", a, n->op == OP_BRZ ? "==" : "!=",
                       s_label_node[n->imm] >= 0 ? s_label_node[n->imm] : (int32_t)idx);
        } else if (s_ptx) {
            snprintf(p, sizeof(p), "%%p%u", idx);
            gpu_printf("  setp.%s.u64 %s, %s, 0;\n", n->op == OP_BRZ ? "eq" : "ne", p, a);
            gpu_printf("  @%s bra %s;\n", p, l);
        } else {
            gpu_printf("  if (%s %s 0) goto %s;\n", a, n->op == OP_BRZ ? "==" : "!=", l);
        }
        return;
    }
    case OP_BR_FCMP: {
        if (s_ptx) {
            emit_ptx_float(idx, n);
            return;
        }
        char l[32], b[32]; label(l, sizeof(l), n->imm);
        reg(a, sizeof(a), n->in0); reg(b, sizeof(b), n->in1);
        if (is_metal_f64(n->in0))
            gpu_printf("  { int order = cf_f64_order(%s, %s); if (%s) pc = %d; }\n",
                       a, b, f64_predicate(n->aux), s_label_node[n->imm]);
        else if (s_c)
            gpu_printf("    if (%s %s %s) pc = %d;\n", a, cc_c(n->aux), b,
                       s_label_node[n->imm] >= 0 ? s_label_node[n->imm] : (int32_t)idx);
        else
            gpu_printf("  if (%s %s %s) goto %s;\n", a, cc_c(n->aux), b, l);
        return;
    }
    case OP_BR_CMP_IMM: {
        char l[32]; label(l, sizeof(l), n->imm); reg(a, sizeof(a), n->in0);
        if (s_ptx) reject(n->op, idx, core, n);
        int32_t imm = (int16_t)n->next;
        if (s_c)
            gpu_printf("    if (%s%s %s %d) pc = %d;\n", signed_compare_cast(n->aux), a, cc_c(n->aux), imm,
                       s_label_node[n->imm] >= 0 ? s_label_node[n->imm] : (int32_t)idx);
        else
            gpu_printf("  if (%s %s %d) goto %s;\n", a, cc_c(n->aux), imm, l);
        return;
    }
    case OP_BR_CMP: {
        char l[32], p[32], b[32]; label(l, sizeof(l), n->imm);
        reg(a, sizeof(a), n->in0); reg(b, sizeof(b), n->in1);
        if (s_c) {
            const char *cast = signed_compare_cast(n->aux);
            gpu_printf("    if (%s%s %s %s%s) pc = %d;\n", cast, a, cc_c(n->aux), cast, b,
                       s_label_node[n->imm] >= 0 ? s_label_node[n->imm] : (int32_t)idx);
        } else if (s_ptx) {
            snprintf(p, sizeof(p), "%%p%u", idx);
            gpu_printf("  setp.%s.%s %s, %s, %s;\n", cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", p, a, b);
            gpu_printf("  @%s bra %s;\n", p, l);
        } else {
            gpu_printf("  if (%s %s %s) goto %s;\n", a, cc_c(n->aux), b, l);
        }
        return;
    }
    case OP_CORE_CALL: {
        if (s_ptx) { ptx_call(idx, n, core); return; }
        if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count ||
            !g_cf.cores[n->imm].is_defined || !s_emit_core[n->imm])
            reject(n->op, idx, core, n);
        emit_frame_push(idx + 1u, idx);
        emit_call_args((uint32_t)n->imm, n->aux);
        gpu_printf("  pc = %u;\n", g_cf.cores[n->imm].start_node);
        return;
    }
    case OP_CORE_TAIL: {
        if (s_ptx) { ptx_call(idx, n, core); return; }
        if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count ||
            !g_cf.cores[n->imm].is_defined || !s_emit_core[n->imm])
            reject(n->op, idx, core, n);
        emit_call_args((uint32_t)n->imm, n->aux);
        gpu_printf("  pc = %u;\n", g_cf.cores[n->imm].start_node);
        return;
    }
    case OP_CALL_IND: {
        if (s_ptx) { ptx_call(idx, n, core); return; }
        char pw[32]; reg(pw, sizeof(pw), n->in0);
        bool first = true;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            if (!s_emit_core[c]) continue;
            gpu_printf("  %s ((uint)%s == %uu) {\n", first ? "if" : "else if",
                       pw, c + 1u);
            first = false;
            emit_frame_push(idx + 1u, idx);
            emit_call_args(c, n->aux);
            gpu_printf("    pc = %u;\n  }\n", g_cf.cores[c].start_node);
        }
        if (first) gpu_printf("  r%u = 0;\n", idx);
        else gpu_printf("  else r%u = 0;\n", idx);
        return;
    }
    case OP_CORE_ADDR:
        if (s_ptx) {
            gpu_printf("  mov.u64 %%r%u, %u;\n", idx, (unsigned)n->imm + 1u);
            return;
        }
        gpu_printf("  r%u = 0x%llxULL;\n", idx,
                   (unsigned long long)((uint32_t)n->imm + 1u));
        return;
    case OP_RET: {
        if (s_ptx && s_ptx_function) {
            reg(a, sizeof(a), n->in0);
            gpu_printf("  mov.b64 %%result, %s;\n  ret;\n", a);
            return;
        }
        char rv[32];
        if (s_c && s_call_wire_count) {
            gpu_printf("  if (cf_sp > 0) {\n");
            if (n->in0 != WIRE_NONE) {
                reg(rv, sizeof(rv), n->in0);
                if (is_fp((uint16_t)n->in0)) {
                    char packed[160];
                    fp_bits_expr(n->in0, rv, packed, sizeof(packed));
                    gpu_printf("    uint64_t cf_retbits = %s;\n", packed);
                } else
                    gpu_printf("    uint64_t cf_ret = %s;\n", rv);
            }
            emit_frame_restore();
            if (n->in0 != WIRE_NONE) {
                gpu_printf("    { uint rw = (uint)*(CF_DEVICE uint64_t *)(cf_frame(cf_globals, "
                           "cf_tid, cf_sp, %u, %uu, %uu) + 8);\n",
                                     s_frame_size, s_frame_stride, s_call_stack_off);
                for (uint32_t k = 0; k < s_call_wire_count; k++) {
                    if (is_fp((uint16_t)n->in0)) {
                        char val[192];
                        fp_value_expr(n->in0, "cf_retbits", val, sizeof(val));
                        gpu_printf("      if (rw == %uu) r%u = %s;\n",
                                   s_call_wires[k], s_call_wires[k], val);
                    } else
                        gpu_printf("      if (rw == %uu) r%u = (uint64_t)cf_ret;\n",
                                   s_call_wires[k], s_call_wires[k]);
                }
                gpu_printf("    }\n");
            }
            gpu_printf("    break;\n  }\n");
        }
        if (n->in0 != WIRE_NONE) {
            reg(a, sizeof(a), n->in0);
            if (s_ptx && g_cf.gpu_inline_args)
                cf_die(0, "--gpu-inline-args requires a void kernel with explicit output buffers");
            if (s_ptx) gpu_printf("  setp.eq.u64 %%p0, %%global_id, 0;\n  @%%p0 st.global.u64 [%%cf_args + %u], %s;\n", CF_GPU_RET_SLOT * 8u, a);
            else if (is_metal_f64(n->in0))
                gpu_printf("  cf_args[%u] = cf_f64_to_int(%s);\n", CF_GPU_RET_SLOT, a);
            else gpu_printf("  cf_args[%u] = %s;\n", CF_GPU_RET_SLOT, a);
        }
        if (s_persistent) gpu_printf("  pc = %u;\n  break;\n", s_pers_end);
        else gpu_printf(s_ptx ? "  ret;\n" : "  return;\n");
        return;
    }
    default: reject(n->op, idx, core, n);
    }
}

/* A device-side call needs the callee's nodes in the same pc dispatcher.
 * Mark the entry core and everything it can reach, directly or indirectly. */
static void mark_core(uint32_t id) {
    if (id >= MAX_CORES || s_emit_core[id]) return;
    const IPCore *c = &g_cf.cores[id];
    if (!c->is_defined) return;
    s_emit_core[id] = true;
    for (uint32_t i = c->start_node; i < c->end_node && i < g_cf.node_count; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
            n->imm >= 0 && n->imm < (int32_t)g_cf.core_count)
            mark_core((uint32_t)n->imm);
        if (n->op == OP_CALL_IND) {
            /* The function pointer can come from OP_CORE_ADDR or a global
             * initialized with a function address; mark every such target. */
            for (uint32_t k = 0; k < g_cf.core_count; k++) {
                if (!g_cf.cores[k].is_defined) continue;
                for (uint32_t a = g_cf.cores[k].start_node;
                     a < g_cf.cores[k].end_node && a < g_cf.node_count; a++)
                    if (g_cf.nodes[a].op == OP_CORE_ADDR &&
                        g_cf.nodes[a].imm >= 0 &&
                        g_cf.nodes[a].imm < (int32_t)g_cf.core_count)
                        mark_core((uint32_t)g_cf.nodes[a].imm);
            }
            {
                uint32_t nic = 0;
                const GlobalInit *inits = cf_global_initializers(&nic);
                for (uint32_t k = 0; k < nic; k++)
                    if (inits[k].sym_kind == INIT_CORE &&
                        inits[k].sym_id < g_cf.core_count)
                        mark_core(inits[k].sym_id);
            }
        }
    }
}

static void select_entry_core(void) {
    memset(s_emit_core, 0, sizeof(s_emit_core));
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (!g_cf.cores[i].is_defined) continue;
        if (s_kernel_filter[0] && strcmp(s_kernel_filter, g_cf.cores[i].name) != 0) continue;
        s_entry_core = i;
        mark_core(i);
        for (uint32_t r = 0; cf_function_gc_root(r); r++) {
            const char *name = cf_function_gc_root(r);
            for (uint32_t id = 0; id < g_cf.core_count; id++)
                if (!strcmp(name, g_cf.cores[id].name)) mark_core(id);
        }
        return;
    }
    cf_die(0, "GPU kernel '%s' not found (check --gpu-kernel)", s_kernel_filter);
}

static bool uses_ordered_atomics(void) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!s_emit_core[c]) continue;
        for (uint32_t i = g_cf.cores[c].start_node; i < g_cf.cores[c].end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) && cf_op_is_atomic(n->op) && ordered_atomic(n)) return true;
        }
    }
    return false;
}

static void emit_core(const IPCore *core) {
    uint8_t ptx_origins[MAX_LOCALS];
    uint32_t begin = core->start_node, end = core->end_node;
    if (end <= begin || end > g_cf.node_count) return;
    s_pers_end = end;
    s_begin_node = begin;
    s_num_params = core->num_params;
    const char *name = core->name;

    for (uint32_t i = 0; i < g_cf.node_count; i++) s_used[i] = s_printf_arg[i] = false;
    for (uint32_t i = 0; i < MAX_LOCALS; i++) s_local_slot[i] = false;
    for (uint32_t i = 0; i < MAX_LOCALS; i++) s_vec_slot[i] = false;
    for (uint32_t i = 0; i < MAX_LABELS; i++) s_label_node[i] = -1;
    for (uint32_t i = 0; i < g_cf.node_count; i++) s_case_target[i] = false;
    unsigned max_slot = 0;
    s_vec_count = 0;
    bool has_stdout = false, has_grid_threads = false;
    /* The dispatcher covers the entry core and every core it can call. */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!s_emit_core[c]) continue;
        const IPCore *cc = &g_cf.cores[c];
        for (uint32_t i = cc->start_node; i < cc->end_node && i < g_cf.node_count; i++) {
            const Node *n = &g_cf.nodes[i];
            if (s_msl && n->op == OP_EXTERN_CALL && !(n->flags & FLAG_DEAD) &&
                !strcmp(g_cf.externs[n->imm].name, "__cf_grid_threads")) has_grid_threads = true;
            if (!(n->flags & FLAG_DEAD) &&
                ((s_ptx && is_printf_call(n)) || (s_msl && (is_printf_call(n) || is_puts_call(n))))) {
                if (s_persistent)
                    cf_die(0, "GPU/Metal: %s is unavailable in persistent kernels", g_cf.externs[n->imm].name);
                if (is_printf_call(n)) mark_printf_args(i, cc->start_node, cc->name);
                has_stdout = true;
            }
            if (n->op == OP_LABEL && n->imm >= 0 && n->imm < MAX_LABELS) {
                s_label_node[n->imm] = (int32_t)i;
                s_case_target[i] = true;
            }
            if (n->op == OP_FFLOP_WR && n->imm < MAX_LOCALS) {
                s_local_slot[n->imm] = true;
                if ((unsigned)n->imm > max_slot) max_slot = (unsigned)n->imm;
            }
        }
    }
    /* Vector slots are discovered after all cores are scanned: a vector can
     * also arrive via an FFLOP_RD that copies another vector flip-flop. */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!s_emit_core[c]) continue;
        const IPCore *cc = &g_cf.cores[c];
        for (uint32_t i = cc->start_node; i < cc->end_node && i < g_cf.node_count; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->op == OP_FFLOP_WR && n->imm < MAX_LOCALS &&
                n->in0 != WIRE_NONE && is_vec_wire(n->in0)) {
                if (!s_vec_slot[n->imm]) {
                    s_vec_slot[n->imm] = true;
                    if (s_vec_count < MAX_LOCALS) s_vec_slots[s_vec_count++] = (uint16_t)n->imm;
                }
            }
        }
    }
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!s_emit_core[c]) continue;
        const IPCore *cc = &g_cf.cores[c];
        for (uint32_t i = cc->start_node; i < cc->end_node && i < g_cf.node_count; i++) {
            const Node *n = &g_cf.nodes[i];
            s_used[i] = true;
            if (n->in0 != WIRE_NONE) s_used[n->in0] = true;
            if (n->in1 != WIRE_NONE) s_used[n->in1] = true;
            if (n->in2 != WIRE_NONE) s_used[n->in2] = true;
        }
    }
    if (!s_ptx && max_slot >= 256u) max_slot = 255u;  /* cf_args has 256 slots */
    s_max_slot = max_slot;
    s_used_count = 0;
    for (uint32_t i = 0; i < g_cf.node_count; i++)
        if (s_used[i] && s_used_count < MAX_NODES)
            s_used_wires[s_used_count++] = (uint16_t)i;
    s_call_wire_count = 0;
    for (uint32_t i = 0; i < MAX_CORES; i++) { s_core_nint[i] = 0; s_core_nfp[i] = 0; s_core_is_callee[i] = false; }
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!s_emit_core[c]) continue;
        const IPCore *cc = &g_cf.cores[c];
        for (uint32_t i = cc->start_node; i < cc->end_node && i < g_cf.node_count; i++) {
            uint8_t op = g_cf.nodes[i].op;
            if ((op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_CALL_IND) &&
                s_call_wire_count < MAX_NODES &&
                op != OP_CORE_TAIL)
                s_call_wires[s_call_wire_count++] = (uint16_t)i;
            if ((op == OP_CORE_CALL || op == OP_CORE_TAIL) &&
                g_cf.nodes[i].imm >= 0 && g_cf.nodes[i].imm < (int32_t)g_cf.core_count) {
                uint32_t t = (uint32_t)g_cf.nodes[i].imm;
                s_core_nint[t] = (uint8_t)(g_cf.nodes[i].aux & 0x0Fu);
                s_core_nfp[t] = (uint8_t)((g_cf.nodes[i].aux >> 4) & 0x0Fu);
                s_core_is_callee[t] = true;
            }
            if (op == OP_CALL_IND)
                for (uint32_t k = 0; k < g_cf.core_count; k++)
                    if (s_emit_core[k]) s_core_is_callee[k] = true;
        }
    }
    s_frame_size = 16u + (max_slot + 1u) * 8u + s_vec_count * 16u +
                   16u * 8u + s_used_count * 8u;
    bool has_calls = false;
    for (uint32_t c = 0; c < g_cf.core_count && !has_calls; c++) {
        if (!s_emit_core[c]) continue;
        const IPCore *cc = &g_cf.cores[c];
        for (uint32_t i = cc->start_node; i < cc->end_node && i < g_cf.node_count; i++) {
            uint8_t op = g_cf.nodes[i].op;
            if (op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_CALL_IND) {
                has_calls = true;
                break;
            }
        }
    }
    s_local_frame_stride = ((uint32_t)g_cf.cores[core - g_cf.cores].local_mem_bytes + 15u) & ~15u;
    if (s_local_frame_stride < 16u) s_local_frame_stride = 16u;
    s_call_stack_off = CF_GPU_CALL_STACK_OFF;
    if (has_calls) {
        uint64_t local = (uint64_t)s_local_frame_stride * CF_GPU_MAX_DEPTH;
        if (local > s_call_stack_off) {
            s_call_stack_off = (uint32_t)((local + 4095u) & ~4095u);
            if (s_call_stack_off == 0u) s_call_stack_off = CF_GPU_CALL_STACK_OFF;
        }
    }
    uint32_t need = s_call_stack_off + (has_calls ? CF_GPU_MAX_DEPTH * s_frame_size : 0u);
    uint32_t local_need = s_local_frame_stride + 64u;
    if (need < local_need) need = local_need;
    need = (need + 4095u) & ~4095u;
    s_frame_stride = need;

    unsigned cid = s_kernel_filter[0] ? 0u : (unsigned)(core - g_cf.cores);
    if (has_stdout && s_ptx)
        gpu_printf(".extern .func (.param .b32 status) vprintf(.param .b64 format, .param .b64 argv);\n\n");
    if (has_stdout && s_msl) emit_stdout_helper();
    if (s_persistent && s_c) {
        if (s_msl) {
            gpu_printf("kernel void cf_k_%u(CF_DEVICE uint64_t *cf_args_pool,\n"
                       "                    CF_DEVICE uchar *cf_globals_pool,\n"
                       "                    device coherent atomic_uint *job_count,\n"
                       "                    device coherent atomic_uint *jobs_done,\n"
                       "                    device coherent atomic_uint *control,\n"
                       "                    ushort cf_tid [[thread_position_in_threadgroup]],\n"
                       "                    ushort cf_gid [[threadgroup_position_in_grid]]) {\n", cid);
            gpu_printf("  uint cf_gbytes = atomic_load_explicit(&control[1], memory_order_relaxed);\n"
                       "  CF_DEVICE uint64_t *cf_args = cf_args_pool + (uint)cf_gid * 256u;\n"
                       "  CF_DEVICE uchar *cf_globals = cf_globals_pool + (uint)cf_gid * cf_gbytes;\n");
        } else {
            gpu_printf("extern \"C\" __global__ void cf_k_%u(uint64_t *cf_args_pool,\n"
                       "                    unsigned char *cf_globals_pool,\n"
                       "                    unsigned int *job_count,\n"
                       "                    unsigned int *jobs_done,\n"
                       "                    unsigned int *control) {\n", cid);
            gpu_printf("  uint cf_gid = blockIdx.x;\n"
                       "  uint64_t cf_tid = threadIdx.x;\n"
                       "  uint cf_gbytes = atomicAdd(&control[1], 0u);\n"
                       "  uint64_t *cf_args = cf_args_pool + (uint64_t)cf_gid * 256u;\n"
                       "  unsigned char *cf_globals = cf_globals_pool + (uint64_t)cf_gid * cf_gbytes;\n");
        }
        for (uint32_t i = 0; i < g_cf.node_count; i++)
            if (s_used[i]) {
                if (s_c && is_vec_wire((uint16_t)i))
                    gpu_printf("  CfVec r%u = {{0, 0}};\n", i);
                else gpu_printf("  %s r%u = 0;\n", c_type((uint16_t)i), i);
            }
        gpu_printf("  uint64_t cf_locals[512] = {0};\n");
        gpu_printf("  CfVec cf_vec_locals[512] = {};\n");
        gpu_printf("  uint64_t cf_call_args[16] = {0};\n");
        gpu_printf("  uint cf_sp = 0;\n");
        gpu_printf("  uint pc = %u;\n  uint prev_gen = 0u;\n", begin);
        gpu_printf("  for (uint cf_i = 0; cf_i < 256u; cf_i++) cf_locals[cf_i] = cf_args[cf_i];\n");
        if (s_msl)
            gpu_printf("  for (;;) {\n"
                       "    uint gen = atomic_load_explicit(&control[0], memory_order_relaxed);\n"
                       "    if (gen == 0u) break;\n"
                       "    if ((uint)cf_gid >= atomic_load_explicit(&job_count[0], memory_order_relaxed)) {\n"
                       "      threadgroup_barrier(mem_flags::mem_threadgroup); continue; }\n"
                       "    if (gen != prev_gen) { prev_gen = gen; pc = %u; cf_sp = 0; "
                       "for (uint cf_i = 0; cf_i < 256u; cf_i++) cf_locals[cf_i] = cf_args[cf_i]; }\n"
                       "    switch (pc) {\n", begin);
        else
            gpu_printf("  for (;;) {\n"
                       "    uint gen = atomicAdd(&control[0], 0u);\n"
                       "    if (gen == 0u) break;\n"
                       "    if (cf_gid >= atomicAdd(&job_count[0], 0u)) { __syncthreads(); continue; }\n"
                       "    if (gen != prev_gen) { prev_gen = gen; pc = %u; cf_sp = 0; "
                       "for (uint cf_i = 0; cf_i < 256u; cf_i++) cf_locals[cf_i] = cf_args[cf_i]; }\n"
                       "    switch (pc) {\n", begin);
    } else if (s_ptx) {
        if (s_ptx_shared_bytes) gpu_printf(".shared .align 16 .b8 cf_scratch[%u];\n", s_ptx_shared_bytes);
        for (unsigned c = 0; c < g_cf.core_count; c++) {
            if (!s_emit_core[c] || !s_core_is_callee[c]) continue;
            ptx_signature(c);
            gpu_printf(";\n");
        }
        s_ptx_function = true;
        for (unsigned c = 0; c < g_cf.core_count; c++) {
            if (!s_emit_core[c] || !s_core_is_callee[c]) continue;
            const IPCore *fn = &g_cf.cores[c];
            ptx_signature(c);
            gpu_printf(" {\n");
            ptx_registers(fn, ptx_origins);
            for (unsigned j = 0; j < fn->num_params; j++)
                gpu_printf("  mov.b64 %%slot%u, %%arg%u;\n", j, j);
            gpu_printf("$restart:\n");
            for (unsigned i = fn->start_node; i < fn->end_node; i++)
                emit_node(i, &g_cf.nodes[i], fn->name, ptx_origins);
            gpu_printf("}\n\n");
        }
        s_ptx_function = false;
        /* The opt-in ABI passes one byte array followed by the globals
         * pointer. Leave the normal pointer ABI and device functions alone. */
        if (g_cf.gpu_inline_args) {
            if (!core->num_params)
                cf_die(0, "--gpu-inline-args requires at least one argument slot");
            gpu_printf(".entry cf_k_%u (.param .align 8 .b8 cf_args[%u], .param .u64 cf_globals)",
                       cid, core->num_params * 8u);
        } else {
            gpu_printf(".entry cf_k_%u (.param .u64 cf_args, .param .u64 cf_globals)", cid);
        }
        if (g_cf.gpu_required_threads) gpu_printf(" .reqntid %u, 1, 1", g_cf.gpu_required_threads);
        gpu_printf(" {\n");
        ptx_registers(core, ptx_origins);
        gpu_printf("  .reg .b64 %%cf_args, %%cf_globals, %%global_id;\n"
                   "  mov.u32 %%t0, %%ctaid.x;\n  mov.u32 %%t1, %%ntid.x;\n"
                   "  mov.u32 %%t2, %%tid.x;\n  mul.wide.u32 %%global_id, %%t0, %%t1;\n"
                   "  cvt.u64.u32 %%addr, %%t2;\n  add.u64 %%global_id, %%global_id, %%addr;\n"
                   "  ld.param.u64 %%cf_globals, [cf_globals];\n");
        if (!g_cf.gpu_inline_args) gpu_printf("  ld.param.u64 %%cf_args, [cf_args];\n");
        for (unsigned i = 0; i < s_num_params; i++)
            gpu_printf(g_cf.gpu_inline_args ? "  ld.param.u64 %%slot%u, [cf_args + %u];\n"
                                           : "  ld.global.u64 %%slot%u, [%%cf_args + %u];\n",
                       i, i * 8u);
        gpu_printf("$restart:\n");
    } else {
        /* MLX generates the Metal entry point and binds its own tensors.
         * Let a header include the same leaf body with thread-local args. */
        bool mlx = s_msl && has_grid_threads && !has_stdout && !has_calls &&
                   !core->local_mem_bytes && core->ret_type.base == TY_VOID;
        if (mlx)
            gpu_printf("#ifdef CFABRIC_MLX\n"
                       "static inline void cf_mlx_%u(thread const uint64_t *cf_args, "
                       "uint cf_tid, uint cf_grid_threads) {\n#else\n", cid);
        if (s_msl)
            gpu_printf("kernel void cf_k_%u(CF_DEVICE uint64_t *cf_args, CF_DEVICE uchar *cf_globals,\n"
                       "                    %s%suint cf_tid [[thread_position_in_grid]]) {\n", cid,
                       has_stdout ? CF_METAL_STDOUT_PARAM ",\n                    " : "",
                       has_grid_threads ? "uint cf_grid_threads [[threads_per_grid]],\n                    " : "");
        else
            gpu_printf("extern \"C\" __global__ void cf_k_%u(uint64_t *cf_args, unsigned char *cf_globals) {\n"
                       "  uint64_t cf_tid = (uint64_t)blockIdx.x * blockDim.x + threadIdx.x;\n", cid);
        if (mlx) gpu_printf("#endif\n");
        if (s_msl && (g_cf.cli_flags & CLI_GPU_SERIAL_LOOP))
            gpu_printf("  if (cf_tid != 0) return;\n");
        for (uint32_t i = 0; i < g_cf.node_count; i++)
            if (s_used[i]) {
                if (s_c && is_vec_wire((uint16_t)i))
                    gpu_printf("  CfVec r%u = {{0, 0}};\n", i);
                else gpu_printf("  %s r%u = 0;\n", c_type((uint16_t)i), i);
            }
        /* Only the declared parameters are inputs. Avoid copying 256
         * argument slots per thread and reserving vector slots in scalar
         * kernels. Keep the shared call-frame layout for device calls. */
        unsigned slots = has_calls ? MAX_LOCALS : core->num_locals;
        if (slots < s_num_params) slots = s_num_params;
        if (!slots) slots = 1;
        gpu_printf("  uint64_t cf_locals[%u] = {0};\n", slots);
        if (s_vec_count)
            gpu_printf("  CfVec cf_vec_locals[%u] = {};\n", slots);
        gpu_printf("  uint64_t cf_call_args[16] = {0};\n");
        gpu_printf("  uint cf_sp = 0;\n");
        for (unsigned i = 0; i < s_num_params; i++)
            gpu_printf("  cf_locals[%u] = cf_args[%u];\n", i, i);
        /* Structured C has no usable device-side goto: lower the netlist to a
         * pc switch, with each node as a case. Branches assign pc instead. */
        if (s_c) gpu_printf("  uint pc = %u;\n  for (;;) {\n    switch (pc) {\n", begin);
    }
    if (s_c) {
        /* Group straight-line nodes into one switch case per basic block.
         * Calls and returns are control nodes: they overwrite pc themselves. */
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            if (!s_emit_core[c]) continue;
            const IPCore *cc = &g_cf.cores[c];
            s_cur_core = c;
            uint32_t i = cc->start_node;
            while (i < cc->end_node && i < g_cf.node_count) {
                uint8_t op = g_cf.nodes[i].op;
                bool is_control = op == OP_LABEL || op == OP_JMP || op == OP_BRZ ||
                                  op == OP_BRNZ || op == OP_BR_CMP || op == OP_BR_CMP_IMM ||
                                  op == OP_BR_FCMP || op == OP_RET || op == OP_CORE_CALL ||
                                  op == OP_CORE_TAIL || op == OP_CALL_IND;
                if (!is_control) {
                    uint32_t j = i;
                    while (j < cc->end_node && j < g_cf.node_count) {
                        uint8_t o = g_cf.nodes[j].op;
                        if (j > i && s_case_target[j]) break;
                        if (o == OP_LABEL || o == OP_JMP || o == OP_BRZ || o == OP_BRNZ ||
                            o == OP_BR_CMP || o == OP_BR_CMP_IMM || o == OP_BR_FCMP ||
                            o == OP_RET || o == OP_CORE_CALL || o == OP_CORE_TAIL ||
                            o == OP_CALL_IND)
                            break;
                        j++;
                    }
                    gpu_printf("    case %u:\n", i);
                    for (uint32_t k = i; k < j; k++) emit_node(k, &g_cf.nodes[k], name, NULL);
                    gpu_printf("      pc = %u;\n      break;\n", j);
                    i = j;
                } else {
                    gpu_printf("    case %u:\n", i);
                    if (op != OP_RET && op != OP_CORE_TAIL)
                        gpu_printf("      pc = %u;\n", i + 1u);
                    emit_node(i, &g_cf.nodes[i], name, NULL);
                    if (op != OP_RET) gpu_printf("      break;\n");
                    i++;
                }
            }
        }
    } else {
        for (uint32_t i = begin; i < end; i++) emit_node(i, &g_cf.nodes[i], name, ptx_origins);
    }
    if (s_persistent && s_c) {
        gpu_printf("      default: pc = 0xFFFFFFFFu; break;\n");
        if (s_msl)
            gpu_printf("    }\n"
                       "    if (pc >= %u) {\n"
                       "      threadgroup_barrier(mem_flags::mem_device);\n"
                       "      if (cf_tid == 0u)\n"
                       "        atomic_store_explicit(&jobs_done[cf_gid], gen, memory_order_relaxed);\n"
                       "      threadgroup_barrier(mem_flags::mem_device);\n"
                       "    }\n  }\n", end);
        else
            gpu_printf("    }\n"
                       "    if (pc >= %u) {\n"
                       "      __threadfence();\n"
                       "      if (cf_tid == 0u) atomicExch(&jobs_done[cf_gid], gen);\n"
                       "      __threadfence();\n"
                       "    }\n  }\n", end);
    } else if (s_c) {
        gpu_printf("      default: pc = 0xFFFFFFFFu; break;\n");
        gpu_printf("    }\n    if (pc == 0xFFFFFFFFu) break;\n  }\n");
    }
    gpu_printf("}\n\n");
}

static void emit_device_helpers(void) {
const char *thread_qual = s_msl ? "thread " : "";
gpu_printf("static inline CF_DEVICE uchar *cf_frame(CF_DEVICE uchar *g, uint tid,\n"
           "                                     uint sp, uint fsize, uint stride,\n"
           "                                     uint off) {\n"
           "  return g + off + (uint64_t)tid * stride + (uint64_t)sp * fsize;\n"
           "}\n\n");
gpu_printf("struct CfVec { uint64_t u[2]; };\n"
           "static inline CfVec cf_vspl_i32(int32_t x) {\n"
           "  CfVec v; uint64_t b = (uint64_t)(uint32_t)x;\n"
           "  v.u[0] = b | (b << 32); v.u[1] = v.u[0]; return v; }\n"
           "static inline CfVec cf_vspl_f32(float x) {\n"
           "  return cf_vspl_i32((int32_t)cf_bits_u32(x)); }\n"
           "static inline CfVec cf_vspl_i8(int8_t x) {\n"
           "  CfVec v; uint64_t b = (uint64_t)(uint8_t)x * 0x0101010101010101ull;\n"
           "  v.u[0] = b; v.u[1] = b; return v; }\n"
           "static inline CfVec cf_vspl_i64(int64_t x) {\n"
           "  CfVec v; v.u[0] = (uint64_t)x; v.u[1] = (uint64_t)x; return v; }\n"
           "static inline CfVec cf_vspl_f64(CF_F64 x) {\n"
           "  return cf_vspl_i64((int64_t)CF_F64_TO_BITS(x)); }\n"
           "static inline CfVec cf_vld(CF_DEVICE uchar *p) {\n"
           "  CfVec v; uint64_t lo = 0, hi = 0;\n"
           "  for (uint i = 0; i < 8; i++) {\n"
           "    lo |= (uint64_t)p[i] << (8u * i);\n"
           "    hi |= (uint64_t)p[8u + i] << (8u * i);\n"
           "  }\n"
           "  v.u[0] = lo; v.u[1] = hi; return v;\n"
           "}\n"
           "static inline void cf_vst(CF_DEVICE uchar *p, CfVec v) {\n"
           "  for (uint i = 0; i < 8; i++) {\n"
           "    p[i] = (uchar)(v.u[0] >> (8u * i));\n"
           "    p[8u + i] = (uchar)(v.u[1] >> (8u * i));\n"
           "  }\n"
           "}\n"
           "static inline uint32_t cf_vget32(CfVec v, uint i) {\n"
           "  return (uint32_t)(v.u[i >> 1] >> (32u * (i & 1u))); }\n"
           "static inline void cf_vput32(%sCfVec *v, uint i, uint32_t x) {\n"
           "  uint s = 32u * (i & 1u);\n"
           "  v->u[i >> 1] = (v->u[i >> 1] & ~(0xFFFFFFFFull << s)) | ((uint64_t)x << s);\n"
           "}\n"
           "static inline uint64_t cf_vget64(CfVec v, uint i) { return v.u[i]; }\n"
           "static inline void cf_vput64(%sCfVec *v, uint i, uint64_t x) { v->u[i] = x; }\n"
           "static inline CfVec cf_vop(uint k, uint op, CfVec a, CfVec b, CfVec c) {\n"
           "  CfVec r = {{0, 0}};\n"
           "  if (k == 0u) {\n"
           "    for (uint i = 0; i < 16u; i++) {\n"
           "      int x = (int)(int8_t)(a.u[i >> 3] >> (8u * (i & 7u)));\n"
           "      int y = (int)(int8_t)(b.u[i >> 3] >> (8u * (i & 7u)));\n"
           "      int z = (int)(int8_t)(c.u[i >> 3] >> (8u * (i & 7u)));\n"
           "      int v = op == 3u ? z + x * y : op == 2u ? x * y :\n"
           "              op == 1u ? x - y : op == 4u ? x & y :\n"
           "              op == 5u ? x | y : op == 6u ? x ^ y : x + y;\n"
           "      r.u[i >> 3] |= (uint64_t)(uint8_t)v << (8u * (i & 7u));\n"
           "    }\n"
           "  } else if (k == 1u || k == 2u) {\n"
           "    for (uint i = 0; i < 4u; i++) {\n"
           "      uint32_t aa = cf_vget32(a, i), bb = cf_vget32(b, i), cc = cf_vget32(c, i);\n"
           "      uint32_t vv;\n"
           "      if (k == 2u) {\n"
           "        float x = cf_bits_f32(aa), y = cf_bits_f32(bb), z = cf_bits_f32(cc);\n"
           "        float f = op == 3u ? z + x * y : op == 2u ? x * y :\n"
           "                  op == 1u ? x - y : x + y;\n"
           "        vv = cf_bits_u32(f);\n"
           "      } else {\n"
           "        int32_t x = (int32_t)aa, y = (int32_t)bb, z = (int32_t)cc;\n"
           "        vv = (uint32_t)(op == 3u ? z + x * y : op == 2u ? x * y :\n"
           "                        op == 1u ? x - y : op == 4u ? x & y :\n"
           "                        op == 5u ? x | y : op == 6u ? x ^ y : x + y);\n"
           "      }\n"
           "      cf_vput32(&r, i, vv);\n"
           "    }\n"
           "  } else {\n"
           "    for (uint i = 0; i < 2u; i++) {\n"
           "      uint64_t aa = cf_vget64(a, i), bb = cf_vget64(b, i), cc = cf_vget64(c, i);\n"
           "      uint64_t vv;\n"
           "      if (k == 3u) {\n"
           "#ifdef CF_SOFT_F64\n"
           "        vv = op == 3u ? cf_f64_fma(aa, bb, cc) :\n"
           "             op == 2u ? cf_f64_mul(aa, bb) : op == 1u ? cf_f64_sub(aa, bb) : cf_f64_add(aa, bb);\n"
           "#else\n"
           "        CF_F64 x = CF_BITS_TO_F64(aa);\n"
           "        CF_F64 y = CF_BITS_TO_F64(bb);\n"
           "        CF_F64 z = CF_BITS_TO_F64(cc);\n"
           "        CF_F64 f = op == 3u ? z + x * y : op == 2u ? x * y :\n"
           "                   op == 1u ? x - y : x + y;\n"
           "        vv = CF_F64_TO_BITS(f);\n"
           "#endif\n"
           "      } else {\n"
           "        int64_t x = (int64_t)aa, y = (int64_t)bb, z = (int64_t)cc;\n"
           "        vv = (uint64_t)(op == 3u ? z + x * y : op == 2u ? x * y :\n"
           "                        op == 1u ? x - y : op == 4u ? x & y :\n"
           "                        op == 5u ? x | y : op == 6u ? x ^ y : x + y);\n"
           "      }\n"
           "      cf_vput64(&r, i, vv);\n"
           "    }\n"
           "  }\n"
           "  return r;\n"
           "}\n"
           "static inline uint64_t cf_vhsum(uint k, CfVec a) {\n"
           "  if (k == 0u) { uint64_t s = 0; for (uint i = 0; i < 16u; i++)\n"
           "    s += (int8_t)(a.u[i >> 3] >> (8u * (i & 7u))); return (uint64_t)s; }\n"
           "  if (k == 1u) { int64_t s = 0; for (uint i = 0; i < 4u; i++)\n"
           "    s += (int32_t)cf_vget32(a, i); return (uint64_t)s; }\n"
           "  if (k == 2u) { float f = 0; for (uint i = 0; i < 4u; i++)\n"
           "    f += cf_bits_f32(cf_vget32(a, i)); return (uint64_t)cf_bits_u32(f); }\n"
           "#ifdef CF_SOFT_F64\n"
           "  if (k == 3u) return cf_f64_add(a.u[0], a.u[1]);\n"
           "#else\n"
           "  if (k == 3u) { CF_F64 f = 0; for (uint i = 0; i < 2u; i++)\n"
           "    f += CF_BITS_TO_F64(a.u[i]); return (uint64_t)CF_F64_TO_BITS(f); }\n"
           "#endif\n"
           "  int64_t s = 0; for (uint i = 0; i < 2u; i++) s += (int64_t)a.u[i];\n"
           "  return (uint64_t)s;\n"
           "}\n\n", thread_qual, thread_qual);
}

static void emit_metal_types(void) {
    gpu_printf("#include <metal_stdlib>\nusing namespace metal;\n");
    if (uses_ordered_atomics())
        gpu_printf("#if __METAL_VERSION__ < 410\n"
                   "#error Ordered atomics require Metal Shading Language 4.1\n"
                   "#endif\n"
                   "#define CF_DEVICE device coherent(device)\n");
    else gpu_printf("#define CF_DEVICE device\n");
    gpu_printf(
               "#define CF_SOFT_F64\n"
               "#define CF_F64 uint64_t\n"
               "#define CF_F64_TO_BITS(x) (x)\n\n"
               "static inline uint cf_bits_u32(float f) { return as_type<uint>(f); }\n"
               "static inline float cf_bits_f32(uint u) { return as_type<float>(u); }\n\n");
    gpu_printf("%s",
#include "gpu_metal_f64.inc"
    );
    emit_device_helpers();
    emit_metal_string_pool();
}

static void emit_metal_global_init(void) {
    uint32_t count;
    const GlobalInit *inits = cf_global_initializers(&count);
    if (!count) return;

    gpu_printf("static inline void cf_init_store(device uchar *dst, uint64_t value, uint size) {\n"
               "  for (uint i = 0; i < size; i++) dst[i] = (uchar)(value >> (i * 8u));\n"
               "}\n"
               "kernel void cf_init_globals(device uchar *g [[buffer(0)]]) {\n");
    for (uint32_t i = 0; i < count; i++) {
        const GlobalInit *init = &inits[i];
        uint32_t off = init->data_off;
        unsigned width = cf_mem_width(init->mem_kind);
        switch (init->sym_kind) {
        case INIT_VALUE:
            gpu_printf("  cf_init_store(g + %u, 0x%llxULL, %uu);\n", off,
                       (unsigned long long)init->val, width);
            break;
        case INIT_MASKED_BYTE:
            gpu_printf("  g[%u] = (g[%u] & %uu) | %uu;\n", off, off,
                       255u & ~(unsigned)init->sym_id, (unsigned)init->val);
            break;
        case INIT_GLOBAL:
            gpu_printf("  cf_init_store(g + %u, (uint64_t)(g + %lld), %uu);\n", off,
                       (long long)(g_cf.globals[init->sym_id].data_off + init->val), width);
            break;
        case INIT_STRING:
            gpu_printf("  cf_init_store(g + %u, CF_STRING_TAG | %lldUL, %uu);\n", off,
                       (long long)init->val, width);
            break;
        case INIT_CORE:
            if (!g_cf.cores[init->sym_id].is_defined)
                cf_die(0, "GPU/Metal: global initializer references an undefined function");
            gpu_printf("  cf_init_store(g + %u, 0x%llxULL, %uu);\n", off,
                       (unsigned long long)(init->sym_id + 1u + (uint64_t)init->val), width);
            break;
        default:
            cf_die(0, "GPU/Metal: unsupported global initializer at data offset %u", off);
        }
    }
    gpu_printf("}\n\n");
}

#include "gpu_gfx1030.inc"

void cf_gpu_emit_source(void) {
    s_gpu_len = 0;
    s_persistent = false;
    s_ptx = (g_cf.target_arch == ARCH_CUDA);
    s_msl = (g_cf.target_arch == ARCH_METAL);
    s_hip = (g_cf.target_arch == ARCH_HIP);
    select_entry_core();
    if (g_cf.gpu_gfx103x) {
        if (!g_cf.gpu_bf16_batch)
            cf_die(0, "gfx103x requires a dense Chapel (x, bf16 weights, y, rows, cols, batch) projection");
        gfx1030_emit();
        return;
    }
    if (s_ptx) {
        unsigned sm = 70;
        bool alloc = false, release = false;
        s_ptx_shared_bytes = 0;
        s_ptx_local = false;
        for (unsigned c = 0; c < g_cf.core_count; c++) {
            if (!s_emit_core[c]) continue;
            const IPCore *entry = &g_cf.cores[c];
            for (uint32_t i = entry->start_node; i < entry->end_node; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->op == OP_STACK_ADDR && !(n->flags & FLAG_DEAD)) s_ptx_local = true;
                if (n->op != OP_EXTERN_CALL || (n->flags & FLAG_DEAD)) continue;
                const char *name = g_cf.externs[n->imm].name;
                if (!strcmp(name, "malloc")) alloc = true;
                if (!strcmp(name, "free")) release = true;
                if (!strcmp(name, "tanhf") && sm < 75) sm = 75;
                if ((!strcmp(name, "cf_cuda_mma_prefetch") || !strcmp(name, "cf_cuda_mma_pair")) &&
                    s_ptx_shared_bytes < 8192) s_ptx_shared_bytes = 8192;
                if (!strcmp(name, "cf_cuda_shared")) ptx_require_shared(i, false);
                if (!strcmp(name, "cf_cuda_shared_bytes")) ptx_require_shared(i, true);
                if (!strncmp(name, "cf_cuda_mma_", 12) || !strcmp(name, "cf_cuda_to_bf16") ||
                    !strcmp(name, "cf_cuda_warp_min_u32") ||
                    !strcmp(name, "cf_cuda_pack_bf16") || !strcmp(name, "cf_cuda_pack_f16")) sm = 80;
            }
        }
        gpu_printf("// CFabric PTX - generated, do not edit\n");
        if (g_cf.gpu_sm)
            gpu_printf(".version 9.0\n.target sm_%ua\n.address_size 64\n\n", g_cf.gpu_sm);
        else gpu_printf(".version 7.0\n.target sm_%u\n.address_size 64\n\n", sm);
        if (alloc) gpu_printf(".extern .func (.param .b64 p) malloc(.param .b64 size);\n");
        if (release) gpu_printf(".extern .func free(.param .b64 p);\n");
        if (g_cf.str_used) {
            gpu_printf(".global .align 8 .b8 cf_strings[%u] = {\n", g_cf.str_used);
            for (uint32_t i = 0; i < g_cf.str_used; i++) {
                if (i) gpu_printf(i % 32u == 0 ? ",\n" : ", ");
                gpu_printf("%u", (unsigned char)g_cf.str_pool[i]);
            }
            gpu_printf("\n};\n\n");
        }
    } else if (s_msl) {
        gpu_printf("// CFabric MSL — generated, do not edit\n");
        if (g_cf.structured_grid_body) {
            gpu_printf("#include <metal_stdlib>\nusing namespace metal;\n"
                       "#ifdef CFABRIC_MLX\n"
                       "static inline void cf_mlx_%u(thread const uint64_t *cf_args, uint cf_tid, "
                       "uint cf_grid_threads, uint cf_group = 1, uint cf_simd = 1) {\n#else\n"
                       "kernel void cf_k_%u(device uint64_t *cf_args, device uchar *cf_globals,\n"
                       "    uint cf_tid [[thread_position_in_grid]], uint cf_grid_threads [[threads_per_grid]],\n"
                       "    uint cf_group [[dispatch_threads_per_threadgroup]], uint cf_simd [[threads_per_simdgroup]]) {\n"
                       "#endif\n%s}\n", s_entry_core, s_entry_core, g_cf.structured_grid_body);
            return;
        }
        emit_metal_types();
        if (g_cf.cli_flags & CLI_GPU_RUN) emit_metal_global_init();
    } else {
        if (g_cf.structured_grid_body) {
            gpu_printf("// CFabric HIP Chapel grid\n"
                       "static __device__ inline void cf_chapel_grid_at(const unsigned long long *args, unsigned cf_block) {\n%s}\n"
                       "static __device__ inline void cf_chapel_grid(const unsigned long long *args) {\n"
                       "  cf_chapel_grid_at(args, blockIdx.x);\n}\n"
                       "extern \"C\" __global__ void cf_k_%u(unsigned long long *args, unsigned char *) {\n"
                       "  cf_chapel_grid(args);\n}\n", g_cf.structured_grid_body, s_entry_core);
            return;
        }
        /* HIP is compiled by hiprtc as C++. <stdint.h> conflicts with HIP's own
         * fixed-width typedefs in ROCm 5.x, so declare the ABI-matching types
         * locally. CF_DEVICE maps the shared helpers' MSL address-space keyword
         * to empty on HIP; `inline` gains __device__ so every helper is
         * device-callable. */
        gpu_printf("// CFabric HIP — generated, do not edit\n"
                   "#define CF_DEVICE\n"
                   "#define inline __device__ inline\n"
                   "#define CF_F64 double\n"
                   "#define CF_BITS_TO_F64(b) cf_bits_f64(b)\n"
                   "#define CF_F64_TO_BITS(x) cf_bits_u64(x)\n"
                   "typedef signed char int8_t;\n"
                   "typedef unsigned char uint8_t;\n"
                   "typedef short int16_t;\n"
                   "typedef unsigned short uint16_t;\n"
                   "typedef int int32_t;\n"
                   "typedef unsigned int uint32_t;\n"
                   "typedef long long int64_t;\n"
                   "typedef unsigned long long uint64_t;\n"
                   "typedef unsigned int uint;\n"
                   "typedef unsigned short ushort;\n"
                   "typedef unsigned char uchar;\n\n");
        /* The optimizer can strength-reduce float work into bit shifts; make
         * the bit casts explicit, and keep FP64 native on HIP. */
        gpu_printf("static inline uint32_t cf_bits_u32(float f) {\n"
                   "    union { float f; uint32_t u; } x; x.f = f; return x.u; }\n"
                   "static inline float cf_bits_f32(uint32_t u) {\n"
                   "    union { float f; uint32_t u; } x; x.u = u; return x.f; }\n"
                   "static inline uint64_t cf_bits_u64(double f) {\n"
                   "    union { double f; uint64_t u; } x; x.f = f; return x.u; }\n"
                   "static inline double cf_bits_f64(uint64_t u) {\n"
                   "    union { double f; uint64_t u; } x; x.u = u; return x.f; }\n\n"
                   "static inline uint cf_d64_to_f32(uint64_t d) {\n"
                   "  return cf_bits_u32((float)cf_bits_f64(d)); }\n"
                   "static inline uint64_t cf_f32_to_d64(uint f) {\n"
                   "  return cf_bits_u64((double)cf_bits_f32(f)); }\n\n");
        emit_device_helpers();
    }
    emit_core(&g_cf.cores[s_entry_core]);
    s_gpu_src[s_gpu_len] = '\0';
}

const char *cf_gpu_kernel_filter(void) { return s_kernel_filter; }

void cf_gpu_set_kernel_filter(const char *name) {
    s_kernel_filter[0] = '\0';
    if (name) snprintf(s_kernel_filter, sizeof(s_kernel_filter), "%s", name);
}

void cf_gpu_emit_persistent(void) {
    if (g_cf.target_arch == ARCH_CUDA)
        cf_die(0, "GPU/CUDA: persistent dispatch is unavailable");
    s_gpu_len = 0;
    s_ptx = false;
    s_msl = (g_cf.target_arch == ARCH_METAL);
    s_hip = (g_cf.target_arch == ARCH_HIP);
    s_persistent = true;
    select_entry_core();
    if (s_msl) {
        gpu_printf("// CFabric persistent MSL — generated, do not edit\n");
        emit_metal_types();
    } else {
        gpu_printf("// CFabric persistent HIP — generated, do not edit\n"
                   "#define CF_DEVICE\n"
                   "#define inline __device__ inline\n"
                   "#define CF_F64 double\n"
                   "#define CF_BITS_TO_F64(b) cf_bits_f64(b)\n"
                   "#define CF_F64_TO_BITS(x) cf_bits_u64(x)\n"
                   "typedef signed char int8_t;\n"
                   "typedef unsigned char uint8_t;\n"
                   "typedef short int16_t;\n"
                   "typedef unsigned short uint16_t;\n"
                   "typedef int int32_t;\n"
                   "typedef unsigned int uint32_t;\n"
                   "typedef long long int64_t;\n"
                   "typedef unsigned long long uint64_t;\n"
                   "typedef unsigned int uint;\n"
                   "typedef unsigned short ushort;\n"
                   "typedef unsigned char uchar;\n\n"
                   "static inline uint32_t cf_bits_u32(float f) {\n"
                   "    union { float f; uint32_t u; } x; x.f = f; return x.u; }\n"
                   "static inline float cf_bits_f32(uint32_t u) {\n"
                   "    union { float f; uint32_t u; } x; x.u = u; return x.f; }\n"
                   "static inline uint64_t cf_bits_u64(double f) {\n"
                   "    union { double f; uint64_t u; } x; x.f = f; return x.u; }\n"
                   "static inline double cf_bits_f64(uint64_t u) {\n"
                   "    union { double f; uint64_t u; } x; x.u = u; return x.f; }\n\n"
                   "static inline uint cf_d64_to_f32(uint64_t d) {\n"
                   "  return cf_bits_u32((float)cf_bits_f64(d)); }\n"
                   "static inline uint64_t cf_f32_to_d64(uint f) {\n"
                   "  return cf_bits_u64((double)cf_bits_f32(f)); }\n\n");
        emit_device_helpers();
    }
    emit_core(&g_cf.cores[s_entry_core]);
    s_gpu_src[s_gpu_len] = '\0';
}

uint32_t cf_gpu_device_extra_bytes(unsigned threads) {
    uint32_t base = ((g_cf.data_used + 7u) & ~7u) + 8u + (1024u * 1024u);
    uint32_t t = threads ? threads : 1u;
    return base + t * s_frame_stride;
}

uint32_t cf_gpu_entry_core(void) { return s_entry_core; }
