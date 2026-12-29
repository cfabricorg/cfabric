#ifndef CF_RT_CAPS_H
#define CF_RT_CAPS_H

#include "cfabric_ir.h"

/* Runtime capabilities.
 *
 * A capability is a function the compiler synthesizes into the circuit netlist
 * on demand. Source never defines it: the frontend registers the symbol when it
 * sees the name, the catalog supplies the signature, and `cf_rt_cap_emit()`
 * writes the body. Because the body is netlist nodes rather than C text, the
 * same implementation reaches every backend -- native emitters, WebAssembly,
 * the JVM target and the Verilog FSMD emitter -- with no per-target code and no
 * runtime library to link.
 *
 * The namespace is reserved: any identifier beginning with `cfrt_` that is not
 * in this catalog is a compile error, never a lookup failure at run time. */

#define CF_RT_MAX_PARAMS 5

/* How a backend realizes a capability.
 *
 *   RT_INLINE  nodes in the caller (both targets)
 *   RT_CORE    a generated function body, own frame, compiled C (native only).
 *              Native-only by construction, so a capability an HDL kernel can
 *              call must never be given this kind.
 *   RT_LOWERED C source appended to the translation unit before it is parsed,
 *              so the frontend compiles it into ordinary netlist cores: the
 *              same body reaches native and RTL, like INLINE, but written in C
 *              rather than as emitters. Restricted to the HLS-safe subset --
 *              pointer-free, recursion-free, no libc.
 *   RT_PORT    a handshake port set on every caller, plus an HDL module that
 *              the top-level design instantiates once (RTL only; the native
 *              implementation is still a real function)
 *
 * A channel is RT_PORT because waiting on another state machine's ready line is
 * not something the netlist can express.
 */
typedef enum {
    CF_RT_KIND_INLINE = 0,
    CF_RT_KIND_CORE,
    CF_RT_KIND_LOWERED,
    CF_RT_KIND_PORT
} CfRtKind;


typedef enum {
    CF_RT_CAP_NONE = 0,
    CF_RT_CAP_CRC32,      /* reflected CRC-32 over the low byte of `word` */
    CF_RT_CAP_SAT_ADD_I16,/* saturating int16 add, for DSP accumulators */
    CF_RT_CAP_RING_INIT,  /* reset a caller-owned ring buffer */
    CF_RT_CAP_RING_PUSH,  /* append a word, reporting whether it fit */
    CF_RT_CAP_RING_POP,   /* remove a word */
    CF_RT_CAP_RING_COUNT, /* occupancy */
    CF_RT_CAP_POOL_INIT,  /* reset a caller-owned arena */
    CF_RT_CAP_POOL_ALLOC, /* bump-allocate, 0 when exhausted */
    CF_RT_CAP_POOL_USED,  /* bytes handed out */
    CF_RT_CAP_POOL_RESET, /* hand it all back */
    CF_RT_CAP_POOL8_ALLOC, /* 8-byte aligned bounded arena allocation */
    CF_RT_CAP_BLOCK_COPY8, /* copy 64-bit words */
    CF_RT_CAP_BLOCK_FILL8, /* fill 64-bit words */
    CF_RT_CAP_FIFO_INIT,  /* reset a channel */
    CF_RT_CAP_FIFO_PUSH,  /* enqueue one word */
    CF_RT_CAP_FIFO_POP,   /* dequeue one word */
    CF_RT_CAP_FIFO_COUNT, /* occupancy */
    CF_RT_CAP_ACTOR_INIT, /* reset an actor mailbox */
    CF_RT_CAP_ACTOR_SEND, /* nonblocking enqueue */
    CF_RT_CAP_ACTOR_RECV, /* dequeue one message */
    CF_RT_CAP_ACTOR_READY,/* whether the mailbox has a message */
    CF_RT_CAP_MIX32,      /* 32-bit hash combine, the first CORE capability */
    CF_RT_CAP_TS_STRING_RETAIN,  /* TypeScript string reference count */
    CF_RT_CAP_TS_STRING_RELEASE,
    CF_RT_CAP_TS_ANY_EMPTY,      /* boxed undefined / null */
    CF_RT_CAP_TS_ANY_FROM_NUMBER,
    CF_RT_CAP_TS_ANY_FROM_BOOL,
    CF_RT_CAP_TS_ANY_EXPECT_NUMBER,
    CF_RT_CAP_TS_ANY_EXPECT_BOOL,
    CF_RT_CAP_TS_ANY_TRUTHY,
    CF_RT_CAP_TS_ANY_RETAIN,
    CF_RT_CAP_TS_STRING_EQUAL,
    CF_RT_CAP_TS_ANY_ARRAY,
    CF_RT_CAP_TS_ANY_OBJECT,
    CF_RT_CAP_TS_ARRAY_PUSH,
    CF_RT_CAP_TS_ANY_RELEASE,
    CF_RT_CAP_TS_OBJECT_SET,
    CF_RT_CAP_TS_NEW_STRING,
    CF_RT_CAP_TS_JOIN_PARTS,
    CF_RT_CAP_TS_ANY_FROM_STRING,
    CF_RT_CAP_TS_ANY_EXPECT_STRING,
    CF_RT_CAP_TS_BOX_OWNED_STRING,
    CF_RT_CAP_TS_ANY_ADD,
    CF_RT_CAP_TS_ANY_EQUAL,
    CF_RT_CAP_TS_ANY_GET,
    CF_RT_CAP_TS_LOG_PARTS,
    CF_RT_CAP_TS_STRING_LOG,
    CF_RT_CAP_TS_ARRAY_FILTER_BOOLEAN,
    CF_RT_CAP_TS_STRING_INCLUDES,
    CF_RT_CAP_TS_STRING_SLICE,
    CF_RT_CAP_TS_STRING_TRIM,
    CF_RT_CAP_TS_MATH_EXTREME,
    CF_RT_CAP_TS_TYPEOF,
    CF_RT_CAP_TS_NULLISH,
    CF_RT_CAP_TS_ARRAY_JOIN,
    CF_RT_CAP_TS_THROW_ERROR,
    CF_RT_CAP_TS_JSON,
    CF_RT_CAP_TS_FS,
    CF_RT_CAP_TS_BIGINT,
    CF_RT_CAP_LISP_INIT,   /* caller-owned cell heap */
    CF_RT_CAP_LISP_EVAL,   /* read and evaluate one form */
    CF_RT_CAP_LISP_TO_INT, /* decode a fixnum result */
    CF_RT_CAP_LISP_PRINT,  /* format a value into the caller's buffer */
    CF_RT_CAP_LISP_COMPILE, /* CORE: read a form and emit bytecode for the VM */
    CF_RT_CAP_LISP_VM,     /* the evaluator as netlist: bytecode VM */
    CF_RT_CAP_LISP_VM_CAPTURE, /* the same, plus environments (tagged dialect) */
    CF_RT_CAP_LISP_CAPTURES,   /* whether the last compile needs the capture VM */
    CF_RT_CAP_SCHED_NEXT,  /* which actor runs next: round-robin over readiness */
    CF_RT_CAP_ACTOR_NEXT,  /* actor-facing alias of the scheduler decision */
    CF_RT_CAP_GC_INIT,     /* create a tracing GC heap */
    CF_RT_CAP_GC_SET_TRACE,/* install language trace/cleanup hooks */
    CF_RT_CAP_GC_SET_ROOT, /* install language root-scan hook */
    CF_RT_CAP_GC_SET_STRESS,/* collect before every allocation */
    CF_RT_CAP_GC_ALLOC,    /* allocate a traced payload object */
    CF_RT_CAP_GC_MARK,     /* mark a payload object from a hook */
    CF_RT_CAP_GC_COLLECT,  /* run a full collection */
    CF_RT_CAP_GC_SET_THRESHOLD, /* set collection byte threshold */
    CF_RT_CAP_GC_DESTROY,  /* destroy heap and free all allocations */
    CF_RT_CAP_FIBER_CREATE,/* create a fiber over an owned stack/context */
    CF_RT_CAP_FIBER_RESUME,/* switch into a fiber */
    CF_RT_CAP_FIBER_YIELD, /* switch back to the resumer */
    CF_RT_CAP_FIBER_SWITCH,/* symmetric switch to a fiber (or main) */
    CF_RT_CAP_FIBER_SWITCH_FN,/* return direct fast-switch function pointer */
    CF_RT_CAP_FIBER_DONE,  /* whether a fiber has completed */
    CF_RT_CAP_FIBER_FREE,  /* release a fiber's stack/context */
    CF_RT_CAP_WREN_BIND,   /* bind Wren auxiliary runtime hook table */
    CF_RT_CAP_WREN_SEQ_TO_LIST,
    CF_RT_CAP_WREN_SEQ_EACH,
    CF_RT_CAP_WREN_SEQ_ALL,
    CF_RT_CAP_WREN_SEQ_ANY,
    CF_RT_CAP_WREN_SEQ_COUNT_ALL,
    CF_RT_CAP_WREN_SEQ_COUNT_FN,
    CF_RT_CAP_WREN_SEQ_CONTAINS,
    CF_RT_CAP_WREN_SEQ_REDUCE1,
    CF_RT_CAP_WREN_SEQ_REDUCE2,
    CF_RT_CAP_WREN_SEQ_JOIN,
    CF_RT_CAP_WREN_STR_SPLIT,
    CF_RT_CAP_WREN_STR_REPLACE,
    CF_RT_CAP_WREN_STR_TRIM,
    CF_RT_CAP_WREN_LIST_SORT,
    CF_RT_CAP_MAP_CREATE,  /* create an insertion-ordered byte-cell map */
    CF_RT_CAP_MAP_FREE,    /* free an ordered map */
    CF_RT_CAP_MAP_GET,     /* look up a key */
    CF_RT_CAP_MAP_SET,     /* insert/update a key */
    CF_RT_CAP_MAP_COUNT,   /* number of entries */
    CF_RT_CAP_MAP_KEY_AT,  /* key pointer by insertion index */
    CF_RT_CAP_MAP_VAL_AT,  /* value pointer by insertion index */
    CF_RT_CAP_UTF8_COUNT,  /* UTF-8 code-point count */
    CF_RT_CAP_UTF8_DECODE_LEN, /* UTF-8 byte sequence length */
    CF_RT_CAP_UTF8_DECODE, /* decode one UTF-8 code point */
    CF_RT_CAP_UTF8_ENCODE_LEN, /* encoded UTF-8 byte length */
    CF_RT_CAP_UTF8_ENCODE, /* encode one UTF-8 code point */
    CF_RT_CAP_UTF8_CP_TO_BYTE, /* code-point index to byte offset */
    CF_RT_CAP_STR_HASH,    /* stable string hash */
    CF_RT_CAP_STR_FIND,    /* byte-substring search from offset */
    CF_RT_CAP_STR_CONTAINS,/* byte-substring search */
    CF_RT_CAP_IC_GET,      /* monomorphic inline-cache lookup/resolve */
    CF_RT_CAP_IC_CLEAR,    /* invalidate an inline-cache entry */
    CF_RT_CAP_EXC_CREATE,  /* create a reusable exception frame stack */
    CF_RT_CAP_EXC_FREE,
    CF_RT_CAP_EXC_SET_HOOKS,
    CF_RT_CAP_EXC_PUSH,
    CF_RT_CAP_EXC_POP,
    CF_RT_CAP_EXC_THROW,
    CF_RT_CAP_EXC_CURRENT_TAG,
    CF_RT_CAP_EXC_CURRENT_PAYLOAD,
    CF_RT_CAP_EXC_CLEAR,
    CF_RT_CAP_VEC_CREATE,  /* create a reusable dynamic 64-bit value vector */
    CF_RT_CAP_VEC_FREE,
    CF_RT_CAP_VEC_LEN,
    CF_RT_CAP_VEC_GET,
    CF_RT_CAP_VEC_SET,
    CF_RT_CAP_VEC_PUSH,
    CF_RT_CAP_VEC_POP,
    CF_RT_CAP_VEC_CLEAR,
    CF_RT_CAP_VEC_REVERSE,
    CF_RT_CAP_VEC_EXTEND,
    CF_RT_CAP_VEC_SLICE,
    CF_RT_CAP_INTERN_CREATE, /* create a reusable string interning table */
    CF_RT_CAP_INTERN_FREE,
    CF_RT_CAP_INTERN_GET,
    CF_RT_CAP_CELL_NEW,      /* reusable closure cell box */
    CF_RT_CAP_CELL_GET,
    CF_RT_CAP_CELL_SET,
    CF_RT_CAP_CLOSURE_NEW,   /* reusable closure (fn + cells) */
    CF_RT_CAP_CLOSURE_SET_CELL,
    CF_RT_CAP_CLOSURE_GET_CELL,
    CF_RT_CAP_CLOSURE_FN,
    CF_RT_CAP_CLASS_NEW,     /* reusable class descriptor with single inheritance */
    CF_RT_CAP_CLASS_SET_ATTR,
    CF_RT_CAP_CLASS_GET_ATTR,
    CF_RT_CAP_CLASS_BASE,
    CF_RT_CAP_OBJ_NEW,       /* reusable object instance */
    CF_RT_CAP_OBJ_CLASS,
    CF_RT_CAP_OBJ_ISINSTANCE,
    CF_RT_CAP_OBJ_SET_ATTR,
    CF_RT_CAP_OBJ_GET_ATTR,
    CF_RT_CAP_DICT_NEW,      /* reusable insertion-ordered int/str dict */
    CF_RT_CAP_DICT_LEN,
    CF_RT_CAP_DICT_SET,
    CF_RT_CAP_DICT_GET,
    CF_RT_CAP_DICT_HAS,
    CF_RT_CAP_DICT_KEY_AT,
    CF_RT_CAP_DICT_VAL_AT,
    CF_RT_CAP_SO_LEN,        /* reusable heap string ops */
    CF_RT_CAP_SO_EQ,
    CF_RT_CAP_SO_CONCAT,
    CF_RT_CAP_SO_REPEAT,
    CF_RT_CAP_SO_UPPER,
    CF_RT_CAP_SO_LOWER,
    CF_RT_CAP_SO_STRIP,
    CF_RT_CAP_SO_SLICE,
    CF_RT_CAP_SO_STARTSWITH,
    CF_RT_CAP_SO_ENDSWITH,
    CF_RT_CAP_SO_FIND,
    CF_RT_CAP_SO_REPLACE,
    CF_RT_CAP_SO_FROM_I64,
    CF_RT_CAP_SO_CHR,
    CF_RT_CAP_SO_ORD,
    CF_RT_CAP_BIGINT_OP,
    CF_RT_CAP_BIGINT_PARSE,
    CF_RT_CAP_BIGINT_TEXT,
    CF_RT_CAP_BIGINT_FLOAT,
    CF_RT_CAP_BIGINT_FROM_FLOAT,
    CF_RT_CAP_BIGINT_COMPARE_FLOAT,
    CF_RT_CAP_BIGINT_RATIO,
    CF_RT_CAP_BIGINT_BOX_FLOAT,
    CF_RT_CAP_BIGINT_EPOCH,
    CF_RT_CAP_BIGINT_TRACK,
    CF_RT_CAP_BIGINT_DUE,
    CF_RT_CAP_BIGINT_MARK,
    CF_RT_CAP_BIGINT_SWEEP,
    CF_RT_CAP_BIGINT_CLEAR,
    CF_RT_CAP_RNG_SEED,      /* reusable xoshiro256** PRNG */
    CF_RT_CAP_RNG_NEXT_U64,
    CF_RT_CAP_RNG_RANDINT,
    CF_RT_CAP_RNG_UNIFORM01,
    CF_RT_CAP_HEX_ENCODE,    /* reusable hex & SHA-256 */
    CF_RT_CAP_SHA256_HEX,
    CF_RT_CAP_RE_MATCH,      /* reusable compact regex matcher */
    CF_RT_CAP_RE_SEARCH,
    CF_RT_CAP_RE_TEST,
    CF_RT_CAP_JSON_QUOTE,    /* reusable JSON helpers */
    CF_RT_CAP_JSON_GET_STR,
    CF_RT_CAP_JSON_GET_I64,
    CF_RT_CAP_CLASS_NEW_MULTI,
    CF_RT_CAP_CLASS_NAME,
    CF_RT_CAP_CLASS_ISSUBCLASS,
    CF_RT_CAP_OBJ_HAS_ATTR,
    CF_RT_CAP_OBJ_DEL_ATTR,
    CF_RT_CAP_DYN_BOX,
    CF_RT_CAP_DYN_KIND,
    CF_RT_CAP_DYN_UNBOX,
    CF_RT_CAP_DICT_DEL,
    CF_RT_CAP_DICT_POP,
    CF_RT_CAP_DICT_UPDATE,
    CF_RT_CAP_DICT_SETDEFAULT,
    CF_RT_CAP_ASYNC_SPAWN,
    CF_RT_CAP_ASYNC_RUN,
    CF_RT_CAP_ASYNC_AWAIT,
    CF_RT_CAP_ASYNC_YIELD_NOW,
    CF_RT_CAP_ASYNC_DONE,
    CF_RT_CAP_ASYNC_RESULT,
#ifndef CF_RT_HTTP
#define CF_RT_HTTP 1
#endif
#if CF_RT_HTTP
    CF_RT_CAP_HTTP_APP_NEW,
    CF_RT_CAP_HTTP_ROUTE,
    CF_RT_CAP_HTTP_ROUTE_MATCH,
    CF_RT_CAP_HTTP_QUERY_GET,
    CF_RT_CAP_HTTP_DISPATCH,
    CF_RT_CAP_HTTP_SERVE,
#endif
    CF_RT_CAP_BUF_NEW,     /* allocate a growable element/byte buffer */
    CF_RT_CAP_BUF_FREE,    /* free a growable buffer */
    CF_RT_CAP_BUF_LEN,     /* element count */
    CF_RT_CAP_BUF_CAP,     /* allocated capacity */
    CF_RT_CAP_BUF_DATA,    /* raw backing pointer */
    CF_RT_CAP_BUF_CLEAR,   /* reset length to zero */
    CF_RT_CAP_BUF_PUSH,    /* append one element by pointer */
    CF_RT_CAP_BUF_POP,     /* pop one element into optional output pointer */
    CF_RT_CAP_BUF_GET,     /* pointer to element at index, or NULL */
    CF_RT_CAP_BUF_PUSH_BYTES, /* append raw bytes (elem_size == 1) */
    CF_RT_CAP_BUF_MAP_NEW,     /* allocate a byte-keyed hash map */
    CF_RT_CAP_BUF_MAP_INSERT,  /* insert/replace, reports replaced */
    CF_RT_CAP_BUF_MAP_GET,     /* value pointer by key or NULL */
    CF_RT_CAP_BUF_MAP_REMOVE,  /* remove by key into optional out */
    CF_RT_CAP_BUF_MAP_LEN,     /* entry count */
    CF_RT_CAP_BUF_MAP_KEY_AT,  /* key pointer/length by ordinal */
    CF_RT_CAP_BUF_MAP_VAL_AT,  /* value pointer by ordinal */
    CF_RT_CAP_BUF_MAP_CLEAR,   /* drop all entries */
    CF_RT_CAP_OMAP_U64_CREATE, /* ordered u64->u64 map convenience constructor */
    CF_RT_CAP_Q_ALLOC,         /* statevector simulator: allocate n qubits */
    CF_RT_CAP_Q_FREE,          /* release a simulator handle */
    CF_RT_CAP_Q_GATE1,         /* single-qubit gate by code (+ angle) */
    CF_RT_CAP_Q_U3,            /* arbitrary single-qubit U3(theta, phi, lambda) */
    CF_RT_CAP_Q_GATE2,         /* two-qubit gate by code (+ angle) */
    CF_RT_CAP_Q_GATE3,         /* three-qubit gate by code */
    CF_RT_CAP_Q_CGATE,         /* controlled 1-qubit gate on a mask of qubits */
    CF_RT_CAP_Q_PHASE_MASK,    /* phase on the subspace where mask bits are 1 */
    CF_RT_CAP_Q_MEASURE,       /* sample one qubit, collapse and renormalize */
    CF_RT_CAP_Q_RESET,         /* measure and flip to |0> */
    CF_RT_CAP_Q_PROB,          /* P(qubit == 1) without collapse */
    CF_RT_CAP_Q_RE,            /* real part of amplitude at basis index */
    CF_RT_CAP_Q_IM,            /* imaginary part of amplitude at basis index */
    CF_RT_CAP_Q_SAMPLE,        /* sample every qubit in a mask, collapse */
    CF_RT_CAP_Q_BITFLIP,       /* stochastic bit-flip channel on one qubit */
    CF_RT_CAP_Q_PHASEFLIP,     /* stochastic phase-flip channel */
    CF_RT_CAP_Q_DEPOLARIZE,    /* stochastic 1-qubit depolarizing channel */
    CF_RT_CAP_Q_SEED,          /* seed the simulator's measurement RNG */
    CF_RT_CAP_DM_ALLOC,        /* density-matrix simulator: allocate n qubits */
    CF_RT_CAP_DM_FREE,         /* release a density-matrix handle */
    CF_RT_CAP_DM_GATE1,        /* 1-qubit gate by code */
    CF_RT_CAP_DM_U3,           /* arbitrary 1-qubit U3(theta, phi, lambda) */
    CF_RT_CAP_DM_GATE2,        /* 2-qubit gate by code */
    CF_RT_CAP_DM_BITFLIP,      /* exact bit-flip channel */
    CF_RT_CAP_DM_PHASEFLIP,    /* exact phase-flip channel */
    CF_RT_CAP_DM_DEPOLARIZE,   /* exact 1-qubit depolarizing channel */
    CF_RT_CAP_DM_PROB,         /* P(qubit == 1) from the diagonal */
    CF_RT_CAP_DM_PROB_INDEX,   /* diagonal population of a basis state */
    CF_RT_CAP_DM_PURITY,       /* Tr(rho^2) */
    CF_RT_CAP_DM_SEED,         /* seed the density-matrix measurement RNG */
    CF_RT_CAP_DM_CGATE,        /* controlled 1-qubit gate on the density matrix */
    CF_RT_CAP_DM_PHASE_MASK,   /* masked phase unitary on the density matrix */
    CF_RT_CAP_DM_GATE3,        /* 3-qubit gate (CCX, CSWAP) */
    CF_RT_CAP_DM_RESET,        /* trace out and re-prepare |0> */
    CF_RT_CAP_DM_AMPLITUDE_DAMP, /* amplitude-damping channel */
    CF_RT_CAP_DM_MEASURE,      /* projective Z measurement, sample and collapse */
    CF_RT_CAP_DM_RE,           /* real part of rho[i][j] */
    CF_RT_CAP_DM_IM,           /* imaginary part of rho[i][j] */
    CF_RT_CAP_DM_LINEAR_ENTROPY, /* 1 - Tr(rho^2) */
    CF_RT_CAP_ST_ALLOC,        /* stabilizer simulator: allocate n Clifford qubits (<=1024) */
    CF_RT_CAP_ST_FREE,         /* release a stabilizer handle */
    CF_RT_CAP_ST_SEED,         /* seed the stabilizer measurement RNG */
    CF_RT_CAP_ST_GATE1,        /* Clifford 1-qubit gate by code (H X Y Z S SDG) */
    CF_RT_CAP_ST_GATE2,        /* Clifford 2-qubit gate by code (CX CZ SWAP CY) */
    CF_RT_CAP_ST_MEASURE,      /* measure qubit in Z/X/Y basis, collapse */
    CF_RT_CAP_ST_PROB,         /* P(qubit == 1): 0, 1/2 or 1 */
    CF_RT_CAP_ST_CLONE,        /* copy a stabilizer handle */
    CF_RT_CAP_ST_RESET,        /* measure Z and flip back to |0> */
    CF_RT_CAP_ST_SAMPLE,       /* non-destructive sampling of qubits 0..62 */
    CF_RT_CAP_ST_EXPECT,       /* Pauli expectation on qubits 0..63 */

    CF_RT_CAP_BUF_MAP_SET_ORDER, /* select deterministic key ordering for maps */
    CF_RT_CAP_COUNT
} CfRtCap;

/* The exact identifier a program calls, e.g. "cfrt_crc32". */
const char *cf_rt_cap_name(CfRtCap cap);

/* Exact identifier match. Returns CF_RT_CAP_NONE when `name` is not a
 * capability (the caller decides whether that is an error). */
CfRtCap cf_rt_cap_lookup(CfStr name);

/* The ABI the catalog promises. Fills `ret`, `params` and `nparams`. */
bool cf_rt_cap_signature(CfRtCap cap, CType *ret, CType *params, uint8_t *nparams);

/* Emit the body into `core`, whose parameter slots 0..num_params-1 already
 * exist and whose start_node is `g_cf.node_count`. Leaves the core ended with
 * OP_RET. */
void cf_rt_cap_emit(IPCore *core, CfRtCap cap);

/* One line per capability, in catalog order: "name(type, ...) -> type". */
void cf_rt_cap_list(FILE *out);

/* The C source of a CF_RT_KIND_CORE capability, or NULL for any other kind.
 * The catalog owns the text; the caller compiles it, never edits it. */
const char *cf_rt_cap_source(CfRtCap cap);

/* How the capability is realized, and whether that needs a channel module. */
CfRtKind cf_rt_cap_kind(CfRtCap cap);

/* Capabilities that must stay as a call so their body is emitted once and
 * shared by every call site (bulk memory helpers). */
bool cf_rt_cap_keep_call(CfRtCap cap);

/* Which runtime a capability belongs to. CF_RT_GROUP_C is the catalog a C
 * program addresses by name; CF_RT_GROUP_TS is the TypeScript runtime, whose
 * helpers a TS program calls by their own names, so the unit is selected by
 * language rather than by a token in the source. */
enum { CF_RT_GROUP_C = 0, CF_RT_GROUP_TS = 1, CF_RT_GROUP_LISP = 2,
       CF_RT_GROUP_GC = 3, CF_RT_GROUP_FIBER = 4, CF_RT_GROUP_MAP = 5,
       CF_RT_GROUP_STR = 6, CF_RT_GROUP_IC = 7, CF_RT_GROUP_WREN = 8,
       CF_RT_GROUP_EXC = 9, CF_RT_GROUP_VEC = 10, CF_RT_GROUP_INTERN = 11,
       CF_RT_GROUP_OBJ = 12, CF_RT_GROUP_STROPS = 13, CF_RT_GROUP_RNG = 14,
       CF_RT_GROUP_HASH = 15, CF_RT_GROUP_RE = 16, CF_RT_GROUP_JSON = 17,
       CF_RT_GROUP_ASYNC = 18, CF_RT_GROUP_BIGINT = 19,
#if CF_RT_HTTP
       CF_RT_GROUP_HTTP = 20,
       CF_RT_GROUP_BUF = 21,
       CF_RT_GROUP_Q = 22,
       CF_RT_GROUP_QDM = 23,
       CF_RT_GROUP_STAB = 24,
       CF_RT_GROUP_COUNT = 25 };
#else
       CF_RT_GROUP_BUF = 20,
       CF_RT_GROUP_Q = 21,
       CF_RT_GROUP_QDM = 22,
       CF_RT_GROUP_STAB = 23,
       CF_RT_GROUP_COUNT = 24 };
#endif

/* The C symbol a CORE capability's unit defines. Equals the capability name
 * unless the runtime already owns the symbol (the TypeScript runtime's helpers
 * are `__cf_ts_*`). NULL for any other kind. */
const char *cf_rt_cap_symbol(CfRtCap cap);

int cf_rt_cap_group(CfRtCap cap);

/* Declarations every capability in a group needs (a shared type, a libc
 * prototype), or NULL when the group's capabilities are self-contained. It is
 * appended to a unit once, before the first capability of that group. */
const char *cf_rt_cap_group_prelude(int group);

#endif
