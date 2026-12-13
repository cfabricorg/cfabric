/* ============================================================================
 * CFabric — JVM classfile backend
 *
 * Walks every defined IP core, lowers it to the typed stack IR, verifies it
 * and emits one `static long f_<name>(long ...)` method per core into a single
 * class (`CFProgram`).
 *
 * Classfile version 49.0: the inference verifier accepts it, so no
 * StackMapTable is required.  A later milestone derives the frames from the
 * stack IR verifier's local/stack state and raises the version.
 *
 * Memory model: one `static byte[] H` shadow heap.  Addresses are `long`
 * offsets; globals live at [0, data_used), string literals at
 * [string_base, string_base + str_used).  Byte-level little-endian accessors
 * are emitted as small static methods and inlined by the JIT.
 * ============================================================================ */
#include "stack_ir.h"
#include "util.h"

#include <stdarg.h>
#include <stdlib.h>

/* --- JVM opcodes ---------------------------------------------------------- */

enum {
    J_OP_NOP_ = 0x00, J_OP_ACONST_NULL = 0x01, J_OP_ICONST_M1 = 0x02, J_OP_ICONST_0 = 0x03,
    J_OP_ICONST_1 = 0x04, J_OP_ICONST_2 = 0x05, J_OP_ICONST_3 = 0x06, J_OP_ICONST_4 = 0x07,
    J_OP_ICONST_5 = 0x08, J_OP_LCONST_0 = 0x09, J_OP_LCONST_1 = 0x0A,
    J_OP_FCONST_0 = 0x0B, J_OP_FCONST_1 = 0x0C, J_OP_FCONST_2 = 0x0D,
    J_OP_DCONST_0 = 0x0E, J_OP_DCONST_1 = 0x0F,
    J_OP_BIPUSH = 0x10, J_OP_SIPUSH = 0x11, J_OP_LDC = 0x12, J_OP_LDC_W = 0x13, J_OP_LDC2_W = 0x14,
    J_OP_ILOAD = 0x15, J_OP_LLOAD = 0x16, J_OP_FLOAD = 0x17, J_OP_DLOAD = 0x18, J_OP_ALOAD = 0x19,
    J_OP_ISTORE = 0x36, J_OP_LSTORE = 0x37, J_OP_FSTORE = 0x38, J_OP_DSTORE = 0x39, J_OP_ASTORE = 0x3A,
    J_OP_IALOAD = 0x2E, J_OP_LALOAD = 0x2F, J_OP_FALOAD = 0x34, J_OP_DALOAD = 0x31,
    J_OP_SALOAD = 0x35, J_OP_BALOAD = 0x33, J_OP_I2B_ = 0x91, J_OP_I2S_ = 0x93,
    J_OP_IASTORE = 0x4F, J_OP_LASTORE = 0x50, J_OP_FASTORE = 0x51, J_OP_DASTORE = 0x52,
    J_OP_BASTORE = 0x54, J_OP_SASTORE = 0x56,
    J_OP_IADD = 0x60, J_OP_LADD = 0x61, J_OP_FADD = 0x62, J_OP_DADD = 0x63,
    J_OP_ISUB = 0x64, J_OP_LSUB = 0x65, J_OP_FSUB = 0x66, J_OP_DSUB = 0x67,
    J_OP_IMUL = 0x68, J_OP_LMUL = 0x69, J_OP_FMUL = 0x6A, J_OP_DMUL = 0x6B,
    J_OP_IDIV = 0x6C, J_OP_LDIV = 0x6D, J_OP_FDIV = 0x6E, J_OP_DDIV = 0x6F,
    J_OP_IREM = 0x70, J_OP_LREM = 0x71,
    J_OP_INEG = 0x74, J_OP_LNEG = 0x75, J_OP_FNEG = 0x76, J_OP_DNEG = 0x77,
    J_OP_ISHL = 0x78, J_OP_LSHL = 0x79, J_OP_ISHR = 0x7A, J_OP_LSHR = 0x7B,
    J_OP_IUSHR = 0x7C, J_OP_LUSHR = 0x7D,
    J_OP_IAND = 0x7E, J_OP_LAND = 0x7F, J_OP_IOR = 0x80, J_OP_LOR = 0x81, J_OP_IXOR = 0x82, J_OP_LXOR = 0x83,
    J_OP_I2L = 0x85, J_OP_I2F = 0x86, J_OP_I2D = 0x87, J_OP_L2I = 0x88, J_OP_L2F = 0x89, J_OP_L2D = 0x8A,
    J_OP_F2I = 0x8B, J_OP_F2L = 0x8C, J_OP_F2D = 0x8D, J_OP_D2I = 0x8E, J_OP_D2L = 0x8F, J_OP_D2F = 0x90,
    J_OP_I2B = 0x91, J_OP_I2S = 0x93,
    J_OP_LCMP = 0x94, J_OP_FCMPL = 0x95, J_OP_FCMPG = 0x96, J_OP_DCMPL = 0x97, J_OP_DCMPG = 0x98,
    J_OP_IFEQ = 0x99, J_OP_IFNE = 0x9A, J_OP_IFLT = 0x9B, J_OP_IFGE = 0x9C, J_OP_IFGT = 0x9D, J_OP_IFLE = 0x9E,
    J_OP_GOTO = 0xA7, J_OP_GOTO_W = 0xC8,
    J_OP_IRETURN = 0xAC, J_OP_LRETURN = 0xAD, J_OP_FRETURN = 0xAE, J_OP_DRETURN = 0xAF,
    J_OP_ARETURN = 0xB0, J_OP_RETURN = 0xB1,
    J_OP_GETSTATIC = 0xB2, J_OP_PUTSTATIC = 0xB3,
    J_OP_INVOKEVIRTUAL = 0xB6, J_OP_INVOKESTATIC = 0xB8,
    J_OP_NEWARRAY = 0xBC,
    J_OP_SWAP = 0x5F
};

/* Short-form load/store opcodes for locals 0..3. */
static uint8_t jvm_load_short(uint8_t type) {
    switch (type) {
    case ST_TYPE_I32: return 0x1A;  /* iload_0 */
    case ST_TYPE_F32: return 0x22;  /* fload_0 */
    case ST_TYPE_F64: return 0x26;  /* dload_0 */
    case ST_TYPE_REF: return 0x2A;  /* aload_0 */
    default:          return 0x1E;  /* lload_0 */
    }
}
static uint8_t jvm_store_short(uint8_t type) {
    switch (type) {
    case ST_TYPE_I32: return 0x3B;  /* istore_0 */
    case ST_TYPE_F32: return 0x43;  /* fstore_0 */
    case ST_TYPE_F64: return 0x47;  /* dstore_0 */
    case ST_TYPE_REF: return 0x4B;  /* astore_0 */
    default:          return 0x3F;  /* lstore_0 */
    }
}
static uint8_t jvm_load(uint8_t type) {
    switch (type) {
    case ST_TYPE_I32: return J_OP_ILOAD;
    case ST_TYPE_F32: return J_OP_FLOAD;
    case ST_TYPE_F64: return J_OP_DLOAD;
    case ST_TYPE_REF: return J_OP_ALOAD;
    default:          return J_OP_LLOAD;
    }
}
static uint8_t jvm_store(uint8_t type) {
    switch (type) {
    case ST_TYPE_I32: return J_OP_ISTORE;
    case ST_TYPE_F32: return J_OP_FSTORE;
    case ST_TYPE_F64: return J_OP_DSTORE;
    case ST_TYPE_REF: return J_OP_ASTORE;
    default:          return J_OP_LSTORE;
    }
}

/* --- Dynamic byte buffer -------------------------------------------------- */

typedef struct {
    uint8_t *p;
    size_t   len;
    size_t   cap;
    bool     oom;
} Buf;

static void buf_need(Buf *b, size_t extra) {
    if (b->oom) return;
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 8192;
    while (cap < b->len + extra) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) { b->oom = true; return; }
    b->p = p;
    b->cap = cap;
}

static void buf_u1(Buf *b, uint8_t v) { buf_need(b, 1); if (!b->oom) b->p[b->len++] = v; }
static void buf_u2(Buf *b, uint16_t v) {
    buf_need(b, 2);
    if (!b->oom) { b->p[b->len++] = (uint8_t)(v >> 8); b->p[b->len++] = (uint8_t)v; }
}
static void buf_u4(Buf *b, uint32_t v) {
    buf_need(b, 4);
    if (!b->oom) {
        b->p[b->len++] = (uint8_t)(v >> 24); b->p[b->len++] = (uint8_t)(v >> 16);
        b->p[b->len++] = (uint8_t)(v >> 8);  b->p[b->len++] = (uint8_t)v;
    }
}
static void buf_bytes(Buf *b, const void *src, size_t n) {
    buf_need(b, n);
    if (!b->oom) { memcpy(b->p + b->len, src, n); b->len += n; }
}

/* --- Constant pool -------------------------------------------------------- */

enum {
    CP_UTF8 = 1, CP_INTEGER = 3, CP_FLOAT = 4, CP_LONG = 5, CP_DOUBLE = 6,
    CP_CLASS = 7, CP_STRING = 8, CP_FIELDREF = 9, CP_METHODREF = 10,
    CP_NAMEANDTYPE = 12
};

#define CP_MAX 65534

typedef struct {
    Buf      raw;
    uint32_t off[CP_MAX + 1];
    uint32_t size[CP_MAX + 1];
    uint16_t count;
    bool     oom;
} Pool;

static bool pool_matches(Pool *pool, uint32_t i, uint8_t tag, const void *body, size_t n) {
    if (pool->size[i] != n + 1) return false;
    const uint8_t *p = pool->raw.p + pool->off[i];
    return p[0] == tag && (n == 0 || memcmp(p + 1, body, n) == 0);
}

static uint16_t pool_find(Pool *pool, uint8_t tag, const void *body, size_t n) {
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->size[i] == 0) continue;   /* the gap after a long/double */
        if (pool_matches(pool, i, tag, body, n)) return (uint16_t)(i + 1);
    }
    return 0;
}

static uint16_t pool_add(Pool *pool, uint8_t tag, const void *body, size_t n) {
    if (pool->oom || pool->count >= CP_MAX) { pool->oom = true; return 0; }
    uint16_t index = (uint16_t)(pool->count + 1);
    pool->off[pool->count] = (uint32_t)pool->raw.len;
    pool->size[pool->count] = (uint32_t)(n + 1);
    buf_u1(&pool->raw, tag);
    buf_bytes(&pool->raw, body, n);
    if (pool->raw.oom) { pool->oom = true; return 0; }
    pool->count++;
    return index;
}

static uint16_t cp_utf8(Pool *pool, const char *s) {
    size_t n = strlen(s);
    uint16_t found = pool_find(pool, CP_UTF8, s, n);
    if (found) return found;
    if (n > 65535) { pool->oom = true; return 0; }
    uint8_t head[2] = { (uint8_t)(n >> 8), (uint8_t)n };
    Buf body = {0};
    buf_bytes(&body, head, 2);
    buf_bytes(&body, s, n);
    uint16_t idx = pool_add(pool, CP_UTF8, body.p, body.len);
    free(body.p);
    return idx;
}

static uint16_t cp_class(Pool *pool, const char *name) {
    uint16_t u = cp_utf8(pool, name);
    uint8_t body[2] = { (uint8_t)(u >> 8), (uint8_t)u };
    uint16_t found = pool_find(pool, CP_CLASS, body, 2);
    return found ? found : pool_add(pool, CP_CLASS, body, 2);
}

static uint16_t cp_string(Pool *pool, const char *s) {
    uint16_t u = cp_utf8(pool, s);
    uint8_t body[2] = { (uint8_t)(u >> 8), (uint8_t)u };
    uint16_t found = pool_find(pool, CP_STRING, body, 2);
    return found ? found : pool_add(pool, CP_STRING, body, 2);
}

static uint16_t cp_int(Pool *pool, int32_t v) {
    uint8_t body[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    uint16_t found = pool_find(pool, CP_INTEGER, body, 4);
    return found ? found : pool_add(pool, CP_INTEGER, body, 4);
}

static uint16_t cp_float(Pool *pool, uint32_t bits) {
    uint8_t body[4] = { (uint8_t)(bits >> 24), (uint8_t)(bits >> 16), (uint8_t)(bits >> 8), (uint8_t)bits };
    uint16_t found = pool_find(pool, CP_FLOAT, body, 4);
    return found ? found : pool_add(pool, CP_FLOAT, body, 4);
}

/* Long and Double entries occupy two constant-pool slots. */
static uint16_t cp_wide(Pool *pool, uint8_t tag, uint64_t bits) {
    uint8_t body[8];
    for (int i = 0; i < 8; i++) body[i] = (uint8_t)(bits >> (56 - 8 * i));
    uint16_t found = pool_find(pool, tag, body, 8);
    if (found) return found;
    if (pool->oom || pool->count + 2 > CP_MAX) { pool->oom = true; return 0; }
    uint16_t index = (uint16_t)(pool->count + 1);
    pool->off[pool->count] = (uint32_t)pool->raw.len;
    pool->size[pool->count] = 9;
    buf_u1(&pool->raw, tag);
    buf_bytes(&pool->raw, body, 8);
    /* The verifier reserves the next slot for the high word. */
    pool->off[pool->count + 1] = 0;
    pool->size[pool->count + 1] = 0;
    pool->count += 2;
    return index;
}

static uint16_t cp_long(Pool *pool, uint64_t bits) { return cp_wide(pool, CP_LONG, bits); }
static uint16_t cp_double(Pool *pool, uint64_t bits) { return cp_wide(pool, CP_DOUBLE, bits); }

static uint16_t cp_nameandtype(Pool *pool, const char *name, const char *desc) {
    uint16_t n = cp_utf8(pool, name), d = cp_utf8(pool, desc);
    uint8_t body[4] = { (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)(d >> 8), (uint8_t)d };
    uint16_t found = pool_find(pool, CP_NAMEANDTYPE, body, 4);
    return found ? found : pool_add(pool, CP_NAMEANDTYPE, body, 4);
}

static uint16_t cp_member(Pool *pool, uint8_t tag, const char *cls, const char *name, const char *desc) {
    uint16_t c = cp_class(pool, cls);
    uint16_t nt = cp_nameandtype(pool, name, desc);
    uint8_t body[4] = { (uint8_t)(c >> 8), (uint8_t)c, (uint8_t)(nt >> 8), (uint8_t)nt };
    uint16_t found = pool_find(pool, tag, body, 4);
    return found ? found : pool_add(pool, tag, body, 4);
}

static uint16_t cp_methodref(Pool *pool, const char *cls, const char *name, const char *desc) {
    return cp_member(pool, CP_METHODREF, cls, name, desc);
}

static uint16_t cp_fieldref(Pool *pool, const char *cls, const char *name, const char *desc) {
    return cp_member(pool, CP_FIELDREF, cls, name, desc);
}

/* --- Emitter state -------------------------------------------------------- */

enum {
    H_LD8, H_LDU8, H_LD16, H_LDU16, H_LD32, H_LDU32, H_LD64,
    H_ST8, H_ST16, H_ST32, H_ST64,
    H_FLD32, H_FLD64, H_FST32, H_FST64,
    H_UDIV, H_UREM, H_UCMP, H_UL2D, H_D2UL, H_LNOT,
    H_COUNT
};

static const char *const h_name[H_COUNT] = {
    "cf_ld8", "cf_ldu8", "cf_ld16", "cf_ldu16", "cf_ld32", "cf_ldu32", "cf_ld64",
    "cf_st8", "cf_st16", "cf_st32", "cf_st64",
    "cf_fld32", "cf_fld64", "cf_fst32", "cf_fst64",
    "cf_udiv", "cf_urem", "cf_ucmp", "cf_ul2d", "cf_d2ul", "cf_lnot"
};
static const char *const h_desc[H_COUNT] = {
    "(J)J", "(J)J", "(J)J", "(J)J", "(J)J", "(J)J", "(J)J",
    "(JJ)V", "(JJ)V", "(JJ)V", "(JJ)V",
    "(J)F", "(J)D", "(FJ)V", "(DJ)V",
    "(JJ)J", "(JJ)J", "(JJ)I", "(J)D", "(D)J", "(J)I"
};

/* Memory accessors.
 *
 * Globals that pass the direct-array analysis live in Java primitive arrays
 * (`?aload`/`?astore`), which is the only form that is cheap in the
 * interpreter *and* vectorizable under C2.  Everything else goes through the
 * shadow heap with byte-at-a-time assembly, which is the best interpreter
 * shape.
 *
 * CF_JVM_BYTEBUF_HEAP=1 swaps the heap accessors for `java.nio.ByteBuffer`
 * views: 58% faster under C2 on a heap-bound kernel, 4.5x slower under the
 * interpreter (each access becomes a virtual call into the buffer class), so
 * it is opt-in.  A byte-array VarHandle view would behave like the ByteBuffer
 * version but needs classfile 51.0, i.e. StackMapTable first (milestone 4).
 *
 * CF_JVM_BYTE_HEAP=1 restores the pre-M3 memory model (no direct arrays, byte
 * assembly) for A/B measurement. */
static bool s_byte_heap;
static bool s_buf_heap;

#define E_FIX_MAX 8192

typedef struct {
    uint32_t pos;
    uint32_t label;
} EFix;

typedef struct {
    Pool      pool;
    Buf       methods;
    uint16_t  method_count;
    Buf       code;
    EFix      fix[E_FIX_MAX];
    uint32_t  nfix;
    uint32_t  label_off[ST_MAX_LABELS];
    uint16_t  helper_ref[H_COUNT];
    uint32_t  helper_used;
    uint16_t  heap_field;
    uint16_t  buf_field;      /* java.nio.ByteBuffer view of the heap */
    bool      buf_used;
    uint16_t  arr_field[ST_ARRAY_MAX];
    uint8_t   arr_used[ST_ARRAY_MAX];
    uint16_t  core_method[MAX_CORES];
    char     *err;
    size_t    errlen;
    bool      ok;
    StProgram prog;
} Emit;

static void e_fail(Emit *e, const char *fmt, ...) {
    if (!e->ok) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->err, e->errlen, fmt, ap);
    va_end(ap);
    e->ok = false;
}

/* --- Code buffer helpers -------------------------------------------------- */

static void c1(Emit *e, uint8_t op) { buf_u1(&e->code, op); }
static void c2(Emit *e, uint8_t op, uint16_t v) { buf_u1(&e->code, op); buf_u2(&e->code, v); }

static void c_local(Emit *e, uint8_t type, uint32_t idx, bool store) {
    uint8_t short0 = store ? jvm_store_short(type) : jvm_load_short(type);
    uint8_t longop = store ? jvm_store(type) : jvm_load(type);
    if (idx <= 3) {
        c1(e, (uint8_t)(short0 + idx));
    } else if (idx <= 255) {
        c1(e, longop);
        buf_u1(&e->code, (uint8_t)idx);
    } else {
        c1(e, 0xC4);          /* wide */
        c1(e, longop);
        buf_u2(&e->code, (uint16_t)idx);
    }
}

static void c_ldc(Emit *e, uint16_t idx) {
    if (idx <= 255) {
        c1(e, J_OP_LDC);
        buf_u1(&e->code, (uint8_t)idx);
    } else {
        c2(e, J_OP_LDC_W, idx);
    }
}

static void c_iconst(Emit *e, int32_t v) {
    if (v >= -1 && v <= 5) c1(e, (uint8_t)(J_OP_ICONST_0 + v));
    else if (v >= -128 && v <= 127) { c1(e, J_OP_BIPUSH); buf_u1(&e->code, (uint8_t)v); }
    else if (v >= -32768 && v <= 32767) c2(e, J_OP_SIPUSH, (uint16_t)v);
    else {
        uint16_t idx = cp_int(&e->pool, v);
        if (e->pool.oom) { e_fail(e, "constant pool overflow"); return; }
        c_ldc(e, idx);
    }
}

static void c_lconst(Emit *e, uint64_t bits) {
    if (bits == 0) { c1(e, J_OP_LCONST_0); return; }
    if (bits == 1) { c1(e, J_OP_LCONST_1); return; }
    uint16_t idx = cp_long(&e->pool, bits);
    if (e->pool.oom) { e_fail(e, "constant pool overflow"); return; }
    c2(e, J_OP_LDC2_W, idx);
}

static void c_dconst(Emit *e, uint64_t bits) {
    if (bits == 0) { c1(e, J_OP_DCONST_0); return; }
    if (bits == 0x3FF0000000000000ull) { c1(e, J_OP_DCONST_1); return; }
    uint16_t idx = cp_double(&e->pool, bits);
    if (e->pool.oom) { e_fail(e, "constant pool overflow"); return; }
    c2(e, J_OP_LDC2_W, idx);
}

static void c_fconst(Emit *e, uint32_t bits) {
    uint16_t idx = cp_float(&e->pool, bits);
    if (e->pool.oom) { e_fail(e, "constant pool overflow"); return; }
    c_ldc(e, idx);
}

static uint16_t e_helper(Emit *e, uint32_t helper) {
    e->helper_used |= 1u << helper;
    if (!e->helper_ref[helper])
        e->helper_ref[helper] = cp_methodref(&e->pool, "CFProgram", h_name[helper], h_desc[helper]);
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->helper_ref[helper];
}

static void c_invokestatic(Emit *e, uint16_t ref) { c2(e, J_OP_INVOKESTATIC, ref); }

/* ByteBuffer view of the shadow heap, registered on first use. */
static uint16_t e_buf(Emit *e) {
    if (!e->buf_field)
        e->buf_field = cp_fieldref(&e->pool, "CFProgram", "BUF", "Ljava/nio/ByteBuffer;");
    e->buf_used = true;
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->buf_field;
}

static const char *st_arr_desc(uint8_t kind) {
    switch (kind) {
    case MEM_I8: case MEM_U8:   return "[B";
    case MEM_I16: case MEM_U16: return "[S";
    case MEM_I32: case MEM_U32: return "[I";
    case MEM_I64:               return "[J";
    case MEM_F32:               return "[F";
    default:                    return "[D";
    }
}

static uint8_t st_arr_atype(uint8_t kind) {
    switch (kind) {
    case MEM_I8: case MEM_U8:   return 8;    /* T_BYTE */
    case MEM_I16: case MEM_U16: return 9;    /* T_SHORT */
    case MEM_I32: case MEM_U32: return 10;   /* T_INT */
    case MEM_I64:               return 11;   /* T_LONG */
    case MEM_F32:               return 6;    /* T_FLOAT */
    default:                    return 7;    /* T_DOUBLE */
    }
}

/* `static final int[] arr_<name>_<global>` field for a direct array. */
static uint16_t e_arr(Emit *e, uint32_t idx) {
    if (!e->arr_field[idx]) {
        const StArray *da = st_array_at(idx);
        const GlobalVar *gv = &g_cf.globals[da->global_id];
        char name[CF_IDENT_SIZE + 24];
        size_t n = 0;
        n += (size_t)snprintf(name, sizeof(name), "arr_");
        for (const char *p = gv->name; *p && n < sizeof(name) - 24; p++)
            name[n++] = ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                         (*p >= '0' && *p <= '9') || *p == '_') ? *p : '_';
        snprintf(name + n, sizeof(name) - n, "_%u", da->global_id);
        e->arr_field[idx] = cp_fieldref(&e->pool, "CFProgram", name, st_arr_desc(da->mem_kind));
    }
    e->arr_used[idx] = 1;
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->arr_field[idx];
}

static void c_invokevirtual_buf(Emit *e, const char *name, const char *desc) {
    c2(e, J_OP_INVOKEVIRTUAL, cp_methodref(&e->pool, "java/nio/ByteBuffer", name, desc));
}
static void c_invokevirtual(Emit *e, uint16_t ref) { c2(e, J_OP_INVOKEVIRTUAL, ref); }

static void c_fixup(Emit *e, uint32_t label) {
    if (e->nfix >= E_FIX_MAX) { e_fail(e, "too many branch fixups in one method"); return; }
    e->fix[e->nfix].pos = (uint32_t)e->code.len;
    e->fix[e->nfix].label = label;
    e->nfix++;
    buf_u4(&e->code, 0);
}

/* --- Method assembly ------------------------------------------------------ */

static void e_begin(Emit *e) {
    e->code.len = 0;
    e->nfix = 0;
    for (uint32_t i = 0; i < e->prog.label_count && i < ST_MAX_LABELS; i++)
        e->label_off[i] = 0;
}

static void e_flush_method(Emit *e, uint16_t name, uint16_t desc, uint16_t access,
                           uint16_t max_stack, uint16_t max_locals) {
    if (!e->ok) return;
    if (e->code.oom || e->code.len > 65535) {
        e_fail(e, "emitted method exceeds the JVM's 64 KiB bytecode limit (%zu bytes)",
               e->code.len);
        return;
    }
    for (uint32_t i = 0; i < e->nfix; i++) {
        uint32_t label = e->fix[i].label;
        int32_t delta = (int32_t)e->label_off[label] - (int32_t)(e->fix[i].pos - 1);
        size_t p = e->fix[i].pos;
        e->code.p[p + 0] = (uint8_t)((uint32_t)delta >> 24);
        e->code.p[p + 1] = (uint8_t)((uint32_t)delta >> 16);
        e->code.p[p + 2] = (uint8_t)((uint32_t)delta >> 8);
        e->code.p[p + 3] = (uint8_t)delta;
    }
    if (e->methods.oom) { e_fail(e, "out of memory while emitting methods"); return; }
    buf_u2(&e->methods, access);
    buf_u2(&e->methods, name);
    buf_u2(&e->methods, desc);
    buf_u2(&e->methods, 1);                         /* one attribute: Code */
    buf_u2(&e->methods, cp_utf8(&e->pool, "Code"));
    buf_u4(&e->methods, (uint32_t)(2 + 2 + 4 + e->code.len + 2 + 2));
    buf_u2(&e->methods, max_stack);
    buf_u2(&e->methods, max_locals);
    buf_u4(&e->methods, (uint32_t)e->code.len);
    buf_bytes(&e->methods, e->code.p, e->code.len);
    buf_u2(&e->methods, 0);                          /* exception table */
    buf_u2(&e->methods, 0);                          /* code attributes */
    e->method_count++;
}

/* --- Stack IR -> bytecode ------------------------------------------------- */

static uint8_t cc_unsigned(uint8_t cc) {
    return cc == CC_LO || cc == CC_LS || cc == CC_HI || cc == CC_HS;
}

/* Map a condition code to the signed JVM branch test / if-opcode. */
static uint8_t cc_if(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return J_OP_IFEQ;
    case CC_NE: return J_OP_IFNE;
    case CC_LT: case CC_LO: return J_OP_IFLT;
    case CC_GE: case CC_HS: return J_OP_IFGE;
    case CC_GT: case CC_HI: return J_OP_IFGT;
    default:    return J_OP_IFLE;   /* CC_LE, CC_LS */
    }
}

/* Leaves -1/0/1 (or an unsigned comparison result) on the stack. */
static void c_compare(Emit *e, uint8_t type, uint8_t cc) {
    if (type == ST_TYPE_I64 && cc_unsigned(cc)) {
        c_invokestatic(e, e_helper(e, H_UCMP));
        return;
    }
    if (type == ST_TYPE_F64) {
        c1(e, (cc == CC_LT || cc == CC_LE) ? J_OP_DCMPG : J_OP_DCMPL);
        return;
    }
    if (type == ST_TYPE_F32) {
        c1(e, (cc == CC_LT || cc == CC_LE) ? J_OP_FCMPG : J_OP_FCMPL);
        return;
    }
    c1(e, J_OP_LCMP);
}

/* Materialize 0/1 from the comparison result on the stack. */
static void c_bool(Emit *e, uint8_t cc) {
    c2(e, cc_if(cc), 7);   /* if -> Ltrue, skipping iconst_0 + goto */
    c1(e, J_OP_ICONST_0);
    c2(e, J_OP_GOTO, 4);   /* skip the iconst_1 */
    c1(e, J_OP_ICONST_1);
}

/* Branch to `label` when the comparison result satisfies `cc`. */
static void c_branch(Emit *e, uint8_t cc, uint32_t label) {
    /* if<inverse> skip; goto_w label; skip: */
    uint8_t inv = cc_if(cc);
    switch (inv) {
    case J_OP_IFEQ: inv = J_OP_IFNE; break;
    case J_OP_IFNE: inv = J_OP_IFEQ; break;
    case J_OP_IFLT: inv = J_OP_IFGE; break;
    case J_OP_IFGE: inv = J_OP_IFLT; break;
    case J_OP_IFGT: inv = J_OP_IFLE; break;
    case J_OP_IFLE: inv = J_OP_IFGT; break;
    default: break;
    }
    c2(e, inv, 8);         /* skip the 5-byte goto_w */
    c1(e, J_OP_GOTO_W);
    c_fixup(e, label);
}

static void c_zero_init(Emit *e) {
    StProgram *p = &e->prog;
    uint32_t slot = 2u * p->num_params;
    while (slot < p->max_locals) {
        if (!p->local_init[slot] || p->local_type[slot] == ST_TYPE_VOID) {
            slot++;
            continue;
        }
        uint8_t type = p->local_type[slot];
        switch (type) {
        case ST_TYPE_I32: c1(e, J_OP_ICONST_0); break;
        case ST_TYPE_F32: c1(e, J_OP_FCONST_0); break;
        case ST_TYPE_F64: c1(e, J_OP_DCONST_0); break;
        default:          c1(e, J_OP_LCONST_0); break;
        }
        c_local(e, type, slot, true);
        slot += (type == ST_TYPE_I64 || type == ST_TYPE_F64) ? 2u : 1u;
    }
}

static void c_bin(Emit *e, const StIns *in) {
    uint8_t type = in->type;
    if (type == ST_TYPE_F64) {
        c1(e, in->a == ST_B_ADD ? J_OP_DADD : in->a == ST_B_SUB ? J_OP_DSUB :
                in->a == ST_B_MUL ? J_OP_DMUL : J_OP_DDIV);
        return;
    }
    if (type == ST_TYPE_F32) {
        c1(e, in->a == ST_B_ADD ? J_OP_FADD : in->a == ST_B_SUB ? J_OP_FSUB :
                in->a == ST_B_MUL ? J_OP_FMUL : J_OP_FDIV);
        return;
    }
    switch (in->a) {
    case ST_B_ADD: c1(e, J_OP_LADD); break;
    case ST_B_SUB: c1(e, J_OP_LSUB); break;
    case ST_B_MUL: c1(e, J_OP_LMUL); break;
    case ST_B_DIV: c1(e, J_OP_LDIV); break;
    case ST_B_REM: c1(e, J_OP_LREM); break;
    case ST_B_AND: c1(e, J_OP_LAND); break;
    case ST_B_OR:  c1(e, J_OP_LOR);  break;
    case ST_B_XOR: c1(e, J_OP_LXOR); break;
    case ST_B_SHL: c1(e, J_OP_L2I); c1(e, J_OP_LSHL); break;
    case ST_B_ASR: c1(e, J_OP_L2I); c1(e, J_OP_LSHR); break;
    case ST_B_LSR: c1(e, J_OP_L2I); c1(e, J_OP_LUSHR); break;
    case ST_B_UDIV: c_invokestatic(e, e_helper(e, H_UDIV)); break;
    case ST_B_UREM: c_invokestatic(e, e_helper(e, H_UREM)); break;
    case ST_B_SMULH:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "multiplyHigh", "(JJ)J"));
        break;
    default:  /* ST_B_MULHI32: (a * b) >>> 32 of two 32-bit operands */
        c1(e, J_OP_LMUL);
        c_lconst(e, 32);
        c1(e, J_OP_L2I);
        c1(e, J_OP_LUSHR);
        break;
    }
}

static void c_un(Emit *e, const StIns *in) {
    uint8_t type = in->type;
    if (type == ST_TYPE_F64) {
        switch (in->a) {
        case ST_U_NEG: c1(e, J_OP_DNEG); break;
        case ST_U_ABS: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "abs", "(D)D")); break;
        case ST_U_SQRT: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "sqrt", "(D)D")); break;
        case ST_U_FLOOR: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "floor", "(D)D")); break;
        case ST_U_FMIN: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(DD)D")); break;
        default: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(DD)D")); break;
        }
        return;
    }
    if (type == ST_TYPE_F32) {
        switch (in->a) {
        case ST_U_NEG: c1(e, J_OP_FNEG); break;
        case ST_U_ABS: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "abs", "(F)F")); break;
        case ST_U_FMIN: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(FF)F")); break;
        case ST_U_FMAX: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(FF)F")); break;
        default:
            /* float sqrt/floor go through double. */
            c1(e, J_OP_F2D);
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math",
                                          in->a == ST_U_SQRT ? "sqrt" : "floor", "(D)D"));
            c1(e, J_OP_D2F);
            break;
        }
        return;
    }
    switch (in->a) {
    case ST_U_NEG: c1(e, J_OP_LNEG); break;
    case ST_U_ABS: c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "abs", "(J)J")); break;
    case ST_U_POPCNT:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "bitCount", "(J)I"));
        c1(e, J_OP_I2L);
        break;
    case ST_U_CTZ:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "numberOfTrailingZeros", "(J)I"));
        c1(e, J_OP_I2L);
        break;
    default: break;
    }
}

static void c_conv(Emit *e, const StIns *in) {
    switch (in->a) {
    case ST_C_I2L: c1(e, J_OP_I2L); break;
    case ST_C_L2I: c1(e, J_OP_L2I); break;
    case ST_C_I2D: c1(e, J_OP_I2D); break;
    case ST_C_L2D: c1(e, J_OP_L2D); break;
    case ST_C_D2I: c1(e, J_OP_D2I); break;
    case ST_C_D2L: c1(e, J_OP_D2L); break;
    case ST_C_L2F: c1(e, J_OP_L2F); break;
    case ST_C_D2F: c1(e, J_OP_D2F); break;
    case ST_C_F2D: c1(e, J_OP_F2D); break;
    case ST_C_F2I: c1(e, J_OP_F2I); break;
    case ST_C_F2L: c1(e, J_OP_F2L); break;
    case ST_CONV_BITS_FROM_D:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "doubleToRawLongBits", "(D)J"));
        break;
    case ST_CONV_BITS_TO_D:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "longBitsToDouble", "(J)D"));
        break;
    case ST_CONV_BITS_FROM_F:
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "floatToRawIntBits", "(F)I"));
        c1(e, J_OP_I2L);
        break;
    case ST_CONV_BITS_TO_F:
        c1(e, J_OP_L2I);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "intBitsToFloat", "(I)F"));
        break;
    case ST_CONV_UTOF: c_invokestatic(e, e_helper(e, H_UL2D)); break;
    case ST_CONV_FTOU: c_invokestatic(e, e_helper(e, H_D2UL)); break;
    default: e_fail(e, "unknown stack IR conversion 0x%x", in->a); break;
    }
}

static bool emit_core(Emit *e, const IPCore *core, uint16_t name_idx, uint16_t desc_idx) {
    StProgram *p = &e->prog;
    char err[256];
    err[0] = 0;

    st_reset(p);
    if (!st_lower_core(p, core, err, sizeof(err))) {
        e_fail(e, "%s", err[0] ? err : "lowering failed");
        return false;
    }
    if (getenv("CF_JVM_TRACE")) {
        fprintf(stderr, "[jvm] core %s params=%u slots=%u wires=%u ins=%u\n",
                core->name, core->num_params, core->num_locals,
                core->end_node - core->start_node, p->count);
        for (uint32_t k = 0; k < p->count && k < 6; k++)
            fprintf(stderr, "  ins %u op=%u type=%u a=%u b=%u\n", k,
                    p->ins[k].op, p->ins[k].type, p->ins[k].a, p->ins[k].b);
    }
    if (!st_verify(p, core, err, sizeof(err))) {
        if (getenv("CF_JVM_TRACE")) {
            static const char *opname[] = {"CONST","LOAD","STORE","POP","DUP","BIN","UN","CONV",
                "CMP","FCMP","LABEL","JMP","BRZ","BRCMP","CALL","RET","RET_VOID","MEM_LD","MEM_ST","INVOKE"};
            for (uint32_t k = 0; k < p->count; k++) {
                const StIns *q = &p->ins[k];
                fprintf(stderr, "  %4u %-8s t=%u a=%u b=%u\n", k,
                        q->op < sizeof(opname)/sizeof(opname[0]) ? opname[q->op] : "?", q->type, q->a, q->b);
            }
        }
        e_fail(e, "%s", err[0] ? err : "verification failed");
        return false;
    }

    e_begin(e);
    c_zero_init(e);

    for (uint32_t i = 0; i < p->count && e->ok; i++) {
        const StIns *in = &p->ins[i];
        switch (in->op) {
        case ST_CONST: {
            uint64_t bits = (uint64_t)p->consts[in->b];
            switch (in->type) {
            case ST_TYPE_F32: c_fconst(e, (uint32_t)bits); break;
            case ST_TYPE_F64: c_dconst(e, bits); break;
            case ST_TYPE_I32: c_iconst(e, (int32_t)bits); break;
            default:          c_lconst(e, bits); break;
            }
            break;
        }
        case ST_LOAD:   c_local(e, in->type, in->a, false); break;
        case ST_STORE:  c_local(e, in->type, in->a, true); break;
        case ST_POP:    c1(e, (in->type == ST_TYPE_I64 || in->type == ST_TYPE_F64) ? 0x58 : 0x57); break;
        case ST_DUP: {
            bool wide = in->type == ST_TYPE_I64 || in->type == ST_TYPE_F64;
            c1(e, wide ? 0x5C : 0x59);   /* dup2 / dup */
            break;
        }
        case ST_BIN: c_bin(e, in); break;
        case ST_UN: c_un(e, in); break;
        case ST_CONV: c_conv(e, in); break;
        case ST_CMP: c_compare(e, in->type, (uint8_t)in->a); c_bool(e, (uint8_t)in->a); break;
        case ST_FCMP: c_compare(e, in->type, (uint8_t)in->a); c_bool(e, (uint8_t)in->a); break;
        case ST_LABEL:
            e->label_off[in->a] = (uint32_t)e->code.len;
            break;
        case ST_JMP:
            c1(e, J_OP_GOTO_W);
            c_fixup(e, in->a);
            break;
        case ST_BRZ:
            c1(e, J_OP_LCONST_0);
            c1(e, J_OP_LCMP);
            /* branch when the value is zero (b==0) or nonzero (b==1) */
            c2(e, in->b ? J_OP_IFEQ : J_OP_IFNE, 8);
            c1(e, J_OP_GOTO_W);
            c_fixup(e, in->a);
            break;
        case ST_BRCMP:
            c_compare(e, in->type, (uint8_t)in->b);
            c_branch(e, (uint8_t)in->b, in->a);
            break;
        case ST_CALL: {
            uint16_t ref = e->core_method[in->a];
            if (!ref) { e_fail(e, "call to core %u has no emitted method", in->a); break; }
            c_invokestatic(e, ref);
            break;
        }
        case ST_RET:
            c1(e, J_OP_LRETURN);
            break;
        case ST_RET_VOID:
            c1(e, J_OP_RETURN);
            break;
        case ST_ARR_BASE:
            c2(e, J_OP_GETSTATIC, e_arr(e, in->a));
            break;
        case ST_ARR_LD: {
            uint8_t kind = (uint8_t)in->b;
            switch (kind) {
            case MEM_I8:  c1(e, J_OP_BALOAD); c1(e, J_OP_I2L); break;
            case MEM_U8:  c1(e, J_OP_BALOAD); c2(e, J_OP_SIPUSH, 0x00FF);
                          c1(e, J_OP_IAND); c1(e, J_OP_I2L); break;
            case MEM_I16: c1(e, J_OP_SALOAD); c1(e, J_OP_I2L); break;
            case MEM_U16: c1(e, J_OP_SALOAD); c_iconst(e, 65535);
                          c1(e, J_OP_IAND); c1(e, J_OP_I2L); break;
            case MEM_I32: c1(e, J_OP_IALOAD); c1(e, J_OP_I2L); break;
            case MEM_U32: c1(e, J_OP_IALOAD); c1(e, J_OP_I2L);
                          c_lconst(e, 0xFFFFFFFFull); c1(e, J_OP_LAND); break;
            case MEM_I64: c1(e, J_OP_LALOAD); break;
            case MEM_F32: c1(e, J_OP_FALOAD); break;
            default:      c1(e, J_OP_DALOAD); break;
            }
            break;
        }
        case ST_ARR_ST: {
            uint8_t kind = (uint8_t)in->b;
            switch (kind) {
            case MEM_F32: c1(e, J_OP_FASTORE); break;
            case MEM_F64: c1(e, J_OP_DASTORE); break;
            case MEM_I64: c1(e, J_OP_LASTORE); break;
            case MEM_I16: case MEM_U16: c1(e, J_OP_L2I); c1(e, J_OP_SASTORE); break;
            case MEM_I8: case MEM_U8:   c1(e, J_OP_L2I); c1(e, J_OP_BASTORE); break;
            default:      c1(e, J_OP_L2I); c1(e, J_OP_IASTORE); break;
            }
            break;
        }
        case ST_SHL_IMM:
        case ST_ASR_IMM:
        case ST_LSR_IMM:
            c1(e, J_OP_BIPUSH);
            buf_u1(&e->code, (uint8_t)(in->a & 63u));
            c1(e, in->op == ST_SHL_IMM ? J_OP_LSHL :
                   in->op == ST_ASR_IMM ? J_OP_LSHR : J_OP_LUSHR);
            break;
        case ST_MEM_LD: {
            uint32_t helper = H_LD64;
            switch (in->a) {
            case MEM_I8:  helper = H_LD8;  break;
            case MEM_U8:  helper = H_LDU8; break;
            case MEM_I16: helper = H_LD16; break;
            case MEM_U16: helper = H_LDU16; break;
            case MEM_I32: helper = H_LD32; break;
            case MEM_U32: helper = H_LDU32; break;
            case MEM_F32: helper = H_FLD32; break;
            case MEM_F64: helper = H_FLD64; break;
            default:      helper = H_LD64; break;
            }
            c_invokestatic(e, e_helper(e, helper));
            break;
        }
        case ST_MEM_ST: {
            uint32_t helper = H_ST64;
            switch (in->a) {
            case MEM_F32: helper = H_FST32; break;
            case MEM_F64: helper = H_FST64; break;
            case MEM_I8: case MEM_U8: helper = H_ST8; break;
            case MEM_I16: case MEM_U16: helper = H_ST16; break;
            case MEM_I32: case MEM_U32: helper = H_ST32; break;
            default: helper = H_ST64; break;
            }
            c_invokestatic(e, e_helper(e, helper));
            break;
        }
        default:
            e_fail(e, "unknown stack IR opcode %u", in->op);
            break;
        }
    }

    if (!e->ok) return false;

    uint32_t max_stack = (uint32_t)p->max_stack + 6u;
    if (max_stack > 65535) max_stack = 65535;
    cf_jvm_stat_ins += p->count;
    cf_jvm_stat_locals += p->max_locals;
    cf_jvm_stat_methods++;
    cf_jvm_stat_fused += p->fused_nodes;
    e_flush_method(e, name_idx, desc_idx, 0x0001 | 0x0008 /* public static */,
                   (uint16_t)max_stack, p->max_locals);
    return e->ok;
}

/* --- Runtime helpers ------------------------------------------------------ */

static void h_getstatic_heap(Emit *e) { c2(e, J_OP_GETSTATIC, e->heap_field); }

/* push (int) H[lload(a) + delta] & 0xff  */
static void h_load_byte(Emit *e, uint32_t addr_local, int delta) {
    h_getstatic_heap(e);
    c_local(e, ST_TYPE_I64, addr_local, false);
    c1(e, J_OP_L2I);
    if (delta) { c_iconst(e, delta); c1(e, J_OP_IADD); }
    c1(e, J_OP_BALOAD);
    c2(e, J_OP_SIPUSH, 0x00FF);
    c1(e, J_OP_IAND);
}

static void h_store_byte(Emit *e, uint32_t addr_local, int delta, uint32_t val_local,
                         int shift, bool wide) {
    h_getstatic_heap(e);
    c_local(e, ST_TYPE_I64, addr_local, false);
    c1(e, J_OP_L2I);
    if (delta) { c_iconst(e, delta); c1(e, J_OP_IADD); }
    c_local(e, ST_TYPE_I64, val_local, false);
    if (wide) {
        /* A 64-bit value must be shifted as a long before truncating. */
        if (shift) {
            c1(e, J_OP_BIPUSH);
            buf_u1(&e->code, (uint8_t)shift);
            c1(e, J_OP_LSHR);
        }
        c1(e, J_OP_L2I);
    } else {
        c1(e, J_OP_L2I);
        if (shift) {
            c_iconst(e, shift);
            c1(e, J_OP_IUSHR);
        }
    }
    c1(e, J_OP_BASTORE);
}

static void emit_helper_load(Emit *e, uint32_t helper) {
    e_begin(e);
    if (s_buf_heap && helper != H_LD8 && helper != H_LDU8) {
        const char *name = helper == H_LD16 || helper == H_LDU16 ? "getShort" :
                           helper == H_LD32 || helper == H_LDU32 ? "getInt" :
                           helper == H_LD64 ? "getLong" :
                           helper == H_FLD32 ? "getFloat" : "getDouble";
        const char *desc = helper == H_LD16 || helper == H_LDU16 ? "(I)S" :
                           helper == H_LD32 || helper == H_LDU32 ? "(I)I" :
                           helper == H_LD64 ? "(I)J" :
                           helper == H_FLD32 ? "(I)F" : "(I)D";
        c2(e, J_OP_GETSTATIC, e_buf(e));
        c_local(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c_invokevirtual_buf(e, name, desc);
        if (helper == H_FLD32) {
            c1(e, J_OP_FRETURN);
        } else if (helper == H_FLD64) {
            c1(e, J_OP_DRETURN);
        } else if (helper == H_LD64) {
            c1(e, J_OP_LRETURN);
        } else {
            if (helper == H_LDU16) { c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND); }
            c1(e, J_OP_I2L);
            if (helper == H_LDU32) {
                c_lconst(e, 0xFFFFFFFFull);
                c1(e, J_OP_LAND);
            }
            c1(e, J_OP_LRETURN);
        }
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                       0x0002 | 0x0008, 6, 4);
        return;
    }
    switch (helper) {
    case H_LD8:
    case H_LDU8:
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c1(e, J_OP_BALOAD);
        if (helper == H_LDU8) {
            c2(e, J_OP_SIPUSH, 0x00FF);
            c1(e, J_OP_IAND);
        }
        c1(e, J_OP_I2L);
        break;
    case H_LD16:
    case H_LDU16:
    case H_LD32:
    case H_LDU32: {
        /* Little-endian assembly.  Every borrowed byte is zero-extended:
         * `baload` sign-extends, and OR-ing into sign-extension bits cannot
         * clear them. */
        int bytes = (helper == H_LD16 || helper == H_LDU16) ? 2 : 4;
        h_load_byte(e, 0, 0);
        for (int i = 1; i < bytes; i++) {
            h_load_byte(e, 0, i);
            c1(e, J_OP_BIPUSH);
            buf_u1(&e->code, (uint8_t)(8 * i));
            c1(e, J_OP_ISHL);
            c1(e, J_OP_IOR);
        }
        if (helper == H_LD16) c1(e, J_OP_I2S);
        c1(e, J_OP_I2L);
        if (helper == H_LDU32) {
            c_lconst(e, 0xFFFFFFFFull);
            c1(e, J_OP_LAND);
        }
        break;
    }
    default: {  /* H_LD64: accumulator in local 2 */
        c1(e, J_OP_LCONST_0);
        c_local(e, ST_TYPE_I64, 2, true);
        for (int i = 7; i >= 0; i--) {
            c_local(e, ST_TYPE_I64, 2, false);
            c1(e, J_OP_BIPUSH);
            buf_u1(&e->code, 8);
            c1(e, J_OP_LSHL);
            c_local(e, ST_TYPE_I64, 2, true);
            c_local(e, ST_TYPE_I64, 2, false);
            h_load_byte(e, 0, i);
            c1(e, J_OP_I2L);
            c1(e, J_OP_LOR);
            c_local(e, ST_TYPE_I64, 2, true);
        }
        c_local(e, ST_TYPE_I64, 2, false);
        break;
    }
    }
    c1(e, J_OP_LRETURN);
    e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                   0x0002 | 0x0008, 10, 4);
}

static void emit_helper_store(Emit *e, uint32_t helper) {
    e_begin(e);
    if (s_buf_heap && helper != H_ST8) {
        const char *name = helper == H_ST16 ? "putShort" :
                           helper == H_ST32 ? "putInt" : "putLong";
        const char *desc = helper == H_ST16 ? "(IS)Ljava/nio/ByteBuffer;" :
                           helper == H_ST32 ? "(II)Ljava/nio/ByteBuffer;" :
                                              "(IJ)Ljava/nio/ByteBuffer;";
        c2(e, J_OP_GETSTATIC, e_buf(e));
        c_local(e, ST_TYPE_I64, 2, false);        /* address */
        c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 0, false);        /* value */
        if (helper != H_ST64) c1(e, J_OP_L2I);    /* narrow to int for 16/32-bit */
        c_invokevirtual_buf(e, name, desc);
        c1(e, 0x57);                              /* pop the returned buffer */
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                       0x0002 | 0x0008, 6, 4);
        return;
    }
    int bytes = helper == H_ST8 ? 1 : helper == H_ST16 ? 2 : helper == H_ST32 ? 4 : 8;
    bool wide = helper == H_ST64;
    for (int i = 0; i < bytes; i++)
        h_store_byte(e, 2, i, 0, 8 * i, wide);
    c1(e, J_OP_RETURN);
    e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                   0x0002 | 0x0008, 8, 4);
}

static void emit_helper_float(Emit *e, uint32_t helper) {
    e_begin(e);
    if (s_buf_heap) {
        if (helper == H_FLD32 || helper == H_FLD64) {
            c2(e, J_OP_GETSTATIC, e_buf(e));
            c_local(e, ST_TYPE_I64, 0, false);
            c1(e, J_OP_L2I);
            c_invokevirtual_buf(e, helper == H_FLD32 ? "getFloat" : "getDouble",
                                helper == H_FLD32 ? "(I)F" : "(I)D");
            c1(e, helper == H_FLD32 ? J_OP_FRETURN : J_OP_DRETURN);
        } else {
            c2(e, J_OP_GETSTATIC, e_buf(e));
            c_local(e, ST_TYPE_I64, helper == H_FST32 ? 1 : 2, false);   /* address */
            c1(e, J_OP_L2I);
            c_local(e, helper == H_FST32 ? ST_TYPE_F32 : ST_TYPE_F64, 0, false);
            c_invokevirtual_buf(e, helper == H_FST32 ? "putFloat" : "putDouble",
                                helper == H_FST32 ? "(IF)Ljava/nio/ByteBuffer;"
                                                  : "(ID)Ljava/nio/ByteBuffer;");
            c1(e, 0x57);                          /* pop the returned buffer */
            c1(e, J_OP_RETURN);
        }
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                       0x0002 | 0x0008, 6, 5);
        return;
    }
    switch (helper) {
    case H_FLD32:
        c_local(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LD32));
        c1(e, J_OP_L2I);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "intBitsToFloat", "(I)F"));
        c1(e, J_OP_FRETURN);
        break;
    case H_FLD64:
        c_local(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "longBitsToDouble", "(J)D"));
        c1(e, J_OP_DRETURN);
        break;
    case H_FST32:
        c_local(e, ST_TYPE_F32, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "floatToRawIntBits", "(F)I"));
        c1(e, J_OP_I2L);
        c_local(e, ST_TYPE_I64, 1, false);   /* float occupies slot 0, long at 1..2 */
        c_invokestatic(e, e_helper(e, H_ST32));
        c1(e, J_OP_RETURN);
        break;
    default:  /* H_FST64 */
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "doubleToRawLongBits", "(D)J"));
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_ST64));
        c1(e, J_OP_RETURN);
        break;
    }
    e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                   0x0002 | 0x0008, 8, 5);
}

static void emit_helper_misc(Emit *e, uint32_t helper) {
    e_begin(e);
    switch (helper) {
    case H_UDIV:
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "divideUnsigned", "(JJ)J"));
        c1(e, J_OP_LRETURN);
        break;
    case H_UREM:
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "remainderUnsigned", "(JJ)J"));
        c1(e, J_OP_LRETURN);
        break;
    case H_UCMP:
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "compareUnsigned", "(JJ)I"));
        c1(e, J_OP_IRETURN);
        break;
    case H_UL2D: {
        /* (double)(x >>> 1) * 2.0 + (double)(x & 1) */
        c_local(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_ICONST_1);
        c1(e, J_OP_LUSHR);
        c1(e, J_OP_L2D);
        c_dconst(e, 0x4000000000000000ull);   /* 2.0 */
        c1(e, J_OP_DMUL);
        c_local(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_LCONST_1);
        c1(e, J_OP_LAND);
        c1(e, J_OP_L2D);
        c1(e, J_OP_DADD);
        c1(e, J_OP_DRETURN);
        break;
    }
    case H_D2UL: {
        /* d < 2^63 ? (long)d : (long)(d - 2^63) + Long.MIN_VALUE */
        c_local(e, ST_TYPE_F64, 0, false);
        c_dconst(e, 0x43E0000000000000ull);   /* 2^63 */
        c1(e, J_OP_DCMPG);
        c2(e, J_OP_IFLT, 14);
        c_local(e, ST_TYPE_F64, 0, false);
        c_dconst(e, 0x43E0000000000000ull);
        c1(e, J_OP_DSUB);
        c1(e, J_OP_D2L);
        c_lconst(e, 0x8000000000000000ull);
        c1(e, J_OP_LADD);
        c1(e, J_OP_LRETURN);
        c_local(e, ST_TYPE_F64, 0, false);
        c1(e, J_OP_D2L);
        c1(e, J_OP_LRETURN);
        break;
    }
    default: {  /* H_LNOT */
        c1(e, J_OP_LCONST_0);
        c1(e, J_OP_LCMP);
        c2(e, J_OP_IFNE, 5);
        c1(e, J_OP_ICONST_1);
        c1(e, J_OP_IRETURN);
        c1(e, J_OP_ICONST_0);
        c1(e, J_OP_IRETURN);
        break;
    }
    }
    if (helper == H_D2UL)
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                       0x0002 | 0x0008, 6, 2);
    else
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]), cp_utf8(&e->pool, h_desc[helper]),
                       0x0002 | 0x0008, 6, 4);
}

/* --- String literal image ------------------------------------------------- */

static size_t base64_encode(const uint8_t *src, size_t n, char *dst) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < n) v |= (uint32_t)src[i + 1] << 8;
        if (i + 2 < n) v |= src[i + 2];
        dst[o++] = tbl[(v >> 18) & 63];
        dst[o++] = tbl[(v >> 12) & 63];
        dst[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        dst[o++] = i + 2 < n ? tbl[v & 63] : '=';
    }
    dst[o] = 0;
    return o;
}

/* <clinit>: allocate the shadow heap and copy the string pool into it. */
static void emit_clinit(Emit *e) {
    e_begin(e);
    c_iconst(e, (int32_t)cf_jvm_heap_bytes());
    c1(e, J_OP_NEWARRAY);
    buf_u1(&e->code, 8);                       /* T_BYTE */
    c2(e, J_OP_PUTSTATIC, e->heap_field);

    /* Little-endian view over the same array; absolute get/put carry the
     * byte order, so the accessors need no per-call adjustment. */
    if (e->buf_used) {
        h_getstatic_heap(e);
        c_invokestatic(e, cp_methodref(&e->pool, "java/nio/ByteBuffer", "wrap",
                                       "([B)Ljava/nio/ByteBuffer;"));
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/ByteOrder", "LITTLE_ENDIAN", "Ljava/nio/ByteOrder;"));
        c_invokevirtual_buf(e, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;");
        c2(e, J_OP_PUTSTATIC, e_buf(e));
    }

    /* Direct arrays are Java objects of their own, not part of the byte heap. */
    for (uint32_t a = 0; a < st_array_count(); a++) {
        if (!e->arr_used[a]) continue;
        const StArray *da = st_array_at(a);
        c_iconst(e, (int32_t)da->count);
        c1(e, J_OP_NEWARRAY);
        buf_u1(&e->code, st_arr_atype(da->mem_kind));
        c2(e, J_OP_PUTSTATIC, e_arr(e, a));
    }

    const char *pool = g_cf.str_pool;
    size_t left = g_cf.str_used;
    size_t off = 0;
    enum { CHUNK = 45000 };
    char *b64 = malloc(CHUNK / 3 * 4 + 8);
    if (b64) {
        while (left) {
            size_t take = left < CHUNK ? left : CHUNK;
            base64_encode((const uint8_t *)pool + off, take, b64);
            c2(e, J_OP_LDC_W, cp_string(&e->pool, b64));
            c_invokestatic(e, cp_methodref(&e->pool, "java/util/Base64", "getDecoder",
                                           "()Ljava/util/Base64$Decoder;"));
            c1(e, J_OP_SWAP);
            c_invokevirtual(e, cp_methodref(&e->pool, "java/util/Base64$Decoder", "decode",
                                            "(Ljava/lang/String;)[B"));
            c_local(e, ST_TYPE_REF, 0, true);
            c_local(e, ST_TYPE_REF, 0, false);
            c1(e, J_OP_ICONST_0);
            h_getstatic_heap(e);
            c_iconst(e, (int32_t)(cf_jvm_string_base() + off));
            c_iconst(e, (int32_t)take);
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                           "(Ljava/lang/Object;ILjava/lang/Object;II)V"));
            off += take;
            left -= take;
        }
        free(b64);
    }
    c1(e, J_OP_RETURN);
    e_flush_method(e, cp_utf8(&e->pool, "<clinit>"), cp_utf8(&e->pool, "()V"), 0x0008, 8, 1);
}

/* --- main wrapper --------------------------------------------------------- */

static void emit_main(Emit *e) {
    e_begin(e);
    if (g_cf.init_core_id >= 0) {
        uint16_t ref = e->core_method[g_cf.init_core_id];
        if (ref) c_invokestatic(e, ref);
    }
    c2(e, J_OP_GETSTATIC, cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
    c2(e, J_OP_LDC_W, cp_string(&e->pool, "result="));
    c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print", "(Ljava/lang/String;)V"));
    if (g_cf.main_core_id >= 0) {
        uint16_t ref = e->core_method[g_cf.main_core_id];
        uint32_t params = g_cf.cores[g_cf.main_core_id].num_params;
        for (uint32_t i = 0; i < params; i++) c_lconst(e, 0);
        if (ref) c_invokestatic(e, ref);
        bool ret_void = cf_core_returns_void(g_cf.main_core_id);
        if (!ret_void) c_local(e, ST_TYPE_I64, 1, true);   /* local 0 holds String[] args */
        c2(e, J_OP_GETSTATIC, cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
        if (ret_void) c1(e, J_OP_LCONST_0);
        else c_local(e, ST_TYPE_I64, 1, false);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "println", "(J)V"));
    }
    c1(e, J_OP_RETURN);
    e_flush_method(e, cp_utf8(&e->pool, "main"), cp_utf8(&e->pool, "([Ljava/lang/String;)V"),
                   0x0001 | 0x0008, 8, 4);
}

/* --- Class assembly ------------------------------------------------------- */

static Buf s_class;

/* Compile-time statistics for --stats. */
uint32_t cf_jvm_stat_ins;
uint32_t cf_jvm_stat_locals;
uint32_t cf_jvm_stat_methods;
uint32_t cf_jvm_stat_fused;
uint32_t cf_jvm_stat_bytes;



static void e_destroy(Emit *e) {
    free(e->pool.raw.p);
    free(e->methods.p);
    free(e->code.p);
    e->pool.raw.p = NULL;
    e->methods.p = NULL;
    e->code.p = NULL;
}

/* Deterministic `f_<name>` (sanitized); a later core with the same name gets
 * an `_<core id>` suffix so the class never holds duplicate methods. */
static void core_method_name(uint32_t core_id, char *name, size_t cap) {
    const IPCore *core = &g_cf.cores[core_id];
    snprintf(name, cap, "f_%s", core->name);
    for (char *p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_'))
            *p = '_';
    for (uint32_t c = 0; c < core_id; c++) {
        const IPCore *prev = &g_cf.cores[c];
        if (prev->state == CF_CORE_PRUNED || !prev->is_defined || !cf_core_has_body(prev))
            continue;
        if (strncmp(prev->name, core->name, sizeof(prev->name)) == 0) {
            size_t n = strlen(name);
            snprintf(name + n, cap - n, "_%u", core_id);
            return;
        }
    }
}

static void core_method_desc(const IPCore *core, char *desc, size_t cap) {
    size_t d = 0;
    desc[d++] = '(';
    for (uint32_t i = 0; i < core->num_params && d + 2 < cap; i++) desc[d++] = 'J';
    desc[d++] = ')';
    desc[d++] = cf_core_returns_void((uint32_t)(core - g_cf.cores)) ? 'V' : 'J';
    desc[d] = 0;
}

bool cf_jvm_emit(char *err, size_t errlen) {
    Emit *e = calloc(1, sizeof(*e));
    if (!e) { snprintf(err, errlen, "out of memory"); return false; }
    e->err = err;
    e->errlen = errlen;
    e->ok = true;
    s_byte_heap = getenv("CF_JVM_BYTE_HEAP") != NULL;
    s_buf_heap = getenv("CF_JVM_BYTEBUF_HEAP") != NULL;
    st_plan_arrays(!s_byte_heap);

    uint16_t this_class = cp_class(&e->pool, "CFProgram");
    uint16_t super_class = cp_class(&e->pool, "java/lang/Object");
    uint16_t heap_name = cp_utf8(&e->pool, "H");
    uint16_t heap_desc = cp_utf8(&e->pool, "[B");
    e->heap_field = cp_fieldref(&e->pool, "CFProgram", "H", "[B");

    /* Pre-register a method reference for every core so forward calls resolve. */
    for (uint32_t c = 0; c < g_cf.core_count && e->ok; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !core->is_defined || !cf_core_has_body(core))
            continue;
        char name[420], desc[512];
        core_method_name(c, name, sizeof(name));
        core_method_desc(core, desc, sizeof(desc));
        e->core_method[c] = cp_methodref(&e->pool, "CFProgram", name, desc);
        if (e->pool.oom) e_fail(e, "constant pool overflow");
    }

    for (uint32_t c = 0; c < g_cf.core_count && e->ok; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !core->is_defined || !cf_core_has_body(core))
            continue;
        char name[420], desc[512];
        core_method_name(c, name, sizeof(name));
        core_method_desc(core, desc, sizeof(desc));
        emit_core(e, core, cp_utf8(&e->pool, name), cp_utf8(&e->pool, desc));
    }

    /* Helpers may reference other helpers (the float accessors go through the
     * integer ones), so emit to a fixpoint instead of one forward pass. */
    uint32_t emitted = 0;
    bool progress = true;
    while (progress && e->ok) {
        progress = false;
        for (uint32_t h = 0; h < H_COUNT; h++) {
            if (!(e->helper_used & (1u << h)) || (emitted & (1u << h))) continue;
            if (h <= H_LD64) emit_helper_load(e, h);
            else if (h <= H_ST64) emit_helper_store(e, h);
            else if (h <= H_FST64) emit_helper_float(e, h);
            else emit_helper_misc(e, h);
            emitted |= 1u << h;
            progress = true;
        }
    }
    if (e->ok) emit_clinit(e);
    if (e->ok) emit_main(e);

    /* Assemble the class file.  Every constant-pool entry must exist before
     * the pool is serialised, so reserve the field name/descriptor indices
     * here rather than while writing the field table. */
    uint16_t buf_name_idx = 0, buf_desc_idx = 0;
    if (e->ok && e->buf_used) {
        buf_name_idx = cp_utf8(&e->pool, "BUF");
        buf_desc_idx = cp_utf8(&e->pool, "Ljava/nio/ByteBuffer;");
    }
    uint16_t arr_name_idx[ST_ARRAY_MAX] = {0}, arr_desc_idx[ST_ARRAY_MAX] = {0};
    uint32_t arr_fields = 0;
    if (e->ok) {
        for (uint32_t a = 0; a < st_array_count(); a++) {
            if (!e->arr_used[a]) continue;
            /* Reuse the field name the accessors already registered. */
            const StArray *da = st_array_at(a);
            const GlobalVar *gv = &g_cf.globals[da->global_id];
            char name[CF_IDENT_SIZE + 24];
            size_t n = (size_t)snprintf(name, sizeof(name), "arr_");
            for (const char *p = gv->name; *p && n < sizeof(name) - 24; p++)
                name[n++] = ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                             (*p >= '0' && *p <= '9') || *p == '_') ? *p : '_';
            snprintf(name + n, sizeof(name) - n, "_%u", da->global_id);
            arr_name_idx[a] = cp_utf8(&e->pool, name);
            arr_desc_idx[a] = cp_utf8(&e->pool, st_arr_desc(da->mem_kind));
            arr_fields++;
        }
    }
    if (e->ok) {
        s_class.len = 0;
        buf_u4(&s_class, 0xCAFEBABEu);
        buf_u2(&s_class, 0);
        buf_u2(&s_class, 49);
        buf_u2(&s_class, (uint16_t)(e->pool.count + 1));
        buf_bytes(&s_class, e->pool.raw.p, e->pool.raw.len);
        buf_u2(&s_class, 0x0031);            /* public final super */
        buf_u2(&s_class, this_class);
        buf_u2(&s_class, super_class);
        buf_u2(&s_class, 0);                 /* interfaces */
        buf_u2(&s_class, (uint16_t)(1 + (e->buf_used ? 1 : 0) + arr_fields));
        buf_u2(&s_class, 0x000A);            /* private static */
        buf_u2(&s_class, heap_name);
        buf_u2(&s_class, heap_desc);
        buf_u2(&s_class, 0);                 /* field attributes */
        if (e->buf_used) {
            buf_u2(&s_class, 0x001A);        /* private static final */
            buf_u2(&s_class, buf_name_idx);
            buf_u2(&s_class, buf_desc_idx);
            buf_u2(&s_class, 0);
        }
        for (uint32_t a = 0; a < st_array_count(); a++) {
            if (!e->arr_used[a]) continue;
            buf_u2(&s_class, 0x001A);        /* private static final */
            buf_u2(&s_class, arr_name_idx[a]);
            buf_u2(&s_class, arr_desc_idx[a]);
            buf_u2(&s_class, 0);
        }
        buf_u2(&s_class, e->method_count);
        buf_bytes(&s_class, e->methods.p, e->methods.len);
        buf_u2(&s_class, 0);                 /* class attributes */
        if (s_class.oom) e_fail(e, "out of memory while writing the class");
    }

    bool ok = e->ok;
    e_destroy(e);
    free(e);
    return ok;
}

bool cf_jvm_write(const char *path, char *err, size_t errlen) {
    if (!s_class.len) { snprintf(err, errlen, "no class file was emitted"); return false; }
    if (!cf_write_file(path, s_class.p, s_class.len)) {
        snprintf(err, errlen, "cannot write '%s'", path);
        return false;
    }
    return true;
}

void cf_jvm_dispose(void) {
    free(s_class.p);
    s_class.p = NULL;
    s_class.len = s_class.cap = 0;
}

