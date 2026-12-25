/* ============================================================================
 * CFabric — JVM classfile backend
 *
 * Walks every defined IP core, lowers it to the typed stack IR, verifies it
 * and emits one `static long f_<name>(long ...)` method per core into a single
 * class (`CFProgram`).
 *
 * Classfile version 52.0 with a StackMapTable derived from the stack IR
 * verifier's CFG dataflow: every branch target and every internal branch
 * join carries an explicit local frame, so the JVM's split verifier checks
 * exactly the state the IR verifier proved.  (Version 49 needed no table but
 * also no modern verifier; version 52 also unlocks VarHandle accessors.)
 *
 * Memory model: one `static byte[] H` shadow heap.  Addresses are `long`
 * offsets; globals live at [0, data_used), string literals at
 * [string_base, string_base + str_used).  Byte-level little-endian accessors
 * are emitted as small static methods and inlined by the JIT.
 * ============================================================================ */
#include "stack_ir.h"
#include "policy.h"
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
    J_OP_IF_ICMPEQ = 0x9F, J_OP_IF_ICMPNE = 0xA0, J_OP_IF_ICMPLT = 0xA1,
    J_OP_IF_ICMPGE = 0xA2, J_OP_IF_ICMPGT = 0xA3, J_OP_IF_ICMPLE = 0xA4,
    J_OP_GOTO = 0xA7, J_OP_GOTO_W = 0xC8,
    J_OP_IRETURN = 0xAC, J_OP_LRETURN = 0xAD, J_OP_FRETURN = 0xAE, J_OP_DRETURN = 0xAF,
    J_OP_ARETURN = 0xB0, J_OP_RETURN = 0xB1,
    J_OP_GETSTATIC = 0xB2, J_OP_PUTSTATIC = 0xB3,
    J_OP_INVOKEVIRTUAL = 0xB6, J_OP_INVOKESPECIAL = 0xB7, J_OP_INVOKESTATIC = 0xB8,
    J_OP_NEW = 0xBB, J_OP_NEWARRAY = 0xBC, J_OP_ANEWARRAY = 0xBD,
    J_OP_I2C = 0x92,
    J_OP_ARRAYLENGTH = 0xBE, J_OP_ATHROW = 0xBF,
    J_OP_AASTORE = 0x53, J_OP_POP = 0x57, J_OP_DUP = 0x59, J_OP_DUP2 = 0x5C,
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

static void core_method_name(uint32_t core_id, char *name, size_t cap);

enum {
    H_LD8, H_LDU8, H_LD16, H_LDU16, H_LD32, H_LDU32, H_LD64,
    H_ST8, H_ST16, H_ST32, H_ST64,
    H_FLD32, H_FLD64, H_FST32, H_FST64,
    H_UDIV, H_UREM, H_UCMP, H_UL2D, H_D2UL, H_LNOT, H_UL2F,
    H_LIB_CSTR, H_LIB_PRINT_BYTES, H_LIB_PRINT_CSTR, H_LIB_PUTS,
    H_LIB_PUTCHAR, H_LIB_PRINT_I64, H_LIB_PRINT_U64,
    H_LIB_PRINT_ONE, H_LIB_PRINT_DOUBLE, H_LIB_EXIT,
    H_STACK_ALLOC, H_STACK_RELEASE,
    H_LIB_MEMCPY, H_LIB_MEMSET, H_LIB_STRLEN, H_LIB_STRCMP,
    H_LIB_MALLOC, H_LIB_FREE, H_LIB_ATOI, H_LIB_GETENV, H_LIB_SIN, H_LIB_COS,
    H_LIB_PRINT_F64_FIX, H_LIB_FMT_F64,
    H_LIB_STRTOL, H_LIB_STRTOUL, H_LIB_STRTOD, H_LIB_STRTOF, H_LIB_MEMCHR,
    H_LIB_STRCSPN, H_LIB_STRSPN, H_LIB_STRPBRK, H_LIB_STRNCAT,
    H_LIB_SN_BEGIN, H_LIB_SN_END,
    H_LIB_QSORT, H_LIB_CMPDISP, H_LIB_VSNPRINTF,
    H_LIB_FMT_INT, H_LIB_FMT_FSTR, H_LIB_ROUND_SIG,
    H_LIB_PRINT_INT_FMT, H_LIB_PRINT_FLOAT,
    H_LIB_PRINTF_RT, H_LIB_SNPRINTF_RT, H_LIB_PRINT_STR,
    H_COUNT
};

static const char *const h_name[H_COUNT] = {
    "cf_ld8", "cf_ldu8", "cf_ld16", "cf_ldu16", "cf_ld32", "cf_ldu32", "cf_ld64",
    "cf_st8", "cf_st16", "cf_st32", "cf_st64",
    "cf_fld32", "cf_fld64", "cf_fst32", "cf_fst64",
    "cf_udiv", "cf_urem", "cf_ucmp", "cf_ul2d", "cf_d2ul", "cf_lnot", "cf_ul2f",
    "cf_cstr", "cf_print_bytes", "cf_print_cstr", "cf_puts",
    "cf_putchar", "cf_print_i64", "cf_print_u64",
    "cf_print_one", "cf_print_double", "cf_exit",
    "cf_stack_alloc", "cf_stack_release",
    "cf_memcpy", "cf_memset", "cf_strlen", "cf_strcmp",
    "cf_malloc", "cf_free", "cf_atoi", "cf_getenv", "cf_sin", "cf_cos",
    "cf_print_f64_fix", "cf_fmt_f64",
    "cf_strtol", "cf_strtoul", "cf_strtod", "cf_strtof", "cf_memchr",
    "cf_strcspn", "cf_strspn", "cf_strpbrk", "cf_strncat",
    "cf_sn_begin", "cf_sn_end",
    "cf_qsort", "cf_cmpdisp", "cf_vsnprintf",
    "cf_fmt_int", "cf_fmt_fstr", "cf_round_sig",
    "cf_print_int_fmt", "cf_print_float",
    "cf_printf_rt", "cf_snprintf_rt", "cf_print_str"
};
static const char *const h_desc[H_COUNT] = {
    "(J)J", "(J)J", "(J)J", "(J)J", "(J)J", "(J)J", "(J)J",
    "(JJ)V", "(JJ)V", "(JJ)V", "(JJ)V",
    "(J)F", "(J)D", "(FJ)V", "(DJ)V",
    "(JJ)J", "(JJ)J", "(JJ)I", "(J)D", "(D)J", "(J)I", "(J)F",
    "(J)Ljava/lang/String;", "(JJ)V", "(J)V", "(J)V",
    "(J)V", "(J)V", "(J)V",
    "(JJJ)V", "(JJD)V", "(J)V",
    "(J)J", "(J)V",
    "(JJJ)V", "(JJJ)V", "(J)J", "(JJ)J",
    "(J)J", "(J)V", "(J)J", "(J)J", "(D)D", "(D)D",
    "(DJ)V", "(DI)Ljava/lang/String;",
    "(JJJ)J", "(JJJ)J", "(JJ)D", "(JJ)F", "(JJJ)J",
    "(JJ)J", "(JJ)J", "(JJ)J", "(JJJ)V",
    "()V", "(JJ)J",
    "(JJJJ)V", "(JJJ)I", "(JJJJ)J",
    "(JIIIIIII)Ljava/lang/String;", "(Ljava/lang/String;I)Ljava/lang/String;",
    "(DI)D", "(JJJJJJJJ)V", "(JJJJJD)V", "(J)J", "(JJJJ)J", "(JJJJ)V"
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
static bool s_flat_bool;

#define E_FIX_MAX 8192
#define E_FRAME_MAX 65536
#define E_MERGE_MAX 256

typedef struct {
    uint32_t pos;    /* the 4-byte placeholder */
    uint32_t label;
    uint32_t base;   /* branch opcode / switch opcode offset for the delta */
} EFix;

/* Fixups for the hand-written helpers, which use a private label space so
 * they cannot collide with (or depend on) the IR's labels. */
typedef struct {
    uint32_t pos;
    uint32_t label;
    uint8_t  width;
} HFix;
#define H_LABEL_MAX 512
#define H_FIX_MAX   256

/* One StackMapTable entry: the bytecode offset and the local-type vector it
 * describes.  `base` is the number of leading JVM locals that are not IR
 * locals (2 for a split part: the long[]/double[] state arrays). */
typedef struct {
    uint32_t off;
    const uint8_t *types;
    uint16_t  n;
    uint16_t  base;      /* leading [J / [D state arrays */
    uint16_t  nparams;   /* leading long parameters (split dispatcher) */
    uint8_t   nstack;    /* operand stack at the join (materialized bool) */
    uint8_t   stack;     /* its single JVM type, when nstack != 0 */
} EFP;

typedef struct {
    Pool      pool;
    Buf       methods;
    uint16_t  method_count;
    Buf       code;
    EFix      fix[E_FIX_MAX];
    uint32_t  nfix;
    uint32_t  label_off[ST_MAX_LABELS];
    uint16_t  helper_ref[H_COUNT];
    uint64_t  helper_used[(H_COUNT + 63) / 64];
    uint16_t  heap_field;
    uint16_t  sp_field;       /* long SP: top of the address-taken-local stack */
    bool      sp_used;
    uint16_t  mp_field;       /* long MP: top of the malloc bump region */
    uint16_t  fl_field;       /* long FL: head of the malloc free list */
    bool      fl_used;
    bool      mp_used;
    uint16_t  buf_field;      /* java.nio.ByteBuffer view of the heap */
    bool      buf_used;
    bool      sink_used;      /* static PrintStream the shim writes to */
    bool      baos_used;      /* static ByteArrayOutputStream for snprintf */
    bool      snfmt_used;     /* static StringBuilder/StringBuilder/byte[] for vsnprintf */
    uint16_t  arr_field[ST_ARRAY_MAX];
    uint8_t   arr_used[ST_ARRAY_MAX];
    uint16_t  core_method[MAX_CORES];
    HFix      hfix[H_FIX_MAX];
    uint32_t  nhfix;
    uint32_t  hlabel[H_LABEL_MAX];
    EFP       frames[E_FRAME_MAX];
    uint32_t  nframes;
    uint8_t  *merged[E_MERGE_MAX];
    uint32_t  nmerged;
    uint16_t  local_base;     /* IR local 0 -> JVM local `local_base` */
    uint16_t  frame_nparams;  /* leading long parameters the frame omits */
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

static void c_local_raw(Emit *e, uint8_t type, uint32_t idx, bool store) {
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

static void c_local(Emit *e, uint8_t type, uint32_t idx, bool store) {
    c_local_raw(e, type, idx + e->local_base, store);
}

static void c_ldc(Emit *e, uint16_t idx) {
    if (idx <= 255) {
        c1(e, J_OP_LDC);
        buf_u1(&e->code, (uint8_t)idx);
    } else {
        c2(e, J_OP_LDC_W, idx);
    }
}

/* StackMapTable frames type every reference local as java/lang/Object, so a
 * load that is used as a java.lang.String needs an explicit downcast. */
static void c_checkcast(Emit *e, const char *cls) {
    c1(e, 0xC0);
    buf_u2(&e->code, cp_class(&e->pool, cls));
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
    e->helper_used[helper / 64] |= 1ull << (helper % 64);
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
    e->fix[e->nfix].base = (uint32_t)e->code.len - 1u;
    e->nfix++;
    buf_u4(&e->code, 0);
}

/* --- Method assembly ------------------------------------------------------ */

/* --- Stack map frames ----------------------------------------------------- */

static void e_frame_push_stack(Emit *e, uint32_t off, const uint8_t *types,
                               uint16_t n, uint16_t base, uint16_t nparams,
                               uint8_t stack, uint8_t nstack) {
    if (!e->ok || off == 0) return;   /* offset 0 is the implicit entry frame */
    if (e->nframes) {
        EFP *last = &e->frames[e->nframes - 1];
        if (last->off > off) { e_fail(e, "stack map frames are not in offset order"); return; }
        if (last->off == off) {
            /* Two labels can share an offset; the JVM allows one frame there,
             * so publish the join of the two states (top where they differ). */
            if (last->n != n || last->base != base || last->nparams != nparams ||
                last->nstack != nstack || last->stack != stack) {
                e_fail(e, "conflicting stack map frames at offset %u", off);
                return;
            }
            if (e->nmerged >= E_MERGE_MAX) { e_fail(e, "too many merged stack map frames"); return; }
            uint8_t *m = malloc(n ? n : 1);
            if (!m) { e_fail(e, "out of memory merging stack map frames"); return; }
            for (uint32_t k = 0; k < n; k++)
                m[k] = last->types[k] == types[k] ? types[k] : ST_TYPE_VOID;
            e->merged[e->nmerged++] = m;
            last->types = m;
            return;
        }
    }
    if (e->nframes >= E_FRAME_MAX) { e_fail(e, "too many stack map frames in one method"); return; }
    e->frames[e->nframes++] = (EFP){ off, types, n, base, nparams, nstack, stack };
}

static void e_frame_push(Emit *e, uint32_t off, const uint8_t *types,
                         uint16_t n, uint16_t base, uint16_t nparams) {
    e_frame_push_stack(e, off, types, n, base, nparams, 0, 0);
}

/* JVM verification_type_info tag for a stack IR type. */
static uint8_t jvm_verif_tag(uint8_t type, bool *object) {
    *object = false;
    switch (type) {
    case ST_TYPE_I32: return 1;   /* ITEM_Integer */
    case ST_TYPE_F32: return 2;   /* ITEM_Float   */
    case ST_TYPE_F64: return 3;   /* ITEM_Double  */
    case ST_TYPE_I64: return 4;   /* ITEM_Long    */
    case ST_TYPE_REF: *object = true; return 7;   /* ITEM_Object */
    default:          return 0;   /* ITEM_Top     */
    }
}

/* Append the StackMapTable code attribute (if any frames were registered). */
static void e_emit_stackmap(Emit *e, uint16_t max_locals) {
    if (!e->ok) return;
    uint32_t count = 0;
    for (uint32_t i = 0; i < e->nframes; i++)
        if (e->frames[i].off) count++;
    if (!count) {
        buf_u2(&e->methods, 0);          /* no code attributes */
        return;
    }

    Buf map = {0};
    buf_u2(&map, (uint16_t)count);
    int64_t prev = -1;
    for (uint32_t i = 0; i < e->nframes && !map.oom; i++) {
        const EFP *f = &e->frames[i];
        if (!f->off) continue;
        buf_u1(&map, 255);               /* full_frame */
        buf_u2(&map, (uint16_t)((int64_t)f->off - (prev + 1)));
        prev = f->off;

        /* Number of entries: a wide value is one entry, trailing tops are
         * omitted, gaps before a later value are explicit top entries. */
        uint32_t last = 0;
        for (uint32_t k = 0; k < f->n; ) {
            uint8_t t = f->types[k];
            if (t == ST_TYPE_VOID) { k++; continue; }
            uint32_t w = cf_jvm_stack_type_width(t);
            last = k + w;
            k += w;
        }
        uint32_t entries = (f->base ? 2u : 0u) + f->nparams;
        for (uint32_t k = 0; k < last; ) {
            uint8_t t = f->types[k];
            uint32_t w = (t == ST_TYPE_VOID) ? 1u : cf_jvm_stack_type_width(t);
            entries++;
            k += w;
        }
        if (entries > max_locals) entries = max_locals;
        buf_u2(&map, (uint16_t)entries);

        for (uint32_t k = 0; k < f->nparams; k++) buf_u1(&map, 4);   /* Long */
        if (f->base >= 1) {
            buf_u1(&map, 7); buf_u2(&map, cp_class(&e->pool, "[J"));
            if (f->base >= 2) { buf_u1(&map, 7); buf_u2(&map, cp_class(&e->pool, "[D")); }
        }
        for (uint32_t k = 0; k < last;) {
            uint8_t t = f->types[k];
            if (t == ST_TYPE_VOID) {
                buf_u1(&map, 0);
                k += 1;
                continue;
            }
            bool object = false;
            uint8_t tag = jvm_verif_tag(t, &object);
            buf_u1(&map, tag);
            if (object) buf_u2(&map, cp_class(&e->pool, "java/lang/Object"));
            k += cf_jvm_stack_type_width(t);
        }
        buf_u2(&map, f->nstack);
        for (uint8_t k = 0; k < f->nstack; k++) {
            bool object = false;
            buf_u1(&map, jvm_verif_tag(f->stack, &object));
        }
    }
    if (map.oom || e->pool.oom) { e_fail(e, "out of memory writing the stack map table"); free(map.p); return; }
    buf_u2(&e->methods, 1);              /* one code attribute */
    buf_u2(&e->methods, cp_utf8(&e->pool, "StackMapTable"));
    buf_u4(&e->methods, (uint32_t)map.len);
    buf_bytes(&e->methods, map.p, map.len);
    free(map.p);
}

static void h_label(Emit *e, uint32_t id) {
    if (id < H_LABEL_MAX) e->hlabel[id] = (uint32_t)e->code.len;
}

static void h_branch(Emit *e, uint8_t op, uint32_t id, uint8_t width) {
    c1(e, op);
    uint32_t at = (uint32_t)e->code.len;
    if (width == 2) buf_u2(&e->code, 0); else buf_u4(&e->code, 0);
    if (e->nhfix < H_FIX_MAX) e->hfix[e->nhfix++] = (HFix){ at, id, width };
    else e_fail(e, "too many helper branch fixups");
}

static void e_begin(Emit *e) {
    e->code.len = 0;
    e->nfix = 0;
    e->nframes = 0;
    e->nhfix = 0;
    e->local_base = 0;
    e->frame_nparams = 0;
    memset(e->hlabel, 0, sizeof(e->hlabel));
    for (uint32_t i = 0; i < e->nmerged; i++) free(e->merged[i]);
    e->nmerged = 0;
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
    for (uint32_t i = 0; i < e->nhfix; i++) {
        uint32_t id = e->hfix[i].label;
        int32_t delta = (int32_t)e->hlabel[id < H_LABEL_MAX ? id : 0] - (int32_t)(e->hfix[i].pos - 1);
        size_t p = e->hfix[i].pos;
        if (e->hfix[i].width == 2) {
            e->code.p[p + 0] = (uint8_t)((uint32_t)delta >> 8);
            e->code.p[p + 1] = (uint8_t)delta;
        } else {
            e->code.p[p + 0] = (uint8_t)((uint32_t)delta >> 24);
            e->code.p[p + 1] = (uint8_t)((uint32_t)delta >> 16);
            e->code.p[p + 2] = (uint8_t)((uint32_t)delta >> 8);
            e->code.p[p + 3] = (uint8_t)delta;
        }
    }
    for (uint32_t i = 0; i < e->nfix; i++) {
        uint32_t label = e->fix[i].label;
        int32_t delta = (int32_t)e->label_off[label] - (int32_t)e->fix[i].base;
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
    /* The attribute body is written after its length, so the StackMapTable has
     * to be built into a scratch buffer first. */
    Buf saved = e->methods;
    e->methods = (Buf){0};
    e_emit_stackmap(e, max_locals);
    Buf attrs = e->methods;
    e->methods = saved;
    if (!e->ok) { free(attrs.p); return; }
    buf_u4(&e->methods, (uint32_t)(2 + 2 + 4 + e->code.len + 2 + attrs.len));
    buf_u2(&e->methods, max_stack);
    buf_u2(&e->methods, max_locals);
    buf_u4(&e->methods, (uint32_t)e->code.len);
    buf_bytes(&e->methods, e->code.p, e->code.len);
    buf_u2(&e->methods, 0);                          /* exception table */
    buf_bytes(&e->methods, attrs.p, attrs.len);      /* code attributes */
    free(attrs.p);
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

/* Materialize 0/1 from the -1/0/1 comparison result on the stack.
 *
 * Two shapes, selected by CF_JVM_FLAT_BOOL:
 *   - default: the branches javac emits (two tiny basic blocks, each with a
 *     frame carrying the [int] on the operand stack).  Wins when the result
 *     feeds a branch, which is how the frontend lowers `!x` and boolean
 *     conditions in conditions.
 *   - flat: the same value from the sign of the comparison result, branchless
 *     and frame-free.  Wins when the result is stored and used as data. */
static bool s_flat_bool;

static void c_bool(Emit *e, uint8_t cc, const StProgram *p, uint32_t i, uint16_t base) {
    uint8_t tag = cc_if(cc);
    /* The branchy shape only describes a locals-only frame when the compare
     * result is the only value on the stack. */
    if (s_flat_bool || p->frame_at[i] == ST_NO_FRAME || st_depth_at(i) != 1) {
        switch (cc) {
        case CC_EQ: case CC_NE:      /* (r | -r) >> 31  ==  0 / -1 */
            c1(e, 0x59);             /* dup */
            c1(e, J_OP_INEG);
            c1(e, J_OP_IOR);
            c1(e, J_OP_BIPUSH); buf_u1(&e->code, 31);
            c1(e, J_OP_ISHR);
            if (cc == CC_EQ) { c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD); }
            else             { c1(e, J_OP_INEG); }
            break;
        case CC_LT: case CC_LO:
            c1(e, J_OP_BIPUSH); buf_u1(&e->code, 31);
            c1(e, J_OP_ISHR);
            c1(e, J_OP_INEG);
            break;
        case CC_GE: case CC_HS:
            c1(e, J_OP_BIPUSH); buf_u1(&e->code, 31);
            c1(e, J_OP_ISHR);
            c1(e, J_OP_ICONST_1);
            c1(e, J_OP_IADD);
            break;
        case CC_LE: case CC_LS:      /* -((r - 1) >> 31) */
            c1(e, J_OP_ICONST_1);
            c1(e, J_OP_ISUB);
            c1(e, J_OP_BIPUSH); buf_u1(&e->code, 31);
            c1(e, J_OP_ISHR);
            c1(e, J_OP_INEG);
            break;
        default:                     /* CC_GT, CC_HI: ((r - 1) >> 31) + 1 */
            c1(e, J_OP_ICONST_1);
            c1(e, J_OP_ISUB);
            c1(e, J_OP_BIPUSH); buf_u1(&e->code, 31);
            c1(e, J_OP_ISHR);
            c1(e, J_OP_ICONST_1);
            c1(e, J_OP_IADD);
            break;
        }
        return;
    }

    const uint8_t *locals = p->frames[p->frame_at[i]].types;
    uint32_t pc = (uint32_t)e->code.len;
    c2(e, tag, 7);                   /* if<cc> -> Ltrue (skips iconst_0+goto) */
    c1(e, J_OP_ICONST_0);
    c2(e, J_OP_GOTO, 4);             /* -> Lend */
    e_frame_push(e, pc + 7, locals, p->max_locals, base, e->frame_nparams);
    c1(e, J_OP_ICONST_1);
    e_frame_push_stack(e, pc + 8, locals, p->max_locals, base, e->frame_nparams, ST_TYPE_I32, 1);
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

/* Branch to `label` when the 0/1 flag on the stack is 1.  A conditional at
 * the end of a basic block goes through c_bool, which materializes a 0/1
 * value rather than the -1/0/1 c_branch tests, so it needs its own test. */
static void c_branch_flag(Emit *e, uint32_t label) {
    c2(e, J_OP_IFEQ, 8);   /* 0: skip the 5-byte goto_w */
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
    case ST_CONV_UTOF_F: c_invokestatic(e, e_helper(e, H_UL2F)); break;
    case ST_CONV_FTOU: c_invokestatic(e, e_helper(e, H_D2UL)); break;
    default: e_fail(e, "unknown stack IR conversion 0x%x", in->a); break;
    }
}

/* --- Method splitting -----------------------------------------------------
 *
 * A JVM method body is limited to 64 KiB.  When the monolithic emission is
 * too large, the IR is partitioned into parts.  Parts are always cut at IR
 * labels, so a part contains no branch targets of its own; a part that is
 * still too large is cut at operand-stack-depth-0 points inside a block.
 *
 * Locals cross a part boundary through two state arrays (`long[]` for the
 * integer locals, `double[]` for the FP locals), one entry per JVM slot.  A
 * part returns the index of the part to run next, or -1 when the core is
 * finished (the return value is left in `sl[max_locals]`).  The public
 * `f_<core>` method is a small dispatcher that allocates the arrays and
 * `tableswitch`es on the returned index. */

typedef struct {
    const uint32_t *ins_part;   /* instruction index -> part index */
    const uint32_t *label_ins;  /* label id -> instruction index */
    uint32_t        ret_idx;    /* state-array index of the return value */
    uint32_t        start;      /* first instruction of the current part */
    uint32_t        end;        /* one past the last instruction of the part */
    uint32_t        body_off;   /* bytecode offset just past the prologue */
} Split;

/* Split mode puts the two state arrays in locals 0 and 1, so IR local `s` is
 * JVM local `s + 2`.  Frames use the same convention (`base = 2`). */
#define SPLIT_LOCAL_BASE 2

static void patch_u4(Buf *b, uint32_t at, uint32_t v) {
    if (!b->p || at + 4 > b->len) return;
    b->p[at + 0] = (uint8_t)(v >> 24);
    b->p[at + 1] = (uint8_t)(v >> 16);
    b->p[at + 2] = (uint8_t)(v >> 8);
    b->p[at + 3] = (uint8_t)v;
}


/* Load the local state a part starts from out of the state arrays. */
static void e_part_load(Emit *e, const uint8_t *types, uint16_t n) {
    for (uint32_t s = 0; s < n;) {
        uint8_t t = types[s];
        switch (t) {
        case ST_TYPE_I64:
            c_local_raw(e, ST_TYPE_REF, 0, false);
            c_iconst(e, (int32_t)s);
            c1(e, J_OP_LALOAD);
            c_local_raw(e, ST_TYPE_I64, s + SPLIT_LOCAL_BASE, true);
            s += 2;
            break;
        case ST_TYPE_F64:
            c_local_raw(e, ST_TYPE_REF, 1, false);
            c_iconst(e, (int32_t)s);
            c1(e, J_OP_DALOAD);
            c_local_raw(e, ST_TYPE_F64, s + SPLIT_LOCAL_BASE, true);
            s += 2;
            break;
        case ST_TYPE_F32:
            c_local_raw(e, ST_TYPE_REF, 1, false);
            c_iconst(e, (int32_t)s);
            c1(e, J_OP_DALOAD);
            c1(e, J_OP_D2F);
            c_local_raw(e, ST_TYPE_F32, s + SPLIT_LOCAL_BASE, true);
            s += 1;
            break;
        case ST_TYPE_I32:
            c_local_raw(e, ST_TYPE_REF, 0, false);
            c_iconst(e, (int32_t)s);
            c1(e, J_OP_LALOAD);
            c1(e, J_OP_L2I);
            c_local_raw(e, ST_TYPE_I32, s + SPLIT_LOCAL_BASE, true);
            s += 1;
            break;
        default:
            s += 1;
            break;
        }
    }
}

/* Store the state a part leaves behind into the state arrays. */
static void e_part_save(Emit *e, const uint8_t *types, uint16_t n) {
    for (uint32_t s = 0; s < n;) {
        uint8_t t = types[s];
        switch (t) {
        case ST_TYPE_I64:
            c_local_raw(e, ST_TYPE_REF, 0, false);
            c_iconst(e, (int32_t)s);
            c_local_raw(e, ST_TYPE_I64, s + SPLIT_LOCAL_BASE, false);
            c1(e, J_OP_LASTORE);
            s += 2;
            break;
        case ST_TYPE_F64:
            c_local_raw(e, ST_TYPE_REF, 1, false);
            c_iconst(e, (int32_t)s);
            c_local_raw(e, ST_TYPE_F64, s + SPLIT_LOCAL_BASE, false);
            c1(e, J_OP_DASTORE);
            s += 2;
            break;
        case ST_TYPE_F32:
            c_local_raw(e, ST_TYPE_REF, 1, false);
            c_iconst(e, (int32_t)s);
            c_local_raw(e, ST_TYPE_F32, s + SPLIT_LOCAL_BASE, false);
            c1(e, J_OP_F2D);
            c1(e, J_OP_DASTORE);
            s += 1;
            break;
        case ST_TYPE_I32:
            c_local_raw(e, ST_TYPE_REF, 0, false);
            c_iconst(e, (int32_t)s);
            c_local_raw(e, ST_TYPE_I32, s + SPLIT_LOCAL_BASE, false);
            c1(e, J_OP_I2L);
            c1(e, J_OP_LASTORE);
            s += 1;
            break;
        default:
            s += 1;
            break;
        }
    }
}

/* Save the state after instruction `i` and return `next`. */
static void e_part_exit(Emit *e, const StProgram *p, uint32_t i, uint32_t next) {
    if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame after ins %u", i); return; }
    e_part_save(e, p->frames[p->frame_at[i]].types, p->max_locals);
    c_iconst(e, (int32_t)next);
    c1(e, J_OP_IRETURN);
}

/* A conditional transfer out of a part.  The condition has already been
 * materialized as 0/1 on the stack.  Both edges are real branch targets, so
 * each gets a locals-only frame; the false edge stays in this part. */
static void e_part_cond_exit(Emit *e, const StProgram *p, const Split *sp,
                             uint32_t i, uint32_t target_label) {
    if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame after ins %u", i); return; }
    uint32_t tins = sp->label_ins[target_label];
    if (tins == 0xFFFFFFFFu) { e_fail(e, "branch to unknown label %u", target_label); return; }
    uint32_t tgt = sp->ins_part[tins];
    const uint8_t *st = p->frames[p->frame_at[i]].types;

    if (tins == i + 1) {            /* both edges go to the same instruction */
        c1(e, 0x57);                /* pop the condition */
        return;
    }
    if (tgt == sp->ins_part[i]) {
        /* The taken edge stays in this part, so it can jump straight to the
         * label: the JVM locals already hold the state the label's frame
         * describes, exactly as a monolithic method would.  A flag of 0 skips
         * the goto and falls through to this part's exit, which is either the
         * rest of the part or its state save. */
        c_branch_flag(e, target_label);
        e_frame_push(e, (uint32_t)e->code.len, st, p->max_locals, SPLIT_LOCAL_BASE, 0);
        return;
    }

    c2(e, J_OP_IFNE, 8);            /* taken: skip the goto_w, return tgt */
    uint32_t gw = (uint32_t)e->code.len + 1;
    c1(e, J_OP_GOTO_W);
    buf_u4(&e->code, 0);

    e_frame_push(e, (uint32_t)e->code.len, st, p->max_locals, SPLIT_LOCAL_BASE, 0);
    e_part_save(e, st, p->max_locals);
    c_iconst(e, (int32_t)tgt);
    c1(e, J_OP_IRETURN);

    uint32_t cont = (uint32_t)e->code.len;
    patch_u4(&e->code, gw, cont - (gw - 1));
    e_frame_push(e, cont, st, p->max_locals, SPLIT_LOCAL_BASE, 0);
}

static const uint8_t s_frame_pc[1] = { ST_TYPE_I32 };

/* The tabulated dispatcher that owns a split core's public signature. */
static bool emit_dispatcher(Emit *e, const StProgram *p, const IPCore *core,
                            uint16_t name_idx, uint16_t desc_idx,
                            uint32_t nparts, const uint16_t *part_ref,
                            uint32_t slen, bool ret_void) {
    (void)core;
    e_begin(e);

    /* The parameters occupy locals 0..2n-1, so the state arrays live past
     * them: sl at 2n, sd at 2n+1, pc at 2n+2.  A variadic core's hidden area
     * pointer is its first parameter, which is not an IR slot: it travels in
     * the extra state-array slot past the return value. */
    uint32_t np = p->num_params;
    uint32_t npar = np + (core->is_variadic ? 1u : 0u);
    uint32_t sl_l = 2u * npar, sd_l = sl_l + 1u, pc_l = sl_l + 2u;
    uint32_t va_idx = p->max_locals + 1u;

    /* long[] sl = new long[slen]; double[] sd = new double[slen]; */
    c_iconst(e, (int32_t)slen);
    c1(e, J_OP_NEWARRAY); buf_u1(&e->code, 11);      /* T_LONG */
    c_local_raw(e, ST_TYPE_REF, sl_l, true);
    c_iconst(e, (int32_t)slen);
    c1(e, J_OP_NEWARRAY); buf_u1(&e->code, 7);       /* T_DOUBLE */
    c_local_raw(e, ST_TYPE_REF, sd_l, true);

    /* A framed core allocates its heap frame once, here; the parts receive
     * the base through the state array (the frame local is part of the frame
     * vector) and the dispatcher releases it when the run finishes. */
    if (p->frame_local >= 0) {
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_iconst(e, (int32_t)p->frame_local);
        c_lconst(e, p->frame_bytes);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c1(e, J_OP_LASTORE);
    }

    /* The ABI passes every parameter as a raw long. */
    for (uint32_t i = 0; i < np; i++) {
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_iconst(e, (int32_t)(2u * i));
        c_local_raw(e, ST_TYPE_I64, core->is_variadic ? 2u * i + 2u : 2u * i, false);
        c1(e, J_OP_LASTORE);
    }
    if (core->is_variadic) {
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_iconst(e, (int32_t)va_idx);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_LASTORE);
    }

    c1(e, J_OP_ICONST_0);
    c_local_raw(e, ST_TYPE_I32, pc_l, true);         /* pc = 0 */
    uint32_t top = (uint32_t)e->code.len;
    e_frame_push(e, top, s_frame_pc, 1, 2, (uint16_t)npar);

    c_local_raw(e, ST_TYPE_I32, pc_l, false);
    c2(e, J_OP_IFGE, 8);                             /* if (pc >= 0) fall through */
    uint32_t goto_done = (uint32_t)e->code.len + 1;
    c1(e, J_OP_GOTO_W);
    buf_u4(&e->code, 0);
    e_frame_push(e, (uint32_t)e->code.len, s_frame_pc, 1, 2, (uint16_t)npar);

    /* tableswitch over the part ids */
    c_local_raw(e, ST_TYPE_I32, pc_l, false);        /* iload pc */
    uint32_t tab = (uint32_t)e->code.len;
    c1(e, 0xAA);
    while ((e->code.len & 3u) != 0) buf_u1(&e->code, 0);
    uint32_t def_pos = (uint32_t)e->code.len;
    buf_u4(&e->code, 0);
    buf_u4(&e->code, 0);                             /* low */
    buf_u4(&e->code, nparts - 1);                    /* high */
    uint32_t off_pos = (uint32_t)e->code.len;
    for (uint32_t k = 0; k < nparts; k++) buf_u4(&e->code, 0);

    uint32_t *case_off = malloc(nparts * sizeof(uint32_t));
    uint32_t *back_pos = malloc(nparts * sizeof(uint32_t));
    if (!case_off || !back_pos) {
        free(case_off); free(back_pos);
        e_fail(e, "out of memory emitting a split-core dispatcher");
        return false;
    }
    for (uint32_t k = 0; k < nparts && e->ok; k++) {
        case_off[k] = (uint32_t)e->code.len;
        e_frame_push(e, case_off[k], s_frame_pc, 1, 2, (uint16_t)npar);
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_local_raw(e, ST_TYPE_REF, sd_l, false);
        c_invokestatic(e, part_ref[k]);
        c_local_raw(e, ST_TYPE_I32, pc_l, true);     /* pc = part_k(sl, sd) */
        back_pos[k] = (uint32_t)e->code.len + 1;
        c1(e, J_OP_GOTO_W);
        buf_u4(&e->code, 0);
    }
    uint32_t done = (uint32_t)e->code.len;
    e_frame_push(e, done, s_frame_pc, 1, 2, (uint16_t)npar);
    if (p->frame_local >= 0) {
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_iconst(e, (int32_t)p->frame_local);
        c1(e, J_OP_LALOAD);
        c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
    }
    if (ret_void) {
        c1(e, J_OP_RETURN);
    } else {
        c_local_raw(e, ST_TYPE_REF, sl_l, false);
        c_iconst(e, (int32_t)p->max_locals);
        c1(e, J_OP_LALOAD);
        c1(e, J_OP_LRETURN);
    }

    patch_u4(&e->code, def_pos, done - tab);
    for (uint32_t k = 0; k < nparts; k++)
        patch_u4(&e->code, off_pos + 4u * k, case_off[k] - tab);
    for (uint32_t k = 0; k < nparts; k++)
        patch_u4(&e->code, back_pos[k], top - (back_pos[k] - 1));
    patch_u4(&e->code, goto_done, done - (goto_done - 1));
    free(case_off);
    free(back_pos);

    e_flush_method(e, name_idx, desc_idx, 0x0001 | 0x0008,
                   8, (uint16_t)(sl_l + 3u));
    return e->ok;
}

/* Indirect call: stage the callee id, the arguments and the result in the
 * core's scratch slots, then tableswitch over the core ids.  The stack is empty
 * at every case target, so the frame is the call site's local state. */
static void emit_call_ind(Emit *e, const StProgram *p, uint32_t i, uint16_t base) {
    const StIns *in = &p->ins[i];
    uint32_t nargs = in->b;
    if (p->ind_scratch < 0 || 2u * (nargs + 3u) > p->ind_slots) {
        e_fail(e, "indirect call without scratch slots");
        return;
    }
    uint32_t sc = (uint32_t)p->ind_scratch + e->local_base;
    uint32_t res = sc + 2u * (1u + nargs);
    uint32_t va = sc + 2u * (nargs + 2u);        /* vararg-area base */

    /* Stack is [a0 .. aN-1, callee]. */
    c_local_raw(e, ST_TYPE_I64, sc, true);
    for (uint32_t k = nargs; k-- > 0;)
        c_local_raw(e, ST_TYPE_I64, sc + 2u + 2u * k, true);

    if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame for an indirect call"); return; }
    const uint8_t *ftypes = p->frames[p->frame_at[i]].types;

    /* A variadic callee takes a hidden pointer to an 8-byte-slot argument
     * area, so pack one when any candidate can be reached this way.  The
     * callee's va_start offsets past its own named parameters. */
    bool need_va = false;
    for (uint32_t k = 0; k < g_cf.core_count; k++) {
        const IPCore *core = &g_cf.cores[k];
        if (e->core_method[k] && core->is_variadic && core->num_params <= nargs) {
            need_va = true;
            break;
        }
    }
    if (need_va) {
        c_lconst(e, nargs ? 8u * (uint64_t)nargs : 8u);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_local_raw(e, ST_TYPE_I64, va, true);
        for (uint32_t a = 0; a < nargs; a++) {
            c_local_raw(e, ST_TYPE_I64, sc + 2u + 2u * a, false);   /* value */
            c_local_raw(e, ST_TYPE_I64, va, false);                 /* address */
            if (a) { c_lconst(e, 8u * (uint64_t)a); c1(e, J_OP_LADD); }
            c_invokestatic(e, e_helper(e, H_ST64));
        }
    }

    c_local_raw(e, ST_TYPE_I64, sc, false);
    c1(e, J_OP_L2I);
    uint32_t tab = (uint32_t)e->code.len;
    c1(e, 0xAA);
    while ((e->code.len & 3u) != 0) buf_u1(&e->code, 0);
    uint32_t def_pos = (uint32_t)e->code.len;
    buf_u4(&e->code, 0);
    buf_u4(&e->code, 0);                             /* low */
    buf_u4(&e->code, g_cf.core_count ? g_cf.core_count - 1 : 0);
    uint32_t off_pos = (uint32_t)e->code.len;
    for (uint32_t k = 0; k < g_cf.core_count; k++) buf_u4(&e->code, 0);

    uint32_t *case_off = malloc((g_cf.core_count ? g_cf.core_count : 1) * sizeof(uint32_t));
    uint32_t *back_pos = malloc((g_cf.core_count ? g_cf.core_count : 1) * sizeof(uint32_t));
    if (!case_off || !back_pos) {
        free(case_off); free(back_pos);
        e_fail(e, "out of memory emitting an indirect call");
        return;
    }
    for (uint32_t k = 0; k < g_cf.core_count; k++) {
        case_off[k] = UINT32_MAX;
        back_pos[k] = UINT32_MAX;
    }

    for (uint32_t k = 0; k < g_cf.core_count && e->ok; k++) {
        const IPCore *core = &g_cf.cores[k];
        bool variadic = core->is_variadic ? core->num_params <= nargs
                                          : core->num_params == nargs;
        if (!e->core_method[k] || !variadic) continue;
        case_off[k] = (uint32_t)e->code.len;
        e_frame_push(e, case_off[k], ftypes, p->max_locals, base, e->frame_nparams);
        uint32_t named = core->is_variadic ? core->num_params : nargs;
        if (core->is_variadic)
            c_local_raw(e, ST_TYPE_I64, va, false);      /* hidden pointer first */
        for (uint32_t a = 0; a < named; a++)
            c_local_raw(e, ST_TYPE_I64, sc + 2u + 2u * a, false);
        c_invokestatic(e, e->core_method[k]);
        if (cf_core_returns_void(k)) {
            c1(e, J_OP_LCONST_0);
        }
        c_local_raw(e, ST_TYPE_I64, res, true);
        back_pos[k] = (uint32_t)e->code.len + 1;
        c1(e, J_OP_GOTO_W);
        buf_u4(&e->code, 0);
    }

    uint32_t def_off = (uint32_t)e->code.len;
    e_frame_push(e, def_off, ftypes, p->max_locals, base, e->frame_nparams);
    c1(e, J_OP_LCONST_0);
    c_local_raw(e, ST_TYPE_I64, res, true);

    uint32_t end = (uint32_t)e->code.len;
    e_frame_push(e, end, ftypes, p->max_locals, base, e->frame_nparams);
    if (need_va) {
        c_local_raw(e, ST_TYPE_I64, va, false);
        c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
    }
    c_local_raw(e, ST_TYPE_I64, res, false);

    patch_u4(&e->code, def_pos, def_off - tab);
    for (uint32_t k = 0; k < g_cf.core_count; k++) {
        uint32_t target = case_off[k] != UINT32_MAX ? case_off[k] : def_off;
        patch_u4(&e->code, off_pos + 4u * k, target - tab);
        if (back_pos[k] != UINT32_MAX)
            patch_u4(&e->code, back_pos[k], end - (back_pos[k] - 1));
    }
    free(case_off);
    free(back_pos);
}

/* Emit one instruction with the monolithic or the split semantics. */
static void emit_one(Emit *e, const StProgram *p, uint32_t i, const Split *sp) {
    const StIns *in = &p->ins[i];
    if (sp) {
        switch (in->op) {
        case ST_LABEL:
            e->label_off[in->a] = (uint32_t)e->code.len;
            if (p->frame_for_label[in->a] != ST_NO_FRAME)
                e_frame_push(e, (uint32_t)e->code.len,
                             p->frames[p->frame_for_label[in->a]].types,
                             p->max_locals, SPLIT_LOCAL_BASE, 0);
            return;
        case ST_JMP: {
            uint32_t tins = sp->label_ins[in->a];
            if (tins == i + 1) {
                /* Falls through anyway.  That is a no-op inside the part, but
                 * at the last instruction it still has to hand control to the
                 * next part instead of leaving the method without a return. */
                if (i + 1 < sp->end) return;
                e_part_exit(e, p, i, sp->ins_part[i + 1]);
                return;
            }
            if (sp->ins_part[tins] == sp->ins_part[i]) {
                c1(e, J_OP_GOTO_W);             /* stays in this part */
                c_fixup(e, in->a);
                return;
            }
            e_part_exit(e, p, i, sp->ins_part[tins]);
            return;
        }
        case ST_BRZ:
            c1(e, J_OP_LCONST_0);
            c1(e, J_OP_LCMP);
            c_bool(e, in->b ? CC_NE : CC_EQ, p, i, SPLIT_LOCAL_BASE);
            e_part_cond_exit(e, p, sp, i, in->a);
            return;
        case ST_BRCMP:
            c_compare(e, in->type, (uint8_t)in->b);
            c_bool(e, (uint8_t)in->b, p, i, SPLIT_LOCAL_BASE);
            e_part_cond_exit(e, p, sp, i, in->a);
            return;
        case ST_RET: {
            if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame after ins %u", i); break; }
            const uint8_t *ft = p->frames[p->frame_at[i]].types;
            uint32_t rl = sp->ret_idx + SPLIT_LOCAL_BASE;   /* value local */
            c_local_raw(e, ST_TYPE_I64, rl, true);
            e_part_save(e, ft, p->max_locals);
            c_local_raw(e, ST_TYPE_REF, 0, false);
            c_iconst(e, (int32_t)sp->ret_idx);
            c_local_raw(e, ST_TYPE_I64, rl, false);
            c1(e, J_OP_LASTORE);
            c1(e, J_OP_ICONST_M1);
            c1(e, J_OP_IRETURN);
            return;
        }
        case ST_RET_VOID:
            if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame after ins %u", i); break; }
            e_part_save(e, p->frames[p->frame_at[i]].types, p->max_locals);
            c1(e, J_OP_ICONST_M1);
            c1(e, J_OP_IRETURN);
            return;
        default:
            break;
        }
    }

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
    case ST_CMP: c_compare(e, in->type, (uint8_t)in->a);
        c_bool(e, (uint8_t)in->a, p, i, sp ? SPLIT_LOCAL_BASE : 0); break;
    case ST_FCMP: c_compare(e, in->type, (uint8_t)in->a);
        c_bool(e, (uint8_t)in->a, p, i, sp ? SPLIT_LOCAL_BASE : 0); break;
    case ST_LABEL:
        e->label_off[in->a] = (uint32_t)e->code.len;
        if (p->frame_for_label[in->a] != ST_NO_FRAME) {
            const uint8_t *ft = p->frames[p->frame_for_label[in->a]].types;
            e_frame_push(e, (uint32_t)e->code.len, ft, p->max_locals, 0, e->frame_nparams);
        } else {
            e_fail(e, "label %u has no stack map frame", in->a);
        }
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
        /* the fallthrough is the target of the conditional branch */
        if (p->frame_at[i] != ST_NO_FRAME)
            e_frame_push(e, (uint32_t)e->code.len, p->frames[p->frame_at[i]].types,
                         p->max_locals, 0, e->frame_nparams);
        break;
    case ST_BRCMP:
        c_compare(e, in->type, (uint8_t)in->b);
        c_branch(e, (uint8_t)in->b, in->a);
        if (p->frame_at[i] != ST_NO_FRAME)
            e_frame_push(e, (uint32_t)e->code.len, p->frames[p->frame_at[i]].types,
                         p->max_locals, 0, e->frame_nparams);
        break;
    case ST_INVOKE: {
        static const uint8_t lib_map[ST_LIB_COUNT] = {
            H_LIB_PRINT_BYTES, H_LIB_PRINT_CSTR, H_LIB_PRINT_I64, H_LIB_PRINT_U64,
            H_LIB_PRINT_ONE, H_LIB_PRINT_DOUBLE, H_LIB_PUTCHAR, H_LIB_PUTS,
            H_LIB_EXIT, H_LIB_MEMCPY, H_LIB_MEMSET, H_LIB_STRLEN, H_LIB_STRCMP,
            H_LIB_MALLOC, H_LIB_FREE, H_LIB_ATOI, H_LIB_GETENV,
            H_LIB_PRINT_F64_FIX, H_LIB_SIN, H_LIB_COS,
            H_LIB_STRTOL, H_LIB_STRTOUL, H_LIB_STRTOD, H_LIB_STRTOF, H_LIB_MEMCHR,
            H_LIB_STRCSPN, H_LIB_STRSPN, H_LIB_STRPBRK, H_LIB_STRNCAT,
            H_LIB_SN_BEGIN, H_LIB_SN_END, H_LIB_QSORT, H_LIB_VSNPRINTF,
            H_LIB_PRINT_INT_FMT, H_LIB_PRINT_FLOAT,
            H_LIB_PRINTF_RT, H_LIB_SNPRINTF_RT, H_LIB_PRINT_STR
        };
        if (in->a >= ST_LIB_COUNT) { e_fail(e, "unknown libc helper %u", in->a); break; }
        c_invokestatic(e, e_helper(e, lib_map[in->a]));
        break;
    }
    case ST_CALL: {
        uint16_t ref = e->core_method[in->a];
        if (!ref) { e_fail(e, "call to core %u has no emitted method", in->a); break; }
        c_invokestatic(e, ref);
        break;
    }
    case ST_VA_AREA: {
        /* Allocate an 8-byte-slot area and pop the arguments into it. */
        if (p->va_tmp < 0) { e_fail(e, "vararg area without a spill cell"); break; }
        uint32_t n = in->b;
        c_lconst(e, n ? 8u * (uint64_t)n : 8u);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_local(e, ST_TYPE_I64, (uint32_t)p->va_tmp, true);
        for (uint32_t a = n; a-- > 0;) {
            c_local(e, ST_TYPE_I64, (uint32_t)p->va_tmp, false);   /* address */
            if (a) { c_lconst(e, 8u * (uint64_t)a); c1(e, J_OP_LADD); }
            c_invokestatic(e, e_helper(e, H_ST64));                /* (value, addr) */
        }
        break;
    }
    case ST_VA_LEAVE:
        if (p->va_tmp < 0) { e_fail(e, "vararg release without a spill cell"); break; }
        c_local(e, ST_TYPE_I64, (uint32_t)p->va_tmp, false);
        c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
        break;
    case ST_VA_BASE:
        /* The hidden area pointer: the first JVM parameter in a monolithic
         * variadic method, or the state-array slot a split part forwards. */
        if (sp) {
            c_local_raw(e, ST_TYPE_REF, 0, false);             /* [J sl */
            c_iconst(e, (int32_t)(p->max_locals + 1));
            c1(e, J_OP_LALOAD);
        } else {
            c_local_raw(e, ST_TYPE_I64, 0, false);
        }
        if (in->b) { c_lconst(e, in->b); c1(e, J_OP_LADD); }
        break;
    case ST_LABEL_ADDR:
        c_lconst(e, (uint64_t)(in->a + 1u));
        break;
    case ST_ALLOCA:
        /* total = ((size + 15) & ~15) + 16; addr = (stack_alloc(total) + 15) & ~15 */
        if (p->frame_local < 0) { e_fail(e, "alloca in a core without a frame"); break; }
        c_lconst(e, 15); c1(e, J_OP_LADD);
        c_lconst(e, (uint64_t)(int64_t)-16); c1(e, J_OP_LAND);
        c_lconst(e, 16); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_lconst(e, 15); c1(e, J_OP_LADD);
        c_lconst(e, (uint64_t)(int64_t)-16); c1(e, J_OP_LAND);
        break;
    case ST_JMP_IND: {
        /* Dispatch over the labels whose address is taken; the value is the
         * dense label id plus one.  The trap is unreachable in valid C but
         * throws immediately instead of falling into unrelated code.
         *
         * In a split part every label starts a part, so each case stores the
         * live locals and returns the target part's index; the dispatcher
         * resumes there.  In a monolithic method the case jumps directly. */
        if (p->addr_max == 0) { e_fail(e, "computed goto without a label address"); break; }
        if (p->frame_at[i] == ST_NO_FRAME) { e_fail(e, "no stack map frame for a computed goto"); break; }
        const uint8_t *ft = p->frames[p->frame_at[i]].types;
        uint32_t high = p->addr_max;
        uint32_t *slots = malloc((size_t)high * sizeof(uint32_t));
        if (!slots) { e_fail(e, "out of memory emitting a computed goto"); break; }
        c1(e, J_OP_L2I);
        uint32_t base = (uint32_t)e->code.len;
        c1(e, 0xAA);                                   /* tableswitch */
        while ((e->code.len & 3u) != 0) buf_u1(&e->code, 0);
        uint32_t def_pos = (uint32_t)e->code.len;
        buf_u4(&e->code, 0);
        buf_u4(&e->code, 1);                           /* low */
        buf_u4(&e->code, high);
        for (uint32_t k = 0; k < high; k++) {
            slots[k] = (uint32_t)e->code.len;
            buf_u4(&e->code, 0);
        }
        uint32_t trap = (uint32_t)e->code.len;
        patch_u4(&e->code, def_pos, trap - base);
        for (uint32_t k = 0; k < high; k++)
            if (!p->label_addr[k] || !sp) patch_u4(&e->code, slots[k], trap - base);
        /* The trap follows the table, so it comes before any case body. */
        e_frame_push(e, trap, ft, p->max_locals, sp ? SPLIT_LOCAL_BASE : 0,
                     sp ? 0 : e->frame_nparams);
        c1(e, J_OP_ACONST_NULL);
        c1(e, J_OP_ATHROW);
        for (uint32_t k = 0; k < high && e->ok; k++) {
            if (!p->label_addr[k]) continue;
            if (!sp) {
                if (e->nfix >= E_FIX_MAX) { e_fail(e, "too many branch fixups in one method"); break; }
                e->fix[e->nfix].pos = slots[k];
                e->fix[e->nfix].label = k;
                e->fix[e->nfix].base = base;
                e->nfix++;
                continue;
            }
            /* Split: this case is a real branch target with its own frame. */
            uint32_t at = (uint32_t)e->code.len;
            e_frame_push(e, at, ft, p->max_locals, SPLIT_LOCAL_BASE, 0);
            patch_u4(&e->code, slots[k], at - base);
            uint32_t tins = sp->label_ins[k];
            if (tins == 0xFFFFFFFFu) { e_fail(e, "computed goto to unknown label %u", k); break; }
            e_part_save(e, ft, p->max_locals);
            c_iconst(e, (int32_t)sp->ins_part[tins]);
            c1(e, J_OP_IRETURN);
        }
        free(slots);
        break;
    }
    case ST_RET:
        if (p->frame_local >= 0) {
            c_local(e, ST_TYPE_I64, (uint32_t)p->frame_local, false);
            c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
        }
        c1(e, J_OP_LRETURN);
        break;
    case ST_RET_VOID:
        if (p->frame_local >= 0) {
            c_local(e, ST_TYPE_I64, (uint32_t)p->frame_local, false);
            c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
        }
        c1(e, J_OP_RETURN);
        break;
    case ST_CALL_IND:
        emit_call_ind(e, p, i, sp ? SPLIT_LOCAL_BASE : 0);
        break;

    case ST_FRAME_ADDR:
        if (p->frame_local < 0) { e_fail(e, "frame address in a core without a frame"); break; }
        c_local(e, ST_TYPE_I64, (uint32_t)p->frame_local, false);
        c_lconst(e, (uint64_t)in->b);
        c1(e, J_OP_LADD);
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

/* Partition the IR into parts.  `off[]` are the monolithic bytecode offsets,
 * used as a size proxy.
 *
 * A part is entered at its first instruction only, so a label may live inside
 * a part only when every edge into it starts inside that part as well; such a
 * label is "absorbed".  Any other label starts a part.  Address-taken labels
 * always start a part because a computed goto resumes a part by index.
 *
 * Consecutive blocks are therefore merged into single-entry regions as long
 * as the region stays below the budget and every label it would absorb is
 * only reachable from inside it.  A single block that does not fit is still
 * cut at points where the operand stack is empty. */
static uint32_t next_part_boundary(const StProgram *p, uint32_t x) {
    uint32_t b = x + 1;
    while (b < p->count) {
        if (p->ins[b].op == ST_LABEL) break;
        if (p->ins[b - 1].op == ST_JMP_IND) break;
        b++;
    }
    return b;
}

static bool parts_push(uint32_t **parts, uint32_t *cap, uint32_t *nparts,
                       uint32_t v) {
    if (*nparts == *cap) {
        uint32_t ncap = *cap * 2;
        uint32_t *np = realloc(*parts, (size_t)ncap * sizeof(uint32_t));
        if (!np) return false;
        *parts = np;
        *cap = ncap;
    }
    (*parts)[(*nparts)++] = v;
    return true;
}

static bool build_parts(Emit *e, const StProgram *p, const uint32_t *off,
                        uint32_t budget, const uint32_t *label_ins,
                        uint32_t **parts_out, uint32_t *nparts_out,
                        uint32_t **ins_part_out) {
    (void)label_ins;
    uint32_t nl = p->label_count ? p->label_count : 1;
    uint32_t *min_src = malloc((size_t)nl * sizeof(uint32_t));
    uint32_t *max_src = malloc((size_t)nl * sizeof(uint32_t));
    if (!min_src || !max_src) {
        free(min_src); free(max_src);
        e_fail(e, "out of memory splitting a method");
        return false;
    }
    /* Range of instruction indices that branch to each label.  A computed
     * goto is conservatively an edge to every address-taken label. */
    for (uint32_t a = 0; a < nl; a++) { min_src[a] = 0xFFFFFFFFu; max_src[a] = 0; }
    for (uint32_t i = 0; i < p->count; i++) {
        const StIns *in = &p->ins[i];
        if (in->op == ST_JMP || in->op == ST_BRZ || in->op == ST_BRCMP) {
            if (in->a >= nl) continue;
            if (i < min_src[in->a]) min_src[in->a] = i;
            if (i > max_src[in->a]) max_src[in->a] = i;
        } else if (in->op == ST_JMP_IND) {
            for (uint32_t a = 0; a < nl && a < p->addr_max; a++) {
                if (!p->label_addr[a]) continue;
                if (i < min_src[a]) min_src[a] = i;
                if (i > max_src[a]) max_src[a] = i;
            }
        }
    }

    uint32_t nparts = 0, cap = 16;
    uint32_t *parts = malloc(cap * sizeof(uint32_t));
    bool ok = parts != NULL;
    if (!ok) e_fail(e, "out of memory splitting a method");
    if (ok && !parts_push(&parts, &cap, &nparts, 0)) {
        ok = false;
        e_fail(e, "out of memory splitting a method");
    }

    uint32_t pos = 0;
    while (ok && pos < p->count) {
        uint32_t s = pos, end = s;

        /* Grow the region to the largest boundary that fits, then move the
         * end back to the first label that cannot be absorbed: one entered
         * from before the region, or from after it (a backward edge, which
         * may leave the region entirely).  Cutting there may expose another
         * such label, so the check repeats. */
        for (;;) {
            uint32_t b = next_part_boundary(p, end);
            if (b <= end) break;
            if (off[b] - off[s] > budget) break;
            end = b;
            if (b == p->count) break;
        }
        while (end > s) {
            uint32_t cut = 0;
            for (uint32_t k = s + 1; k < end; k++) {
                if (p->ins[k].op != ST_LABEL) continue;
                uint32_t a = p->ins[k].a;
                if (a >= nl) continue;
                if (p->label_addr[a] || min_src[a] < s || max_src[a] >= end) {
                    cut = k;
                    break;
                }
            }
            if (!cut) break;
            end = cut;
        }

        if (end == s) {
            /* One block is larger than the budget on its own: cut it at an
             * operand-stack empty point inside, or keep it whole when it has
             * none (the budget is a soft target). */
            uint32_t bnd = next_part_boundary(p, s);
            uint32_t best = 0, first = 0;
            for (uint32_t k = s + 1; k < bnd; k++) {
                if (p->frame_at[k - 1] == ST_NO_FRAME || st_depth_at(k - 1) != 0) continue;
                if (!first) first = k;
                if (off[k] - off[s] > budget) break;
                best = k;
            }
            if (!best) best = first;
            if (!best) {
                if (off[bnd] - off[s] > 65535) {
                    e_fail(e, "cannot split a %u-byte basic block below the 64 KiB limit",
                           off[bnd] - off[s]);
                    ok = false;
                    break;
                }
                end = bnd;
            } else {
                end = best;
            }
        }

        if (end >= p->count) break;
        if (parts[nparts - 1] != end && !parts_push(&parts, &cap, &nparts, end)) {
            e_fail(e, "out of memory splitting a method");
            ok = false;
            break;
        }
        pos = end;
    }

    free(min_src);
    free(max_src);
    if (!ok) { free(parts); return false; }

    uint32_t *ins_part = malloc((size_t)p->count * sizeof(uint32_t));
    if (!ins_part) { free(parts); e_fail(e, "out of memory splitting a method"); return false; }
    for (uint32_t i = 0; i < p->count; i++) ins_part[i] = 0xFFFFFFFFu;
    for (uint32_t k = 0; k < nparts; k++) {
        uint32_t start = parts[k];
        uint32_t end = (k + 1 < nparts) ? parts[k + 1] : p->count;
        for (uint32_t i = start; i < end; i++) ins_part[i] = k;
    }
    /* Adjacent labels make an empty range; the label belongs to the part that
     * follows it. */
    for (uint32_t i = p->count; i-- > 0;) {
        if (ins_part[i] == 0xFFFFFFFFu) {
            if (i + 1 < p->count) ins_part[i] = ins_part[i + 1];
            else ins_part[i] = nparts - 1;
        }
    }
    *parts_out = parts;
    *nparts_out = nparts;
    *ins_part_out = ins_part;
    return true;
}

static bool emit_split(Emit *e, const StProgram *p, const IPCore *core,
                       uint16_t name_idx, uint16_t desc_idx,
                       const uint32_t *off, uint32_t budget,
                       uint32_t core_id) {
    uint32_t *label_ins = malloc((p->label_count ? p->label_count : 1) * sizeof(uint32_t));
    if (!label_ins) { e_fail(e, "out of memory splitting a method"); return false; }
    for (uint32_t a = 0; a < p->label_count; a++) label_ins[a] = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < p->count; i++)
        if (p->ins[i].op == ST_LABEL) label_ins[p->ins[i].a] = i;

    uint32_t *parts = NULL, *ins_part = NULL, nparts = 0;
    if (!build_parts(e, p, off, budget, label_ins, &parts, &nparts, &ins_part)) {
        free(label_ins);
        return false;
    }
    if (!nparts || !e->ok) {
        free(parts); free(ins_part); free(label_ins);
        if (!e->ok) return false;
        e_fail(e, "internal error: no parts were produced");
        return false;
    }
    if (nparts > 4000) {
        e_fail(e, "core '%s' needs %u parts; the split budget is too small",
               core->name, nparts);
        free(parts); free(ins_part); free(label_ins);
        return false;
    }
    if (cf_safe_getenv("CF_JVM_TRACE")) {
        fprintf(stderr, "[jvm] core %s split into %u parts (%zu bytes monolithic)\n",
                core->name, nparts, (size_t)off[p->count]);
    }

    char base[420];
    core_method_name(core_id, base, sizeof(base));
    uint16_t *part_ref = malloc(nparts * sizeof(uint16_t));
    if (!part_ref) { free(parts); free(ins_part); free(label_ins); e_fail(e, "out of memory splitting a method"); return false; }

    uint32_t ret_idx = p->max_locals;         /* state-array index */
    Split sp = { .ins_part = ins_part, .label_ins = label_ins,
                 .ret_idx = ret_idx };

    for (uint32_t k = 0; k < nparts && e->ok; k++) {
        uint32_t start = parts[k];
        uint32_t end = (k + 1 < nparts) ? parts[k + 1] : p->count;
        char pname[460];
        snprintf(pname, sizeof(pname), "%s_p%u", base, k);
        uint16_t pname_idx = cp_utf8(&e->pool, pname);
        part_ref[k] = cp_methodref(&e->pool, "CFProgram", pname, "([J[D)I");

        e_begin(e);
        e->local_base = SPLIT_LOCAL_BASE;
        sp.start = start;
        sp.end = end;

        /* Entry state: the join at a label, the linear state at a mid-block
         * split, and params+zero-init for part 0. */
        const uint8_t *entry;
        if (start == 0) {
            entry = p->frames[p->frame_entry].types;
        } else if (p->ins[start].op == ST_LABEL) {
            uint32_t a = p->ins[start].a;
            if (p->frame_for_label[a] == ST_NO_FRAME) { e_fail(e, "label %u has no frame", a); break; }
            entry = p->frames[p->frame_for_label[a]].types;
        } else {
            if (p->frame_at[start - 1] == ST_NO_FRAME) { e_fail(e, "no state before split point %u", start); break; }
            entry = p->frames[p->frame_at[start - 1]].types;
        }
        if (cf_safe_getenv("CF_JVM_TRACE_PARTS")) {
            fprintf(stderr, "[jvm] part %u entry:", k);
            for (uint32_t q = 0; q < p->max_locals; q++) fprintf(stderr, " %u", entry[q]);
            fprintf(stderr, "\n");
        }
        e_part_load(e, entry, p->max_locals);
        sp.body_off = (uint32_t)e->code.len;
        e_frame_push(e, sp.body_off, entry, p->max_locals, SPLIT_LOCAL_BASE, 0);

        for (uint32_t i = start; i < end && e->ok; i++)
            emit_one(e, p, i, &sp);

        /* A part that falls out of its range continues with the next one,
         * unless its last instruction already transferred control.  An empty
         * part (two adjacent labels) forwards its entry state. */
        if (e->ok && end < p->count) {
            uint8_t lastop = (end > start) ? p->ins[end - 1].op : ST_LABEL;
            if (lastop != ST_JMP && lastop != ST_RET && lastop != ST_RET_VOID &&
                lastop != ST_JMP_IND) {
                const uint8_t *out = entry;
                if (end > start) {
                    if (p->ins[end - 1].op == ST_LABEL)
                        out = p->frames[p->frame_for_label[p->ins[end - 1].a]].types;
                    else
                        out = p->frames[p->frame_at[end - 1]].types;
                }
                if (cf_safe_getenv("CF_JVM_TRACE_PARTS")) {
                    fprintf(stderr, "[jvm] part %u exit:", k);
                    for (uint32_t q = 0; q < p->max_locals; q++) fprintf(stderr, " %u", out[q]);
                    fprintf(stderr, "\n");
                }
                e_part_save(e, out, p->max_locals);
                c_iconst(e, (int32_t)ins_part[end]);
                c1(e, J_OP_IRETURN);
            }
        }

        uint32_t max_stack = 2u * (uint32_t)p->max_stack + p->fuse_stack + 4u;
        if (max_stack > 65535) max_stack = 65535;
        if (cf_safe_getenv("CF_JVM_TRACE_PARTS")) {
            fprintf(stderr, "[jvm] part %u [%u,%u) len=%zu ops:", k, start, end, e->code.len);
            for (uint32_t i = start; i < end; i++) fprintf(stderr, " %u", p->ins[i].op);
            fprintf(stderr, "\n");
        }
        e_flush_method(e, pname_idx, cp_utf8(&e->pool, "([J[D)I"), 0x0002 | 0x0008,
                       (uint16_t)max_stack,
                       (uint16_t)(p->max_locals + SPLIT_LOCAL_BASE + 2));
    }

    if (e->ok)
        emit_dispatcher(e, p, core, name_idx, desc_idx, nparts, part_ref,
                        (uint32_t)p->max_locals + 2u,
                        cf_core_returns_void(core_id));

    free(part_ref);
    free(parts);
    free(ins_part);
    free(label_ins);
    return e->ok;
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
    if (cf_safe_getenv("CF_JVM_TRACE")) {
        fprintf(stderr, "[jvm] core %s params=%u slots=%u wires=%u ins=%u maxl=%u ind=%d/%u fr=%d\n",
                core->name, core->num_params, core->num_locals,
                core->end_node - core->start_node, p->count,
                p->max_locals, p->ind_scratch, p->ind_slots, p->frame_local);
        for (uint32_t k = 0; k < p->count && k < 90; k++)
            fprintf(stderr, "  ins %u op=%u type=%u a=%u b=%u%s%lld\n", k,
                    p->ins[k].op, p->ins[k].type, p->ins[k].a, p->ins[k].b,
                    p->ins[k].op == ST_CONST ? " const=" : "",
                    p->ins[k].op == ST_CONST ? (long long)p->consts[p->ins[k].b] : 0LL);
    }
    if (!st_verify(p, core, err, sizeof(err))) {
        if (cf_safe_getenv("CF_JVM_TRACE")) {
            static const char *opname[] = {"CONST","LOAD","STORE","POP","DUP","BIN","UN","CONV",
                "CMP","FCMP","LABEL","JMP","BRZ","BRCMP","CALL","RET","RET_VOID","MEM_LD","MEM_ST",
                "SHL_IMM","ASR_IMM","LSR_IMM","ARR_BASE","ARR_LD","ARR_ST","FRAME_ADDR","INVOKE"};
            for (uint32_t k = 0; k < p->count; k++) {
                const StIns *q = &p->ins[k];
                fprintf(stderr, "  %4u %-8s t=%u a=%u b=%u\n", k,
                        q->op < sizeof(opname)/sizeof(opname[0]) ? opname[q->op] : "?", q->type, q->a, q->b);
            }
        }
        e_fail(e, "%s", err[0] ? err : "verification failed");
        return false;
    }

    /* First try the monolithic method and remember where each instruction
     * starts, so a split can be sized from the real bytecode. */
    uint32_t *off = malloc(((size_t)p->count + 1) * sizeof(uint32_t));
    if (!off) { e_fail(e, "out of memory emitting a core"); return false; }
    e_begin(e);
    /* A variadic core receives a hidden area pointer as its first parameter;
     * every IR slot therefore lives two JVM slots higher. */
    if (core->is_variadic) {
        if ((uint32_t)p->max_locals + 2u > ST_MAX_LOCALS) {
            free(off);
            e_fail(e, "core '%s': too many JVM locals for a variadic method", core->name);
            return false;
        }
        e->local_base = 2;
        e->frame_nparams = 1;
    }
    c_zero_init(e);
    if (p->frame_local >= 0) {
        c_lconst(e, p->frame_bytes);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_local(e, ST_TYPE_I64, (uint32_t)p->frame_local, true);
    }
    /* The indirect-call scratch slots are "always long" in every frame, so
     * give them a value on the entry path too. */
    if (p->atomic_tmp >= 0) {
        for (uint32_t k = 0; k < 4; k += 2) {
            c1(e, J_OP_LCONST_0);
            c_local(e, ST_TYPE_I64, (uint32_t)p->atomic_tmp + k, true);
        }
    }
    if (p->va_tmp >= 0) {
        c1(e, J_OP_LCONST_0);
        c_local(e, ST_TYPE_I64, (uint32_t)p->va_tmp, true);
    }
    if (p->ind_scratch >= 0) {
        for (uint32_t k = 0; k + 1 < p->ind_slots; k += 2) {
            c1(e, J_OP_LCONST_0);
            c_local(e, ST_TYPE_I64, (uint32_t)p->ind_scratch + k, true);
        }
    }
    for (uint32_t i = 0; i < p->count && e->ok; i++) {
        off[i] = (uint32_t)e->code.len;
        emit_one(e, p, i, NULL);
    }
    off[p->count] = (uint32_t)e->code.len;
    if (!e->ok) { free(off); return false; }

    /* Leave headroom for a part's prologue/epilogue and its frames: the
     * 65535-byte limit is on code_length, not on the attribute. */
    uint32_t budget = 56000;
    const char *force = cf_safe_getenv("CF_JVM_FORCE_SPLIT");
    if (force && *force) {
        long v = strtol(force, NULL, 10);
        if (v >= 64 && v < 60000) budget = (uint32_t)v;
        else budget = 4000;      /* sensible default for a malformed value */
    }

    uint32_t max_stack = 2u * (uint32_t)p->max_stack + p->fuse_stack + 2u +
                         (p->ind_scratch >= 0 ? 2u * 128u : 0u);
    if (max_stack > 65535) max_stack = 65535;
    cf_jvm_stat_ins += p->count;
    cf_jvm_stat_locals += p->max_locals;
    cf_jvm_stat_methods++;
    cf_jvm_stat_fused += p->fused_nodes;

    if (off[p->count] <= budget) {
        free(off);
        e_flush_method(e, name_idx, desc_idx, 0x0001 | 0x0008 /* public static */,
                       (uint16_t)max_stack, (uint16_t)(p->max_locals + e->local_base));
        return e->ok;
    }

    /* The monolithic body is sitting in e->code; split() calls e_begin. */
    uint32_t core_id = (uint32_t)(core - g_cf.cores);
    bool ok = emit_split(e, p, core, name_idx, desc_idx, off, budget, core_id);
    free(off);
    return ok;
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

/* Frames for the two hand-written helpers that branch internally.  Their
 * local state is fixed by the descriptor: one double / one long parameter. */
static const uint8_t s_frame_darg[2] = { ST_TYPE_F64, ST_TYPE_VOID };
static const uint8_t s_frame_larg[4] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID };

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
    case H_UL2D:
    case H_UL2F: {
        /* Java has no unsigned integer -> float conversion.  Parsing the exact
         * decimal form is the only correctly-rounded one-liner: a hi/lo split
         * would double-round the halfway cases this target has to get right. */
        c_local(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "toUnsignedString",
                                       "(J)Ljava/lang/String;"));
        if (helper == H_UL2F) {
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "parseFloat",
                                           "(Ljava/lang/String;)F"));
            c1(e, J_OP_FRETURN);
        } else {
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "parseDouble",
                                           "(Ljava/lang/String;)D"));
            c1(e, J_OP_DRETURN);
        }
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
        e_frame_push(e, (uint32_t)e->code.len, s_frame_darg, 2, 0, 0);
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
        e_frame_push(e, (uint32_t)e->code.len, s_frame_larg, 4, 0, 0);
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

/* --- Address-taken-local stack -------------------------------------------- *
 *
 * A core with &locals gets a frame in the shadow heap.  SP is a bump pointer;
 * every activation allocates its frame at entry and restores SP before each
 * return, so recursion nests naturally and no object is allocated. */
static uint16_t e_mp_field(Emit *e) {
    if (!e->mp_field)
        e->mp_field = cp_fieldref(&e->pool, "CFProgram", "MP", "J");
    e->mp_used = true;
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->mp_field;
}

static uint16_t e_fl_field(Emit *e) {
    if (!e->fl_field)
        e->fl_field = cp_fieldref(&e->pool, "CFProgram", "FL", "J");
    e->fl_used = true;
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->fl_field;
}

static uint16_t e_sp_field(Emit *e) {
    if (!e->sp_field)
        e->sp_field = cp_fieldref(&e->pool, "CFProgram", "SP", "J");
    e->sp_used = true;
    if (e->pool.oom) e_fail(e, "constant pool overflow");
    return e->sp_field;
}

static void emit_helper_stack(Emit *e, uint32_t helper) {
    e_begin(e);
    if (helper == H_STACK_ALLOC) {
        /* J f = (SP + 7) & ~7; SP = f + n; return f; */
        c2(e, J_OP_GETSTATIC, e_sp_field(e));
        c_lconst(e, 7);
        c1(e, J_OP_LADD);
        c_lconst(e, (uint64_t)(int64_t)-8);
        c1(e, J_OP_LAND);
        c1(e, 0x5C);                          /* dup2 */
        c_local(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_LADD);
        c2(e, J_OP_PUTSTATIC, e_sp_field(e));
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 2);
    } else {
        c_local(e, ST_TYPE_I64, 0, false);
        c2(e, J_OP_PUTSTATIC, e_sp_field(e));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 2, 2);
    }
}

/* --- libc memory/string/math ---------------------------------------------- */
static void c_getout(Emit *e);
static void c_new_string(Emit *e, uint32_t off_local, uint32_t len_local);

/* --- vsnprintf's runtime formatter --------------------------------------- *
 *
 * The format string is only known at run time, so the helper walks it and, per
 * conversion, builds a Java format specifier (stripping C length modifiers)
 * and formats the value taken from the va_list cursor through String.format.
 * The output accumulates in a static StringBuilder; %f without flags/width
 * uses the exact BigDecimal path.  Statics (rather than locals) keep the
 * StringBuilder type visible across branch targets.
 */
static uint16_t snf_field(Emit *e, const char *name, const char *desc) {
    e->snfmt_used = true;
    return cp_fieldref(&e->pool, "CFProgram", name, desc);
}
static void sn_sb_get(Emit *e) {
    c2(e, J_OP_GETSTATIC, snf_field(e, "SBF", "Ljava/lang/StringBuilder;"));
}
static void sn_spec_get(Emit *e) {
    c2(e, J_OP_GETSTATIC, snf_field(e, "SPECB", "Ljava/lang/StringBuilder;"));
}
static void sn_spec_new(Emit *e) {
    c1(e, J_OP_NEW);
    buf_u2(&e->code, cp_class(&e->pool, "java/lang/StringBuilder"));
    c1(e, J_OP_DUP);
    c2(e, J_OP_INVOKESPECIAL,
       cp_methodref(&e->pool, "java/lang/StringBuilder", "<init>", "()V"));
    c2(e, J_OP_PUTSTATIC, snf_field(e, "SPECB", "Ljava/lang/StringBuilder;"));
}
static void sn_append_char(Emit *e, int ch) {
    sn_sb_get(e); c_iconst(e, ch);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(C)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}
static void sn_append_local(Emit *e, uint32_t local) {
    sn_sb_get(e); c_local(e, ST_TYPE_I32, local, false);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(C)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}
/* Java's Formatter rejects '#' on %g, and C's %#g output is exactly what
 * Java prints by default, so drop the flag before formatting. */
static void sn_spec_drop_hash(Emit *e) {
    sn_spec_get(e);
    sn_spec_get(e);
    c_ldc(e, cp_string(&e->pool, "#"));
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "indexOf",
                                    "(Ljava/lang/String;)I"));
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "deleteCharAt",
                                    "(I)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}
static void sn_spec_append(Emit *e, int ch) {
    sn_spec_get(e); c_iconst(e, ch);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(C)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}
static void sn_spec_append_local(Emit *e, uint32_t local) {
    sn_spec_get(e); c_local(e, ST_TYPE_I32, local, false);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(C)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}
/* ch = fmt[i] (a C string in the shadow heap). */
static void sn_fmt_byte(Emit *e, uint32_t i_local) {
    h_getstatic_heap(e);
    c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
    c_local(e, ST_TYPE_I32, i_local, false);
    c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
    c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
    c_local(e, ST_TYPE_I32, 10, true);
}
/* val = H[cur]; cur += 8 */
static void sn_load_val(Emit *e) {
    c_local(e, ST_TYPE_I64, 6, false);
    c_invokestatic(e, e_helper(e, H_LD64));
    c_local(e, ST_TYPE_I64, 16, true);
    c_local(e, ST_TYPE_I64, 6, false); c_lconst(e, 8); c1(e, J_OP_LADD);
    c_local(e, ST_TYPE_I64, 6, true);
}
/* String.format(Locale.ROOT, SPECB.toString(), {boxed val}) */
static void sn_format_value(Emit *e, int kind) {
    c2(e, J_OP_GETSTATIC,
       cp_fieldref(&e->pool, "java/util/Locale", "ROOT", "Ljava/util/Locale;"));
    sn_spec_get(e);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "toString",
                                    "()Ljava/lang/String;"));
    c1(e, J_OP_ICONST_1);
    c1(e, 0xBD);                                  /* anewarray */
    buf_u2(&e->code, cp_class(&e->pool, "java/lang/Object"));
    c1(e, J_OP_DUP); c1(e, J_OP_ICONST_0);
    switch (kind) {
    case 0:                                       /* Long */
        c_local(e, ST_TYPE_I64, 16, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "valueOf",
                                       "(J)Ljava/lang/Long;"));
        break;
    case 1:                                       /* Integer */
        c_local(e, ST_TYPE_I64, 16, false); c1(e, J_OP_L2I);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Integer", "valueOf",
                                       "(I)Ljava/lang/Integer;"));
        break;
    case 2:                                       /* Double */
        c_local(e, ST_TYPE_I64, 16, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "longBitsToDouble",
                                       "(J)D"));
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "valueOf",
                                       "(D)Ljava/lang/Double;"));
        break;
    default: {                                    /* C string in the heap */
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
        c1(e, J_OP_DUP);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 16, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 16, false);
        c_invokestatic(e, e_helper(e, H_LIB_STRLEN)); c1(e, J_OP_L2I);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                       "Ljava/nio/charset/Charset;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/String", "<init>",
                        "([BIILjava/nio/charset/Charset;)V"));
        break;
    }
    }
    c1(e, J_OP_AASTORE);
    c_invokestatic(e, cp_methodref(&e->pool, "java/lang/String", "format",
                                   "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)"
                                   "Ljava/lang/String;"));
}
/* SBF.append(cf_fmt_int(val, base, flags, width, prec, hasPrec, signed, upper)). */
static void sn_append_int(Emit *e, int base, int signed_mode, int upper) {
    c_local(e, ST_TYPE_I64, 16, false);
    c_iconst(e, base);
    c_local(e, ST_TYPE_I32, 22, false);   /* flags */
    c_local(e, ST_TYPE_I32, 23, false);   /* width */
    c_local(e, ST_TYPE_I32, 13, false);   /* prec */
    c_local(e, ST_TYPE_I32, 14, false);   /* hasPrec */
    c_iconst(e, signed_mode); c_iconst(e, upper);
    c_invokestatic(e, e_helper(e, H_LIB_FMT_INT));
    c_local(e, ST_TYPE_REF, 21, true);
    sn_sb_get(e);
    c_local(e, ST_TYPE_REF, 21, false);
    c_checkcast(e, "java/lang/String");
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
    h_branch(e, J_OP_GOTO, 0, 2);
}

/* SBF.append(<sn_format_value>) */
static void sn_format_append(Emit *e, int kind) {
    sn_sb_get(e);
    sn_format_value(e, kind);
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                    "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
    c1(e, J_OP_POP);
}


/* --- strtod / strtof scanning --------------------------------------------- *
 *
 * The decimal prefix scanner is straightforward bytecode; the C spellings of
 * infinity, NaN and hexadecimal floats are recognised here too because
 * Double.parseDouble/Float.parseFloat already accept "Infinity", "NaN" and
 * "0x1.8p3" once the prefix is delimited.  Locals: s 0-1, endp 2-3, i 4,
 * start 5, nd 6, save 7, off 8, len 9, ch 10, tmp 11. */
static void lc_byte(Emit *e, int delta, uint32_t out) {
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I32, 4, false);
    if (delta) { c_iconst(e, delta); c1(e, J_OP_IADD); }
    c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
    c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
    c_local_raw(e, ST_TYPE_I32, out, true);
}
/* Fold the case of ch and compare: if ((ch|0x20) == tolower(c)) goto target. */
static void lc_fold_eq(Emit *e, int c, uint32_t target) {
    c_local_raw(e, ST_TYPE_I32, 10, false);
    c_iconst(e, 0x20); c1(e, J_OP_IOR);
    c_iconst(e, (int)((unsigned char)c | 0x20));
    h_branch(e, J_OP_IF_ICMPEQ, target, 2);
}
static void lc_match(Emit *e, int delta, int c, uint32_t fail) {
    lc_byte(e, delta, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false);
    c_iconst(e, 0x20); c1(e, J_OP_IOR);
    c_iconst(e, (int)((unsigned char)c | 0x20));
    h_branch(e, J_OP_IF_ICMPNE, fail, 2);
}
static void lc_write_endp(Emit *e, uint32_t skip) {
    c_local_raw(e, ST_TYPE_I64, 2, false);
    c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
    h_branch(e, J_OP_IFEQ, skip, 2);
    c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_I2L);
    c_local_raw(e, ST_TYPE_I64, 2, false);
    c_invokestatic(e, e_helper(e, H_ST64));
}
static void lc_return(Emit *e, bool as_float, uint64_t dbits, uint32_t fbits) {
    if (as_float) c_fconst(e, fbits); else c_dconst(e, dbits);
    c1(e, as_float ? J_OP_FRETURN : J_OP_DRETURN);
}

static void emit_strto_float(Emit *e, uint32_t helper) {
    const bool as_float = helper == H_LIB_STRTOF;
    static const uint8_t fr[13] = {
        ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
        ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32,
        ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32,
        ST_TYPE_REF };
    uint16_t digit = cp_methodref(&e->pool, "java/lang/Character", "digit", "(II)I");
    for (uint32_t k = 4; k <= 11; k++) { c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, k, true); }
    c1(e, J_OP_ACONST_NULL); c_local_raw(e, ST_TYPE_REF, 12, true);
    /* --- whitespace --- */
    h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    /* Exact compares: folding case would map '\r' (0x0D) onto '-' (0x2D). */
    for (const char *ws = " \t\n\r\v\f"; *ws; ws++) {
        c_local_raw(e, ST_TYPE_I32, 10, false);
        c_iconst(e, (unsigned char)*ws);
        h_branch(e, J_OP_IF_ICMPEQ, 1, 2);
    }
    h_branch(e, J_OP_GOTO, 2, 2);
    h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 0, 2);
    /* --- sign --- */
    h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 4, false); c_local_raw(e, ST_TYPE_I32, 5, true);
    c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 11, true);      /* neg = 0 */
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '-');
    h_branch(e, J_OP_IF_ICMPNE, 3, 2);
    c1(e, J_OP_ICONST_1); c_local_raw(e, ST_TYPE_I32, 11, true);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 4, 2);
    h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '+');
    h_branch(e, J_OP_IF_ICMPNE, 4, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    /* --- special spellings --- */
    h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
    h_branch(e, J_OP_IF_ICMPEQ, 21, 2);
    h_branch(e, J_OP_GOTO, 23, 2);
    h_label(e, 21); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 1, 10);
    lc_fold_eq(e, 'x', 24);
    h_branch(e, J_OP_GOTO, 23, 2);
    h_label(e, 23); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_fold_eq(e, 'i', 25);
    lc_fold_eq(e, 'n', 28);
    h_branch(e, J_OP_GOTO, 30, 2);
    /* --- hex float: 0x<hex>[.<hex>][p<exp>] --- */
    h_label(e, 24); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 4, false); c_local_raw(e, ST_TYPE_I32, 7, true);  /* save = i */
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 2);
    c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 6, true);                  /* nd = 0 */
    h_label(e, 31); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, 16);
    c_invokestatic(e, digit);
    h_branch(e, J_OP_IFLT, 41, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 31, 2);
    h_label(e, 41); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '.');
    h_branch(e, J_OP_IF_ICMPNE, 42, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 32); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, 16);
    c_invokestatic(e, digit);
    h_branch(e, J_OP_IFLT, 42, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 32, 2);
    h_label(e, 42); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 6, false);
    h_branch(e, J_OP_IFEQ, 43, 2);                       /* no hex digits */
    lc_fold_eq(e, 'p', 47);
    c_iconst(e, -1); c_local_raw(e, ST_TYPE_I32, 6, true);   /* hex, needs p0 */
    h_branch(e, J_OP_GOTO, 11, 2);                       /* no exponent */
    h_label(e, 47); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 4, false); c_local_raw(e, ST_TYPE_I32, 7, true);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '+');
    h_branch(e, J_OP_IF_ICMPEQ, 45, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '-');
    h_branch(e, J_OP_IF_ICMPNE, 46, 2);
    h_label(e, 45); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 46); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, 10);
    c_invokestatic(e, digit);
    h_branch(e, J_OP_IFLT, 35, 2);                       /* roll the exponent back */
    h_label(e, 34); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, 10);
    c_invokestatic(e, digit);
    h_branch(e, J_OP_IFGE, 34, 2);
    h_branch(e, J_OP_GOTO, 11, 2);
    h_label(e, 35); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 7, false); c_local_raw(e, ST_TYPE_I32, 4, true);  /* i = save */
    h_branch(e, J_OP_GOTO, 11, 2);
    h_label(e, 43); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    /* "0x" with no digits: only the '0' converts. */
    c_local_raw(e, ST_TYPE_I32, 7, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD);
    c_local_raw(e, ST_TYPE_I32, 4, true);
    lc_write_endp(e, 44);
    h_label(e, 44); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_return(e, as_float, 0, 0);
    /* --- infinity --- */
    h_label(e, 25); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_match(e, 1, 'n', 26);
    lc_match(e, 2, 'f', 26);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 3);
    lc_match(e, 0, 'i', 26);
    lc_match(e, 1, 'n', 26);
    lc_match(e, 2, 'i', 26);
    lc_match(e, 3, 't', 26);
    lc_match(e, 4, 'y', 26);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 5);
    h_label(e, 26); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_write_endp(e, 27);
    h_label(e, 27); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFEQ, 37, 2);
    lc_return(e, as_float, 0xFFF0000000000000ull, 0xFF800000u);
    h_label(e, 37); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_return(e, as_float, 0x7FF0000000000000ull, 0x7F800000u);
    /* --- nan and nan(n-char-sequence) --- */
    h_label(e, 28); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_match(e, 1, 'a', 30);
    lc_match(e, 2, 'n', 30);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 3);
    h_label(e, 29); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '(');
    h_branch(e, J_OP_IF_ICMPNE, 36, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 38); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); h_branch(e, J_OP_IFEQ, 36, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, ')');
    h_branch(e, J_OP_IF_ICMPEQ, 39, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 38, 2);
    h_label(e, 39); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 36); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_write_endp(e, 40);
    h_label(e, 40); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFEQ, 48, 2);
    lc_return(e, as_float, 0xFFF8000000000000ull, 0xFFC00000u);
    h_label(e, 48); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_return(e, as_float, 0x7FF8000000000000ull, 0x7FC00000u);
    /* --- decimal --- */
    h_label(e, 30); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 6, true);      /* nd = 0 */
    h_branch(e, J_OP_GOTO, 5, 2);
    /* --- integer digits --- */
    h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
    h_branch(e, J_OP_IF_ICMPLT, 6, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
    h_branch(e, J_OP_IF_ICMPGT, 6, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 5, 2);
    /* --- fraction --- */
    h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '.');
    h_branch(e, J_OP_IF_ICMPNE, 8, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
    h_branch(e, J_OP_IF_ICMPLT, 8, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
    h_branch(e, J_OP_IF_ICMPGT, 8, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 7, 2);
    /* --- exponent --- */
    h_label(e, 8); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 6, false);
    h_branch(e, J_OP_IFEQ, 12, 2);                               /* no digits */
    lc_fold_eq(e, 'e', 9);
    h_branch(e, J_OP_GOTO, 11, 2);
    h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 4, false); c_local_raw(e, ST_TYPE_I32, 7, true); /* save */
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '+');
    h_branch(e, J_OP_IF_ICMPEQ, 18, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '-');
    h_branch(e, J_OP_IF_ICMPNE, 19, 2);
    h_label(e, 18); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 19); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
    h_branch(e, J_OP_IF_ICMPLT, 10, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
    h_branch(e, J_OP_IF_ICMPGT, 10, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_label(e, 20); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_byte(e, 0, 10);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
    h_branch(e, J_OP_IF_ICMPLT, 11, 2);
    c_local_raw(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
    h_branch(e, J_OP_IF_ICMPGT, 11, 2);
    c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
    h_branch(e, J_OP_GOTO, 20, 2);
    h_label(e, 10); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I32, 7, false); c_local_raw(e, ST_TYPE_I32, 4, true);
    /* --- build the prefix string and parse it --- */
    h_label(e, 11); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_write_endp(e, 16);
    h_label(e, 16); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I32, 5, false); c1(e, J_OP_IADD);
    c_local_raw(e, ST_TYPE_I32, 8, true);                        /* off */
    c_local_raw(e, ST_TYPE_I32, 4, false);
    c_local_raw(e, ST_TYPE_I32, 5, false); c1(e, J_OP_ISUB);
    c_local_raw(e, ST_TYPE_I32, 9, true);                        /* len */
    c_new_string(e, 8, 9);
    c_local_raw(e, ST_TYPE_REF, 12, true);
    c_local_raw(e, ST_TYPE_I32, 6, false); c_iconst(e, -1);
    h_branch(e, J_OP_IF_ICMPNE, 51, 2);
    c_local_raw(e, ST_TYPE_REF, 12, false); c_checkcast(e, "java/lang/String");
    c_ldc(e, cp_string(&e->pool, "p0"));
    c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "concat",
                                    "(Ljava/lang/String;)Ljava/lang/String;"));
    c_local_raw(e, ST_TYPE_REF, 12, true);
    h_label(e, 51); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    c_local_raw(e, ST_TYPE_REF, 12, false); c_checkcast(e, "java/lang/String");
    if (as_float) {
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Float", "parseFloat",
                                       "(Ljava/lang/String;)F"));
        c1(e, J_OP_FRETURN);
    } else {
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "parseDouble",
                                       "(Ljava/lang/String;)D"));
        c1(e, J_OP_DRETURN);
    }
    /* --- no conversion --- */
    h_label(e, 12); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_write_endp(e, 17);
    h_label(e, 17); e_frame_push(e, (uint32_t)e->code.len, fr, 13, 0, 0);
    lc_return(e, as_float, 0, 0);
    e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                   cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 13);
}

static const uint8_t s_qs_fr[16] = {
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID };

/* Sift the element at `root` down a max-heap of `len` elements.  The loop
 * head and its exit label are supplied by the caller (heapsort sifts twice:
 * once while building the heap and once per extraction). */
static void qs_sift(Emit *e, uint32_t loop, uint32_t done, uint32_t join,
                    uint32_t root_local, uint32_t len_local,
                    uint16_t cmpdisp, uint16_t arraycopy, uint32_t child_local) {
    h_label(e, loop); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
    /* child = 2*root + 1 */
    c_local_raw(e, ST_TYPE_I64, root_local, false);
    c1(e, J_OP_ICONST_1); c1(e, J_OP_LSHL);
    c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, child_local, true);
    /* if (child >= len) break */
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, len_local, false);
    c1(e, J_OP_LCMP);
    h_branch(e, J_OP_IFGE, done, 2);
    /* if (child + 1 < len && cmp(child, child+1) < 0) child++ */
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, len_local, false);
    c1(e, J_OP_LCMP);
    h_branch(e, J_OP_IFGE, join, 2);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, child_local, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, 6, false);
    c_invokestatic(e, cmpdisp);
    h_branch(e, J_OP_IFGE, join, 2);
    c_local_raw(e, ST_TYPE_I64, child_local, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, child_local, true);
    h_label(e, join); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
    /* if (cmp(root, child) >= 0) break */
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, root_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD);
    c_local_raw(e, ST_TYPE_I64, 6, false);
    c_invokestatic(e, cmpdisp);
    h_branch(e, J_OP_IFGE, done, 2);
    /* swap(root, child) through the scratch element in local 8 */
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, root_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
    h_getstatic_heap(e); c_local_raw(e, ST_TYPE_I64, 8, false); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
    c_invokestatic(e, arraycopy);
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, root_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
    c_invokestatic(e, arraycopy);
    h_getstatic_heap(e); c_local_raw(e, ST_TYPE_I64, 8, false); c1(e, J_OP_L2I);
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I64, 0, false);
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, 4, false);
    c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
    c_local_raw(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
    c_invokestatic(e, arraycopy);
    /* root = child; continue */
    c_local_raw(e, ST_TYPE_I64, child_local, false);
    c_local_raw(e, ST_TYPE_I64, root_local, true);
    h_branch(e, J_OP_GOTO, loop, 2);
}

static const uint8_t s_str_fr[8] = {
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
    ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID };

static void emit_helper_libmem(Emit *e, uint32_t helper) {
    e_begin(e);
    switch (helper) {
    case H_LIB_MEMCPY:
        /* System.arraycopy(H, src, H, dst, n) */
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                       "(Ljava/lang/Object;ILjava/lang/Object;II)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 6);
        break;
    case H_LIB_MEMSET:
        /* Arrays.fill(H, dst, dst + n, (byte)val) */
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c1(e, J_OP_IADD);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c1(e, J_OP_I2B);
        c_invokestatic(e, cp_methodref(&e->pool, "java/util/Arrays", "fill", "([BIIB)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 6);
        break;
    case H_LIB_STRLEN: {
        static const uint8_t fr[4] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32 };
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 2, true);
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 3, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 4, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I32, 2, false);
        c_local(e, ST_TYPE_I32, 3, false);
        c1(e, J_OP_IADD);
        c1(e, J_OP_BALOAD);
        h_branch(e, J_OP_IFEQ, 1, 2);
        c1(e, 0x84); buf_u1(&e->code, 3); buf_u1(&e->code, 1);   /* iinc 3,1 */
        h_branch(e, J_OP_GOTO, 0, 2);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 4, 0, 0);
        c_local(e, ST_TYPE_I32, 3, false);
        c1(e, J_OP_I2L);
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 4, 4);
        break;
    }
    case H_LIB_STRCMP: {
        static const uint8_t fr[6] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64,
                                       ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_VOID };
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 4, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 6, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        h_branch(e, J_OP_IF_ICMPNE, 1, 2);
        /* Equal bytes: if the byte is NUL the strings are equal, else advance. */
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        h_branch(e, J_OP_IFEQ, 3, 2);
        h_branch(e, J_OP_GOTO, 2, 2);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 6, 0, 0);
        c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 0, 2);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 6, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        c1(e, J_OP_ISUB);
        c1(e, J_OP_I2L);
        c1(e, J_OP_LRETURN);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 6, 0, 0);
        c1(e, J_OP_LCONST_0);
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 6);
        break;
    }
    case H_LIB_ATOI: {
        static const uint8_t fr[8] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32,
                                       ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
                                       ST_TYPE_I32, ST_TYPE_I32 };
        /* v=0 (4), i=0 (2), neg=0 (6), ch (7); optional '-'; then digits. */
        c1(e, J_OP_LCONST_0);
        c_local(e, ST_TYPE_I64, 4, true);
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 2, true);
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 6, true);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c1(e, J_OP_BALOAD);
        c_local(e, ST_TYPE_I32, 7, true);
        c_local(e, ST_TYPE_I32, 7, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x2D);               /* '-' */
        h_branch(e, J_OP_IF_ICMPNE, 2, 2);
        c1(e, J_OP_ICONST_1);
        c_local(e, ST_TYPE_I32, 6, true);
        c1(e, J_OP_ICONST_1);
        c_local(e, ST_TYPE_I32, 2, true);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 2, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c_local(e, ST_TYPE_I32, 7, true);
        c_local(e, ST_TYPE_I32, 7, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x30);               /* '0' */
        h_branch(e, J_OP_IF_ICMPLT, 1, 2);
        c_local(e, ST_TYPE_I32, 7, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x39);               /* '9' */
        h_branch(e, J_OP_IF_ICMPGT, 1, 2);
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 10); c1(e, J_OP_LMUL);
        c_local(e, ST_TYPE_I32, 7, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x30);
        c1(e, J_OP_ISUB);
        c1(e, J_OP_I2L);
        c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 4, true);
        c1(e, 0x84); buf_u1(&e->code, 2); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 0, 2);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        c_local(e, ST_TYPE_I32, 6, false);
        h_branch(e, J_OP_IFEQ, 3, 2);
        c_local(e, ST_TYPE_I64, 4, false);
        c1(e, J_OP_LNEG);
        c1(e, J_OP_LRETURN);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        c_local(e, ST_TYPE_I64, 4, false);
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 8);
        break;
    }
    case H_LIB_MALLOC: {
        /* First-fit allocator over an 8-byte boundary-tagged block list.
         * Header word: total block bytes | 0x8000000000000000 when free.
         * A free block keeps the next free offset in its payload.
         * Locals: n 0-1, need 2-3, cur 4-5, prev 6-7, size 8-9,
         * next 10-11, diff 12-13, rest 14-15. */
        static const uint8_t fr[16] = {
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID };
        for (uint32_t k = 2; k <= 14; k += 2) {
            c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, k, true);
        }
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 0, 2);
        c1(e, J_OP_LCONST_1); c_local(e, ST_TYPE_I64, 0, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        /* need = ((n + 7) & ~7) + 8 */
        c_local(e, ST_TYPE_I64, 0, false);
        c_lconst(e, 7); c1(e, J_OP_LADD);
        c_lconst(e, (uint64_t)(int64_t)-8); c1(e, J_OP_LAND);
        c_lconst(e, 8); c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 2, true);
        /* cur = FL, prev = 0 */
        c2(e, J_OP_GETSTATIC, e_fl_field(e)); c_local(e, ST_TYPE_I64, 4, true);
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 6, true);
        /* walk the free list for the first block that fits */
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 2, 2);
        c_local(e, ST_TYPE_I64, 4, false);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_lconst(e, 0x7FFFFFFFFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 8, true);
        c_local(e, ST_TYPE_I64, 8, false);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 2, 2);
        c_local(e, ST_TYPE_I64, 4, false); c_local(e, ST_TYPE_I64, 6, true);
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_local(e, ST_TYPE_I64, 4, true);
        h_branch(e, J_OP_GOTO, 1, 2);
        /* no block: bump */
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 3, 2);
        c2(e, J_OP_GETSTATIC, e_mp_field(e));
        c_local(e, ST_TYPE_I64, 14, true);         /* blk = MP */
        c2(e, J_OP_GETSTATIC, e_mp_field(e));
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LADD);
        c2(e, J_OP_PUTSTATIC, e_mp_field(e));      /* MP += need */
        c_local(e, ST_TYPE_I64, 2, false);         /* value: need */
        c_local(e, ST_TYPE_I64, 14, false);        /* address: blk */
        c_invokestatic(e, e_helper(e, H_ST64));    /* header = need */
        c_local(e, ST_TYPE_I64, 14, false);        /* blk */
        c_lconst(e, 8); c1(e, J_OP_LADD);          /* payload */
        c1(e, J_OP_LRETURN);
        /* unlink the free block */
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_local(e, ST_TYPE_I64, 10, true);         /* next */
        c_local(e, ST_TYPE_I64, 6, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 4, 2);
        c_local(e, ST_TYPE_I64, 10, false);
        c2(e, J_OP_PUTSTATIC, e_fl_field(e));      /* FL = next */
        h_branch(e, J_OP_GOTO, 5, 2);
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 10, false);
        c_local(e, ST_TYPE_I64, 6, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));    /* prev->next = next */
        /* split when the remainder can hold a header and a payload */
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 8, false);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 12, true);         /* diff */
        c_local(e, ST_TYPE_I64, 12, false); c_lconst(e, 16); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFLT, 8, 2);
        /* rest = cur + need; header(rest) = diff | FREE */
        c_local(e, ST_TYPE_I64, 4, false);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 14, true);
        c_local(e, ST_TYPE_I64, 12, false);
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LOR);
        c_local(e, ST_TYPE_I64, 14, false);
        c_invokestatic(e, e_helper(e, H_ST64));
        /* rest->next = next; link rest after prev (or at the head) */
        c_local(e, ST_TYPE_I64, 10, false);
        c_local(e, ST_TYPE_I64, 14, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));
        c_local(e, ST_TYPE_I64, 6, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 6, 2);
        c_local(e, ST_TYPE_I64, 14, false);
        c2(e, J_OP_PUTSTATIC, e_fl_field(e));
        h_branch(e, J_OP_GOTO, 7, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 14, false);
        c_local(e, ST_TYPE_I64, 6, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 2, false);          /* header = need (used) */
        c_local(e, ST_TYPE_I64, 4, false);
        c_invokestatic(e, e_helper(e, H_ST64));
        c_local(e, ST_TYPE_I64, 4, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c1(e, J_OP_LRETURN);
        /* fits exactly (or with an unusable remainder): keep the whole block */
        h_label(e, 8); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 8, false);          /* header = size (used) */
        c_local(e, ST_TYPE_I64, 4, false);
        c_invokestatic(e, e_helper(e, H_ST64));
        c_local(e, ST_TYPE_I64, 4, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 16);
        break;
    }
    case H_LIB_FREE: {
        /* Mark the block free, insert it into the address-ordered free list
         * and coalesce with its physical neighbours (the list is sorted, so
         * they are its list neighbours whenever no live block intervenes).
         * Locals: p 0-1, blk 2-3, size 4-5, prev 6-7, cur 8-9, psz 10-11. */
        static const uint8_t fr[12] = {
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID };
        for (uint32_t k = 2; k <= 10; k += 2) {
            c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, k, true);
        }
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 9, 2);
        c_local(e, ST_TYPE_I64, 0, false);
        c_lconst(e, 8); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 2, true);           /* blk = p - 8 */
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_local(e, ST_TYPE_I64, 4, true);           /* header */
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LAND);
        c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 9, 2);               /* already free */
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LOR);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_ST64));     /* mark free */
        /* find the insertion point: prev < blk < cur */
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 6, true);
        c2(e, J_OP_GETSTATIC, e_fl_field(e)); c_local(e, ST_TYPE_I64, 8, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_local(e, ST_TYPE_I64, 8, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 1, 2);
        c_local(e, ST_TYPE_I64, 8, false);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 1, 2);
        c_local(e, ST_TYPE_I64, 8, false); c_local(e, ST_TYPE_I64, 6, true);
        c_local(e, ST_TYPE_I64, 8, false);
        c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_local(e, ST_TYPE_I64, 8, true);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* merge with the successor when contiguous */
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_local(e, ST_TYPE_I64, 8, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 3, 2);
        c_local(e, ST_TYPE_I64, 2, false);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 8, false);
        c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 3, 2);
        c_local(e, ST_TYPE_I64, 4, false);
        c_local(e, ST_TYPE_I64, 8, false);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_lconst(e, 0x7FFFFFFFFFFFFFFFull); c1(e, J_OP_LAND);
        c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 4, true);           /* size += next size */
        c_local(e, ST_TYPE_I64, 8, false);
        c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_local(e, ST_TYPE_I64, 8, true);           /* cur = next->next */
        /* merge with the predecessor when contiguous */
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_local(e, ST_TYPE_I64, 6, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 5, 2);
        c_local(e, ST_TYPE_I64, 6, false);
        c_invokestatic(e, e_helper(e, H_LD64));
        c_lconst(e, 0x7FFFFFFFFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 10, true);          /* psz */
        c_local(e, ST_TYPE_I64, 6, false);
        c_local(e, ST_TYPE_I64, 10, false); c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 5, 2);
        c_local(e, ST_TYPE_I64, 10, false);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_LADD);
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LOR);
        c_local(e, ST_TYPE_I64, 6, false);
        c_invokestatic(e, e_helper(e, H_ST64));     /* prev = merged */
        c_local(e, ST_TYPE_I64, 8, false);
        c_local(e, ST_TYPE_I64, 6, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));     /* prev->next = cur */
        h_branch(e, J_OP_GOTO, 9, 2);
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_local(e, ST_TYPE_I64, 4, false);
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LOR);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_ST64));     /* blk->size = merged|FREE */
        c_local(e, ST_TYPE_I64, 8, false);
        c_local(e, ST_TYPE_I64, 2, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));     /* blk->next = cur */
        c_local(e, ST_TYPE_I64, 6, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 6, 2);
        c_local(e, ST_TYPE_I64, 2, false);
        c2(e, J_OP_PUTSTATIC, e_fl_field(e));       /* FL = blk */
        h_branch(e, J_OP_GOTO, 9, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_local(e, ST_TYPE_I64, 2, false);
        c_local(e, ST_TYPE_I64, 6, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_ST64));     /* prev->next = blk */
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 12);
        break;
    }
    case H_LIB_GETENV:
        c1(e, J_OP_LCONST_0);
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 2, 2);
        break;
    case H_LIB_STRTOL:
    case H_LIB_STRTOUL: {
        /* (s, endp, base) -> long.  Skips whitespace, an optional sign and a
         * base prefix (0x / leading 0 for base 0), then accumulates digits via
         * Character.digit; writes the first unparsed character through endp.
         * Locals: s 0-1, endp 2-3, base 4-5 (its low half is read as an int),
         * i 6, neg 7, ch 8, b 9, digits 10, d 11, v 12-13. */
        static const uint8_t fr[16] = {
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_REF, ST_TYPE_REF };
        /* Every local in a frame vector must be defined on every path. */
        for (uint32_t k = 6; k <= 11; k++) { c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, k, true); }
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 12, true);
        c1(e, J_OP_ACONST_NULL); c_local(e, ST_TYPE_REF, 14, true);
        c1(e, J_OP_ACONST_NULL); c_local(e, ST_TYPE_REF, 15, true);
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 6, true);      /* i = 0 */
        /* --- skip whitespace --- */
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c_local(e, ST_TYPE_I32, 8, true);                            /* ch */
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x20);
        h_branch(e, J_OP_IF_ICMPEQ, 1, 2);
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x09);
        h_branch(e, J_OP_IF_ICMPLT, 2, 2);
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x0D);
        h_branch(e, J_OP_IF_ICMPLE, 1, 2);
        h_branch(e, J_OP_GOTO, 2, 2);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);       /* i++ */
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- sign --- */
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 7, true);      /* neg = 0 */
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x2D);                  /* '-' */
        h_branch(e, J_OP_IF_ICMPNE, 3, 2);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 7, true);
        c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 4, 2);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x2B);                  /* '+' */
        h_branch(e, J_OP_IF_ICMPNE, 4, 2);
        c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
        /* --- base prefix --- */
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c_local(e, ST_TYPE_I32, 8, true);                            /* reload ch */
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 9, true);                            /* b = (int)base */
        c_local(e, ST_TYPE_I32, 9, false);
        h_branch(e, J_OP_IFEQ, 5, 2);                                /* b == 0 */
        c_local(e, ST_TYPE_I32, 9, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 16);
        h_branch(e, J_OP_IF_ICMPNE, 7, 2);                           /* b != 16 */
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x30);                  /* '0' */
        h_branch(e, J_OP_IF_ICMPNE, 6, 2);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD);
        c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x20); c1(e, J_OP_IOR);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x78);                  /* 'x' */
        h_branch(e, J_OP_IF_ICMPNE, 6, 2);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 16);
        c_local(e, ST_TYPE_I32, 9, true);
        c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 2);       /* i += 2 */
        h_branch(e, J_OP_GOTO, 7, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I32, 9, false);
        h_branch(e, J_OP_IFNE, 7, 2);                                /* explicit 16 */
        c_local(e, ST_TYPE_I32, 8, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 0x30);                  /* '0' */
        h_branch(e, J_OP_IF_ICMPNE, 8, 2);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 8);
        c_local(e, ST_TYPE_I32, 9, true);
        h_branch(e, J_OP_GOTO, 7, 2);
        h_label(e, 8); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 10);
        c_local(e, ST_TYPE_I32, 9, true);
        /* --- digits --- */
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I32, 9, false);
        c1(e, J_OP_ICONST_2);
        h_branch(e, J_OP_IF_ICMPLT, 10, 2);
        c_local(e, ST_TYPE_I32, 9, false);
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 36);
        h_branch(e, J_OP_IF_ICMPGT, 10, 2);
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 12, true);     /* v = 0 */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 10, true);     /* digits = 0 */
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c_local(e, ST_TYPE_I32, 8, true);
        c_local(e, ST_TYPE_I32, 8, false);
        c_local(e, ST_TYPE_I32, 9, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Character", "digit", "(II)I"));
        c_local(e, ST_TYPE_I32, 11, true);                           /* d */
        c_local(e, ST_TYPE_I32, 11, false);
        h_branch(e, J_OP_IFLT, 13, 2);
        c1(e, 0x84); buf_u1(&e->code, 6); buf_u1(&e->code, 1);
        c1(e, 0x84); buf_u1(&e->code, 10); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 9, 2);
        h_label(e, 13); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I32, 10, false);
        h_branch(e, J_OP_IFEQ, 10, 2);                               /* no digits */
        /* The digits, with the sign, as an exact integer; strtol saturates at
         * the type's limits and strtoul wraps/saturates unsigned. */
        c_local(e, ST_TYPE_I32, 6, false);
        c_local(e, ST_TYPE_I32, 10, false); c1(e, J_OP_ISUB);          /* ds = i - digits */
        c_local(e, ST_TYPE_I32, 7, false); c1(e, J_OP_ISUB);           /* include '-' */
        c_local(e, ST_TYPE_I32, 8, true);                              /* dstart */
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 8, false); c1(e, J_OP_IADD);
        c_local(e, ST_TYPE_I32, 7, true);                              /* off */
        c_local(e, ST_TYPE_I32, 6, false);
        c_local(e, ST_TYPE_I32, 8, false); c1(e, J_OP_ISUB);
        c_local(e, ST_TYPE_I32, 11, true);                             /* len */
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/math/BigInteger"));
        c1(e, J_OP_DUP);
        c_new_string(e, 7, 11);
        c_local(e, ST_TYPE_I32, 9, false);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/math/BigInteger", "<init>",
                        "(Ljava/lang/String;I)V"));
        c_local(e, ST_TYPE_REF, 14, true);
        if (helper == H_LIB_STRTOUL) {
            c_local(e, ST_TYPE_REF, 14, false); c_checkcast(e, "java/math/BigInteger");
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "abs",
                                            "()Ljava/math/BigInteger;"));
            c_local(e, ST_TYPE_REF, 15, true);
            c_local(e, ST_TYPE_REF, 15, false); c_checkcast(e, "java/math/BigInteger");
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "bitLength",
                                            "()I"));
            c_iconst(e, 64);
            h_branch(e, J_OP_IF_ICMPLE, 20, 2);
            c_lconst(e, 0xFFFFFFFFFFFFFFFFull); c_local(e, ST_TYPE_I64, 12, true);
            h_branch(e, J_OP_GOTO, 23, 2);
            h_label(e, 20); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
            c_local(e, ST_TYPE_REF, 14, false); c_checkcast(e, "java/math/BigInteger");
            c2(e, J_OP_GETSTATIC,
               cp_fieldref(&e->pool, "java/math/BigInteger", "ONE",
                           "Ljava/math/BigInteger;"));
            c_iconst(e, 64);
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "shiftLeft",
                                            "(I)Ljava/math/BigInteger;"));
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "mod",
                                            "(Ljava/math/BigInteger;)Ljava/math/BigInteger;"));
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "longValue",
                                            "()J"));
            c_local(e, ST_TYPE_I64, 12, true);
            h_branch(e, J_OP_GOTO, 23, 2);
        } else {
            c_local(e, ST_TYPE_REF, 14, false); c_checkcast(e, "java/math/BigInteger");
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "bitLength",
                                            "()I"));
            c_iconst(e, 63);
            h_branch(e, J_OP_IF_ICMPLE, 20, 2);
            c_local(e, ST_TYPE_REF, 14, false); c_checkcast(e, "java/math/BigInteger");
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "signum",
                                            "()I"));
            h_branch(e, J_OP_IFLE, 21, 2);
            c_lconst(e, 0x7FFFFFFFFFFFFFFFull); c_local(e, ST_TYPE_I64, 12, true);
            h_branch(e, J_OP_GOTO, 23, 2);
            h_label(e, 21); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
            c_lconst(e, 0x8000000000000000ull); c_local(e, ST_TYPE_I64, 12, true);
            h_branch(e, J_OP_GOTO, 23, 2);
            h_label(e, 20); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
            c_local(e, ST_TYPE_REF, 14, false); c_checkcast(e, "java/math/BigInteger");
            c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigInteger", "longValue",
                                            "()J"));
            c_local(e, ST_TYPE_I64, 12, true);
        }
        h_label(e, 23); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 14, 2);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD); c1(e, J_OP_I2L);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_ST64));                      /* *endp = s+i */
        h_label(e, 14); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 12, false);
        c1(e, J_OP_LRETURN);
        h_label(e, 10); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 11, 2);
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_ST64));                      /* *endp = s */
        h_label(e, 11); e_frame_push(e, (uint32_t)e->code.len, fr, 16, 0, 0);
        c1(e, J_OP_LCONST_0); c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 16);
        break;
    }
    case H_LIB_STRTOD:
    case H_LIB_STRTOF:
        emit_strto_float(e, helper);
        break;
    case H_LIB_MEMCHR: {
        /* (s, ch, n) -> address of the first matching byte, or 0. */
        static const uint8_t fr[8] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64,
                                       ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
                                       ST_TYPE_I64, ST_TYPE_VOID };
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 6, true);      /* i = 0 */
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        c_local(e, ST_TYPE_I64, 6, false);
        c_local(e, ST_TYPE_I64, 4, false);
        c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 2, 2);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 6, false); c1(e, J_OP_L2I);
        c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IF_ICMPNE, 1, 2);
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 6, false);
        c1(e, J_OP_LADD);
        c1(e, J_OP_LRETURN);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        c_local(e, ST_TYPE_I64, 6, false);
        c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
        c_local(e, ST_TYPE_I64, 6, true);
        h_branch(e, J_OP_GOTO, 0, 2);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        c1(e, J_OP_LCONST_0); c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 8);
        break;
    }
    case H_LIB_STRCSPN:
    case H_LIB_STRSPN:
    case H_LIB_STRPBRK: {
        /* (s, set) -> span length, or the first byte in `set` for strpbrk.
         * Nested byte loops keep every frame a vector of ints. */
        static const uint8_t fr[8] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64,
                                       ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32,
                                       ST_TYPE_I32, ST_TYPE_I32 };
        for (uint32_t k = 4; k <= 7; k++) { c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, k, true); }
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        c_local(e, ST_TYPE_I32, 6, true);                            /* ch */
        c_local(e, ST_TYPE_I32, 6, false);
        h_branch(e, J_OP_IFEQ, 4, 2);
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 5, true);      /* j = 0 */
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 5, false); c1(e, J_OP_IADD); c1(e, J_OP_BALOAD);
        c2(e, J_OP_SIPUSH, 0x00FF); c1(e, J_OP_IAND);
        c_local(e, ST_TYPE_I32, 7, true);                            /* set[j] */
        c_local(e, ST_TYPE_I32, 7, false);
        if (helper != H_LIB_STRPBRK) {
            if (helper == H_LIB_STRCSPN) h_branch(e, J_OP_IFEQ, 3, 2);   /* end of set: next char */
            else                         h_branch(e, J_OP_IFEQ, 4, 2);   /* end of set: done */
            c_local(e, ST_TYPE_I32, 7, false);
            c_local(e, ST_TYPE_I32, 6, false);
            if (helper == H_LIB_STRCSPN) h_branch(e, J_OP_IF_ICMPEQ, 4, 2);
            else                         h_branch(e, J_OP_IF_ICMPEQ, 3, 2);
            c1(e, 0x84); buf_u1(&e->code, 5); buf_u1(&e->code, 1);
            h_branch(e, J_OP_GOTO, 1, 2);
            h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
            c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
            h_branch(e, J_OP_GOTO, 0, 2);
            h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
            c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_I2L); c1(e, J_OP_LRETURN);
        } else {
            h_branch(e, J_OP_IFEQ, 2, 2);                            /* end of set */
            c_local(e, ST_TYPE_I32, 7, false);
            c_local(e, ST_TYPE_I32, 6, false);
            h_branch(e, J_OP_IF_ICMPNE, 3, 2);
            c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
            c_local(e, ST_TYPE_I32, 4, false); c1(e, J_OP_IADD); c1(e, J_OP_I2L);
            c1(e, J_OP_LRETURN);
            h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
            c1(e, 0x84); buf_u1(&e->code, 5); buf_u1(&e->code, 1);
            h_branch(e, J_OP_GOTO, 1, 2);
            h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
            c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 1);
            h_branch(e, J_OP_GOTO, 0, 2);
            h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 8, 0, 0);
            c1(e, J_OP_LCONST_0); c1(e, J_OP_LRETURN);
        }
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 8);
        break;
    }
    case H_LIB_STRNCAT: {
        /* (dst, src, n): append min(n, strlen(src)) bytes and terminate. */
        c_local(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LIB_STRLEN));
        c1(e, J_OP_L2I); c_local(e, ST_TYPE_I32, 6, true);           /* dl */
        c_local(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_LIB_STRLEN));
        c1(e, J_OP_L2I); c_local(e, ST_TYPE_I32, 7, true);           /* sl */
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 7, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(II)I"));
        c1(e, J_OP_ICONST_0);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(II)I"));
        c_local(e, ST_TYPE_I32, 8, true);                            /* k */
        /* System.arraycopy(H, (int)src, H, (int)dst + dl, k) */
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD);
        c_local(e, ST_TYPE_I32, 8, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                       "(Ljava/lang/Object;ILjava/lang/Object;II)V"));
        /* H[(int)dst + dl + k] = 0 */
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD);
        c_local(e, ST_TYPE_I32, 8, false); c1(e, J_OP_IADD);
        c1(e, J_OP_ICONST_0); c1(e, J_OP_BASTORE);
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 9);
        break;
    }
    case H_LIB_SN_BEGIN:
        e->baos_used = true;
        e->sink_used = true;
        c1(e, J_OP_NEW);
        buf_u2(&e->code, cp_class(&e->pool, "java/io/ByteArrayOutputStream"));
        c1(e, J_OP_DUP);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/io/ByteArrayOutputStream", "<init>", "()V"));
        c2(e, J_OP_PUTSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "BAOS", "Ljava/io/ByteArrayOutputStream;"));
        /* A PrintStream over that buffer keeps SINK's declared type. */
        c1(e, J_OP_NEW);
        buf_u2(&e->code, cp_class(&e->pool, "java/io/PrintStream"));
        c1(e, J_OP_DUP);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "BAOS", "Ljava/io/ByteArrayOutputStream;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/io/PrintStream", "<init>", "(Ljava/io/OutputStream;)V"));
        c2(e, J_OP_PUTSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "SINK", "Ljava/io/PrintStream;"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 0);
        break;
    case H_LIB_SN_END: {
        /* Copy min(size-1, length) formatted bytes into the caller's buffer,
         * terminate it, restore System.out, and return the full length. */
        e->baos_used = true;
        e->sink_used = true;
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "SINK", "Ljava/io/PrintStream;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "flush", "()V"));
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "BAOS", "Ljava/io/ByteArrayOutputStream;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/ByteArrayOutputStream",
                                        "toByteArray", "()[B"));
        c_local(e, ST_TYPE_REF, 4, true);
        c_local(e, ST_TYPE_REF, 4, false);
        c1(e, J_OP_ARRAYLENGTH);
        c_local(e, ST_TYPE_I32, 5, true);                            /* len */
        c_local(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);                      /* n - 1 */
        c_local(e, ST_TYPE_I32, 5, false); c1(e, J_OP_I2L);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(JJ)J"));
        c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 6, true);                            /* k */
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 6, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(II)I"));
        c_local(e, ST_TYPE_I32, 6, true);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 7, true);                            /* dst */
        c_local(e, ST_TYPE_REF, 4, false);
        c1(e, J_OP_ICONST_0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I32, 7, false);
        c_local(e, ST_TYPE_I32, 6, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                       "(Ljava/lang/Object;ILjava/lang/Object;II)V"));
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I32, 7, false);
        c_local(e, ST_TYPE_I32, 6, false); c1(e, J_OP_IADD);
        c1(e, J_OP_ICONST_0); c1(e, J_OP_BASTORE);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
        c2(e, J_OP_PUTSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "SINK", "Ljava/io/PrintStream;"));
        c1(e, J_OP_ACONST_NULL);
        c2(e, J_OP_PUTSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "BAOS", "Ljava/io/ByteArrayOutputStream;"));
        c_local(e, ST_TYPE_I32, 5, false); c1(e, J_OP_I2L); c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 8);
        break;
    }
    case H_LIB_QSORT: {
        /* Heapsort over `size`-byte elements; the comparator is a core id
         * dispatched by cf_cmpdisp.  One scratch element comes from the frame
         * arena and is released before returning.  Locals: base 0-1, n 2-3,
         * size 4-5, cmp 6-7, key 8-9, start/end 10-11, root 12-13,
         * child 14-15. */
        uint16_t arraycopy = cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                          "(Ljava/lang/Object;ILjava/lang/Object;II)V");
        uint16_t cmpdisp = e_helper(e, H_LIB_CMPDISP);
        for (uint32_t k = 8; k <= 15; k += 2) { c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, k, true); }
        /* n < 2 || size == 0 -> done */
        c_local(e, ST_TYPE_I64, 2, false); c_lconst(e, 2); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFLT, 7, 2);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 7, 2);
        c_local(e, ST_TYPE_I64, 4, false);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_local(e, ST_TYPE_I64, 8, true);                            /* key */
        /* --- build the max-heap: root = n/2 - 1 down to 0 --- */
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_LSHR);
        c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 12, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 12, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFLT, 3, 2);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        qs_sift(e, 8, 2, 20, 12, 2, cmpdisp, arraycopy, 14);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 12, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 12, true);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- repeatedly move the maximum to the end --- */
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 10, true);                           /* end = n - 1 */
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 10, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFLE, 7, 2);
        /* swap(0, end): key = H[base]; H[base] = H[base+end*size]; H[...] = key */
        h_getstatic_heap(e); c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        h_getstatic_heap(e); c_local(e, ST_TYPE_I64, 8, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_invokestatic(e, arraycopy);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 10, false); c_local(e, ST_TYPE_I64, 4, false);
        c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
        h_getstatic_heap(e); c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_invokestatic(e, arraycopy);
        h_getstatic_heap(e); c_local(e, ST_TYPE_I64, 8, false); c1(e, J_OP_L2I);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I64, 0, false);
        c_local(e, ST_TYPE_I64, 10, false); c_local(e, ST_TYPE_I64, 4, false);
        c1(e, J_OP_LMUL); c1(e, J_OP_LADD); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_invokestatic(e, arraycopy);
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 12, true);     /* root = 0 */
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        qs_sift(e, 11, 6, 21, 12, 10, cmpdisp, arraycopy, 14);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 10, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);
        c_local(e, ST_TYPE_I64, 10, true);
        h_branch(e, J_OP_GOTO, 4, 2);
        /* --- done: release the scratch element --- */
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c_local(e, ST_TYPE_I64, 8, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFEQ, 9, 2);
        c_local(e, ST_TYPE_I64, 8, false);
        c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, s_qs_fr, 16, 0, 0);
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 16);
        break;
    }
    case H_LIB_CMPDISP: {
        /* (a, b, cmp) -> int: dispatch to the comparator core.  A core id
         * that names no two-parameter core compares equal. */
        static const uint8_t fr[6] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64,
                                       ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID };
        uint32_t lbl = 0;
        for (uint32_t k = 0; k < g_cf.core_count; k++) {
            const IPCore *core = &g_cf.cores[k];
            if (!e->core_method[k] || core->num_params != 2 || core->is_variadic ||
                cf_core_returns_void(k))
                continue;
            c_local(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
            c_iconst(e, (int32_t)k);
            h_branch(e, J_OP_IF_ICMPNE, lbl, 2);
            c_local(e, ST_TYPE_I64, 0, false);
            c_local(e, ST_TYPE_I64, 2, false);
            c_invokestatic(e, e->core_method[k]);
            c1(e, J_OP_L2I);
            c1(e, J_OP_IRETURN);
            h_label(e, lbl++);
            e_frame_push(e, (uint32_t)e->code.len, fr, 6, 0, 0);
        }
        c1(e, J_OP_ICONST_0);
        c1(e, J_OP_IRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 6);
        break;
    }
    case H_LIB_VSNPRINTF: {
        /* (buf, size, fmt, cursor) -> long.  Runtime format string: parse one
         * conversion at a time and let String.format render it. */
        static const uint8_t fr[25] = {
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32,
            ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_REF,
            ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32 };
        uint16_t arraycopy = cp_methodref(&e->pool, "java/lang/System", "arraycopy",
                                          "(Ljava/lang/Object;ILjava/lang/Object;II)V");
        for (uint32_t k = 8; k <= 15; k++) { c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, k, true); }
        c1(e, J_OP_LCONST_0); c_local(e, ST_TYPE_I64, 16, true);
        for (uint32_t k = 18; k <= 20; k++) { c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, k, true); }
        c1(e, J_OP_ACONST_NULL); c_local(e, ST_TYPE_REF, 21, true);
        for (uint32_t k = 22; k <= 24; k++) { c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, k, true); }
        /* SBF = new StringBuilder(); i = 0 */
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/lang/StringBuilder"));
        c1(e, J_OP_DUP);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/StringBuilder", "<init>", "()V"));
        c2(e, J_OP_PUTSTATIC, snf_field(e, "SBF", "Ljava/lang/StringBuilder;"));
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 8, true);
        /* --- loop head --- */
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_fmt_byte(e, 8);
        c_local(e, ST_TYPE_I32, 10, false);
        h_branch(e, J_OP_IFEQ, 13, 2);                    /* end of format */
        c_local(e, ST_TYPE_I32, 10, false);
        c_iconst(e, '%');
        h_branch(e, J_OP_IF_ICMPNE, 16, 2);               /* literal run */
        c_local(e, ST_TYPE_I32, 8, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD);
        c_local(e, ST_TYPE_I32, 9, true);
        sn_fmt_byte(e, 9);
        c_local(e, ST_TYPE_I32, 10, false);
        c_iconst(e, '%');
        h_branch(e, J_OP_IF_ICMPEQ, 17, 2);               /* %% */
        /* spec = "%" + flags + width + "." prec + conv */
        sn_spec_new(e);
        sn_spec_append(e, '%');
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);   /* i++ */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 15, true); /* hasFW */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 12, true); /* is64 */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 22, true); /* flags */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 23, true); /* width */
        c1(e, J_OP_BIPUSH); buf_u1(&e->code, 6);
        c_local(e, ST_TYPE_I32, 13, true);                       /* prec = 6 */
        /* --- flags: record the bit and append the character --- */
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_fmt_byte(e, 8);
        {
            static const char flag_chars[5] = { '-', '+', ' ', '#', '0' };
            static const int flag_bits[5] = { 1, 2, 4, 8, 16 };
            for (int k = 0; k < 5; k++) {
                c_local(e, ST_TYPE_I32, 10, false);
                c_iconst(e, (unsigned char)flag_chars[k]);
                h_branch(e, J_OP_IF_ICMPEQ, (uint32_t)(33 + k), 2);
            }
            h_branch(e, J_OP_GOTO, 2, 2);
            for (int k = 0; k < 5; k++) {
                h_label(e, (uint32_t)(33 + k));
                e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
                c_local(e, ST_TYPE_I32, 22, false);
                c_iconst(e, flag_bits[k]);
                c1(e, J_OP_IOR);
                c_local(e, ST_TYPE_I32, 22, true);
                h_branch(e, J_OP_GOTO, 38, 2);
            }
            h_label(e, 38); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
            sn_spec_append_local(e, 10);
            c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 15, true);
            c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
            h_branch(e, J_OP_GOTO, 1, 2);
        }
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_fmt_byte(e, 8);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
        h_branch(e, J_OP_IF_ICMPLT, 3, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
        h_branch(e, J_OP_IF_ICMPLE, 6, 2);
        h_branch(e, J_OP_GOTO, 3, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_spec_append_local(e, 10);
        c_local(e, ST_TYPE_I32, 23, false); c1(e, J_OP_BIPUSH); buf_u1(&e->code, 10);
        c1(e, J_OP_IMUL);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '0'); c1(e, J_OP_ISUB);
        c1(e, J_OP_IADD); c_local(e, ST_TYPE_I32, 23, true);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 15, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 2, 2);
        /* --- precision --- */
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '.');
        h_branch(e, J_OP_IF_ICMPNE, 4, 2);
        sn_spec_append(e, '.');
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 14, true); /* hasPrec */
        /* Precision alone still takes the exact BigDecimal path for %f. */
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 13, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_label(e, 18); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_fmt_byte(e, 8);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '0');
        h_branch(e, J_OP_IF_ICMPLT, 4, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '9');
        h_branch(e, J_OP_IF_ICMPGT, 4, 2);
        sn_spec_append_local(e, 10);
        c_local(e, ST_TYPE_I32, 13, false); c1(e, J_OP_BIPUSH); buf_u1(&e->code, 10);
        c1(e, J_OP_IMUL);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, '0'); c1(e, J_OP_ISUB);
        c1(e, J_OP_IADD); c_local(e, ST_TYPE_I32, 13, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 18, 2);
        /* --- length modifiers (stripped; l/z/j/t mean 64-bit) --- */
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_fmt_byte(e, 8);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, 'l'); h_branch(e, J_OP_IF_ICMPEQ, 24, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, 'h'); h_branch(e, J_OP_IF_ICMPEQ, 25, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, 'z'); h_branch(e, J_OP_IF_ICMPEQ, 26, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, 'j'); h_branch(e, J_OP_IF_ICMPEQ, 26, 2);
        c_local(e, ST_TYPE_I32, 10, false); c_iconst(e, 't'); h_branch(e, J_OP_IF_ICMPEQ, 26, 2);
        /* conv */
        c_local(e, ST_TYPE_I32, 10, false); c_local(e, ST_TYPE_I32, 11, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        c_local(e, ST_TYPE_I32, 11, false);
        h_branch(e, J_OP_IFEQ, 13, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'd'); h_branch(e, J_OP_IF_ICMPEQ, 7, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'i'); h_branch(e, J_OP_IF_ICMPEQ, 7, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'x'); h_branch(e, J_OP_IF_ICMPEQ, 8, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'X'); h_branch(e, J_OP_IF_ICMPEQ, 39, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'o'); h_branch(e, J_OP_IF_ICMPEQ, 40, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'u'); h_branch(e, J_OP_IF_ICMPEQ, 9, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'c'); h_branch(e, J_OP_IF_ICMPEQ, 10, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 's'); h_branch(e, J_OP_IF_ICMPEQ, 11, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'f'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'F'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'e'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'E'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'g'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'G'); h_branch(e, J_OP_IF_ICMPEQ, 12, 2);
        h_branch(e, J_OP_GOTO, 15, 2);
        /* --- mods --- */
        h_label(e, 24); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 12, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 4, 2);
        h_label(e, 25); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 4, 2);
        h_label(e, 26); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 12, true);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 4, 2);
        /* Integer conversions go through cf_fmt_int: C's precision has no
         * Java Formatter equivalent, and %u has no Java conversion at all. */
        /* --- d / i --- */
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 12, false); h_branch(e, J_OP_IFNE, 20, 2);
        c_local(e, ST_TYPE_I64, 16, false); c1(e, J_OP_L2I); c1(e, J_OP_I2L);
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 20); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_int(e, 10, 1, 0);
        /* --- x --- */
        h_label(e, 8); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 12, false); h_branch(e, J_OP_IFNE, 21, 2);
        c_local(e, ST_TYPE_I64, 16, false); c_lconst(e, 0xFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 21); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_int(e, 16, 0, 0);
        /* --- X --- */
        h_label(e, 39); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 12, false); h_branch(e, J_OP_IFNE, 44, 2);
        c_local(e, ST_TYPE_I64, 16, false); c_lconst(e, 0xFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 44); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_int(e, 16, 0, 1);
        /* --- o --- */
        h_label(e, 40); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 12, false); h_branch(e, J_OP_IFNE, 45, 2);
        c_local(e, ST_TYPE_I64, 16, false); c_lconst(e, 0xFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 45); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_int(e, 8, 0, 0);
        /* --- u --- */
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 12, false); h_branch(e, J_OP_IFNE, 23, 2);
        c_local(e, ST_TYPE_I64, 16, false); c_lconst(e, 0xFFFFFFFFull); c1(e, J_OP_LAND);
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 23); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_int(e, 10, 0, 0);
        /* --- c --- */
        h_label(e, 10); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        sn_spec_append(e, 'c');
        sn_format_append(e, 1);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- s --- */
        h_label(e, 11); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        sn_spec_append(e, 's');
        sn_format_append(e, 3);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- f / e / g --- */
        h_label(e, 12); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_load_val(e);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'f'); h_branch(e, J_OP_IF_ICMPEQ, 19, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'F'); h_branch(e, J_OP_IF_ICMPEQ, 19, 2);
        h_branch(e, J_OP_GOTO, 22, 2);
        h_label(e, 19); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c_local(e, ST_TYPE_I32, 15, false); h_branch(e, J_OP_IFNE, 22, 2);
        /* %f without flags or width: exact BigDecimal rounding. */
        c_local(e, ST_TYPE_I64, 16, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "longBitsToDouble",
                                       "(J)D"));
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 13, false); c1(e, J_OP_BIPUSH); buf_u1(&e->code, 30);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(II)I"));
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(II)I"));
        c_invokestatic(e, e_helper(e, H_LIB_FMT_F64));
        c_local(e, ST_TYPE_REF, 21, true);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 24, true);   /* keep zeros */
        h_branch(e, J_OP_GOTO, 42, 2);
        h_label(e, 22); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        /* %g rounds to `prec` significant digits half-even first. */
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'g'); h_branch(e, J_OP_IF_ICMPEQ, 48, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'G'); h_branch(e, J_OP_IF_ICMPNE, 49, 2);
        h_label(e, 48); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c_local(e, ST_TYPE_I64, 16, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "longBitsToDouble",
                                       "(J)D"));
        c_local(e, ST_TYPE_I32, 13, false);
        c_invokestatic(e, e_helper(e, H_LIB_ROUND_SIG));
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "doubleToRawLongBits",
                                       "(D)J"));
        c_local(e, ST_TYPE_I64, 16, true);
        h_label(e, 49); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        /* %#g: Java rejects the flag and already keeps the zeros. */
        c_local(e, ST_TYPE_I32, 22, false); c_iconst(e, 8); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 46, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'g'); h_branch(e, J_OP_IF_ICMPEQ, 47, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'G'); h_branch(e, J_OP_IF_ICMPNE, 46, 2);
        h_label(e, 47); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_spec_drop_hash(e);
        h_label(e, 46); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_spec_append_local(e, 11);
        sn_format_value(e, 2);
        c_local(e, ST_TYPE_REF, 21, true);
        /* keep = '#' set, or the conversion is not %g */
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 24, true);
        c_local(e, ST_TYPE_I32, 22, false); c_iconst(e, 8); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFNE, 42, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'g'); h_branch(e, J_OP_IF_ICMPEQ, 43, 2);
        c_local(e, ST_TYPE_I32, 11, false); c_iconst(e, 'G'); h_branch(e, J_OP_IF_ICMPEQ, 43, 2);
        h_branch(e, J_OP_GOTO, 42, 2);
        h_label(e, 43); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c1(e, J_OP_ICONST_0); c_local(e, ST_TYPE_I32, 24, true);
        h_label(e, 42); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c_local(e, ST_TYPE_REF, 21, false);
        c_checkcast(e, "java/lang/String");
        c_local(e, ST_TYPE_I32, 24, false);
        c_invokestatic(e, e_helper(e, H_LIB_FMT_FSTR));
        c_local(e, ST_TYPE_REF, 21, true);
        sn_sb_get(e);
        c_local(e, ST_TYPE_REF, 21, false);
        c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- unknown conversion: echo it --- */
        h_label(e, 15); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_char(e, '%');
        sn_append_local(e, 11);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- literal run --- */
        h_label(e, 16); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_local(e, 10);
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 0, 2);
        h_label(e, 17); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_append_char(e, '%');
        c1(e, 0x84); buf_u1(&e->code, 8); buf_u1(&e->code, 2);
        h_branch(e, J_OP_GOTO, 0, 2);
        /* --- copy the result into the caller's buffer --- */
        h_label(e, 13); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        sn_sb_get(e);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "toString",
                                        "()Ljava/lang/String;"));
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                       "Ljava/nio/charset/Charset;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "getBytes",
                                        "(Ljava/nio/charset/Charset;)[B"));
        c2(e, J_OP_PUTSTATIC, snf_field(e, "BYTES", "[B"));
        c2(e, J_OP_GETSTATIC, snf_field(e, "BYTES", "[B"));
        c1(e, J_OP_ARRAYLENGTH);
        c_local(e, ST_TYPE_I32, 18, true);                        /* len */
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LSUB);
        c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 18, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "min", "(II)I"));
        c_local(e, ST_TYPE_I32, 19, true);                        /* k */
        c1(e, J_OP_ICONST_0);
        c_local(e, ST_TYPE_I32, 19, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math", "max", "(II)I"));
        c_local(e, ST_TYPE_I32, 19, true);
        c_local(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local(e, ST_TYPE_I32, 20, true);                        /* dst */
        c2(e, J_OP_GETSTATIC, snf_field(e, "BYTES", "[B"));
        c1(e, J_OP_ICONST_0);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I32, 20, false);
        c_local(e, ST_TYPE_I32, 19, false);
        c_invokestatic(e, arraycopy);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFLE, 14, 2);
        h_getstatic_heap(e);
        c_local(e, ST_TYPE_I32, 20, false);
        c_local(e, ST_TYPE_I32, 19, false); c1(e, J_OP_IADD);
        c1(e, J_OP_ICONST_0); c1(e, J_OP_BASTORE);
        h_label(e, 14); e_frame_push(e, (uint32_t)e->code.len, fr, 25, 0, 0);
        c_local(e, ST_TYPE_I32, 18, false); c1(e, J_OP_I2L); c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 16, 25);
        break;
    }
    case H_LIB_SNPRINTF_RT: {
        /* (J dst, J size, J fmt_slot, J area) -> J length.  The packed area
         * holds every argument; `fmt_slot` is the format's index (0 for
         * printf, 2 for snprintf) and the conversions read from the slot
         * after it, like the unnamed arguments after a variadic call's named
         * parameters. */
        c_local_raw(e, ST_TYPE_I64, 6, false);        /* area */
        c_local_raw(e, ST_TYPE_I64, 4, false); c_lconst(e, 8); c1(e, J_OP_LMUL);
        c1(e, J_OP_LADD);
        c_local_raw(e, ST_TYPE_I64, 8, true);         /* fmt address */
        c_local_raw(e, ST_TYPE_I64, 0, false);        /* dst */
        c_local_raw(e, ST_TYPE_I64, 2, false);        /* size */
        c_local_raw(e, ST_TYPE_I64, 8, false);
        c_invokestatic(e, e_helper(e, H_LD64));       /* fmt */
        c_local_raw(e, ST_TYPE_I64, 8, false); c_lconst(e, 8); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_LIB_VSNPRINTF));
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 10);
        break;
    }
    case H_LIB_PRINTF_RT: {
        /* (J area) -> void: measure, format into a scratch buffer, print. */
        c_lconst(e, 0); c_lconst(e, 0); c_lconst(e, 0);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LIB_SNPRINTF_RT));
        c_local_raw(e, ST_TYPE_I64, 2, true);         /* len */
        c_local_raw(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
        c_invokestatic(e, e_helper(e, H_STACK_ALLOC));
        c_local_raw(e, ST_TYPE_I64, 4, true);         /* buf */
        c_local_raw(e, ST_TYPE_I64, 4, false);
        c_local_raw(e, ST_TYPE_I64, 2, false); c1(e, J_OP_LCONST_1); c1(e, J_OP_LADD);
        c_lconst(e, 0);                               /* format is slot 0 */
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LIB_SNPRINTF_RT));
        c1(e, 0x58);                                  /* pop2 (long result) */
        c_local_raw(e, ST_TYPE_I64, 4, false);
        c_local_raw(e, ST_TYPE_I64, 2, false);
        c_invokestatic(e, e_helper(e, H_LIB_PRINT_BYTES));
        c_local_raw(e, ST_TYPE_I64, 4, false);
        c_invokestatic(e, e_helper(e, H_STACK_RELEASE));
        c_local_raw(e, ST_TYPE_I64, 2, false);        /* printf returns the length */
        c1(e, J_OP_LRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 6);
        break;
    }
    case H_LIB_PRINT_STR: {
        /* (J fmt_off, J fmt_len, J kind, J value) -> void: a %s (kind 2,
         * heap string) or %c (kind 3) conversion with a width, flags or
         * precision, formatted by java.util.Formatter.  The two kinds share
         * the long prefix, so they are emitted as two straight-line tails. */
        c_local_raw(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_iconst(e, 2);
        h_branch(e, J_OP_IF_ICMPNE, 0, 2);
        for (int pass = 0; pass < 2; pass++) {
            if (pass) { h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, s_str_fr, 8, 0, 0); }
            c_getout(e);
            c2(e, J_OP_GETSTATIC,
               cp_fieldref(&e->pool, "java/util/Locale", "ROOT", "Ljava/util/Locale;"));
            c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
            c1(e, J_OP_DUP);
            h_getstatic_heap(e);
            c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
            c_local_raw(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
            c2(e, J_OP_GETSTATIC,
               cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                           "Ljava/nio/charset/Charset;"));
            c2(e, J_OP_INVOKESPECIAL,
               cp_methodref(&e->pool, "java/lang/String", "<init>",
                            "([BIILjava/nio/charset/Charset;)V"));
            c1(e, J_OP_ICONST_1);
            c1(e, 0xBD);                              /* anewarray */
            buf_u2(&e->code, cp_class(&e->pool, "java/lang/Object"));
            c1(e, J_OP_DUP); c1(e, J_OP_ICONST_0);
            if (pass == 0) {
                c_local_raw(e, ST_TYPE_I64, 6, false);
                c_invokestatic(e, e_helper(e, H_LIB_CSTR));
            } else {
                c_local_raw(e, ST_TYPE_I64, 6, false); c1(e, J_OP_L2I);
                c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Integer", "valueOf",
                                               "(I)Ljava/lang/Integer;"));
            }
            c1(e, J_OP_AASTORE);
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/String", "format",
                                           "(Ljava/util/Locale;Ljava/lang/String;"
                                           "[Ljava/lang/Object;)Ljava/lang/String;"));
            c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                            "(Ljava/lang/String;)V"));
            c1(e, J_OP_RETURN);
        }
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 8);
        break;
    }
    case H_LIB_PRINT_INT_FMT: {
        /* (J v, J base, J flags, J width, J prec, J hasPrec, J signed,
         *  J upper) -> void: print the C-formatted integer.  Longs, not ints,
         * because the stack IR only produces I64 constants. */
        c_getout(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        for (uint32_t k = 2; k <= 14; k += 2) {
            c_local_raw(e, ST_TYPE_I64, k, false);
            c1(e, J_OP_L2I);
        }
        c_invokestatic(e, e_helper(e, H_LIB_FMT_INT));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 16);
        break;
    }
    case H_LIB_PRINT_FLOAT: {
        /* (J fmt_off, J fmt_len, J prec, J keep, J round, D value) -> void.
         * String.format through Locale.ROOT, preceded by an exact
         * significant-digit rounding for %g and followed by the C spellings
         * (inf/nan) and the %g trailing-zero trim. */
        static const uint8_t fr[12] = {
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID,
            ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_F64, ST_TYPE_VOID };
        c_local_raw(e, ST_TYPE_I64, 8, false); c1(e, J_OP_L2I);
        h_branch(e, J_OP_IFEQ, 0, 2);
        c_local_raw(e, ST_TYPE_F64, 10, false);
        c_local_raw(e, ST_TYPE_I64, 4, false); c1(e, J_OP_L2I);
        c_invokestatic(e, e_helper(e, H_LIB_ROUND_SIG));
        c_local_raw(e, ST_TYPE_F64, 10, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr, 12, 0, 0);
        c_getout(e);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/util/Locale", "ROOT", "Ljava/util/Locale;"));
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
        c1(e, J_OP_DUP);
        h_getstatic_heap(e);
        c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_L2I);
        c_local_raw(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                       "Ljava/nio/charset/Charset;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/String", "<init>",
                        "([BIILjava/nio/charset/Charset;)V"));
        c1(e, J_OP_ICONST_1);
        c1(e, 0xBD);                                  /* anewarray */
        buf_u2(&e->code, cp_class(&e->pool, "java/lang/Object"));
        c1(e, J_OP_DUP); c1(e, J_OP_ICONST_0);
        c_local_raw(e, ST_TYPE_F64, 10, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "valueOf",
                                       "(D)Ljava/lang/Double;"));
        c1(e, J_OP_AASTORE);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/String", "format",
                                       "(Ljava/util/Locale;Ljava/lang/String;"
                                       "[Ljava/lang/Object;)Ljava/lang/String;"));
        c_local_raw(e, ST_TYPE_I64, 6, false); c1(e, J_OP_L2I);
        c_invokestatic(e, e_helper(e, H_LIB_FMT_FSTR));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 12);
        break;
    }
    case H_LIB_FMT_INT: {
        /* C printf integer conversion with precision:
         * cf_fmt_int(v, base, flags, width, prec, hasPrec, signedMode, upper)
         * flags: 1 '-' 2 '+' 4 ' ' 8 '#' 16 '0'.  Java's Formatter rejects a
         * precision on integers and has no %u, so the digits, the precision
         * zeros, the sign/prefix and the width are composed here.
         * Locals: v 0-1, base 2, flags 3, width 4, prec 5, hasPrec 6,
         * signedMode 7, upper 8, digits 9, sb 10, pad 11, headLen 12,
         * signch 13, prefix 14, i 15, mag 16-17, zeroPad 18. */
        static const uint8_t fr_top[19] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_dig[19] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_REF, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_mid[19] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_REF, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_z[19] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_REF, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32 };
        static const uint8_t fr_full[19] = { ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_REF, ST_TYPE_REF, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I64, ST_TYPE_VOID, ST_TYPE_I32 };
        /* mag = v; if (signedMode && v < 0) mag = -mag */
        c_local_raw(e, ST_TYPE_I64, 0, false); c_local_raw(e, ST_TYPE_I64, 16, true);
        c_local_raw(e, ST_TYPE_I32, 7, false); h_branch(e, J_OP_IFEQ, 1, 2);
        c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 1, 2);
        c_local_raw(e, ST_TYPE_I64, 16, false); c1(e, J_OP_LNEG);
        c_local_raw(e, ST_TYPE_I64, 16, true);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr_top, 19, 0, 0);
        /* digits = Long.toUnsignedString(mag, base) */
        c_local_raw(e, ST_TYPE_I64, 16, false);
        c_local_raw(e, ST_TYPE_I32, 2, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "toUnsignedString",
                                       "(JI)Ljava/lang/String;"));
        c_local_raw(e, ST_TYPE_REF, 9, true);
        /* if (upper) digits = digits.toUpperCase(Locale.ROOT) */
        c_local_raw(e, ST_TYPE_I32, 8, false); h_branch(e, J_OP_IFEQ, 2, 2);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/util/Locale", "ROOT", "Ljava/util/Locale;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "toUpperCase",
                                        "(Ljava/util/Locale;)Ljava/lang/String;"));
        c_local_raw(e, ST_TYPE_REF, 9, true);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr_dig, 19, 0, 0);
        /* if (hasPrec) { (mag==0 && prec==0) ? "" : pad with zeros } */
        c_local_raw(e, ST_TYPE_I32, 6, false); h_branch(e, J_OP_IFEQ, 5, 2);
        c_local_raw(e, ST_TYPE_I64, 16, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 4, 2);
        c_local_raw(e, ST_TYPE_I32, 5, false); h_branch(e, J_OP_IFNE, 4, 2);
        c_ldc(e, cp_string(&e->pool, ""));
        c_local_raw(e, ST_TYPE_REF, 9, true);
        h_branch(e, J_OP_GOTO, 5, 2);
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr_dig, 19, 0, 0);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr_dig, 19, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "length", "()I"));
        c_local_raw(e, ST_TYPE_I32, 5, false);
        h_branch(e, J_OP_IF_ICMPGE, 5, 2);
        c_ldc(e, cp_string(&e->pool, "0"));
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "concat",
                                        "(Ljava/lang/String;)Ljava/lang/String;"));
        c_local_raw(e, ST_TYPE_REF, 9, true);
        h_branch(e, J_OP_GOTO, 3, 2);
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr_dig, 19, 0, 0);
        /* headLen = signch = prefix = pad = i = 0 */
        for (uint32_t k = 11; k <= 15; k++) {
            c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, k, true);
        }
        /* sign character (signed conversions only) */
        c_local_raw(e, ST_TYPE_I32, 7, false); h_branch(e, J_OP_IFEQ, 8, 2);
        c_local_raw(e, ST_TYPE_I64, 0, false); c1(e, J_OP_LCONST_0); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFGE, 6, 2);
        c_iconst(e, '-'); c_local_raw(e, ST_TYPE_I32, 13, true);
        h_branch(e, J_OP_GOTO, 7, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 3, false); c_iconst(e, 2); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 9, 2);
        c_iconst(e, '+'); c_local_raw(e, ST_TYPE_I32, 13, true);
        h_branch(e, J_OP_GOTO, 7, 2);
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 3, false); c_iconst(e, 4); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 7, 2);
        c_iconst(e, ' '); c_local_raw(e, ST_TYPE_I32, 13, true);
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 13, false); h_branch(e, J_OP_IFEQ, 8, 2);
        c1(e, J_OP_ICONST_1); c_local_raw(e, ST_TYPE_I32, 12, true);
        h_label(e, 8); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        /* '#' prefix: 0x/0X for hex, a leading 0 for octal */
        c_local_raw(e, ST_TYPE_I32, 3, false); c_iconst(e, 8); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 20, 2);
        c_local_raw(e, ST_TYPE_I32, 2, false); c_iconst(e, 16);
        h_branch(e, J_OP_IF_ICMPNE, 16, 2);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "length", "()I"));
        h_branch(e, J_OP_IFEQ, 16, 2);
        c_local_raw(e, ST_TYPE_I32, 8, false); h_branch(e, J_OP_IFEQ, 17, 2);
        c_iconst(e, 17); c_local_raw(e, ST_TYPE_I32, 14, true);
        h_branch(e, J_OP_GOTO, 18, 2);
        h_label(e, 17); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_iconst(e, 16); c_local_raw(e, ST_TYPE_I32, 14, true);
        h_label(e, 18); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 12, false); c_iconst(e, 2); c1(e, J_OP_IADD);
        c_local_raw(e, ST_TYPE_I32, 12, true);
        h_branch(e, J_OP_GOTO, 20, 2);
        h_label(e, 16); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 2, false); c_iconst(e, 8);
        h_branch(e, J_OP_IF_ICMPNE, 20, 2);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "length", "()I"));
        h_branch(e, J_OP_IFEQ, 19, 2);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String"); c_iconst(e, 0);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "charAt", "(I)C"));
        c_iconst(e, '0');
        h_branch(e, J_OP_IF_ICMPEQ, 20, 2);
        h_label(e, 19); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        c_iconst(e, 8); c_local_raw(e, ST_TYPE_I32, 14, true);
        c_local_raw(e, ST_TYPE_I32, 12, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD);
        c_local_raw(e, ST_TYPE_I32, 12, true);
        h_label(e, 20); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        /* pad = width - headLen - digits.length(); clamp at 0 */
        c_local_raw(e, ST_TYPE_I32, 4, false);
        c_local_raw(e, ST_TYPE_I32, 12, false); c1(e, J_OP_ISUB);
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "length", "()I"));
        c1(e, J_OP_ISUB);
        c_local_raw(e, ST_TYPE_I32, 11, true);
        c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFGE, 21, 2);
        c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 11, true);
        h_label(e, 21); e_frame_push(e, (uint32_t)e->code.len, fr_mid, 19, 0, 0);
        /* zeroPad = (flags & 16) != 0 && !hasPrec */
        c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 18, true);
        c_local_raw(e, ST_TYPE_I32, 3, false); c_iconst(e, 16); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 22, 2);
        c_local_raw(e, ST_TYPE_I32, 6, false); h_branch(e, J_OP_IFNE, 22, 2);
        c1(e, J_OP_ICONST_1); c_local_raw(e, ST_TYPE_I32, 18, true);
        h_label(e, 22); e_frame_push(e, (uint32_t)e->code.len, fr_z, 19, 0, 0);
        /* sb = new StringBuilder() */
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/lang/StringBuilder"));
        c1(e, J_OP_DUP);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/StringBuilder", "<init>", "()V"));
        c_local_raw(e, ST_TYPE_REF, 10, true);
        /* leading spaces unless left-justified or zero-padded */
        c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFLE, 23, 2);
        c_local_raw(e, ST_TYPE_I32, 3, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFNE, 23, 2);
        c_local_raw(e, ST_TYPE_I32, 18, false); h_branch(e, J_OP_IFNE, 23, 2);
        c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 15, true);
        h_label(e, 24); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 15, false);
        c_local_raw(e, ST_TYPE_I32, 11, false);
        h_branch(e, J_OP_IF_ICMPGE, 23, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder"); c_iconst(e, ' ');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(C)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        c1(e, 0x84); buf_u1(&e->code, 15); buf_u1(&e->code, 1);   /* i++ */
        h_branch(e, J_OP_GOTO, 24, 2);
        h_label(e, 23); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        /* sign character */
        c_local_raw(e, ST_TYPE_I32, 13, false); h_branch(e, J_OP_IFEQ, 25, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder");
        c_local_raw(e, ST_TYPE_I32, 13, false);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(C)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        h_label(e, 25); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        /* 0x / 0X / octal 0 prefix */
        c_local_raw(e, ST_TYPE_I32, 14, false); h_branch(e, J_OP_IFEQ, 29, 2);
        c_local_raw(e, ST_TYPE_I32, 14, false); c_iconst(e, 16);
        h_branch(e, J_OP_IF_ICMPNE, 27, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder");
        c_ldc(e, cp_string(&e->pool, "0x"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        h_branch(e, J_OP_GOTO, 29, 2);
        h_label(e, 27); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 14, false); c_iconst(e, 17);
        h_branch(e, J_OP_IF_ICMPNE, 28, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder");
        c_ldc(e, cp_string(&e->pool, "0X"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        h_branch(e, J_OP_GOTO, 29, 2);
        h_label(e, 28); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder"); c_iconst(e, '0');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(C)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        h_label(e, 29); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        /* zero padding */
        c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFLE, 31, 2);
        c_local_raw(e, ST_TYPE_I32, 3, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFNE, 31, 2);
        c_local_raw(e, ST_TYPE_I32, 18, false); h_branch(e, J_OP_IFEQ, 31, 2);
        c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 15, true);
        h_label(e, 30); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 15, false);
        c_local_raw(e, ST_TYPE_I32, 11, false);
        h_branch(e, J_OP_IF_ICMPGE, 31, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder"); c_iconst(e, '0');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(C)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        c1(e, 0x84); buf_u1(&e->code, 15); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 30, 2);
        h_label(e, 31); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        /* digits */
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder");
        c_local_raw(e, ST_TYPE_REF, 9, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        /* trailing spaces when left-justified */
        c_local_raw(e, ST_TYPE_I32, 11, false); h_branch(e, J_OP_IFLE, 33, 2);
        c_local_raw(e, ST_TYPE_I32, 3, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IAND);
        h_branch(e, J_OP_IFEQ, 33, 2);
        c1(e, J_OP_ICONST_0); c_local_raw(e, ST_TYPE_I32, 15, true);
        h_label(e, 32); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 15, false);
        c_local_raw(e, ST_TYPE_I32, 11, false);
        h_branch(e, J_OP_IF_ICMPGE, 33, 2);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder"); c_iconst(e, ' ');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "append",
                                        "(C)Ljava/lang/StringBuilder;"));
        c1(e, J_OP_POP);
        c1(e, 0x84); buf_u1(&e->code, 15); buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 32, 2);
        h_label(e, 33); e_frame_push(e, (uint32_t)e->code.len, fr_full, 19, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 10, false); c_checkcast(e, "java/lang/StringBuilder");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/StringBuilder", "toString",
                                        "()Ljava/lang/String;"));
        c1(e, J_OP_ARETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 19);
        break;
    }
    case H_LIB_FMT_FSTR: {
        /* cf_fmt_fstr(s, keep) -> String: C spellings for inf/nan, and for
         * %g the trailing-zero removal C's default (%g without '#') does;
         * Java's Formatter always keeps them.  Locals: s 0, keep 1, e 2,
         * dot 3, end 4. */
        static const uint8_t fr_t[5] = {
            ST_TYPE_REF, ST_TYPE_I32, ST_TYPE_VOID, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_e[5] = {
            ST_TYPE_REF, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_full[5] = {
            ST_TYPE_REF, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32, ST_TYPE_I32 };
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_ldc(e, cp_string(&e->pool, "NaN"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "equals",
                                        "(Ljava/lang/Object;)Z"));
        h_branch(e, J_OP_IFEQ, 0, 2);
        c_ldc(e, cp_string(&e->pool, "nan")); c1(e, J_OP_ARETURN);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr_t, 5, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_ldc(e, cp_string(&e->pool, "Infinity"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "equals",
                                        "(Ljava/lang/Object;)Z"));
        h_branch(e, J_OP_IFEQ, 1, 2);
        c_ldc(e, cp_string(&e->pool, "inf")); c1(e, J_OP_ARETURN);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr_t, 5, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_ldc(e, cp_string(&e->pool, "-Infinity"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "equals",
                                        "(Ljava/lang/Object;)Z"));
        h_branch(e, J_OP_IFEQ, 2, 2);
        c_ldc(e, cp_string(&e->pool, "-inf")); c1(e, J_OP_ARETURN);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr_t, 5, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 1, false); h_branch(e, J_OP_IFNE, 9, 2);
        /* e = indexOf('e'); if (e < 0) e = indexOf('E'); if (e < 0) e = len */
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String"); c_iconst(e, 'e');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "indexOf", "(I)I"));
        c_local_raw(e, ST_TYPE_I32, 2, true);
        c_local_raw(e, ST_TYPE_I32, 2, false); h_branch(e, J_OP_IFGE, 3, 2);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String"); c_iconst(e, 'E');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "indexOf", "(I)I"));
        c_local_raw(e, ST_TYPE_I32, 2, true);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr_e, 5, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 2, false); h_branch(e, J_OP_IFGE, 4, 2);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "length", "()I"));
        c_local_raw(e, ST_TYPE_I32, 2, true);
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr_e, 5, 0, 0);
        /* dot = indexOf('.'); no fraction -> unchanged */
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String"); c_iconst(e, '.');
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "indexOf", "(I)I"));
        c_local_raw(e, ST_TYPE_I32, 3, true);
        c_local_raw(e, ST_TYPE_I32, 3, false); h_branch(e, J_OP_IFLT, 9, 2);
        c_local_raw(e, ST_TYPE_I32, 3, false);
        c_local_raw(e, ST_TYPE_I32, 2, false);
        h_branch(e, J_OP_IF_ICMPGE, 9, 2);
        c_local_raw(e, ST_TYPE_I32, 2, false); c_local_raw(e, ST_TYPE_I32, 4, true);
        /* while (end > dot + 1 && s.charAt(end - 1) == '0') end-- */
        h_label(e, 5); e_frame_push(e, (uint32_t)e->code.len, fr_full, 5, 0, 0);
        c_local_raw(e, ST_TYPE_I32, 4, false);
        c_local_raw(e, ST_TYPE_I32, 3, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD);
        h_branch(e, J_OP_IF_ICMPLE, 6, 2);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_local_raw(e, ST_TYPE_I32, 4, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_ISUB);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "charAt", "(I)C"));
        c_iconst(e, '0');
        h_branch(e, J_OP_IF_ICMPNE, 6, 2);
        c1(e, 0x84); buf_u1(&e->code, 4); buf_u1(&e->code, 0xFF);   /* end-- */
        h_branch(e, J_OP_GOTO, 5, 2);
        h_label(e, 6); e_frame_push(e, (uint32_t)e->code.len, fr_full, 5, 0, 0);
        /* if (end == dot + 1) end = dot: drop the decimal point too */
        c_local_raw(e, ST_TYPE_I32, 4, false);
        c_local_raw(e, ST_TYPE_I32, 3, false); c1(e, J_OP_ICONST_1); c1(e, J_OP_IADD);
        h_branch(e, J_OP_IF_ICMPNE, 7, 2);
        c_local_raw(e, ST_TYPE_I32, 3, false); c_local_raw(e, ST_TYPE_I32, 4, true);
        h_label(e, 7); e_frame_push(e, (uint32_t)e->code.len, fr_full, 5, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String"); c1(e, J_OP_ICONST_0);
        c_local_raw(e, ST_TYPE_I32, 4, false);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "substring",
                                        "(II)Ljava/lang/String;"));
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c_local_raw(e, ST_TYPE_I32, 2, false);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "substring",
                                        "(I)Ljava/lang/String;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "concat",
                                        "(Ljava/lang/String;)Ljava/lang/String;"));
        c1(e, J_OP_ARETURN);
        h_label(e, 9); e_frame_push(e, (uint32_t)e->code.len, fr_t, 5, 0, 0);
        c_local_raw(e, ST_TYPE_REF, 0, false); c_checkcast(e, "java/lang/String");
        c1(e, J_OP_ARETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 5);
        break;
    }
    case H_LIB_ROUND_SIG: {
        /* cf_round_sig(v, prec) -> double: round v to `prec` significant
         * decimal digits with C's half-even rule.  Java's Formatter rounds
         * half-up, so %g pre-rounds here and then formats the result.
         * Locals: v 0-1, prec 2. */
        static const uint8_t fr_t[3] = { ST_TYPE_F64, ST_TYPE_VOID, ST_TYPE_VOID };
        static const uint8_t fr_p[3] = { ST_TYPE_F64, ST_TYPE_VOID, ST_TYPE_I32 };
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "isNaN", "(D)Z"));
        h_branch(e, J_OP_IFNE, 3, 2);
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "isInfinite", "(D)Z"));
        h_branch(e, J_OP_IFNE, 3, 2);
        /* BigDecimal loses -0.0's sign; keep it. */
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "doubleToRawLongBits",
                                       "(D)J"));
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 4, 2);
        h_branch(e, J_OP_GOTO, 3, 2);
        h_label(e, 4); e_frame_push(e, (uint32_t)e->code.len, fr_p, 3, 0, 0);
        /* C treats a %g precision of 0 as 1. */
        c_local(e, ST_TYPE_I32, 2, false); h_branch(e, J_OP_IFGT, 0, 2);
        c1(e, J_OP_ICONST_1); c_local(e, ST_TYPE_I32, 2, true);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr_p, 3, 0, 0);
        /* new BigDecimal(v).round(new MathContext(prec, HALF_EVEN)).doubleValue() */
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/math/BigDecimal"));
        c1(e, J_OP_DUP);
        c_local(e, ST_TYPE_F64, 0, false);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/math/BigDecimal", "<init>", "(D)V"));
        c1(e, J_OP_NEW); buf_u2(&e->code, cp_class(&e->pool, "java/math/MathContext"));
        c1(e, J_OP_DUP);
        c_local(e, ST_TYPE_I32, 2, false);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/math/RoundingMode", "HALF_EVEN",
                       "Ljava/math/RoundingMode;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/math/MathContext", "<init>",
                        "(ILjava/math/RoundingMode;)V"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigDecimal", "round",
                                        "(Ljava/math/MathContext;)Ljava/math/BigDecimal;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigDecimal", "doubleValue",
                                        "()D"));
        c1(e, J_OP_DRETURN);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr_t, 3, 0, 0);
        c_local(e, ST_TYPE_F64, 0, false);
        c1(e, J_OP_DRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 3);
        break;
    }
    case H_LIB_FMT_F64: {
        /* BigDecimal loses both the sign of -0.0 and the non-finite values.
         * Locals: v 0-1, prec 2, result 3. */
        static const uint8_t fr_top[4] = {
            ST_TYPE_F64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_VOID };
        static const uint8_t fr_ref[4] = {
            ST_TYPE_F64, ST_TYPE_VOID, ST_TYPE_I32, ST_TYPE_REF };
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "isNaN", "(D)Z"));
        h_branch(e, J_OP_IFEQ, 0, 2);
        c_ldc(e, cp_string(&e->pool, "nan")); c1(e, J_OP_ARETURN);
        h_label(e, 0); e_frame_push(e, (uint32_t)e->code.len, fr_top, 4, 0, 0);
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "isInfinite", "(D)Z"));
        h_branch(e, J_OP_IFEQ, 1, 2);
        c_local(e, ST_TYPE_F64, 0, false); c1(e, J_OP_DCONST_0);
        c1(e, J_OP_DCMPL);
        h_branch(e, J_OP_IFLE, 2, 2);
        c_ldc(e, cp_string(&e->pool, "inf")); c1(e, J_OP_ARETURN);
        h_label(e, 2); e_frame_push(e, (uint32_t)e->code.len, fr_top, 4, 0, 0);
        c_ldc(e, cp_string(&e->pool, "-inf")); c1(e, J_OP_ARETURN);
        h_label(e, 1); e_frame_push(e, (uint32_t)e->code.len, fr_top, 4, 0, 0);
        /* new BigDecimal(v).setScale(prec, HALF_EVEN).toPlainString() */
        c1(e, J_OP_NEW);
        buf_u2(&e->code, cp_class(&e->pool, "java/math/BigDecimal"));
        c1(e, J_OP_DUP);
        c_local(e, ST_TYPE_F64, 0, false);
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/math/BigDecimal", "<init>", "(D)V"));
        c_local(e, ST_TYPE_I32, 2, false);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/math/RoundingMode", "HALF_EVEN",
                       "Ljava/math/RoundingMode;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigDecimal", "setScale",
                                        "(ILjava/math/RoundingMode;)Ljava/math/BigDecimal;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/math/BigDecimal", "toPlainString",
                                        "()Ljava/lang/String;"));
        c_local(e, ST_TYPE_REF, 3, true);
        /* BigDecimal(-0.0) is plain 0: put the sign back. */
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "doubleToRawLongBits",
                                       "(D)J"));
        c_lconst(e, 0x8000000000000000ull); c1(e, J_OP_LCMP);
        h_branch(e, J_OP_IFNE, 3, 2);
        c_ldc(e, cp_string(&e->pool, "-"));
        c_local(e, ST_TYPE_REF, 3, false);
        c_checkcast(e, "java/lang/String");
        c_invokevirtual(e, cp_methodref(&e->pool, "java/lang/String", "concat",
                                        "(Ljava/lang/String;)Ljava/lang/String;"));
        c1(e, J_OP_ARETURN);
        h_label(e, 3); e_frame_push(e, (uint32_t)e->code.len, fr_ref, 4, 0, 0);
        c_local(e, ST_TYPE_REF, 3, false);
        c_checkcast(e, "java/lang/String");
        c1(e, J_OP_ARETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 6, 4);
        break;
    }
    case H_LIB_PRINT_F64_FIX:
        c_getout(e);
        c_local(e, ST_TYPE_F64, 0, false);
        c_local(e, ST_TYPE_I64, 2, false); c1(e, J_OP_L2I);
        c_invokestatic(e, e_helper(e, H_LIB_FMT_F64));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 4);
        break;
    default:  /* sin/cos */
        c_local(e, ST_TYPE_F64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Math",
                                       helper == H_LIB_SIN ? "sin" : "cos", "(D)D"));
        c1(e, J_OP_DRETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 2, 2);
        break;
    }
}

/* --- libc output shim ----------------------------------------------------- *
 *
 * These are the only runtime helpers with loops.  They implement the pieces the
 * lowering cannot express as Java library calls: C-string length, and turning
 * a heap range into a java.lang.String.  Everything else is one call. */
static void c_getout(Emit *e) {
    /* Printf and snprintf share one sink: System.out normally, or the
     * ByteArrayOutputStream a snprintf call installs for its arguments. */
    e->sink_used = true;
    c2(e, J_OP_GETSTATIC, cp_fieldref(&e->pool, "CFProgram", "SINK", "Ljava/io/PrintStream;"));
}

static void c_new_string(Emit *e, uint32_t off_local, uint32_t len_local) {
    c1(e, J_OP_NEW);
    buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
    c1(e, 0x59);                              /* dup */
    h_getstatic_heap(e);
    c_local_raw(e, ST_TYPE_I32, off_local, false);
    c_local_raw(e, ST_TYPE_I32, len_local, false);
    c2(e, J_OP_GETSTATIC,
       cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                   "Ljava/nio/charset/Charset;"));
    c2(e, J_OP_INVOKESPECIAL,
       cp_methodref(&e->pool, "java/lang/String", "<init>",
                    "([BIILjava/nio/charset/Charset;)V"));
}

static void emit_helper_libc(Emit *e, uint32_t helper) {
    e_begin(e);
    switch (helper) {
    case H_LIB_CSTR: {
        /* (J)String: scan for the NUL, then build the String from the heap. */
        static const uint8_t fr[4] = { ST_TYPE_I64, ST_TYPE_VOID,
                                       ST_TYPE_I32, ST_TYPE_I32 };
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c_local_raw(e, ST_TYPE_I32, 2, true);
        c1(e, J_OP_ICONST_0);
        c_local_raw(e, ST_TYPE_I32, 3, true);

        h_label(e, 0);
        e_frame_push(e, (uint32_t)e->code.len, fr, 4, 0, 0);
        h_getstatic_heap(e);
        c_local_raw(e, ST_TYPE_I32, 2, false);
        c_local_raw(e, ST_TYPE_I32, 3, false);
        c1(e, J_OP_IADD);
        c1(e, J_OP_BALOAD);
        h_branch(e, J_OP_IFNE, 1, 2);
        h_branch(e, J_OP_GOTO, 2, 2);

        h_label(e, 1);
        e_frame_push(e, (uint32_t)e->code.len, fr, 4, 0, 0);
        c1(e, 0x84);                          /* iinc 3, 1 */
        buf_u1(&e->code, 3);
        buf_u1(&e->code, 1);
        h_branch(e, J_OP_GOTO, 0, 2);

        h_label(e, 2);
        e_frame_push(e, (uint32_t)e->code.len, fr, 4, 0, 0);
        c_new_string(e, 2, 3);
        c1(e, J_OP_ARETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 8, 4);
        break;
    }
    case H_LIB_PRINT_BYTES: {
        /* (JJ)V: print H[off .. off+len). */
        c_getout(e);
        c1(e, J_OP_NEW);
        buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
        c1(e, 0x59);
        h_getstatic_heap(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c_local_raw(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_L2I);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                       "Ljava/nio/charset/Charset;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/String", "<init>",
                        "([BIILjava/nio/charset/Charset;)V"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 10, 4);
        break;
    }
    case H_LIB_PRINT_CSTR:
    case H_LIB_PUTS: {
        c_getout(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, e_helper(e, H_LIB_CSTR));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream",
                                        helper == H_LIB_PUTS ? "println" : "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 4, 2);
        break;
    }
    case H_LIB_PUTCHAR:
        c_getout(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c1(e, J_OP_I2C);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print", "(C)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 4, 2);
        break;
    case H_LIB_PRINT_I64:
        c_getout(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print", "(J)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 4, 2);
        break;
    case H_LIB_PRINT_U64:
        c_getout(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "toUnsignedString",
                                       "(J)Ljava/lang/String;"));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print",
                                        "(Ljava/lang/String;)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 4, 2);
        break;
    case H_LIB_PRINT_ONE:
    case H_LIB_PRINT_DOUBLE: {
        /* (JJ value-or-double)V: System.out.printf(ROOT, fmt, boxed(value)).
         * Locale.ROOT keeps the C locale's '.' decimal separator (the default
         * locale would print commas on many systems). */
        c_getout(e);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/util/Locale", "ROOT", "Ljava/util/Locale;"));
        c1(e, J_OP_NEW);
        buf_u2(&e->code, cp_class(&e->pool, "java/lang/String"));
        c1(e, 0x59);
        h_getstatic_heap(e);
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c_local_raw(e, ST_TYPE_I64, 2, false);
        c1(e, J_OP_L2I);
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/nio/charset/StandardCharsets", "ISO_8859_1",
                       "Ljava/nio/charset/Charset;"));
        c2(e, J_OP_INVOKESPECIAL,
           cp_methodref(&e->pool, "java/lang/String", "<init>",
                        "([BIILjava/nio/charset/Charset;)V"));
        c1(e, J_OP_ICONST_1);                 /* one boxed argument */
        c2(e, J_OP_ANEWARRAY, cp_class(&e->pool, "java/lang/Object"));
        c1(e, 0x59);                          /* dup */
        c1(e, J_OP_ICONST_0);
        if (helper == H_LIB_PRINT_ONE) {
            c_local_raw(e, ST_TYPE_I64, 4, false);
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Long", "valueOf",
                                           "(J)Ljava/lang/Long;"));
        } else {
            c_local_raw(e, ST_TYPE_F64, 4, false);
            c_invokestatic(e, cp_methodref(&e->pool, "java/lang/Double", "valueOf",
                                           "(D)Ljava/lang/Double;"));
        }
        c1(e, J_OP_AASTORE);
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "printf",
                                        "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/io/PrintStream;"));
        c1(e, J_OP_POP);
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 12, 6);
        break;
    }
    default:  /* H_LIB_EXIT */
        c_local_raw(e, ST_TYPE_I64, 0, false);
        c1(e, J_OP_L2I);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "exit", "(I)V"));
        c1(e, J_OP_RETURN);
        e_flush_method(e, cp_utf8(&e->pool, h_name[helper]),
                       cp_utf8(&e->pool, h_desc[helper]), 0x0002 | 0x0008, 2, 2);
        break;
    }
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

    /* The libc shim's print sink defaults to System.out; snprintf briefly
     * replaces it with a ByteArrayOutputStream. */
    if (e->sink_used) {
        c2(e, J_OP_GETSTATIC,
           cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
        c2(e, J_OP_PUTSTATIC,
           cp_fieldref(&e->pool, "CFProgram", "SINK", "Ljava/io/PrintStream;"));
    }

    /* Address-taken-local frames bump-allocate from the end of the strings;
     * malloc starts 8 MiB higher so the two regions never overlap. */
    if (e->sp_used) {
        c_lconst(e, (uint64_t)(((cf_jvm_string_base() + g_cf.str_used + 7u) & ~7u)));
        c2(e, J_OP_PUTSTATIC, e_sp_field(e));
    }
    if (e->mp_used) {
        c_lconst(e, (uint64_t)(((cf_jvm_string_base() + g_cf.str_used + 7u) & ~7u)) +
                    (uint64_t)(8u << 20));
        c2(e, J_OP_PUTSTATIC, e_mp_field(e));
    }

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
    /* CF_JVM_PLAIN_MAIN=1 makes `main` behave like a C main: run the program
     * and exit with its return value, with no "result=" wrapper.  That is the
     * mode the differential suite uses to compare stdout with clang. */
    bool plain = cf_safe_getenv("CF_JVM_PLAIN_MAIN") != NULL;
    e_begin(e);
    if (g_cf.init_core_id >= 0) {
        uint16_t ref = e->core_method[g_cf.init_core_id];
        if (ref) c_invokestatic(e, ref);
    }
    if (!plain) {
        c2(e, J_OP_GETSTATIC, cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
        c2(e, J_OP_LDC_W, cp_string(&e->pool, "result="));
        c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "print", "(Ljava/lang/String;)V"));
    }
    uint16_t ref = g_cf.main_core_id >= 0 ? e->core_method[g_cf.main_core_id] : 0;
    bool ret_void = g_cf.main_core_id < 0 || cf_core_returns_void(g_cf.main_core_id);
    if (g_cf.main_core_id >= 0) {
        const IPCore *mc = &g_cf.cores[g_cf.main_core_id];
        /* A variadic main has no caller to pack an argument area; a null
         * pointer keeps the signature valid (reading it is undefined). */
        if (mc->is_variadic) c_lconst(e, 0);
        for (uint32_t i = 0; i < mc->num_params; i++) c_lconst(e, 0);
        if (ref) c_invokestatic(e, ref);
    }
    if (plain) {
        if (!ret_void) c1(e, J_OP_L2I);
        else c1(e, J_OP_ICONST_0);
        c_invokestatic(e, cp_methodref(&e->pool, "java/lang/System", "exit", "(I)V"));
        c1(e, J_OP_RETURN);
    } else {
        if (g_cf.main_core_id >= 0) {
            if (!ret_void) c_local(e, ST_TYPE_I64, 1, true);   /* local 0 holds String[] args */
            c2(e, J_OP_GETSTATIC, cp_fieldref(&e->pool, "java/lang/System", "out", "Ljava/io/PrintStream;"));
            if (ret_void) c1(e, J_OP_LCONST_0);
            else c_local(e, ST_TYPE_I64, 1, false);
            c_invokevirtual(e, cp_methodref(&e->pool, "java/io/PrintStream", "println", "(J)V"));
        }
        c1(e, J_OP_RETURN);
    }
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
    st_frames_free(&e->prog);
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
    uint32_t longs = core->num_params + (core->is_variadic ? 1u : 0u);
    for (uint32_t i = 0; i < longs && d + 2 < cap; i++) desc[d++] = 'J';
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
    s_byte_heap = cf_safe_getenv("CF_JVM_BYTE_HEAP") != NULL;
    s_buf_heap = cf_safe_getenv("CF_JVM_BYTEBUF_HEAP") != NULL;
    s_flat_bool = cf_safe_getenv("CF_JVM_FLAT_BOOL") != NULL;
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
    uint64_t emitted[(H_COUNT + 63) / 64] = {0};
    bool progress = true;
    while (progress && e->ok) {
        progress = false;
        for (uint32_t h = 0; h < H_COUNT; h++) {
            if (!(e->helper_used[h / 64] & (1ull << (h % 64))) ||
                (emitted[h / 64] & (1ull << (h % 64)))) continue;
            if (h == H_STACK_ALLOC || h == H_STACK_RELEASE) emit_helper_stack(e, h);
            else if (h >= H_LIB_MEMCPY) emit_helper_libmem(e, h);
            else if (h <= H_LD64) emit_helper_load(e, h);
            else if (h <= H_ST64) emit_helper_store(e, h);
            else if (h <= H_FST64) emit_helper_float(e, h);
            else if (h < H_LIB_CSTR) emit_helper_misc(e, h);
            else emit_helper_libc(e, h);
            emitted[h / 64] |= 1ull << (h % 64);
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
    uint16_t sp_name_idx = 0, sp_desc_idx = 0, mp_name_idx = 0, mp_desc_idx = 0;
    uint16_t fl_name_idx = 0, fl_desc_idx = 0;
    uint16_t sink_name_idx = 0, sink_desc_idx = 0;
    uint16_t baos_name_idx = 0, baos_desc_idx = 0;
    uint16_t sbf_name_idx = 0, sbf_desc_idx = 0, specb_name_idx = 0, specb_desc_idx = 0;
    uint16_t bytes_name_idx = 0, bytes_desc_idx = 0;
    if (e->ok && e->snfmt_used) {
        sbf_name_idx = cp_utf8(&e->pool, "SBF");
        sbf_desc_idx = cp_utf8(&e->pool, "Ljava/lang/StringBuilder;");
        specb_name_idx = cp_utf8(&e->pool, "SPECB");
        specb_desc_idx = cp_utf8(&e->pool, "Ljava/lang/StringBuilder;");
        bytes_name_idx = cp_utf8(&e->pool, "BYTES");
        bytes_desc_idx = cp_utf8(&e->pool, "[B");
    }
    if (e->ok && e->sink_used) {
        sink_name_idx = cp_utf8(&e->pool, "SINK");
        sink_desc_idx = cp_utf8(&e->pool, "Ljava/io/PrintStream;");
    }
    if (e->ok && e->baos_used) {
        baos_name_idx = cp_utf8(&e->pool, "BAOS");
        baos_desc_idx = cp_utf8(&e->pool, "Ljava/io/ByteArrayOutputStream;");
    }
    if (e->ok && e->sp_used) {
        sp_name_idx = cp_utf8(&e->pool, "SP");
        sp_desc_idx = cp_utf8(&e->pool, "J");
    }
    if (e->ok && e->mp_used) {
        mp_name_idx = cp_utf8(&e->pool, "MP");
        mp_desc_idx = cp_utf8(&e->pool, "J");
    }
    if (e->ok && e->fl_used) {
        fl_name_idx = cp_utf8(&e->pool, "FL");
        fl_desc_idx = cp_utf8(&e->pool, "J");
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
        buf_u2(&s_class, 52);
        buf_u2(&s_class, (uint16_t)(e->pool.count + 1));
        buf_bytes(&s_class, e->pool.raw.p, e->pool.raw.len);
        buf_u2(&s_class, 0x0031);            /* public final super */
        buf_u2(&s_class, this_class);
        buf_u2(&s_class, super_class);
        buf_u2(&s_class, 0);                 /* interfaces */
        buf_u2(&s_class, (uint16_t)(1 + (e->buf_used ? 1 : 0) +
                                    (e->sp_used ? 1 : 0) +
                                    (e->mp_used ? 1 : 0) +
                                    (e->fl_used ? 1 : 0) +
                                    (e->sink_used ? 1 : 0) +
                                    (e->baos_used ? 1 : 0) +
                                    (e->snfmt_used ? 3 : 0) + arr_fields));
        buf_u2(&s_class, 0x000A);            /* private static */
        buf_u2(&s_class, heap_name);
        buf_u2(&s_class, heap_desc);
        buf_u2(&s_class, 0);                 /* field attributes */
        if (e->sp_used) {
            buf_u2(&s_class, 0x000A);        /* private static long SP */
            buf_u2(&s_class, sp_name_idx);
            buf_u2(&s_class, sp_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->mp_used) {
            buf_u2(&s_class, 0x000A);        /* private static long MP */
            buf_u2(&s_class, mp_name_idx);
            buf_u2(&s_class, mp_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->fl_used) {
            buf_u2(&s_class, 0x000A);        /* private static long FL */
            buf_u2(&s_class, fl_name_idx);
            buf_u2(&s_class, fl_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->buf_used) {
            buf_u2(&s_class, 0x001A);        /* private static final */
            buf_u2(&s_class, buf_name_idx);
            buf_u2(&s_class, buf_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->sink_used) {
            buf_u2(&s_class, 0x000A);        /* private static PrintStream SINK */
            buf_u2(&s_class, sink_name_idx);
            buf_u2(&s_class, sink_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->baos_used) {
            buf_u2(&s_class, 0x000A);        /* private static BAOS */
            buf_u2(&s_class, baos_name_idx);
            buf_u2(&s_class, baos_desc_idx);
            buf_u2(&s_class, 0);
        }
        if (e->snfmt_used) {
            buf_u2(&s_class, 0x000A); buf_u2(&s_class, sbf_name_idx);
            buf_u2(&s_class, sbf_desc_idx); buf_u2(&s_class, 0);
            buf_u2(&s_class, 0x000A); buf_u2(&s_class, specb_name_idx);
            buf_u2(&s_class, specb_desc_idx); buf_u2(&s_class, 0);
            buf_u2(&s_class, 0x000A); buf_u2(&s_class, bytes_name_idx);
            buf_u2(&s_class, bytes_desc_idx); buf_u2(&s_class, 0);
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

