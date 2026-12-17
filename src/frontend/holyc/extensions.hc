// Extra allocation and vector helpers for -std=holyc-lang.
_extern realloc U8 *__hc_realloc(U8 *p,I64 n);
U8 *ReAlloc(U8 *p,I64 size) {
    if (!p) return MAlloc(size);
    if (size < 0) size = 0;
    if (size > I64_MAX - 16) Exit(1);
    p = __hc_realloc(p - 16, size + 16);
    if (!p) Exit(1);
    *p(I64 *) = size;
    return p + 16;
}

// holyc-lang's range containers all store eight-byte elements.
class IntVec   { I64 size; I64 *entries; };
class FloatVec { I64 size; F64 *entries; };
class PtrVec   { I64 size; U0 **entries; };

U8 *__hc_vec_storage(U8 *entries, I64 count) {
    if (count < 0 || count > (I64_MAX - 16) / 8) Exit(1);
    return ReAlloc(entries, count * 8);
}
U8 *__hc_vec_grow(U8 *entries, I64 count) {
    if (count < MSize(entries) / 8) return entries;
    return __hc_vec_storage(entries, 2 * count + 1);
}
IntVec *IntVecNew(I64 size=32) {
    IntVec *v = CAlloc(sizeof(IntVec));
    v->entries = __hc_vec_storage(NULL, size);
    return v;
}
FloatVec *FloatVecNew(I64 size=32) {
    FloatVec *v = CAlloc(sizeof(FloatVec));
    v->entries = __hc_vec_storage(NULL, size);
    return v;
}
PtrVec *PtrVecNew(I64 size=32) {
    PtrVec *v = CAlloc(sizeof(PtrVec));
    v->entries = __hc_vec_storage(NULL, size);
    return v;
}
U0 IntVecPush(IntVec *v, I64 value) {
    v->entries = __hc_vec_grow(v->entries, v->size);
    v->entries[v->size++] = value;
}
U0 FloatVecPush(FloatVec *v, F64 value) {
    v->entries = __hc_vec_grow(v->entries, v->size);
    v->entries[v->size++] = value;
}
U0 PtrVecPush(PtrVec *v, U0 *value) {
    v->entries = __hc_vec_grow(v->entries, v->size);
    v->entries[v->size++] = value;
}
U0 IntVecRelease(IntVec *v) { if (v) { Free(v->entries); Free(v); } }
U0 FloatVecRelease(FloatVec *v) { if (v) { Free(v->entries); Free(v); } }
U0 PtrVecRelease(PtrVec *v, U0 (*release)(U0 *)=NULL) {
    if (!v) return;
    if (release) for (auto item : v) release(item);
    Free(v->entries);
    Free(v);
}
