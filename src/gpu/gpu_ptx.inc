/* PTX wires carry raw bits in .b64 registers. Typed narrow loads extend
 * directly, and narrow stores truncate the source register. */
static void emit_ptx_memory(uint32_t idx, const Node *n, const char *core) {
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
    char base[32];
    reg(base, sizeof(base), n->in0);
    if (n->in1 != WIRE_NONE) {
        unsigned scale = MEM_AUX_SCALE(n->aux);
        if (scale)
            gpu_printf("  mad.lo.u64 %%addr, %%r%u, %u, %s;\n", n->in1, 1u << scale, base);
        else
            gpu_printf("  add.u64 %%addr, %%r%u, %s;\n", n->in1, base);
        strcpy(base, "%addr");
    }
    if (n->op == OP_MEM_LD)
        gpu_printf("  ld.global.%s %%r%u, [%s%+d];\n", type, idx, base, n->imm);
    else
        gpu_printf("  st.global.%s [%s%+d], %%r%u;\n", type, base, n->imm, n->in2);
}

static bool emit_ptx_node(uint32_t idx, const Node *n) {
    unsigned a = n->in0, b = n->in1, c = n->in2;
    switch (n->op) {
    case OP_SHL: case OP_ASR: case OP_LSR:
        gpu_printf("  cvt.u32.u64 %%t0, %%r%u;\n  and.b32 %%t0, %%t0, 63;\n"
                   "  %s %%r%u, %%r%u, %%t0;\n", b,
                   n->op == OP_SHL ? "shl.b64" : n->op == OP_ASR ? "shr.s64" : "shr.u64", idx, a);
        break;
    case OP_BR_CMP_IMM:
        gpu_printf("  setp.%s.%s %%p0, %%r%u, %d;\n  @%%p0 bra $L%u;\n",
                   cc_ptx(n->aux), n->aux >= CC_LO ? "u64" : "s64", a, (int16_t)n->next, (unsigned)n->imm);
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
