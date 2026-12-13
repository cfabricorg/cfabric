/* ============================================================================
 * CFabric — Typed Stack IR
 *
 * A target-independent, verifier-checked stack machine: an operand stack over
 * a typed local array with a CFG (labels + branches).  The JVM and WebAssembly
 * both execute this shape, so one lowering serves both, and a portable
 * interpreter can walk the same instruction list.
 *
 * Design rules:
 *   - Locals are first-class.  The operand stack exists for expression
 *     evaluation only; program values live in locals.
 *   - The stack is EMPTY at every label and every branch.  Each netlist node
 *     stores its result into a local, so block boundaries never have live
 *     stack values.  The verifier enforces this, and the JVM emitter relies on
 *     it to compile a label to a fixed bytecode offset.
 *   - Control flow is a CFG, not structured.  Backends that need structure
 *     (wasm) stackify on top.
 *
 * Local indices are JVM slot indices: 32-bit slots are one JVM local, 64-bit
 * values (int64, double) occupy two.  A wasm backend would remap them.
 * ============================================================================ */
#ifndef CF_STACK_IR_H
#define CF_STACK_IR_H

#include "cfabric_ir.h"

/* Operand/local types. */
enum StType {
    ST_TYPE_VOID = 0,
    ST_TYPE_I32,   /* int32, pointers-as-int, boolean 0/1 */
    ST_TYPE_I64,   /* int64, addresses, raw FP bit patterns */
    ST_TYPE_F32,
    ST_TYPE_F64,
    ST_TYPE_REF    /* Java object reference (statics, arrays) */
};

/* Binary operations (ST_BIN). */
enum StBin {
    ST_B_ADD, ST_B_SUB, ST_B_MUL, ST_B_DIV, ST_B_REM,
    ST_B_AND, ST_B_OR, ST_B_XOR, ST_B_SHL, ST_B_ASR, ST_B_LSR,
    ST_B_UDIV, ST_B_UREM, ST_B_SMULH, ST_B_MULHI32
};

/* Unary operations (ST_UN). */
enum StUn {
    ST_U_NEG, ST_U_BITNOT, ST_U_LNOT, ST_U_ABS,
    ST_U_SQRT, ST_U_FLOOR, ST_U_POPCNT, ST_U_CTZ,
    ST_U_FMIN, ST_U_FMAX
};

/* Conversions (ST_CONV): a = (from_type << 8) | to_type. */
enum StConv {
    ST_C_I2L = (ST_TYPE_I32 << 8) | ST_TYPE_I64,
    ST_C_L2I = (ST_TYPE_I64 << 8) | ST_TYPE_I32,
    ST_C_I2D = (ST_TYPE_I32 << 8) | ST_TYPE_F64,
    ST_C_L2D = (ST_TYPE_I64 << 8) | ST_TYPE_F64,
    ST_C_D2I = (ST_TYPE_F64 << 8) | ST_TYPE_I32,
    ST_C_D2L = (ST_TYPE_F64 << 8) | ST_TYPE_I64,
    ST_C_L2F = (ST_TYPE_I64 << 8) | ST_TYPE_F32,
    ST_C_D2F = (ST_TYPE_F64 << 8) | ST_TYPE_F32,
    ST_C_F2D = (ST_TYPE_F32 << 8) | ST_TYPE_F64,
    ST_C_F2I = (ST_TYPE_F32 << 8) | ST_TYPE_I32,
    ST_C_F2L = (ST_TYPE_F32 << 8) | ST_TYPE_I64
};

/* Unsigned and raw-bit conversions need runtime helpers, and their encodings
 * live above the (from << 8 | to) range so they stay distinct from equal
 * signed type pairs (double -> int64 vs. double -> bits). */
enum {
    ST_CONV_UTOF        = 0x1000,  /* uint64 -> f64 */
    ST_CONV_FTOU        = 0x1001,  /* f64 -> uint64 */
    ST_CONV_BITS_FROM_D = 0x2000,  /* f64 -> int64 raw bits */
    ST_CONV_BITS_TO_D   = 0x2001,  /* int64 raw bits -> f64 */
    ST_CONV_BITS_FROM_F = 0x2002,  /* f32 -> int64 raw bits */
    ST_CONV_BITS_TO_F   = 0x2003,  /* int64 raw bits -> f32 */
    ST_CONV_UTOF_F      = 0x1002   /* uint64 -> f32 (single rounding) */
};

enum StOp {
    ST_CONST = 0,  /* b = constant index in the program's table */
    ST_LOAD,       /* a = local, type */
    ST_STORE,      /* a = local, type */
    ST_POP,        /* pop one value of `type` */
    ST_DUP,        /* duplicate top of stack */
    ST_BIN,        /* a = StBin, type; pops 2, pushes 1 */
    ST_UN,         /* a = StUn,  type; pops 1, pushes 1 */
    ST_CONV,       /* a = StConv; pops 1, pushes 1 */
    ST_CMP,        /* a = CC_*, type; pops 2, pushes i32 0/1 */
    ST_FCMP,       /* a = CC_*, type (F32/F64); pops 2, pushes i32 0/1 */
    ST_LABEL,      /* a = label id */
    ST_JMP,        /* a = label id */
    ST_BRZ,        /* a = label id, b = 1 for "branch if nonzero" */
    ST_BRCMP,      /* a = label id, b = CC_*, type; pops 2 */
    ST_CALL,       /* a = core id, b = argument count; pops argc, pushes 1 */
    ST_RET,        /* type; pops 1 */
    ST_RET_VOID,
    ST_MEM_LD,     /* a = MemKind, b = Mem_AUX scale (0..3); pops addr, pushes value */
    ST_MEM_ST,     /* a = MemKind; pops value then addr */
    ST_SHL_IMM,    /* a = count (0..63); pops one i64, pushes one */
    ST_ASR_IMM,
    ST_LSR_IMM,
    ST_ARR_BASE,   /* a = direct-array index; pushes the array reference */
    ST_ARR_LD,     /* b = MemKind; pops i32 index and the reference, pushes value */
    ST_ARR_ST,     /* b = MemKind; pops value, i32 index and the reference */
    ST_FRAME_ADDR, /* b = byte offset into this activation's heap frame */
    ST_CALL_IND,   /* b = argument count; the callee id is below the arguments */
    ST_INVOKE,     /* a = StLib id; pops per helper, pushes nothing */

    /* Variadic definitions.  A variadic core takes a hidden first parameter:
     * a pointer to an area holding every argument in an 8-byte slot.  A call
     * site packs the area; va_start returns a cursor into it. */
    ST_VA_AREA,    /* b = argument count; pops them, fills a fresh area, stores
                    * its base in `va_tmp`, pushes nothing */
    ST_VA_LEAVE,   /* release the area in `va_tmp`; operand stack unchanged */
    ST_VA_BASE,    /* b = byte offset; push this core's va-area cursor */

    /* Computed goto.  A label's address is its dense label id plus one (so it
     * is never null); ST_JMP_IND dispatches over the ids whose address is
     * taken. */
    ST_LABEL_ADDR, /* a = label id; pushes a + 1 */
    ST_JMP_IND,    /* pops an address and jumps to the addressed label */

    ST_ALLOCA      /* pops a size; bumps the frame arena, pushes the address */
};

/* Runtime helpers reference-counted into the emitted class. */
enum StHelper {
    ST_H_UDIV = 0, ST_H_UREM, ST_H_UCMP, ST_H_UL2D, ST_H_D2UL,
    ST_H_HEAP
};

/* M5 libc shim: the primitive an ST_INVOKE instruction calls.  The lowering
 * turns a C library call into a sequence of these, so the classfile only ever
 * contains straight calls to small generated helpers. */
enum StLib {
    ST_LIB_PRINT_BYTES = 0, /* (J heap_off, J len)                     */
    ST_LIB_PRINT_CSTR,      /* (J heap_off) C string, NUL terminated   */
    ST_LIB_PRINT_I64,       /* (J value) signed decimal                */
    ST_LIB_PRINT_U64,       /* (J value) unsigned decimal              */
    ST_LIB_PRINT_ONE,       /* (J fmt_off, J fmt_len, J bits) %d/%x/…  */
    ST_LIB_PRINT_DOUBLE,    /* (J fmt_off, J fmt_len, F64 value)       */
    ST_LIB_PUTCHAR,         /* (J ch)                                  */
    ST_LIB_PUTS,            /* (J heap_off) C string + newline         */
    ST_LIB_EXIT,            /* (J code)                                */
    ST_LIB_MEMCPY,          /* (J dst, J src, J n)                     */
    ST_LIB_MEMSET,          /* (J dst, J val, J n)                     */
    ST_LIB_STRLEN,          /* (J s) -> J                              */
    ST_LIB_STRCMP,          /* (J a, J b) -> J                         */
    ST_LIB_MALLOC,          /* (J n) -> J                              */
    ST_LIB_FREE,            /* (J p)                                   */
    ST_LIB_ATOI,            /* (J s) -> J                              */
    ST_LIB_GETENV,          /* (J name) -> J (0)                       */
    ST_LIB_PRINT_F64_FIX,   /* (D value, J precision) fixed-point %f   */
    ST_LIB_SIN,             /* (D) -> D                                */
    ST_LIB_COS,             /* (D) -> D                                */
    ST_LIB_STRTOL,          /* (J s, J endp, J base) -> J, saturating  */
    ST_LIB_STRTOUL,         /* (J s, J endp, J base) -> J, unsigned    */
    ST_LIB_STRTOD,          /* (J s, J endp) -> D                      */
    ST_LIB_STRTOF,          /* (J s, J endp) -> F                      */
    ST_LIB_MEMCHR,          /* (J s, J ch, J n) -> J address or 0      */
    ST_LIB_STRCSPN,         /* (J s, J reject) -> J                    */
    ST_LIB_STRSPN,          /* (J s, J accept) -> J                    */
    ST_LIB_STRPBRK,         /* (J s, J accept) -> J address or 0       */
    ST_LIB_STRNCAT,         /* (J dst, J src, J n)                     */
    ST_LIB_SN_BEGIN,        /* () install a fresh buffer sink          */
    ST_LIB_SN_END,          /* (J buf, J n) -> J full length           */
    ST_LIB_QSORT,           /* (J base, J n, J size, J cmp)            */
    ST_LIB_VSNPRINTF,       /* (J buf, J n, J fmt, J cursor) -> J len  */
    ST_LIB_PRINT_INT_FMT,   /* (J v, J base, J flags, J width, J prec,
                             *  J hasPrec, J signed, J upper)          */
    ST_LIB_PRINT_FLOAT,     /* (J fmt_off, J fmt_len, J prec, J keep,
                             *  D value): String.format + C fixups     */
    ST_LIB_PRINTF_RT,       /* (J area) -> J length: runtime format     */
    ST_LIB_SNPRINTF_RT,     /* (J dst, J size, J fmt_slot, J area) -> J */
    ST_LIB_PRINT_STR,       /* (J fmt_off, J fmt_len, J kind, J value):
                             *  %s (kind 2) / %c (kind 3) with width       */
    ST_LIB_COUNT
};

uint32_t cf_jvm_stack_type_width(uint8_t type);
/* A call's result is absent for a void callee. */
static inline bool cf_core_returns_void(uint32_t core_id) {
    if (core_id >= g_cf.core_count) return false;
    const CType *rt = &g_cf.cores[core_id].ret_type;
    return rt->base == TY_VOID && rt->ptr_depth == 0;
}

typedef struct {
    uint8_t  op;
    uint8_t  type;
    uint16_t a;
    uint32_t b;
} StIns;

#define ST_MAX_INS       131072u  /* per core; ~4-6 ins per netlist node */
#define ST_MAX_LOCALS    65535u
#define ST_MAX_LABELS    65536u
#define ST_MAX_WIRES     65534u   /* netlist nodes per core */

/* One deduplicated local-type vector used by the JVM StackMapTable. */
typedef struct {
    uint8_t *types;   /* frame_len entries, ST_TYPE_VOID = JVM `top` */
} StFrame;

#define ST_NO_FRAME 0xFFFFu

typedef struct {
    StIns    ins[ST_MAX_INS];
    uint32_t count;

    /* Constant table: raw 64-bit payloads indexed by ST_CONST.b. */
    int64_t  consts[ST_MAX_INS];
    uint32_t const_count;

    /* Verification / emission results. */
    uint16_t max_stack;
    uint16_t max_locals;
    uint16_t num_params;

    /* Netlist label id -> dense per-core label index, and back. */
    int32_t  label_slot[ST_MAX_LABELS];
    uint32_t label_net[ST_MAX_LABELS];
    uint32_t label_count;
    uint8_t  label_seen[ST_MAX_LABELS];

    /* Dense label ids whose address is taken (`&&label`).  ST_JMP_IND has an
     * implicit edge to each of them; `addr_max` is the highest such id + 1,
     * i.e. the top of the dispatch range. */
    uint8_t  label_addr[ST_MAX_LABELS];
    uint16_t addr_max;

    /* Per-local verification state (parallel arrays, JVM slot indexed). */
    uint8_t  local_type[ST_MAX_LOCALS + 1];
    uint8_t  local_written[ST_MAX_LOCALS + 1];

    /* Locals the emitter must zero at method entry: flip-flop slots (read at
     * joins) and cross-block temporaries.  Block-local temps are provably
     * stored before they are loaded. */
    uint8_t  local_init[ST_MAX_LOCALS + 1];

    /* StackMapTable frames (M4).  A frame is a per-slot vector of StType
     * values (`ST_TYPE_VOID` is the JVM `top`).  `frame_for_label` is the
     * joined entry state of a branch target; `frame_at` is the state after an
     * instruction whose operand stack is empty, i.e. a legal split point and
     * the state an internal branch target needs.  Both are deduplicated into
     * the `frames` table. */
    uint16_t frame_at[ST_MAX_INS];
    uint16_t frame_for_label[ST_MAX_LABELS];
    uint16_t frame_entry;      /* params + zero-init: the state after entry */
    StFrame *frames;
    uint32_t frame_count;
    uint32_t frame_cap;

    /* Scratch slots for indirect calls: fn, its arguments, and the result,
     * one 2-slot cell each, reserved above the IR locals. */
    int32_t  ind_scratch;
    uint32_t ind_slots;

    /* One spill cell for the atomic read-modify-write and compare-and-swap
     * lowerings, which need to keep the old value across a store. */
    int32_t  atomic_tmp;

    /* Cell holding the base of the vararg area a variadic call is building
     * (or -1 when the core makes no direct call to a variadic core). */
    int32_t  va_tmp;

    /* Two cells holding an snprintf buffer and size while its format
     * arguments are evaluated (or -1 when the core calls no snprintf). */
    int32_t  sn_tmp;

    /* Stack frame for address-taken locals: a heap region allocated by the
     * emitted prologue and released before every return.  `frame_local` is the
     * JVM local holding its base (or -1 when the core needs no frame). */
    int32_t  frame_local;
    uint32_t frame_bytes;

    /* Code-shaping statistics (materialised by the lowering). */
    uint32_t fused_nodes;
    uint16_t fuse_stack;   /* extra depth a fused chain adds at its user */

    /* Set by the verifier when the program is well formed. */
    bool     verified;
} StProgram;

/* --- Direct Java arrays ----------------------------------------------------
 *
 * A global C array whose every access is a same-width, same-scale indexed
 * access and whose address never escapes can live in a Java primitive array
 * instead of the shadow heap.  That turns each element access into a single
 * `?aload`/`?astore`, which is one opcode in the interpreter and a
 * vectorizable, bounds-check-eliminable access under C2.
 */
#define ST_ARRAY_MAX 256

typedef struct {
    uint32_t global_id;
    uint8_t  mem_kind;   /* element accessor kind (MEM_I32, MEM_F64, ...) */
    uint8_t  elem_size;  /* bytes per element */
    uint32_t count;      /* elements */
} StArray;

void           st_plan_arrays(bool enable);          /* classify every global */
uint32_t       st_array_count(void);
const StArray *st_array_at(uint32_t index);
int32_t        st_array_for_global(uint32_t global_id);   /* index or -1 */

/* Direct-array index for the wire currently known to hold an array base, or
 * -1.  Valid only while a core is being lowered / planned. */
int32_t        st_wire_array(uint32_t wire);
int32_t        st_wire_array_index(uint32_t wire);
int32_t        st_wire_array_offset(uint32_t wire);

/* Lower one netlist core into `p` (which must have been reset).  Returns false
 * and leaves a diagnostic in `err` if the core uses an unsupported op. */
bool st_lower_core(StProgram *p, const IPCore *core, char *err, size_t errlen);

/* Verify stack depth/types and local lifetime.  Returns false with a
 * diagnostic if the program violates the IR invariants.  On success the
 * StackMapTable frame table is filled in as well. */
bool st_verify(StProgram *p, const IPCore *core, char *err, size_t errlen);

/* Operand-stack depth after instruction `i`, as computed by the verifier.  A
 * depth of zero marks a point where a method may be split and where an
 * internal branch target has a locals-only frame. */
uint16_t st_depth_at(uint32_t i);

/* Release the frame table (called by st_reset). */
void st_frames_free(StProgram *p);

static inline void st_reset(StProgram *p) {
    st_frames_free(p);
    p->count = 0;
    p->const_count = 0;
    p->max_stack = 0;
    p->max_locals = 0;
    p->num_params = 0;
    p->label_count = 0;
    p->addr_max = 0;
    p->frame_local = -1;
    p->frame_bytes = 0;
    p->ind_scratch = -1;
    p->ind_slots = 0;
    p->atomic_tmp = -1;
    p->va_tmp = -1;
    p->sn_tmp = -1;
    p->verified = false;
    memset(p->label_slot, -1, sizeof(p->label_slot));
    memset(p->label_seen, 0, sizeof(p->label_seen));
    memset(p->label_addr, 0, sizeof(p->label_addr));
    memset(p->local_type, 0, sizeof(p->local_type));
    memset(p->local_written, 0, sizeof(p->local_written));
    memset(p->local_init, 0, sizeof(p->local_init));
    memset(p->frame_at, 0xFF, sizeof(p->frame_at));
    memset(p->frame_for_label, 0xFF, sizeof(p->frame_for_label));
    p->fused_nodes = 0;
}

#endif /* CF_STACK_IR_H */
