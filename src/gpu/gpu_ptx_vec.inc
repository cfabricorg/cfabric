/* Represent each 128-bit wire by its scalar register plus a high half.
 * Keep memory operations at element alignment, even for an unaligned slice. */
static void ptx_lane(unsigned tmp, unsigned wire, unsigned lane, unsigned bits) {
    unsigned shift = lane * bits;
    gpu_printf("  bfe.u64 %%x%u, %%%c%u, %u, %u;\n", tmp, shift < 64 ? 'r' : 'h',
               wire, shift % 64, bits);
}

static void ptx_put_lane(unsigned wire, unsigned lane, unsigned bits) {
    unsigned shift = lane * bits;
    char half = shift < 64 ? 'r' : 'h';
    if (shift % 64 == 0) gpu_printf("  mov.b64 %%%c%u, %%x0;\n", half, wire);
    else gpu_printf("  bfi.b64 %%%c%u, %%x0, %%%c%u, %u, %u;\n",
                    half, wire, half, wire, shift % 64, bits);
}

static void emit_ptx_vector(unsigned idx, const Node *n, const char *core) {
    unsigned a = n->in0, b = n->in1, c = n->in2;
    unsigned kind = n->aux;
    bool fp = kind == VEC_F32x4 || kind == VEC_F64x2;
    unsigned bits = kind == VEC_I8x16 ? 8 : kind == VEC_F32x4 || kind == VEC_I32x4 ? 32 : 64;
    if (n->op == OP_VBIT) {
        const char *op = kind == 0 ? "and" : kind == 1 ? "or" : "xor";
        gpu_printf("  %s.b64 %%r%u, %%r%u, %%r%u;\n  %s.b64 %%h%u, %%h%u, %%h%u;\n",
                   op, idx, a, b, op, idx, a, b);
        return;
    }
    if (n->op == OP_VPACK2) {
        gpu_printf("  mov.b64 %%r%u, %%r%u;\n  mov.b64 %%h%u, %%r%u;\n", idx, a, idx, b);
        return;
    }
    if (n->op == OP_VANY) {
        if (n->imm == 4) reject(n->op, idx, core, n);
        gpu_printf("  or.b64 %%r%u, %%r%u, %%h%u;\n", idx, a, a);
        return;
    }
    if (n->op == OP_VLOAD || n->op == OP_VSTORE) {
        if (b == WIRE_NONE) gpu_printf("  mov.b64 %%addr, %%r%u;\n", a);
        else gpu_printf("  mad.lo.u64 %%addr, %%r%u, 16, %%r%u;\n", b, a);
    }
    if (n->op == OP_VPADAL) bits = kind == VEC_I64x2 ? 64 : 32;
    if (n->op == OP_VFCMP_LE) bits = 64;
    for (unsigned j = 0; j < 128 / bits; j++) {
        int offset = n->imm + (int)(j * (bits / 8));
        switch (n->op) {
        case OP_VLOAD:
            gpu_printf("  ld.u%u %%x0, [%%addr%+d];\n", bits, offset);
            break;
        case OP_VSTORE:
            ptx_lane(0, c, j, bits);
            gpu_printf("  st.u%u [%%addr%+d], %%x0;\n", bits, offset);
            continue;
        case OP_VSPLAT:
            gpu_printf("  mov.b64 %%x0, %%r%u;\n", a);
            break;
        case OP_VPADAL:
            ptx_lane(0, a, j, bits);
            for (unsigned k = 0; k < bits / 8; k++) {
                ptx_lane(1, b, j * (bits / 8) + k, 8);
                gpu_printf("  add.u64 %%x0, %%x0, %%x1;\n");
            }
            break;
        case OP_VHSUM:
            ptx_lane(0, a, j, bits);
            if (!fp && bits < 64) gpu_printf("  cvt.s64.s%u %%x0, %%x0;\n", bits);
            if (j == 0) gpu_printf("  mov.b64 %%x3, %%x0;\n");
            else if (kind == VEC_F32x4)
                gpu_printf("  cvt.u32.u64 %%t0, %%x3;\n  cvt.u32.u64 %%t1, %%x0;\n"
                           "  add.rn.f32 %%t0, %%t0, %%t1;\n  cvt.u64.u32 %%x3, %%t0;\n");
            else gpu_printf("  %s %%x3, %%x3, %%x0;\n", fp ? "add.rn.f64" :
                            n->imm == OP_VMIN ? "min.s64" : n->imm == OP_VMAX ? "max.s64" : "add.u64");
            continue;
        case OP_VCMPEQZ: case OP_VFCMP_LE:
            ptx_lane(0, a, j, bits);
            if (b == WIRE_NONE) gpu_printf("  mov.b64 %%x1, 0;\n");
            else ptx_lane(1, b, j, bits);
            gpu_printf("  setp.%s %%p0, %%x0, %%x1;\n  selp.b64 %%x0, -1, 0, %%p0;\n",
                       n->op == OP_VFCMP_LE ? "le.f64" : "eq.u64");
            break;
        case OP_VADD: case OP_VSUB: case OP_VMUL: case OP_VFMA: case OP_VMIN: case OP_VMAX: {
            bool minmax = n->op == OP_VMIN || n->op == OP_VMAX;
            bool fused = n->op == OP_VFMA;
            unsigned inputs = fused ? 3 : 2;
            for (unsigned k = 0; k < inputs; k++) {
                ptx_lane(k, k == 0 ? a : k == 1 ? b : c, j, bits);
                if (fp && bits == 32) gpu_printf("  cvt.u32.u64 %%t%u, %%x%u;\n", k, k);
                if (!fp && minmax && bits < 64) gpu_printf("  cvt.s64.s%u %%x%u, %%x%u;\n", bits, k, k);
            }
            const char *op = minmax ? (n->op == OP_VMIN ? "min" : "max") :
                             fused ? "fma.rn" : n->op == OP_VMUL ? (fp ? "mul.rn" : "mul.lo") :
                             n->op == OP_VSUB ? (fp ? "sub.rn" : "sub") : (fp ? "add.rn" : "add");
            if (fp && bits == 32)
                gpu_printf("  %s.f32 %%t0, %%t0, %%t1%s;\n  cvt.u64.u32 %%x0, %%t0;\n", op, fused ? ", %t2" : "");
            else gpu_printf("  %s.%s %%x0, %%x0, %%x1%s;\n", op, fp ? "f64" : minmax ? "s64" : "u64",
                            fused ? ", %x2" : "");
            break;
        }
        default: reject(n->op, idx, core, n); return;
        }
        ptx_put_lane(idx, j, bits);
    }
    if (n->op == OP_VHSUM) gpu_printf("  mov.b64 %%r%u, %%x3;\n", idx);
}
