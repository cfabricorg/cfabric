#ifndef CF_VECTOR_AXPY_H
#define CF_VECTOR_AXPY_H

#include "cfabric_ir.h"

/* Unit-stride FP32/FP64 updates. A chain of scaled rows accumulates
 * in source order. Overwrite and scaled-destination forms take one term.
 * The caller checks arithmetic policy, trip count and every row overlap. */
enum { CF_AXPY_TERMS = 4 };
typedef struct {
    uint16_t src, scale;
    int src_slot, scale_slot;
} CfIrAxpyTerm;

typedef struct {
    int count;
    CfIrAxpyTerm terms[CF_AXPY_TERMS];
    uint16_t dst;
    uint16_t dst_scale;            /* optional b, otherwise WIRE_NONE */
    uint16_t first, limit;          /* first index and exclusive limit on vector starts */
    int dst_slot, end_slot, dst_scale_slot;
    uint32_t loop;
    uint8_t kind;
    bool overwrite;
    int chunks;                     /* number of 128-bit vectors per iteration */
} CfIrAxpy;

static inline void cf_ir_emit_axpy(const CfIrAxpy *op,
        uint16_t (*emit)(uint8_t, uint8_t, uint8_t, uint16_t, uint16_t, uint16_t, int32_t)) {
    const uint8_t kind = op->kind;
    const uint8_t shift = (kind == VEC_F32x4 || kind == VEC_F32x8) ? 2 : 3;
    const int32_t vec_bytes = (int32_t)cf_vec_bytes(kind);
    const uint8_t vec = FLAG_PURE | FLAG_FLOAT;
    uint16_t src[CF_AXPY_TERMS], scale[CF_AXPY_TERMS];
    uint16_t first = emit(OP_SHL_IMM, FLAG_PURE, shift, op->first, WIRE_NONE, WIRE_NONE, 0);
    uint16_t limit = emit(OP_SHL_IMM, FLAG_PURE, shift, op->limit, WIRE_NONE, WIRE_NONE, 0);
    for (int i = 0; i < op->count; i++) {
        const CfIrAxpyTerm *t = &op->terms[i];
        uint16_t a = emit(OP_VSPLAT, vec, kind, t->scale, WIRE_NONE, WIRE_NONE, 0);
        uint16_t p = emit(OP_ADD, FLAG_PURE, 0, t->src, first, WIRE_NONE, 0);
        emit(OP_FFLOP_WR, FLAG_FLOAT, 0, a, WIRE_NONE, WIRE_NONE, t->scale_slot);
        emit(OP_FFLOP_WR, 0, 0, p, WIRE_NONE, WIRE_NONE, t->src_slot);
    }
    if (op->dst_scale != WIRE_NONE) {
        uint16_t b = emit(OP_VSPLAT, vec, kind, op->dst_scale, WIRE_NONE, WIRE_NONE, 0);
        emit(OP_FFLOP_WR, FLAG_FLOAT, 0, b, WIRE_NONE, WIRE_NONE, op->dst_scale_slot);
    }
    uint16_t dst = emit(OP_ADD, FLAG_PURE, 0, op->dst, first, WIRE_NONE, 0);
    uint16_t end = emit(OP_ADD, FLAG_PURE, 0, op->terms[0].src, limit, WIRE_NONE, 0);
    emit(OP_FFLOP_WR, 0, 0, dst, WIRE_NONE, WIRE_NONE, op->dst_slot);
    emit(OP_FFLOP_WR, 0, 0, end, WIRE_NONE, WIRE_NONE, op->end_slot);

    emit(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, op->loop);
    dst = emit(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, op->dst_slot);
    for (int i = 0; i < op->count; i++) {
        const CfIrAxpyTerm *t = &op->terms[i];
        src[i] = emit(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, t->src_slot);
        scale[i] = emit(OP_FFLOP_RD, vec, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, t->scale_slot);
    }
    uint16_t b = op->dst_scale == WIRE_NONE ? WIRE_NONE :
        emit(OP_FFLOP_RD, vec, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, op->dst_scale_slot);
    for (int u = 0; u < op->chunks; u++) {
        int32_t off = u * vec_bytes;
        uint16_t x = emit(OP_VLOAD, vec, kind, src[0], WIRE_NONE, WIRE_NONE, off);
        uint16_t result;
        if (op->overwrite) {
            result = emit(OP_VMUL, vec, kind, scale[0], x, WIRE_NONE, 0);
        } else {
            uint16_t y = emit(OP_VLOAD, vec, kind, dst, WIRE_NONE, WIRE_NONE, off);
            if (b == WIRE_NONE) {
                result = emit(OP_VFMA, vec, kind, scale[0], x, y, 0);
            } else {
                uint16_t by = emit(OP_VMUL, vec, kind, b, y, WIRE_NONE, 0);
                uint16_t ax = emit(OP_VMUL, vec, kind, scale[0], x, WIRE_NONE, 0);
                result = emit(OP_VADD, vec, kind, by, ax, WIRE_NONE, 0);
            }
        }
        for (int i = 1; i < op->count; i++) {
            x = emit(OP_VLOAD, vec, kind, src[i], WIRE_NONE, WIRE_NONE, off);
            result = emit(OP_VFMA, vec, kind, scale[i], x, result, 0);
        }
        emit(OP_VSTORE, 0, kind, dst, WIRE_NONE, result, off);
    }
    uint16_t step = emit(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                         (int32_t)cf_add_const(op->chunks * vec_bytes));
    dst = emit(OP_ADD, FLAG_PURE, 0, dst, step, WIRE_NONE, 0);
    for (int i = 0; i < op->count; i++) {
        src[i] = emit(OP_ADD, FLAG_PURE, 0, src[i], step, WIRE_NONE, 0);
        emit(OP_FFLOP_WR, 0, 0, src[i], WIRE_NONE, WIRE_NONE, op->terms[i].src_slot);
    }
    end = emit(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, op->end_slot);
    emit(OP_FFLOP_WR, 0, 0, dst, WIRE_NONE, WIRE_NONE, op->dst_slot);
    uint16_t more = emit(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, src[0], end, WIRE_NONE, 0);
    emit(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, op->loop);
}
#endif
