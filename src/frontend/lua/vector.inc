/* Widen one straight-line table assignment at a time. Every subscript
 * must be the induction variable, so even aliased tables only interact
 * within a lane. The scalar parser has already checked bounds and types. */
static bool vector_body(Cursor c, CfStr index) {
    for (; c.tok != END; lex(&c)) {
        if (c.tok != '[') continue;
        lex(&c);
        if (c.tok != NAME || !cf_str_eq(c.text, index)) return false;
        lex(&c);
        if (c.tok != ']') return false;
    }
    return true;
}

/* AUDIT[GREEN] LUA-12 (source): conservative NEON widening (remove FLAG_PURE on OP_VLOAD per LUA-08) */
static bool vector_table(Parser *p, Local *var, Cursor body, unsigned first) {
    enum { CAP = 48 };
    unsigned size = g_cf.node_count - first;
    if (g_cf.no_simd || g_cf.target_arch != ARCH_ARM64 || !cf_bulk_mem_ok() || var->limit % 2 ||
        size > CAP || !size || !vector_body(body, var->name))
        return false;
    Node scalar[CAP];
    memcpy(scalar, g_cf.nodes + first, size * sizeof(Node));
    if (scalar[size - 1].op != OP_MEM_ST) return false;
    for (unsigned j = 0; j < size; j++) {
        Node *n = &scalar[j];
        /* Only clone wires defined inside this expression. */
        const uint16_t inputs[] = {n->in0, n->in1, n->in2};
        for (int k = 0; k < 3; k++)
            if (inputs[k] != WIRE_NONE && (inputs[k] < first || inputs[k] >= first + j))
                return false;
        switch (n->op) {
        case OP_CONST: case OP_FFLOP_RD:
        case OP_FADD: case OP_FSUB: case OP_FMUL:
            break;
        case OP_MEM_ST:
            if (j != size - 1) return false;
            /* fall through */
        case OP_MEM_LD:
            if (n->aux != MEM_AUX(MEM_F64, 3) || n->in1 == WIRE_NONE ||
                g_cf.nodes[n->in1].op != OP_CONST) return false;
            break;
        default: return false;
        }
    }

    /* Replace the first scalar body with a pairwise expansion. Reuse
     * pointers and broadcasts, but reload table values for each pair. */
    g_cf.node_count = first;
    uint16_t wires[CAP];
    const int fp = FLAG_FLOAT | FLAG_PURE;
    for (unsigned i = 0; i < var->limit; i += 2) {
        for (unsigned j = 0; j < size; j++) {
            Node *n = &scalar[j];
            if (n->op == OP_CONST || n->op == OP_FFLOP_RD) {
                if (n->op == OP_FFLOP_RD && (unsigned)n->imm == var->slot) {
                    Value lo = number(p, i + 1), hi = number(p, i + 2);
                    wires[j] = node(p, OP_VPACK2, fp, VEC_F64x2, lo.w, hi.w, 0);
                } else if (!i) {
                    uint16_t w = node(p, n->op, n->flags, n->aux, WIRE_NONE, WIRE_NONE, n->imm);
                    wires[j] = n->flags & FLAG_FLOAT ?
                        node(p, OP_VSPLAT, fp, VEC_F64x2, w, WIRE_NONE, 0) : w;
                }
                continue;
            }
            uint16_t a = wires[n->in0 - first];
            if (n->op == OP_MEM_LD)
                wires[j] = node(p, OP_VLOAD, fp, VEC_F64x2, a, WIRE_NONE, i * 8);
            else if (n->op == OP_MEM_ST)
                emit(p, OP_VSTORE, 0, VEC_F64x2, a, WIRE_NONE, wires[n->in2 - first], i * 8);
            else if (!p->core->no_fp_contract && n->op == OP_FADD && scalar[n->in0 - first].op == OP_FMUL) {
                Node *mul = &scalar[n->in0 - first];
                wires[j] = emit(p, OP_VFMA, fp, VEC_F64x2, wires[mul->in0 - first],
                                wires[mul->in1 - first], wires[n->in1 - first], 0);
            } else {
                int code = n->op == OP_FADD ? OP_VADD : n->op == OP_FSUB ? OP_VSUB : OP_VMUL;
                wires[j] = node(p, code, fp, VEC_F64x2, a, wires[n->in1 - first], 0);
            }
        }
    }
    return true;
}
