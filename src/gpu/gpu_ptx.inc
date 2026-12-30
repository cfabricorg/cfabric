static unsigned s_ptx_shared_bytes;
static bool s_ptx_local;

/* All calls, including those in device functions, address the same block
 * scratch array. Size it before emitting the module-level declaration. */
static void ptx_require_shared(uint32_t idx, bool sized) {
    const unsigned limit = 16384;
    int64_t bytes = limit;
    if (sized) {
        const Node *arg = idx ? &g_cf.nodes[idx - 1] : NULL;
        if (g_cf.nodes[idx].aux != 1 || !arg || arg->op != OP_ARG ||
            (arg->flags & FLAG_DEAD) || arg->in0 == WIRE_NONE || g_cf.nodes[arg->in0].op != OP_CONST)
            cf_die(0, "GPU/CUDA: cf_cuda_shared_bytes requires a constant byte count");
        bytes = g_cf.consts[g_cf.nodes[arg->in0].imm];
        if (bytes < 1 || bytes > limit)
            cf_die(0, "GPU/CUDA: cf_cuda_shared_bytes requires 1..%u bytes", limit);
    }
    if (bytes > s_ptx_shared_bytes) s_ptx_shared_bytes = (unsigned)bytes;
}

enum { PTX_SCRATCH = 1, PTX_OTHER = 2 };

static bool ptx_scratch_call(const Node *n) {
    if (n->op != OP_EXTERN_CALL) return false;
    const char *name = g_cf.externs[n->imm].name;
    return !strcmp(name, "cf_cuda_shared") || !strcmp(name, "cf_cuda_shared_bytes");
}

/* Only the low 32 bits of (i+k)*stride reach a block-relative address.
 * Fold a fixed row offset into the instruction so adjacent accesses can
 * reuse the scaled index, including after an unsigned 32-bit cast. */
static uint16_t ptx_shared_index(uint16_t index, unsigned scale, int *offset) {
    const Node *v = &g_cf.nodes[index];
    if (v->op == OP_UXTW) v = &g_cf.nodes[v->in0];
    if (v->op != OP_ADD_IMM) return index;
    int64_t delta = *offset + (int64_t)v->imm * (1u << scale);
    if (delta < 0 || delta >= s_ptx_shared_bytes) return index;
    *offset = (int)delta;
    return v->in0;
}

/* PTX wires carry raw bits in .b64 registers. Typed narrow loads extend
 * directly, and narrow stores truncate the source register. */
static void emit_ptx_memory(uint32_t idx, const Node *n, const char *core, const uint8_t *origins) {
    const char *type = NULL;
    switch (MEM_AUX_KIND(n->aux)) {
    case MEM_I8: type = "s8"; break;
    case MEM_U8: type = "u8"; break;
    case MEM_I16: type = "s16"; break;
    case MEM_U16: type = "u16"; break;
    case MEM_I32: type = "s32"; break;
    case MEM_U32: case MEM_F32: type = "u32"; break;
    case MEM_I64: case MEM_F64: type = "u64"; break;
    default: reject(n->op, idx, core, n); return;
    }
    const Node *p = n->in0 == WIRE_NONE ? NULL : &g_cf.nodes[n->in0];
    bool shared = s_ptx_shared_bytes && p && (ptx_scratch_call(p) ||
                  (p->op == OP_FFLOP_RD && (unsigned)p->imm < MAX_LOCALS && origins[p->imm] == PTX_SCRATCH));
    const char *space = shared ? ".shared" : (s_ptx_shared_bytes || s_ptx_local ? "" : ".global");
    char base[32];
    unsigned scale = MEM_AUX_SCALE(n->aux);
    int offset = n->imm;
    if (shared) {
        /* Both scratch intrinsics return the very start of cf_scratch.
         * Use block-relative offsets directly, even in a 64-bit module. */
        gpu_printf("  mov.u32 %%t1, cf_scratch;\n");
        if (n->in1 != WIRE_NONE) {
            uint16_t index = ptx_shared_index(n->in1, scale, &offset);
            gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n", index);
            gpu_printf("  mad.lo.u32 %%t1, %%t0, %u, %%t1;\n", 1u << scale);
        }
        strcpy(base, "%t1");
    } else {
        reg(base, sizeof(base), n->in0);
        if (n->in1 != WIRE_NONE) {
            if (scale)
                gpu_printf("  mad.lo.u64 %%addr, %%r%u, %u, %s;\n", n->in1, 1u << scale, base);
            else
                gpu_printf("  add.u64 %%addr, %%r%u, %s;\n", n->in1, base);
            strcpy(base, "%addr");
        }
    }
    if (n->op == OP_MEM_LD)
        gpu_printf("  ld%s.%s %%r%u, [%s%+d];\n", space, type, idx, base, offset);
    else
        gpu_printf("  st%s.%s [%s%+d], %%r%u;\n", space, type, base, offset, n->in2);
}

/* Keep IEEE bit patterns across argument slots, locals and memory. ptxas
 * coalesces the low-word extracts around single-precision instructions. */
static void emit_ptx_float(uint32_t idx, const Node *n) {
    bool single = is_f32(idx);
    char a[32], b[32], c[32], d[32];
    reg(a, sizeof(a), n->in0);
    reg(b, sizeof(b), n->in1);
    reg(c, sizeof(c), n->in2);
    reg(d, sizeof(d), idx);
    bool from_int = n->op == OP_ITOF || n->op == OP_UTOF;
    bool to_int = n->op == OP_FTOI || n->op == OP_FTOU;
    bool compare = n->op == OP_FCMP || n->op == OP_BR_FCMP;
    if (compare || to_int) single = is_f32(n->in0);
    if (n->op == OP_F64_TO_F32) single = true;
    if (n->op == OP_F32_TO_F64) single = false;
    if ((single && !from_int && n->op != OP_F64_TO_F32) || n->op == OP_F32_TO_F64) {
        gpu_printf("  cvt.u32.u64 %%t0, %s;\n", a);
        strcpy(a, "%t0");
        if (n->in1 != WIRE_NONE) {
            gpu_printf("  cvt.u32.u64 %%t1, %s;\n", b);
            strcpy(b, "%t1");
        }
        if (n->op == OP_DSP_FMADD || n->op == OP_DSP_FMSUB) {
            gpu_printf("  cvt.u32.u64 %%t2, %s;\n", c);
            strcpy(c, "%t2");
        }
    }
    const char *type = single ? "f32" : "f64";
    if (compare) {
        gpu_printf("  setp.%s.%s %%p0, %s, %s;\n",
                   n->aux == CC_NE ? "neu" : cc_ptx(n->aux), type, a, b);
        if (n->op == OP_BR_FCMP) gpu_printf("  @%%p0 bra $L%u;\n", (unsigned)n->imm);
        else gpu_printf("  selp.u64 %s, 1, 0, %%p0;\n", d);
        return;
    }
    if (to_int) {
        gpu_printf("  cvt.rzi.%s.%s %s, %s;\n", n->op == OP_FTOI ? "s64" : "u64", type, d, a);
        return;
    }
    if (single) strcpy(d, "%t3");
    switch (n->op) {
    case OP_ITOF: case OP_UTOF:
        gpu_printf("  cvt.rn.%s.%s %s, %s;\n", type, n->op == OP_ITOF ? "s64" : "u64", d, a);
        break;
    case OP_F32_TO_F64: case OP_F64_TO_F32:
        gpu_printf("  cvt.%s %s, %s;\n", single ? "rn.f32.f64" : "f64.f32", d, a);
        break;
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        if (n->op == OP_DSP_FMSUB) {
            gpu_printf("  neg.%s %s, %s;\n", type, d, a);
            strcpy(a, d);
        }
        gpu_printf("  fma.rn.%s %s, %s, %s, %s;\n", type, d, a, b, c);
        break;
    case OP_FNEG: case OP_FABS: case OP_FSQRT:
        gpu_printf("  %s.%s %s, %s;\n", n->op == OP_FNEG ? "neg" :
                   n->op == OP_FABS ? "abs" : "sqrt.rn", type, d, a);
        break;
    case OP_FFLOOR:
        gpu_printf("  cvt.rmi.%s.%s %s, %s;\n", type, type, d, a);
        break;
    default:
        gpu_printf("  %s.%s %s, %s, %s;\n",
                   n->op == OP_FADD ? "add.rn" : n->op == OP_FSUB ? "sub.rn" :
                   n->op == OP_FMUL ? "mul.rn" : n->op == OP_FDIV ? "div.rn" :
                   n->op == OP_FMIN ? "min" : "max", type, d, a, b);
    }
    if (single) gpu_printf("  cvt.u64.u32 %%r%u, %%t3;\n", idx);
}

/* A byte scale clamp can otherwise become two 32-bit compares and a
 * select. Only narrow when the source wire is known to be zero extended. */
static bool emit_ptx_minmax(uint32_t idx, const Node *n) {
    if (n->aux < CC_LO || n->aux > CC_HS || n->imm < 0) return false;
    unsigned x = n->in2;
    if (n->in0 != x && n->in1 != x) return false;
    const Node *bound = &g_cf.nodes[n->in0 == x ? n->in1 : n->in0];
    if (bound->op != OP_CONST || g_cf.consts[bound->imm] != n->imm) return false;
    const Node *v = &g_cf.nodes[x];
    /* Inlined helpers can leave a local write/read pair. Take only the
     * width proof from an immediately preceding write. Keep the actual
     * read as the operand, and never search across a branch or label. */
    if (v->op == OP_FFLOP_RD && x > g_cf.cores[s_cur_core].start_node) {
        const Node *wr = &g_cf.nodes[x - 1];
        if (wr->op == OP_FFLOP_WR && !(wr->flags & FLAG_DEAD) &&
            wr->imm == v->imm && wr->in0 != WIRE_NONE)
            v = &g_cf.nodes[wr->in0];
    }
    if (v->op == OP_MEM_LD) {
        unsigned kind = MEM_AUX_KIND(v->aux);
        if (kind != MEM_U8 && kind != MEM_U16 && kind != MEM_U32) return false;
    } else if (v->op != OP_UXTB && v->op != OP_UXTH && v->op != OP_UXTW) {
        return false;
    }
    bool lower = n->aux == CC_LO || n->aux == CC_LS;
    bool minimum = lower == (n->in0 == x);
    gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  %s.u32 %%t0, %%t0, %d;\n"
               "  cvt.u64.u32 %%r%u, %%t0;\n", x, minimum ? "min" : "max", n->imm, idx);
    return true;
}

static bool emit_ptx_node(uint32_t idx, const Node *n) {
    unsigned a = n->in0, b = n->in1, c = n->in2;
    switch (n->op) {
    case OP_STACK_ADDR:
        gpu_printf("  mov.u64 %%addr, cf_frame;\n  cvta.local.u64 %%r%u, %%addr;\n", idx);
        if (n->imm) gpu_printf("  add.u64 %%r%u, %%r%u, %d;\n", idx, idx, n->imm);
        break;
    case OP_MEM_BLOCK:
        if (n->imm <= 0) break;
        gpu_printf("  {\n    .reg .b64 dst, src;\n    mov.b64 dst, %%r%u;\n", a);
        if (b != WIRE_NONE) gpu_printf("    mov.b64 src, %%r%u;\n", b);
        else gpu_printf("    mov.u32 %%t1, 0;\n");
        gpu_printf("    mov.u32 %%t0, %d;\n$copy%u:\n", n->imm, idx);
        if (b != WIRE_NONE) gpu_printf("    ld.u8 %%t1, [src];\n    add.u64 src, src, 1;\n");
        gpu_printf("    st.u8 [dst], %%t1;\n    add.u64 dst, dst, 1;\n"
                   "    sub.u32 %%t0, %%t0, 1;\n    setp.ne.u32 %%p0, %%t0, 0;\n"
                   "    @%%p0 bra $copy%u;\n  }\n", idx);
        break;
    case OP_SHL: case OP_ASR: case OP_LSR:
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  and.b32 %%t0, %%t0, 63;\n"
                   "  %s %%r%u, %%r%u, %%t0;\n", b,
                   n->op == OP_SHL ? "shl.b64" : n->op == OP_ASR ? "shr.s64" : "shr.u64", idx, a);
        break;
    case OP_BR_CMP_IMM:
        gpu_printf("  setp.%s.%s %%p0, %%r%u, %d;\n  @%%p0 bra $L%u;\n",
                   cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", a, (int16_t)n->next, (unsigned)n->imm);
        break;
    case OP_ABS:
        gpu_printf("  abs.s64 %%r%u, %%r%u;\n", idx, a);
        break;
    case OP_NEG: case OP_BITNOT:
        gpu_printf("  %s %%r%u, %%r%u;\n", n->op == OP_NEG ? "neg.s64" : "not.b64", idx, a);
        break;
    case OP_LNOT:
        gpu_printf("  setp.eq.u64 %%p0, %%r%u, 0;\n  selp.u64 %%r%u, 1, 0, %%p0;\n", a, idx);
        break;
    case OP_POPCNT: case OP_CTZ: case OP_CLZ:
        if (n->op == OP_CTZ) gpu_printf("  brev.b64 %%addr, %%r%u;\n  clz.b64 %%t0, %%addr;\n", a);
        else gpu_printf("  %s.b64 %%t0, %%r%u;\n", n->op == OP_POPCNT ? "popc" : "clz", a);
        gpu_printf("  cvt.u64.u32 %%r%u, %%t0;\n", idx);
        break;
    case OP_SDIV: case OP_UDIV: case OP_SMOD: case OP_UMOD:
        gpu_printf("  %s.%s %%r%u, %%r%u, %%r%u;\n",
                   n->op == OP_SDIV || n->op == OP_UDIV ? "div" : "rem",
                   n->op == OP_SDIV || n->op == OP_SMOD ? "s64" : "u64", idx, a, b);
        break;
    case OP_SMULH:
        gpu_printf("  mul.hi.s64 %%r%u, %%r%u, %%r%u;\n", idx, a, b);
        break;
    case OP_MULHI32:
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  cvt.u32.u64 %%t1, %%r%u;\n"
                   "  mul.hi.u32 %%t0, %%t0, %%t1;\n  cvt.u64.u32 %%r%u, %%t0;\n", a, b, idx);
        break;
    case OP_DSP_MADD:
        gpu_printf("  mad.lo.u64 %%r%u, %%r%u, %%r%u, %%r%u;\n", idx, a, b, c);
        break;
    case OP_DSP_MSUB:
        gpu_printf("  mul.lo.u64 %%addr, %%r%u, %%r%u;\n  sub.u64 %%r%u, %%r%u, %%addr;\n", a, b, idx, c);
        break;
    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
        gpu_printf("  %s %%addr, %%r%u, %u;\n  add.u64 %%r%u, %%r%u, %%addr;\n",
                   n->op == OP_DSP_ADD_SHL ? "shl.b64" : "shr.s64", b, n->aux, idx, a);
        break;
    case OP_MUX_CMP_IMM:
        if (emit_ptx_minmax(idx, n)) break;
        gpu_printf("  setp.%s.%s %%p0, %%r%u, %d;\n  selp.u64 %%r%u, %%r%u, %%r%u, %%p0;\n",
                   cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", c, n->imm, idx, a, b);
        break;
    case OP_MUX_TST1:
        gpu_printf("  and.b64 %%addr, %%r%u, 1;\n  setp.eq.u64 %%p0, %%addr, 0;\n"
                   "  add.u64 %%addr, %%r%u, %u;\n  selp.u64 %%r%u, %%r%u, %%addr, %%p0;\n",
                   c, b, n->aux, idx, a);
        break;
    default: return false;
    }
    return true;
}



/* The C frontend places all arguments immediately before the call, after
 * evaluating nested expressions. Read them in source order, not ABI order. */
static bool emit_ptx_builtin(uint32_t idx, const Node *n, const char *name) {
    if (strncmp(name, "cf_cuda_", 8)) return false;
    name += 8;
    unsigned args[4] = {0};
    unsigned count = n->aux;
    if (count > 4 || count > idx) cf_die(0, "GPU/CUDA: invalid arguments to %s", name);
    for (unsigned i = 0; i < count; i++) {
        const Node *arg = &g_cf.nodes[idx - count + i];
        if (arg->op != OP_ARG || arg->in0 == WIRE_NONE || (arg->flags & FLAG_DEAD))
            cf_die(0, "GPU/CUDA: missing argument to %s", name);
        args[i] = arg->in0;
    }
    unsigned base = 0;
    const char *indexed = !strcmp(name, "mma_zero_at") ? "mma_zero" :
                          !strcmp(name, "mma_read_at") ? "mma_read" :
                          !strcmp(name, "mma_accum_f16_at") ? "mma_accum_f16" :
                          !strcmp(name, "mma_accum_bf16_at") ? "mma_accum_bf16" : NULL;
    if (indexed) {
        if (!count || g_cf.nodes[args[0]].op != OP_CONST ||
            (uint64_t)g_cf.consts[g_cf.nodes[args[0]].imm] >= 16)
            cf_die(0, "GPU/CUDA: cf_cuda_%s requires a constant slot in 0..15", name);
        base = 4 * (unsigned)g_cf.consts[g_cf.nodes[args[0]].imm];
        name = indexed;
        count--;
        for (unsigned j = 0; j < count; j++) args[j] = args[j + 1];
    }
    /* Two pages of four 256-word planes. Each lane only consumes its own
     * transfers, so independent warps need no block-wide synchronization. */
    if ((count == 2 && !strcmp(name, "mma_prefetch")) ||
        (count == 1 && !strcmp(name, "mma_pair"))) {
        gpu_printf("  mov.u32 %%t0, %%tid.x;\n  mov.u32 %%t1, cf_scratch;\n"
                   "  mad.lo.u32 %%t1, %%t0, 4, %%t1;\n"
                   "  cvt.u32.u64 %%t2, %%r%u;\n"
                   "  and.b32 %%t2, %%t2, %u;\n  mad.lo.u32 %%t1, %%t2, 256, %%t1;\n",
                   args[count-1], count == 2 ? 16u : 24u);
        if (count == 2) {
            for (unsigned j = 0; j < 4; j++)
                gpu_printf("  cp.async.ca.shared.global [%%t1+%u], [%%r%u+%u], 4;\n",
                           j*1024, args[0], j*128);
            gpu_printf("  cp.async.commit_group;\n");
        } else {
            gpu_printf("  ld.shared.u32 %%t2, [%%t1];\n  ld.shared.u32 %%t3, [%%t1+1024];\n"
                       "  mov.b64 %%r%u, {%%t2,%%t3};\n", idx);
        }
        return true;
    }
    if (!count && (!strcmp(name, "mma_wait_next") || !strcmp(name, "mma_drain"))) {
        gpu_printf("  cp.async.wait_group %u;\n", !strcmp(name, "mma_wait_next") ? 1u : 0u);
        return true;
    }
    if ((!count && !strcmp(name, "shared")) || (count == 1 && !strcmp(name, "shared_bytes"))) {
        gpu_printf("  mov.u64 %%addr, cf_scratch;\n  cvta.shared.u64 %%r%u, %%addr;\n", idx);
        return true;
    }
    if (!count) {
        const char *special = !strcmp(name, "thread") ? "tid.x" :
                              !strcmp(name, "block") ? "ctaid.x" :
                              !strcmp(name, "block_y") ? "ctaid.y" :
                              !strcmp(name, "block_z") ? "ctaid.z" :
                              !strcmp(name, "block_size") ? "ntid.x" :
                              !strcmp(name, "grid_size") ? "nctaid.x" :
                              !strcmp(name, "lane") ? "laneid" : NULL;
        if (special)
            gpu_printf("  mov.u32 %%t0, %%%s;\n  cvt.u64.u32 %%r%u, %%t0;\n", special, idx);
        else if (!strcmp(name, "mma_zero")) {
            for (unsigned j = 0; j < 4; j++) gpu_printf("  mov.b32 %%mma%u, 0;\n", base + j);
        }
        else if (!strcmp(name, "barrier")) gpu_printf("  bar.sync 0;\n");
        else return false;
        return true;
    }
    if (count == 1 && !strcmp(name, "mma_read")) {
        /* ptxas folds the selectors when the component is a constant. */
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n"
                   "  and.b32 %%t1, %%t0, 1;\n  setp.eq.u32 %%p0, %%t1, 0;\n"
                   "  selp.b32 %%t2, %%mma%u, %%mma%u, %%p0;\n"
                   "  selp.b32 %%t3, %%mma%u, %%mma%u, %%p0;\n"
                   "  setp.lt.u32 %%p0, %%t0, 2;\n"
                   "  selp.b32 %%t0, %%t2, %%t3, %%p0;\n  cvt.u64.u32 %%r%u, %%t0;\n",
                   args[0], base, base + 1, base + 2, base + 3, idx);
        return true;
    }
    bool accum = count == 3 && (!strcmp(name, "mma_accum_f16") || !strcmp(name, "mma_accum_bf16"));
    if (accum || (count == 4 && (!strcmp(name, "mma_f16") || !strcmp(name, "mma_bf16")))) {
        const char *type = name + (accum ? 10 : 4);
        char fragment[48];
        if (accum)
            snprintf(fragment, sizeof fragment, "{%%mma%u,%%mma%u,%%mma%u,%%mma%u}",
                     base, base + 1, base + 2, base + 3);
        const char *dest = accum ? fragment : "{acc0,acc1,acc2,acc3}";
        const unsigned *ab = args + !accum;
        gpu_printf("  {\n    .reg .b32 a<4>, b<2>;\n"
                   "    mov.b64 {a0,a1}, %%r%u;\n    mov.b64 {a2,a3}, %%r%u;\n"
                   "    mov.b64 {b0,b1}, %%r%u;\n", ab[0], ab[1], ab[2]);
        if (!accum)
            gpu_printf("    .reg .f32 acc<4>;\n    ld.v4.f32 %s, [%%r%u];\n", dest, args[0]);
        gpu_printf("    mma.sync.aligned.m16n8k16.row.col.f32.%s.%s.f32\n"
                   "      %s, {a0,a1,a2,a3}, {b0,b1}, %s;\n", type, type, dest, dest);
        if (!accum) gpu_printf("    st.v4.f32 [%%r%u], %s;\n", args[0], dest);
        gpu_printf("  }\n");
        return true;
    }
    if (count == 1 && (!strcmp(name, "to_f16") || !strcmp(name, "to_bf16"))) {
        gpu_printf("  {\n    .reg .b16 h;\n    cvt.u32.u64 %%t0, %%r%u;\n"
                   "    cvt.rn.%s.f32 h, %%t0;\n    cvt.u64.u16 %%r%u, h;\n  }\n",
                   args[0], name + 3, idx);
        return true;
    }
    if (count == 2 && (!strcmp(name, "sub_f16x2") || !strcmp(name, "mul_f16x2"))) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  cvt.u32.u64 %%t1, %%r%u;\n"
                   "  %s.rn.f16x2 %%t0, %%t0, %%t1;\n  cvt.u64.u32 %%r%u, %%t0;\n",
                   args[0], args[1], name[0] == 's' ? "sub" : "mul", idx);
        return true;
    }
    bool scaled = count == 2 && !strcmp(name, "scaled_e2m1x4");
    if (scaled && !g_cf.gpu_sm)
        cf_die(0, "GPU/CUDA: cf_cuda_scaled_e2m1x4 requires --gpu-sm=100a, 110a or 120a");
    if (scaled || (g_cf.gpu_sm && count == 1 && !strcmp(name, "unpack_e2m1x4"))) {
        gpu_printf("  {\n    .reg .b8 x,y;\n    .reg .b16 u;\n    .reg .b32 lo,hi;\n"
                   "    cvt.u16.u64 u, %%r%u;\n    mov.b16 {x,y}, u;\n"
                   "    cvt.rn.f16x2.e2m1x2 lo, x;\n"
                   "    cvt.rn.f16x2.e2m1x2 hi, y;\n", args[0]);
        if (scaled)
            gpu_printf("    .reg .b8 s;\n    .reg .b32 scale;\n"
                       "    cvt.u8.u64 s, %%r%u;\n    mov.b16 u, {s,s};\n"
                       "    cvt.rn.f16x2.e4m3x2 scale, u;\n"
                       "    mul.rn.f16x2 lo, lo, scale;\n"
                       "    mul.rn.f16x2 hi, hi, scale;\n", args[1]);
        gpu_printf("    mov.b64 %%r%u, {lo,hi};\n  }\n", idx);
        return true;
    }
    if (count == 1 && !strcmp(name, "unpack_e2m1x4")) {
        /* All eight magnitudes have a zero low byte in binary16.
         * PRMT selects a high byte per nibble. The sign bit is inverted
         * in the table. An unmasked selector returns 1 for positive codes
         * and the replicated sign of 1 (zero) for negative codes. */
        gpu_printf("  {\n    .reg .b32 codes, mag, flip, lo, hi;\n"
                   "    cvt.u32.u64 codes, %%r%u;\n"
                   "    and.b32 mag, codes, 0x7777;\n"
                   "    prmt.b32 mag, 0xbebcb880, 0xc6c4c2c0, mag;\n"
                   "    prmt.b32 flip, 0x01010101, 0x01010101, codes;\n"
                   "    shl.b32 flip, flip, 7;\n"
                   "    xor.b32 mag, mag, flip;\n"
                   "    prmt.b32 lo, mag, 0, 0x1404;\n"
                   "    prmt.b32 hi, mag, 0, 0x3424;\n"
                   "    mov.b64 %%r%u, {lo, hi};\n  }\n", args[0], idx);
        return true;
    }
    if (count == 1 && !strcmp(name, "load_stream_u32")) {
        gpu_printf("  ld.global.cs.u32 %%r%u, [%%r%u];\n", idx, args[0]);
        return true;
    }
    if (count == 1 && !strcmp(name, "load_f32x2")) {
        gpu_printf("  ld.global.b64 %%r%u, [%%r%u];\n", idx, args[0]);
        return true;
    }
    if (count == 3 && !strcmp(name, "store_f32x2")) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n"
                   "  cvt.u32.u64 %%t1, %%r%u;\n"
                   "  st.global.v2.b32 [%%r%u], {%%t0, %%t1};\n",
                   args[1], args[2], args[0]);
        return true;
    }
    if (count == 1 && !strcmp(name, "uint_as_float")) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n", args[0]);
    } else if (count == 1 && !strcmp(name, "from_e4m3")) {
        if (!g_cf.gpu_sm)
            cf_die(0, "GPU/CUDA: cf_cuda_from_e4m3 requires --gpu-sm=100a, 110a or 120a");
        /* E4M3 values fit exactly in FP16. Only the low byte and the
         * corresponding low half of the packed conversion are live. */
        gpu_printf("  {\n    .reg .b16 pair,lo,hi;\n    .reg .b32 halves;\n"
                   "    cvt.u16.u64 pair, %%r%u;\n    cvt.rn.f16x2.e4m3x2 halves, pair;\n"
                   "    mov.b32 {lo,hi}, halves;\n    cvt.f32.f16 %%t0, lo;\n  }\n", args[0]);
    } else if (count == 1 && !strcmp(name, "from_bf16")) {
        /* BF16 shares its exponent and high significand bits with FP32. */
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  shl.b32 %%t0, %%t0, 16;\n", args[0]);
    } else if (count == 1 && !strcmp(name, "from_f16")) {
        /* Select a half lane directly from a packed word. The optional
         * unsigned-short cast preserves the low 16 bits of the shift. */
        unsigned src = args[0], lane = 0;
        if (g_cf.nodes[src].op == OP_UXTH) src = g_cf.nodes[src].in0;
        const Node *word = &g_cf.nodes[src];
        if (word->op == OP_LSR_IMM && word->aux <= 48 && !(word->aux % 16)) {
            src = word->in0;
            lane = word->aux / 16u;
        }
        gpu_printf("  {\n    .reg .b16 h<4>;\n    mov.b64 {h0,h1,h2,h3}, %%r%u;\n"
                   "    cvt.f32.f16 %%t0, h%u;\n  }\n", src, lane);
    } else if (count == 2 && (!strcmp(name, "pack_f16") || !strcmp(name, "pack_bf16"))) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  cvt.u32.u64 %%t1, %%r%u;\n"
                   "  cvt.rn.%sx2.f32 %%t0, %%t1, %%t0;\n", args[0], args[1], name + 5);
    } else if (count == 2 && !strcmp(name, "atomic_add")) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  atom.add.f32 %%t0, [%%r%u], %%t0;\n",
                   args[1], args[0]);
    } else if (count == 1 && !strcmp(name, "ballot")) {
        gpu_printf("  setp.ne.u64 %%p0, %%r%u, 0;\n"
                   "  vote.sync.ballot.b32 %%t0, %%p0, 0xffffffff;\n", args[0]);
    } else if (count == 1 && !strcmp(name, "warp_min_u32")) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n"
                   "  redux.sync.min.u32 %%t0, %%t0, 0xffffffff;\n", args[0]);
    } else if (count == 2 && (!strcmp(name, "shuffle_down") || !strcmp(name, "shuffle_xor") ||
                              !strcmp(name, "shuffle_index"))) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  cvt.u32.u64 %%t1, %%r%u;\n"
                   "  shfl.sync.%s.b32 %%t0, %%t0, %%t1, 31, 0xffffffff;\n",
                   args[0], args[1], !strcmp(name, "shuffle_down") ? "down" :
                   !strcmp(name, "shuffle_index") ? "idx" : "bfly");
    } else if (count == 1 && (!strcmp(name, "sum4") || !strcmp(name, "sum8") || !strcmp(name, "sum16"))) {
        /* Adjacent groups can finish on different iterations. Only name
         * lanes in this row, including when the final warp has idle groups. */
        unsigned width = !strcmp(name, "sum4") ? 4 : !strcmp(name, "sum8") ? 8 : 16;
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  mov.u32 %%t2, %%laneid;\n"
                   "  and.b32 %%t2, %%t2, %u;\n  shl.b32 %%t3, %u, %%t2;\n",
                   args[0], 32-width, (1u << width)-1);
        for (unsigned delta = width/2; delta; delta >>= 1)
            gpu_printf("  shfl.sync.bfly.b32 %%t1, %%t0, %u, 31, %%t3;\n"
                       "  add.rn.f32 %%t0, %%t0, %%t1;\n", delta);
    } else if (count == 1 && (!strcmp(name, "warp_sum") || !strcmp(name, "warp_max"))) {
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n", args[0]);
        for (unsigned mask = 16; mask; mask >>= 1)
            gpu_printf("  shfl.sync.bfly.b32 %%t1, %%t0, %u, 31, 0xffffffff;\n"
                       "  %s.f32 %%t0, %%t0, %%t1;\n", mask,
                       !strcmp(name, "warp_sum") ? "add.rn" : "max");
    } else if (count == 1) {
        const char *op = !strcmp(name, "rsqrt") ? "rsqrt" :
                         !strcmp(name, "exp2") ? "ex2" : !strcmp(name, "log2") ? "lg2" : NULL;
        if (!op) return false;
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  %s.approx.f32 %%t0, %%t0;\n", args[0], op);
    } else return false;
    gpu_printf("  cvt.u64.u32 %%r%u, %%t0;\n", idx);
    return true;
}

/* Device scope for communication between blocks. Sequentially consistent
 * accesses use an SC fence followed by acquire/release operations. */
static void emit_ptx_atomic(uint32_t idx, const Node *n, const char *core) {
    unsigned order = atomic_order(n);
    if (order == ATOMIC_SEQ_CST) gpu_printf("  fence.sc.gpu;\n");
    if (n->op == OP_ATOMIC_FENCE) {
        if (order != ATOMIC_RELAXED && order != ATOMIC_SEQ_CST)
            gpu_printf("  fence.acq_rel.gpu;\n");
        return;
    }
    bool wide = n->aux == MEM_I64;
    if (!wide && n->aux != MEM_I32 && n->aux != MEM_U32)
        cf_die(0, "GPU/CUDA: %s in '%s' needs a 32 or 64-bit object", cf_op_name(n->op), core);
    unsigned bits = wide ? 64 : 32;
    const char *sem = order == ATOMIC_RELAXED ? "relaxed" :
                      order == ATOMIC_RELEASE || n->op == OP_ATOMIC_ST ? "release" :
                      order <= ATOMIC_ACQUIRE || n->op == OP_ATOMIC_LD ? "acquire" : "acq_rel";
    const char *tmp = wide ? "%wide" : "%t";
    gpu_printf("  {\n    .reg .b64 %%wide<3>;\n");
    if (n->op == OP_ATOMIC_LD) {
        gpu_printf("    ld.%s.gpu.b%u %s0, [%%r%u];\n", sem, bits, tmp, n->in0);
    } else if (n->op == OP_ATOMIC_CAS) {
        gpu_printf("    ld.b%u %s1, [%%r%u];\n    cvt.u%u.u64 %s2, %%r%u;\n"
                   "    atom.%s.gpu.cas.b%u %s0, [%%r%u], %s1, %s2;\n"
                   "    setp.eq.u%u %%p0, %s0, %s1;\n"
                   "    @!%%p0 st.b%u [%%r%u], %s0;\n    selp.u64 %%r%u, 1, 0, %%p0;\n",
                   bits, tmp, n->in1, bits, tmp, n->in2, sem, bits, tmp, n->in0, tmp, tmp,
                   bits, tmp, tmp, bits, n->in1, tmp, idx);
    } else {
        gpu_printf("    cvt.u%u.u64 %s1, %%r%u;\n", bits, tmp, n->in1);
        if (n->op == OP_ATOMIC_ST)
            gpu_printf("    st.%s.gpu.b%u [%%r%u], %s1;\n", sem, bits, n->in0, tmp);
        else {
            const char *op = "add.u";
            if (n->op == OP_ATOMIC_RMW) {
                switch ((unsigned)n->imm >> ATOMIC_ORDER_BITS) {
                case ATOMIC_RMW_AND: op = "and.b"; break;
                case ATOMIC_RMW_OR: op = "or.b"; break;
                case ATOMIC_RMW_XOR: op = "xor.b"; break;
                case ATOMIC_RMW_EXCHANGE: op = "exch.b"; break;
                default: reject(n->op, idx, core, n); return;
                }
            }
            gpu_printf("    atom.%s.gpu.%s%u %s0, [%%r%u], %s1;\n", sem, op, bits, tmp, n->in0, tmp);
        }
    }
    if (n->op != OP_ATOMIC_CAS && n->op != OP_ATOMIC_ST)
        gpu_printf("    cvt.u64.u%u %%r%u, %s0;\n", bits, idx, tmp);
    gpu_printf("  }\n");
}

static bool s_ptx_function;

static void ptx_signature(unsigned cid) {
    gpu_printf(".func (.reg .b64 %%result) cf_fn_%u(.reg .b64 %%cf_globals, .reg .b64 %%global_id", cid);
    for (unsigned j = 0; j < g_cf.cores[cid].num_params; j++)
        gpu_printf(", .reg .b64 %%arg%u", j);
    gpu_printf(")");
}

static void ptx_call(uint32_t idx, const Node *n, const char *core) {
    unsigned count = n->aux;
    if (idx < count || n->in2 != WIRE_NONE) reject(n->op, idx, core, n);
    for (unsigned j = idx - count; j < idx; j++) {
        const Node *arg = &g_cf.nodes[j];
        if (arg->op != OP_ARG || arg->in0 == WIRE_NONE || (arg->flags & FLAG_DEAD))
            cf_die(0, "GPU/CUDA: missing argument in '%s'", core);
    }
    if (n->op == OP_CORE_TAIL) {
        if ((unsigned)n->imm != s_cur_core || count != s_num_params) reject(n->op, idx, core, n);
        for (unsigned j = 0; j < count; j++)
            gpu_printf("  mov.b64 %%slot%u, %%r%u;\n", j, g_cf.nodes[idx - count + j].in0);
        gpu_printf("  bra $restart;\n");
        return;
    }
    bool indirect = n->op == OP_CALL_IND;
    bool found = false;
    for (unsigned c = 0; c < g_cf.core_count; c++) {
        if (!indirect && c != (unsigned)n->imm) continue;
        if (!s_emit_core[c] || g_cf.cores[c].num_params != count || g_cf.cores[c].is_variadic) continue;
        if (indirect) gpu_printf("  setp.eq.u64 %%p0, %%r%u, %u;\n  @%%p0 ", n->in0, c + 1);
        gpu_printf("  call (%%r%u), cf_fn_%u, (%%cf_globals, %%global_id", idx, c);
        for (unsigned j = idx - count; j < idx; j++) gpu_printf(", %%r%u", g_cf.nodes[j].in0);
        gpu_printf(");\n");
        found = true;
    }
    if (!found) reject(n->op, idx, core, n);
}

static void ptx_registers(const IPCore *core, uint8_t *origins) {
    unsigned slots = core->num_params + 1u;
    bool frame = false, mma = false;
    /* A parameter has an incoming value. A local is scratch only if
     * every live write, including loop backedges, supplies scratch. */
    if (s_ptx_shared_bytes) {
        memset(origins, 0, MAX_LOCALS);
        memset(origins, PTX_OTHER, core->num_params);
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_STACK_ADDR) frame = true;
        if (s_ptx_shared_bytes && n->op == OP_FFLOP_WR && (unsigned)n->imm < MAX_LOCALS) {
            bool scratch = n->in0 != WIRE_NONE && ptx_scratch_call(&g_cf.nodes[n->in0]);
            origins[n->imm] |= scratch ? PTX_SCRATCH : PTX_OTHER;
        }
        if (n->op == OP_EXTERN_CALL && !strncmp(g_cf.externs[n->imm].name, "cf_cuda_mma_", 12))
            mma = true;
        if ((n->op == OP_FFLOP_WR || n->op == OP_FFLOP_RD) && (unsigned)n->imm >= slots)
            slots = (unsigned)n->imm + 1u;
    }
    if (mma) gpu_printf("  .reg .b32 %%mma<64>;\n");
    if (frame) gpu_printf("  .local .align 16 .b8 cf_frame[%u];\n", core->local_mem_bytes ? core->local_mem_bytes : 16u);
    gpu_printf("  .reg .b64 %%addr, %%slot<%u>;\n  .reg .b32 %%t<8>;\n", slots);
    gpu_printf("  .reg .pred %%p<%u>;\n  .reg .b64 %%r<%u>;\n", core->end_node + 1u, core->end_node + 1u);
    gpu_printf("  .reg .b64 %%x<4>, %%h<%u>, %%hi_slot<%u>;\n", core->end_node + 1u, slots);
    s_cur_core = (unsigned)(core - g_cf.cores);
    s_num_params = core->num_params;
}

static bool emit_ptx_libcall(uint32_t idx, const Node *n, const char *name) {
    if (idx < n->aux || !n->aux || n->aux > 3) return false;
    Node op = *n;
    uint16_t args[3] = {WIRE_NONE, WIRE_NONE, WIRE_NONE};
    for (unsigned j = 0; j < n->aux; j++) {
        const Node *arg = &g_cf.nodes[idx - n->aux + j];
        if (arg->op != OP_ARG || arg->in0 == WIRE_NONE) return false;
        args[j] = arg->in0;
    }
    op.in0 = args[0];
    op.in1 = args[1];
    op.in2 = args[2];
    if (n->aux == 1 && (!strcmp(name, "malloc") || !strcmp(name, "free"))) {
        gpu_printf("  {\n    .param .b64 ptr;\n    st.param.b64 [ptr], %%r%u;\n", args[0]);
        if (!strcmp(name, "malloc"))
            gpu_printf("    .param .b64 allocation;\n    call (allocation), malloc, (ptr);\n"
                       "    ld.param.b64 %%r%u, [allocation];\n", idx);
        else gpu_printf("    call free, (ptr);\n");
        gpu_printf("  }\n");
        return true;
    }
    if (n->aux == 3 && (!strcmp(name, "fma") || !strcmp(name, "fmaf"))) {
        op.op = OP_DSP_FMADD;
        emit_ptx_float(idx, &op);
        return true;
    }
    if (n->aux != 1 || !is_f32(idx) || !is_f32(args[0])) return false;
    const char *ins = !strcmp(name, "expf") || !strcmp(name, "exp2f") ? "ex2.approx.f32" :
                      !strcmp(name, "logf") || !strcmp(name, "log2f") ? "lg2.approx.f32" :
                      !strcmp(name, "sinf") ? "sin.approx.f32" :
                      !strcmp(name, "cosf") ? "cos.approx.f32" :
                      !strcmp(name, "tanhf") ? "tanh.approx.f32" :
                      !strcmp(name, "ceilf") ? "cvt.rpi.f32.f32" :
                      !strcmp(name, "truncf") ? "cvt.rzi.f32.f32" : NULL;
    if (!ins) return false;
    gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n", args[0]);
    if (!strcmp(name, "expf")) gpu_printf("  mul.rn.f32 %%t0, %%t0, 0f3fb8aa3b;\n");
    gpu_printf("  %s %%t0, %%t0;\n", ins);
    if (!strcmp(name, "logf")) gpu_printf("  mul.rn.f32 %%t0, %%t0, 0f3f317218;\n");
    gpu_printf("  cvt.u64.u32 %%r%u, %%t0;\n", idx);
    return true;
}
