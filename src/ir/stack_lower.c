/* ============================================================================
 * CFabric — Netlist -> typed stack IR lowering
 *
 * One netlist core becomes one StProgram.
 *
 * Milestone 2 code shaping:
 *
 *   1. Single-use, side-effect-free nodes in the same basic block are FUSED
 *      into their user: the tree is evaluated in postorder and only its root
 *      is stored to a local.  This removes the `store; load` pair around
 *      every expression (a large win for the interpreter and C1, which is
 *      where bytecode shape still costs).
 *   2. Only materialized values get a JVM local.  Local slots are recycled
 *      within a basic block after their last use (per-type free lists, so a
 *      slot never changes JVM type), and cross-block values keep their slot
 *      for the whole method.
 *   3. Block-local temps are provably defined before use, so they are not
 *      zero-initialised; flip-flop slots and cross-block temps are, because
 *      the JVM verifier requires definite assignment at every merge.
 *
 * Local layout (JVM slot numbering):
 *   0 .. 2*num_locals-1   flip-flop slots; parameters are the first
 *                         num_params slots (the frontend already places them
 *                         there), each a 64-bit local pair
 *   first_temp ..         recycled wire temporaries
 * ============================================================================ */
#include "stack_ir.h"
#include "policy.h"

#include <stdlib.h>

#define ST_ARG_MAX      128
#define ST_FUSE_DEPTH   16    /* max fused expression height */
#define ST_FUSE_SLACK   (ST_FUSE_DEPTH + 4)  /* emitted stack above the IR model */
#define ST_FUSE_SCAN    64    /* max distance for the flop write barrier */
#define ST_ACTIVE_MAX   1024  /* simultaneously live temporaries */
#define MAX_WIRES_PROV  ST_MAX_WIRES

/* --- Direct-array plan ---------------------------------------------------- */

static StArray  s_arr[ST_ARRAY_MAX];
static uint32_t s_arr_count;
static bool     s_arr_disq[ST_ARRAY_MAX];

/* Sorted (data offset -> global id) table for GLOB_ADDR decoding. */
struct StOffEnt { uint32_t off; int32_t global; };
static struct StOffEnt s_offtab[MAX_GLOBALS];
static uint32_t s_offtab_count;

/* Provenance of the wire / flip-flop slot currently being analysed: the direct
 * array it points into (or -1). */
static int32_t s_prov[MAX_WIRES_PROV];      /* array index, or -1 */
static int32_t s_prov_off[MAX_WIRES_PROV];  /* constant byte offset into it */
static int32_t s_prov_idx[MAX_WIRES_PROV];  /* wire holding the element index, or -1 */
static int32_t s_slot_prov[MAX_LOCALS];
static int32_t s_slot_prov_off[MAX_LOCALS];
static int32_t s_slot_prov_idx[MAX_LOCALS];

/* Per-wire analysis, indexed by (wire - start_node). */
static uint16_t s_use[ST_MAX_WIRES];
static uint32_t s_user[ST_MAX_WIRES];
static uint32_t s_root[ST_MAX_WIRES];    /* materialized ancestor */
static uint32_t s_efflast[ST_MAX_WIRES]; /* last position the value is read */
static uint16_t s_block[ST_MAX_WIRES];
static uint16_t s_depth[ST_MAX_WIRES];
static uint16_t s_local[ST_MAX_WIRES];
static uint8_t  s_mat[ST_MAX_WIRES];

/* Per-type free lists of recycled temporary slots.  Slots are numbered from a
 * single counter so two kinds can never collide, and every slot keeps one JVM
 * type for the whole method. */
enum { TK_I64 = 0, TK_F64, TK_F32, TK_I32, TK_COUNT };
static uint16_t s_free[TK_COUNT][ST_ACTIVE_MAX];
static uint32_t s_nfree[TK_COUNT];
static uint16_t s_next_temp;

typedef struct {
    uint16_t temp;
    uint8_t  kind;
    uint32_t last;
    bool     shared;     /* last use is in another block: never recycled */
} ActiveTemp;
static ActiveTemp s_active[ST_ACTIVE_MAX];
static uint32_t s_nactive;

typedef struct {
    StProgram    *p;
    const IPCore *core;
    uint32_t      start_node;
    uint32_t      end_node;
    uint32_t      nw;
    uint32_t      slot_count;
    uint32_t      first_temp;
    uint32_t      max_temp;
    uint16_t      arg_wire[ST_ARG_MAX];
    uint8_t       arg_type[ST_ARG_MAX];
    uint32_t      nargs;
    uint32_t      tail_label;     /* entry point after the parameter prologue */
    uint32_t      node_index;
    uint32_t      fused;
    uint32_t      sn_depth;       /* >0 while formatting a snprintf call */
    char         *err;
    size_t        errlen;
    bool          failed;
} Lower;

/* Strings live immediately after the data arena in the shadow heap. */
static uint32_t st_string_base(void) {
    return (g_cf.data_used + 15u) & ~15u;
}
uint32_t cf_jvm_string_base(void) { return st_string_base(); }
static bool s_uses_frame;
static bool s_uses_malloc;
uint32_t cf_jvm_heap_bytes(void) {
    /* 8 MiB of C-stack frames and 8 MiB of malloc, allocated lazily so a
     * program that uses neither keeps the small heap. */
    return st_string_base() + g_cf.str_used + 65536u +
           ((s_uses_frame || s_uses_malloc) ? (16u << 20) : 0u);
}

static uint8_t st_kind_size(uint8_t kind) { return cf_mem_width(kind); }

static uint8_t st_type_mem_kind(uint16_t base) {
    switch (base) {
    case TY_BOOL: case TY_I8:  return MEM_I8;
    case TY_U8:                return MEM_U8;
    case TY_I16:               return MEM_I16;
    case TY_U16:               return MEM_U16;
    case TY_I32:               return MEM_I32;
    case TY_U32:               return MEM_U32;
    case TY_I64: case TY_U64:  return MEM_I64;
    case TY_F32:               return MEM_F32;
    case TY_F64:               return MEM_F64;
    default:                   return 0xFF;
    }
}

/* The global whose storage contains `off`, and how far into it (used for the
 * GLOB_ADDR immediates an aggregate initializer produces: base + k). */
static int32_t st_global_containing(uint32_t off, int32_t *delta) {
    uint32_t lo = 0, hi = s_offtab_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (s_offtab[mid].off <= off) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return -1;
    const struct StOffEnt *e = &s_offtab[lo - 1];
    if (e->global < 0) return -1;
    const GlobalVar *gv = &g_cf.globals[e->global];
    if ((uint64_t)off < gv->data_off || (uint64_t)off >= gv->data_off + gv->byte_size)
        return -1;
    *delta = (int32_t)(off - gv->data_off);
    return e->global;
}

static int32_t st_global_at_offset(uint32_t off) {
    uint32_t lo = 0, hi = s_offtab_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (s_offtab[mid].off < off) lo = mid + 1;
        else hi = mid;
    }
    if (lo < s_offtab_count && s_offtab[lo].off == off) return s_offtab[lo].global;
    return -1;
}

int32_t st_array_for_global(uint32_t global_id) {
    for (uint32_t i = 0; i < s_arr_count; i++)
        if (s_arr[i].global_id == global_id) return (int32_t)i;
    return -1;
}

uint32_t st_array_count(void) { return s_arr_count; }

const StArray *st_array_at(uint32_t index) {
    return index < s_arr_count ? &s_arr[index] : NULL;
}

int32_t st_wire_array(uint32_t wire) {
    if (wire >= ST_MAX_WIRES) return -1;
    return s_prov[wire];
}

/* Element index wire carried by an array-derived address, or WIRE_NONE. */
int32_t st_wire_array_index(uint32_t wire) {
    if (wire >= ST_MAX_WIRES) return -1;
    return s_prov_idx[wire];
}

/* Constant byte offset carried by an array-derived address. */
int32_t st_wire_array_offset(uint32_t wire) {
    if (wire >= ST_MAX_WIRES) return 0;
    return s_prov_off[wire];
}

/* --- Provenance ------------------------------------------------------------
 * Which wires/slots hold the base address of which direct array, and how many
 * bytes into it.  Conservative: any write of a non-array value into a slot
 * invalidates it, and any use that is not address arithmetic or a memory
 * access disqualifies the array entirely.
 */
static void st_prov_run(const IPCore *core, bool plan) {
    uint32_t start = core->start_node, end = core->end_node;
    uint32_t nw = end - start;

    for (uint32_t i = start; i < end; i++) {
        s_prov[i] = -1; s_prov_off[i] = 0; s_prov_idx[i] = -1;
    }
    for (uint32_t s = 0; s < MAX_LOCALS; s++) {
        s_slot_prov[s] = -1; s_slot_prov_off[s] = 0; s_slot_prov_idx[s] = -1;
    }
    if (!nw) return;

    for (int pass = 0; pass < 4; pass++) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            int32_t g = -1;
            switch (n->op) {
            case OP_GLOB_ADDR: {
                int32_t delta = 0;
                int32_t id = st_global_containing((uint32_t)n->imm, &delta);
                if (id < 0) id = st_global_at_offset((uint32_t)n->imm);
                if (id >= 0) {
                    int32_t a = st_array_for_global((uint32_t)id);
                    if (a >= 0) { g = a; s_prov_off[i] = delta; s_prov_idx[i] = -1; }
                }
                break;
            }
            case OP_COPY:
                if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end) {
                    g = s_prov[n->in0];
                    s_prov_off[i] = s_prov_off[n->in0];
                    s_prov_idx[i] = s_prov_idx[n->in0];
                }
                break;
            case OP_ADD_IMM:
                if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end &&
                    s_prov[n->in0] >= 0) {
                    g = s_prov[n->in0];
                    s_prov_off[i] = s_prov_off[n->in0] + n->imm;
                    s_prov_idx[i] = s_prov_idx[n->in0];
                }
                break;
            case OP_SUB_IMM:
                if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end &&
                    s_prov[n->in0] >= 0) {
                    g = s_prov[n->in0];
                    s_prov_off[i] = s_prov_off[n->in0] - n->imm;
                    s_prov_idx[i] = s_prov_idx[n->in0];
                }
                break;
            case OP_ADD: {
                /* pointer + constant (either side) */
                uint16_t pw = WIRE_NONE, cw = WIRE_NONE;
                if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end &&
                    s_prov[n->in0] >= 0) { pw = n->in0; cw = n->in1; }
                else if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end &&
                         s_prov[n->in1] >= 0) { pw = n->in1; cw = n->in0; }
                if (pw == WIRE_NONE || cw == WIRE_NONE || cw < start || cw >= end)
                    break;
                const Node *other = &g_cf.nodes[cw];
                if (other->op == OP_CONST) {
                    g = s_prov[pw];
                    s_prov_off[i] = s_prov_off[pw] + (int32_t)g_cf.consts[other->imm];
                    s_prov_idx[i] = s_prov_idx[pw];
                    break;
                }
                /* pointer + element index: allowed only once per address, and
                 * only when the scale is already folded in (byte arrays) or is
                 * an explicit shift by log2(element size). */
                int32_t a = s_prov[pw];
                if (s_prov_idx[pw] >= 0) { s_arr_disq[a] = true; break; }
                uint8_t esize = s_arr[a].elem_size;
                if (esize == 1) {
                    g = a;
                    s_prov_off[i] = s_prov_off[pw];
                    s_prov_idx[i] = cw;
                    break;
                }
                uint32_t want = esize == 8 ? 3 : esize == 4 ? 2 : 1;
                if (other->op == OP_SHL_IMM && (uint32_t)(other->aux & 63u) == want) {
                    g = a;
                    s_prov_off[i] = s_prov_off[pw];
                    s_prov_idx[i] = other->in0;
                    break;
                }
                s_arr_disq[a] = true;   /* folded address we cannot decompose */
                break;
            }
            case OP_FFLOP_RD:
                if (n->imm >= 0 && n->imm < MAX_LOCALS && s_slot_prov[n->imm] >= 0) {
                    g = s_slot_prov[n->imm];
                    s_prov_off[i] = s_slot_prov_off[n->imm];
                    s_prov_idx[i] = s_slot_prov_idx[n->imm];
                }
                break;
            case OP_FFLOP_WR: {
                if (n->imm < 0 || n->imm >= MAX_LOCALS) break;
                int32_t pw = (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end)
                             ? s_prov[n->in0] : -1;
                int32_t poff = pw >= 0 ? s_prov_off[n->in0] : 0;
                int32_t pidx = pw >= 0 ? s_prov_idx[n->in0] : -1;
                if (pw < 0) {
                    s_slot_prov[n->imm] = -2;               /* slot also holds non-pointers */
                } else if (s_slot_prov[n->imm] == -1) {
                    s_slot_prov[n->imm] = pw;
                    s_slot_prov_off[n->imm] = poff;
                    s_slot_prov_idx[n->imm] = pidx;
                } else if (s_slot_prov[n->imm] != pw || s_slot_prov_off[n->imm] != poff ||
                           s_slot_prov_idx[n->imm] != pidx) {
                    s_slot_prov[n->imm] = -2;
                }
                break;
            }
            default:
                break;
            }
            if (g >= 0 && s_prov[i] < 0) s_prov[i] = g;
        }
    }

    if (!plan) return;

    /* Validate every use of an array-derived wire. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (w == WIRE_NONE || w < start || w >= end) continue;
            int32_t a = s_prov[w];
            if (a < 0) continue;
            bool ok = false;
            switch (n->op) {
            case OP_COPY: case OP_ADD_IMM: case OP_SUB_IMM: case OP_FFLOP_WR:
                ok = (k == 0);
                break;
            case OP_ADD: {
                /* The address side may be added to a constant or to the
                 * element index (byte arrays, or an explicit shift). */
                uint16_t other = k == 0 ? n->in1 : n->in0;
                if (other == WIRE_NONE || other < start || other >= end) break;
                const Node *on = &g_cf.nodes[other];
                ok = on->op == OP_CONST || on->op == OP_SHL_IMM ||
                     s_arr[a].elem_size == 1;
                break;
            }
            case OP_MEM_LD: case OP_MEM_ST:
                ok = (k == 0);
                if (ok) {
                    /* An address that already carries an element index cannot
                     * also take one from the access node: two dynamic terms
                     * would have to be summed. */
                    if (s_prov_idx[w] >= 0 && n->in1 != WIRE_NONE) {
                        ok = false;
                        break;
                    }
                    uint8_t kind = MEM_AUX_KIND(n->aux);
                    uint8_t scale = MEM_AUX_SCALE(n->aux);
                    const StArray *arr = &s_arr[a];
                    uint32_t want_scale = arr->elem_size == 8 ? 3 : arr->elem_size == 4 ? 2 :
                                          arr->elem_size == 2 ? 1 : 0;
                    /* A constant element index carries its offset in `imm`
                     * and has no scale; an indexed access must scale by
                     * exactly the element size. */
                    bool scale_ok = n->in1 == WIRE_NONE || scale == want_scale;
                    if ((n->aux & MEM_AUX_VOLATILE) || st_kind_size(kind) != arr->elem_size ||
                        !scale_ok || (n->imm % (int32_t)arr->elem_size) != 0)
                        ok = false;
                }
                break;
            default:
                ok = false;
                break;
            }
            if (!ok) {
                if (cf_safe_getenv("CF_JVM_TRACE_PLAN"))
                    fprintf(stderr, "[plan] core '%s' node w%u (%s) disqualifies "
                            "array '%s' (operand %d, kind %u, scale %u, imm %d)\n",
                            core->name, i, cf_op_name(n->op),
                            g_cf.globals[s_arr[a].global_id].name, k,
                            MEM_AUX_KIND(n->aux), MEM_AUX_SCALE(n->aux), n->imm);
                s_arr_disq[a] = true;
                s_prov[w] = -1;    /* stop tracking this global here */
            }
        }
    }
}

void st_plan_arrays(bool enable) {
    s_arr_count = 0;
    s_offtab_count = 0;
    s_uses_frame = false;
    s_uses_malloc = false;
    if (!enable) return;

    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *gv = &g_cf.globals[i];
        if (gv->replacement) continue;
        if (s_offtab_count < MAX_GLOBALS) {
            s_offtab[s_offtab_count].off = gv->data_off;
            s_offtab[s_offtab_count].global = (int32_t)i;
            s_offtab_count++;
        }
    }
    /* insertion sort by offset (the table is small relative to the sort's cost
     * only when already ordered, which it usually is) */
    for (uint32_t i = 1; i < s_offtab_count; i++) {
        uint32_t k = i;
        while (k > 0 && s_offtab[k - 1].off > s_offtab[k].off) {
            struct StOffEnt t = s_offtab[k - 1];
            s_offtab[k - 1] = s_offtab[k];
            s_offtab[k] = t;
            k--;
        }
    }
    /* ambiguous offsets (aliased statics) cannot be classified */
    for (uint32_t i = 1; i < s_offtab_count; i++)
        if (s_offtab[i].off == s_offtab[i - 1].off)
            s_offtab[i].global = s_offtab[i - 1].global = -2;

    for (uint32_t i = 0; i < g_cf.global_count && s_arr_count < ST_ARRAY_MAX; i++) {
        const GlobalVar *gv = &g_cf.globals[i];
        if (gv->replacement || gv->addr_taken) continue;
        const CType *t = &gv->type;
        if (!t->is_array || t->ptr_depth || t->inner_shape) continue;
        uint8_t kind = st_type_mem_kind(t->base);
        if (kind == 0xFF) continue;
        uint8_t size = st_kind_size(kind);
        if (!size || gv->byte_size == 0 || gv->byte_size % size) continue;
        s_arr[s_arr_count].global_id = i;
        s_arr[s_arr_count].mem_kind = kind;
        s_arr[s_arr_count].elem_size = size;
        s_arr[s_arr_count].count = gv->byte_size / size;
        s_arr_disq[s_arr_count] = false;
        s_arr_count++;
    }
    if (!s_arr_count) return;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !core->is_defined || !cf_core_has_body(core))
            continue;
        st_prov_run(core, true);
        uint32_t keep = 0;
        for (uint32_t i = 0; i < s_arr_count; i++) {
            if (s_arr_disq[i]) continue;
            s_arr[keep++] = s_arr[i];
        }
        s_arr_count = keep;
        if (!s_arr_count) return;
    }
}

static void st_fail(Lower *L, const Node *n, uint32_t index) {
    if (L->failed) return;
    snprintf(L->err, L->errlen, "core '%s': unsupported op %s at wire %u",
             L->core->name, cf_op_name(n->op), index);
    L->failed = true;
}

static uint32_t st_new_label(Lower *L) {
    uint32_t id = L->p->label_count++;
    if (id >= ST_MAX_LABELS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': too many labels", L->core->name);
            L->failed = true;
        }
        return 0;
    }
    return id;
}

static uint32_t st_net_label(Lower *L, uint32_t net) {
    if (net >= ST_MAX_LABELS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': label %u out of range", L->core->name, net);
            L->failed = true;
        }
        return 0;
    }
    if (L->p->label_slot[net] < 0) {
        uint32_t id = L->p->label_count++;
        if (id >= ST_MAX_LABELS) {
            if (!L->failed) {
                snprintf(L->err, L->errlen, "core '%s': too many labels", L->core->name);
                L->failed = true;
            }
            return 0;
        }
        L->p->label_slot[net] = (int32_t)id;
        L->p->label_net[id] = net;
    }
    return (uint32_t)L->p->label_slot[net];
}

static bool st_push(Lower *L, uint8_t op, uint8_t type, uint16_t a, uint32_t b) {
    StProgram *p = L->p;
    if (p->count >= ST_MAX_INS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': stack IR overflow (%u instructions)",
                     L->core->name, p->count);
            L->failed = true;
        }
        return false;
    }
    p->ins[p->count++] = (StIns){ .op = op, .type = type, .a = a, .b = b };
    return true;
}

static uint32_t st_const(Lower *L, uint64_t bits) {
    StProgram *p = L->p;
    for (uint32_t i = 0; i < p->const_count; i++)
        if ((uint64_t)p->consts[i] == bits) return i;
    if (p->const_count >= ST_MAX_INS) {
        if (!L->failed) {
            snprintf(L->err, L->errlen, "core '%s': constant pool overflow", L->core->name);
            L->failed = true;
        }
        return 0;
    }
    p->consts[p->const_count] = (int64_t)bits;
    return p->const_count++;
}

/* --- Wire typing ---------------------------------------------------------- */

static uint8_t st_mem_type(uint8_t kind) {
    switch (kind) {
    case MEM_F32: return ST_TYPE_F32;
    case MEM_F64: return ST_TYPE_F64;
    default:      return ST_TYPE_I64;
    }
}

static uint8_t st_wire_type(const Node *n) {
    if (n->op == OP_MEM_LD) return st_mem_type(MEM_AUX_KIND(n->aux));
    if (!(n->flags & FLAG_FLOAT)) return ST_TYPE_I64;
    return (n->flags & FLAG_F32) ? ST_TYPE_F32 : ST_TYPE_F64;
}

static uint8_t st_slot_type(const IPCore *core, uint32_t slot) {
    if (slot < core->num_locals && core->slots[slot].is_fp)
        return core->slots[slot].is_f32 ? ST_TYPE_F32 : ST_TYPE_F64;
    return ST_TYPE_I64;
}

static uint32_t st_slot_local(uint32_t slot) { return 2u * slot; }
static uint32_t st_temp_local(const Lower *L, uint32_t temp) { return L->first_temp + 2u * temp; }

/* --- Fusion analysis ------------------------------------------------------ */

static bool st_is_value_op(uint8_t op) {
    switch (op) {
    case OP_CONST: case OP_COPY:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR:
    case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_AND_IMM:
    case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
    case OP_POPCNT: case OP_CTZ:
    case OP_CMP: case OP_CMP_IMM:
    case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1:
    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_DSP_MADD: case OP_DSP_MSUB: case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
    case OP_SMULH: case OP_MULHI32:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR:
    case OP_FMIN: case OP_FMAX: case OP_FCMP:
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU:
    case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_FFLOP_RD:
    case OP_GLOB_ADDR: case OP_STR_ADDR: case OP_STACK_ADDR: case OP_CORE_ADDR:
    case OP_VA_BASE:
    case OP_LABEL_ADDR:
    case OP_MEM_LD:
    case OP_CORE_CALL:   /* not fusable, but its result needs a local */
    case OP_EXTERN_CALL:
    case OP_CALL_IND:
    case OP_ATOMIC_LD: case OP_ATOMIC_ADD: case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
    case OP_ALLOCA:      /* not fusable, but its result needs a local */
        return true;
    default:
        return false;
    }
}

/* Ops whose result can be recomputed at the user's position.  MEM_LD is
 * excluded (a store in between could change what it reads), as are the MUX
 * forms (they expand to branches). */
static bool st_op_fusable(uint8_t op) {
    switch (op) {
    case OP_CONST: case OP_COPY:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR:
    case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_AND_IMM:
    case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
    case OP_POPCNT: case OP_CTZ:
    case OP_CMP: case OP_CMP_IMM:
    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_DSP_MADD: case OP_DSP_MSUB: case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
    case OP_SMULH: case OP_MULHI32:
    case OP_GLOB_ADDR: case OP_STR_ADDR: case OP_STACK_ADDR: case OP_CORE_ADDR:
    case OP_FFLOP_RD:
        return true;
    default:
        return false;
    }
}

static bool st_is_terminator(uint8_t op) {
    switch (op) {
    case OP_JMP: case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
    case OP_BR_FCMP: case OP_RET: case OP_CORE_TAIL: case OP_JMP_IND:
        return true;
    default:
        return false;
    }
}

/* A flip-flop read is only movable if nothing rewrites the same slot before
 * its user. */
static bool st_slot_written_between(uint32_t from, uint32_t to, int32_t slot) {
    uint32_t limit = (to - from) < ST_FUSE_SCAN ? to : from + ST_FUSE_SCAN;
    for (uint32_t j = from + 1; j < limit; j++) {
        const Node *n = &g_cf.nodes[j];
        if (n->op == OP_FFLOP_WR && n->imm == slot) return true;
        if (n->op == OP_LABEL) return true;
    }
    return to - from >= ST_FUSE_SCAN;
}

/* Deferring a fused node also defers every fused OP_FFLOP_RD in its subtree,
 * so none of their slots may be written between `from` and `to`. */
static bool st_fused_slot_clobbered(uint32_t w, uint32_t start, uint32_t end,
                                    uint32_t from, uint32_t to) {
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_FFLOP_RD) return st_slot_written_between(from, to, n->imm);
    uint16_t ops[3] = { n->in0, n->in1, n->in2 };
    for (int k = 0; k < 3; k++) {
        uint16_t ow = ops[k];
        if (ow == WIRE_NONE || ow < start || ow >= end) continue;
        if (s_mat[ow - start]) continue;
        if (st_fused_slot_clobbered(ow, start, end, from, to)) return true;
    }
    return false;
}

/* --- Temp allocation ------------------------------------------------------ */

static uint8_t st_temp_kind(uint8_t type) {
    switch (type) {
    case ST_TYPE_F64: return TK_F64;
    case ST_TYPE_F32: return TK_F32;
    case ST_TYPE_I32: return TK_I32;
    default:          return TK_I64;
    }
}

static uint32_t st_alloc_temp(Lower *L, uint8_t type) {
    /* I64 and F64 are both 2-slot values but different JVM types, so they use
     * separate pools; the index space is shared so slots never collide. */
    uint8_t kind = st_temp_kind(type);
    if (s_nfree[kind]) return s_free[kind][--s_nfree[kind]];
    uint32_t t = s_next_temp++;
    if (t + 1 > L->max_temp) L->max_temp = t + 1;
    return t;
}

static void st_free_temp(uint8_t kind, uint16_t temp) {
    if (s_nfree[kind] < ST_ACTIVE_MAX) s_free[kind][s_nfree[kind]++] = temp;
}

static void st_note_temp(const Lower *L, uint32_t node, uint16_t temp, uint8_t type) {
    if (s_nactive >= ST_ACTIVE_MAX) return;
    uint32_t idx = node - L->start_node;
    uint32_t last = s_efflast[idx] ? s_efflast[idx] : node;
    s_active[s_nactive++] = (ActiveTemp){
        .temp = temp,
        .kind = st_temp_kind(type),
        .last = last,
        .shared = s_block[last - L->start_node] != s_block[idx],
    };
}

static void st_retire_temps(Lower *L, uint32_t node) {
    for (uint32_t i = 0; i < s_nactive; ) {
        ActiveTemp *a = &s_active[i];
        if (a->last == node) {
            if (a->shared) {
                /* Live across blocks: keep the slot and its zero-init. */
                L->p->local_init[st_temp_local(L, a->temp)] = 1;
            } else {
                st_free_temp(a->kind, a->temp);
            }
            s_active[i] = s_active[--s_nactive];
            continue;
        }
        i++;
    }
}

/* --- Analysis ------------------------------------------------------------- */

static void st_analyze(Lower *L) {
    uint32_t start = L->start_node, end = L->end_node, nw = L->nw;
    memset(s_use, 0, nw * sizeof(s_use[0]));
    memset(s_user, 0xFF, nw * sizeof(s_user[0]));
    memset(s_mat, 0, nw);
    memset(s_depth, 0, nw * sizeof(s_depth[0]));
    for (uint32_t k = 0; k < TK_COUNT; k++) s_nfree[k] = 0;
    s_next_temp = 0;
    s_nactive = 0;

    /* Use counts, unique user and last use. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (w == WIRE_NONE || w < start || w >= end) continue;
            uint32_t idx = (uint32_t)(w - start);
            if (s_use[idx] < 0xFFFF) s_use[idx]++;
            if (s_use[idx] == 1) s_user[idx] = i;
        }
    }

    /* Basic blocks: a label, the core entry, or the node after a terminator
     * starts a new one. */
    uint32_t blk = 0;
    bool term = true;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (i != start && (n->op == OP_LABEL || term)) blk++;
        if (blk > 0xFFFF) blk = 0xFFFF;
        s_block[i - start] = (uint16_t)blk;
        term = st_is_terminator(n->op) || n->op == OP_LABEL;
    }

    /* Fusion, in definition order: the depth of a fused chain is final before
     * its users are visited.  CF_JVM_NO_FUSE=1 gives the pre-M2 code shape for
     * A/B measurements. */
    bool allow_fuse = cf_safe_getenv("CF_JVM_NO_FUSE") == NULL;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        uint32_t idx = i - start;
        if (!st_is_value_op(n->op)) {
            s_mat[idx] = 1;
            continue;
        }
        bool fusable = allow_fuse && st_op_fusable(n->op) && s_use[idx] == 1 &&
                       s_user[idx] != 0xFFFFFFFFu &&
                       s_user[idx] > i &&
                       s_block[s_user[idx] - start] == s_block[idx];
        if (fusable && st_fused_slot_clobbered(i, start, end, i, s_user[idx]))
            fusable = false;
        if (fusable) {
            uint32_t depth = 1;
            uint16_t ops[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                uint16_t w = ops[k];
                if (w == WIRE_NONE || w < start || w >= end) continue;
                uint32_t oi = (uint32_t)(w - start);
                if (!s_mat[oi] && (uint32_t)s_depth[oi] + 1 > depth) depth = (uint32_t)s_depth[oi] + 1;
            }
            if (depth > ST_FUSE_DEPTH) fusable = false;
            else s_depth[idx] = (uint16_t)depth;
        }
        s_mat[idx] = fusable ? 0 : 1;
        if (fusable) L->fused++;
    }

    /* A fused node is evaluated where its materialized ancestor lives, so a
     * value read by a fused chain is live until that ancestor's position. */
    for (uint32_t i = end; i-- > start; ) {
        uint32_t idx = i - start;
        if (g_cf.nodes[i].op == OP_ARG) {
            /* An argument is read by the *call*, not by the ARG node: keep the
             * value's temp alive until the call evaluates its arguments. */
            uint32_t c = i + 1;
            while (c < end && g_cf.nodes[c].op != OP_CORE_CALL &&
                   g_cf.nodes[c].op != OP_EXTERN_CALL &&
                   g_cf.nodes[c].op != OP_CALL_IND &&
                   g_cf.nodes[c].op != OP_CORE_TAIL)
                c++;
            s_root[idx] = c < end ? c : i;
            continue;
        }
        if (s_mat[idx] || !st_is_value_op(g_cf.nodes[i].op)) s_root[idx] = i;
        else s_root[idx] = s_root[s_user[idx] - start];
    }
    memset(s_efflast, 0, nw * sizeof(s_efflast[0]));
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (w == WIRE_NONE || w < start || w >= end) continue;
            uint32_t idx = (uint32_t)(w - start);
            if (s_root[i - start] > s_efflast[idx]) s_efflast[idx] = s_root[i - start];
        }
    }
}

/* --- Emission primitives -------------------------------------------------- */

static void st_emit_value_op(Lower *L, uint32_t i);

static char st_operand(Lower *L, uint32_t wire, uint8_t expect) {
    const Node *n = &g_cf.nodes[wire];
    uint8_t type = st_wire_type(n);
    if (expect && type != expect) {
        if (!L->failed) {
            snprintf(L->err, L->errlen,
                     "core '%s': wire %u has type %u where %u was expected (node %u, %s)",
                     L->core->name, wire, type, expect, L->node_index,
                     cf_op_name(g_cf.nodes[L->node_index].op));
            L->failed = true;
        }
        return ST_TYPE_VOID;
    }
    uint32_t idx = wire - L->start_node;
    if (s_mat[idx]) {
        st_push(L, ST_LOAD, type, (uint16_t)st_temp_local(L, s_local[idx]), 0);
    } else {
        st_emit_value_op(L, wire);
    }
    return type;
}

static void st_store_value(Lower *L, uint32_t wire, uint8_t type) {
    uint32_t idx = wire - L->start_node;
    if (s_mat[idx])
        st_push(L, ST_STORE, type, (uint16_t)st_temp_local(L, s_local[idx]), 0);
}

/* A shift by a constant is one opcode shorter than const+shift, and keeps the
 * count as an int (no long->int narrowing). */
static bool st_emit_shift(Lower *L, uint8_t bin, uint32_t wire) {
    const Node *c = &g_cf.nodes[wire];
    if (c->op != OP_CONST) return false;
    int64_t v = g_cf.consts[c->imm];
    if (v < 0 || v > 63) return false;
    if (bin == ST_B_SHL) st_push(L, ST_SHL_IMM, ST_TYPE_I64, (uint16_t)v, 0);
    else if (bin == ST_B_ASR) st_push(L, ST_ASR_IMM, ST_TYPE_I64, (uint16_t)v, 0);
    else if (bin == ST_B_LSR) st_push(L, ST_LSR_IMM, ST_TYPE_I64, (uint16_t)v, 0);
    else return false;
    return true;
}

static void st_const_i64(Lower *L, int64_t v) {
    st_push(L, ST_CONST, ST_TYPE_I64, 0, st_const(L, (uint64_t)v));
}

static void st_to_bits(Lower *L, uint8_t type) {
    if (type == ST_TYPE_F64)      st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_BITS_FROM_D, 0);
    else if (type == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_BITS_FROM_F, 0);
}

static void st_from_bits(Lower *L, uint8_t type) {
    if (type == ST_TYPE_F64)      st_push(L, ST_CONV, ST_TYPE_F64, ST_CONV_BITS_TO_D, 0);
    else if (type == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F32, ST_CONV_BITS_TO_F, 0);
}


/* Pack a variadic call's arguments into a fresh 8-byte-slot area and push the
 * values the callee's JVM signature expects: the hidden area pointer first,
 * then the named arguments (reloaded from the area, so no argument expression
 * is evaluated twice).  A variadic argument has already been through the C
 * default promotions, so each one is exactly one slot. */
static void st_va_call_args(Lower *L, uint32_t nargs, uint32_t named) {
    for (uint32_t a = 0; a < nargs; a++) {
        if (L->arg_wire[a] == WIRE_NONE) {
            if (!L->failed) {
                snprintf(L->err, L->errlen, "core '%s': call argument %u is missing",
                         L->core->name, a);
                L->failed = true;
            }
            return;
        }
        uint8_t t = st_operand(L, L->arg_wire[a], 0);
        if (t == ST_TYPE_I32) st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        st_to_bits(L, t);
        L->arg_wire[a] = WIRE_NONE;
    }
    L->nargs = 0;
    if (L->p->va_tmp < 0) {
        snprintf(L->err, L->errlen, "core '%s': variadic call without a spill cell", L->core->name);
        L->failed = true;
        return;
    }
    st_push(L, ST_VA_AREA, ST_TYPE_VOID, 0, nargs);
    uint32_t base = (uint32_t)L->p->va_tmp;
    st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)base, 0);      /* hidden pointer */
    for (uint32_t a = 0; a < named; a++) {
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)base, 0);
        if (a) {
            st_const_i64(L, (int64_t)(8u * a));
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
        }
        st_push(L, ST_MEM_LD, ST_TYPE_I64, MEM_I64, 0);
    }
}

/* Address of an OP_MEM_LD/ST operand: base + (idx << scale) + imm. */
static void st_address(Lower *L, const Node *n) {
    if (n->in0 == WIRE_NONE) {
        st_const_i64(L, n->imm);
        return;
    }
    st_operand(L, n->in0, ST_TYPE_I64);
    if (n->in1 != WIRE_NONE) {
        uint8_t scale = MEM_AUX_SCALE(n->aux);
        st_operand(L, n->in1, ST_TYPE_I64);
        if (scale) {
            st_const_i64(L, (int64_t)scale);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_SHL, 0);
        }
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
    }
    if (n->imm) {
        st_const_i64(L, n->imm);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
    }
}

/* --- Value-producing nodes (leaves the result on the operand stack) ------- */

static void st_emit_value_op(Lower *L, uint32_t i) {
    const Node *n = &g_cf.nodes[i];
    uint8_t type = st_wire_type(n);
    uint8_t cc = n->aux;

    switch (n->op) {
    case OP_CONST: {
        uint64_t bits = (uint64_t)g_cf.consts[n->imm];
        st_push(L, ST_CONST, type, 0, st_const(L, type == ST_TYPE_F32 ? (uint32_t)bits : bits));
        return;
    }

    case OP_COPY:
        st_operand(L, n->in0, 0);
        return;

    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD: {
        uint8_t bin;
        switch (n->op) {
        case OP_ADD: bin = ST_B_ADD; break;
        case OP_SUB: bin = ST_B_SUB; break;
        case OP_MUL: bin = ST_B_MUL; break;
        case OP_AND: bin = ST_B_AND; break;
        case OP_OR:  bin = ST_B_OR;  break;
        case OP_XOR: bin = ST_B_XOR; break;
        case OP_SHL: bin = ST_B_SHL; break;
        case OP_ASR: bin = ST_B_ASR; break;
        case OP_LSR: bin = ST_B_LSR; break;
        case OP_SDIV: bin = ST_B_DIV; break;
        case OP_SMOD: bin = ST_B_REM; break;
        case OP_UDIV: bin = ST_B_UDIV; break;
        default:      bin = ST_B_UREM; break;
        }
        st_operand(L, n->in0, ST_TYPE_I64);
        if ((bin == ST_B_SHL || bin == ST_B_ASR || bin == ST_B_LSR) &&
            st_emit_shift(L, bin, n->in1))
            return;
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, bin, 0);
        return;
    }

    case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, n->op == OP_SHL_IMM ? ST_SHL_IMM :
                   n->op == OP_ASR_IMM ? ST_ASR_IMM : ST_LSR_IMM,
                ST_TYPE_I64, (uint16_t)(n->aux & 63u), 0);
        return;
    }

    case OP_ADD_IMM: case OP_SUB_IMM:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_BIN, ST_TYPE_I64, n->op == OP_ADD_IMM ? ST_B_ADD : ST_B_SUB, 0);
        return;

    case OP_AND_IMM:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, g_cf.consts[n->imm]);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        return;

    case OP_NEG:
        st_operand(L, n->in0, type);
        st_push(L, ST_UN, type, ST_U_NEG, 0);
        return;

    case OP_BITNOT:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, -1);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_XOR, 0);
        return;

    case OP_LNOT:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, 0);
        st_push(L, ST_CMP, ST_TYPE_I64, CC_EQ, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        return;

    case OP_ABS:
        st_operand(L, n->in0, type);
        st_push(L, ST_UN, type, ST_U_ABS, 0);
        return;

    case OP_POPCNT: case OP_CTZ:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_UN, ST_TYPE_I64, n->op == OP_POPCNT ? ST_U_POPCNT : ST_U_CTZ, 0);
        return;

    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW: {
        uint32_t bits = n->op == OP_SXTB || n->op == OP_UXTB ? 8 :
                        n->op == OP_SXTH || n->op == OP_UXTH ? 16 : 32;
        uint32_t shift = 64 - bits;
        uint8_t bin = (n->op == OP_SXTB || n->op == OP_SXTH || n->op == OP_SXTW)
                      ? ST_B_ASR : ST_B_LSR;
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_SHL_IMM, ST_TYPE_I64, (uint16_t)shift, 0);
        st_push(L, bin == ST_B_ASR ? ST_ASR_IMM : ST_LSR_IMM, ST_TYPE_I64, (uint16_t)shift, 0);
        return;
    }

    case OP_CMP:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_CMP, ST_TYPE_I64, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        return;

    case OP_CMP_IMM:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_CMP, ST_TYPE_I64, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        return;

    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, n->op == OP_DSP_ADD_SHL ? ST_SHL_IMM : ST_ASR_IMM,
                ST_TYPE_I64, (uint16_t)(n->aux & 63u), 0);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
        return;

    case OP_DSP_MADD: case OP_DSP_MSUB:
        if (n->op == OP_DSP_MSUB) st_operand(L, n->in2, ST_TYPE_I64);
        st_operand(L, n->in0, ST_TYPE_I64);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MUL, 0);
        if (n->op == OP_DSP_MADD) st_operand(L, n->in2, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, n->op == OP_DSP_MADD ? ST_B_ADD : ST_B_SUB, 0);
        return;

    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        if (n->op == OP_DSP_FMSUB) st_operand(L, n->in2, type);
        st_operand(L, n->in0, type);
        st_operand(L, n->in1, type);
        st_push(L, ST_BIN, type, ST_B_MUL, 0);
        if (n->op == OP_DSP_FMADD) st_operand(L, n->in2, type);
        st_push(L, ST_BIN, type, n->op == OP_DSP_FMADD ? ST_B_ADD : ST_B_SUB, 0);
        return;

    case OP_SMULH:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_SMULH, 0);
        return;

    case OP_MULHI32:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, 0xFFFFFFFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_const_i64(L, 0xFFFFFFFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MULHI32, 0);
        return;

    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
        uint8_t bin = (n->op == OP_FADD) ? ST_B_ADD :
                      (n->op == OP_FSUB) ? ST_B_SUB :
                      (n->op == OP_FMUL) ? ST_B_MUL : ST_B_DIV;
        st_operand(L, n->in0, type);
        st_operand(L, n->in1, type);
        st_push(L, ST_BIN, type, bin, 0);
        return;
    }

    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR: {
        uint8_t un = (n->op == OP_FNEG) ? ST_U_NEG :
                     (n->op == OP_FABS) ? ST_U_ABS :
                     (n->op == OP_FSQRT) ? ST_U_SQRT : ST_U_FLOOR;
        st_operand(L, n->in0, type);
        st_push(L, ST_UN, type, un, 0);
        return;
    }

    case OP_FMIN: case OP_FMAX:
        st_operand(L, n->in0, type);
        st_operand(L, n->in1, type);
        st_push(L, ST_UN, type, n->op == OP_FMIN ? ST_U_FMIN : ST_U_FMAX, 0);
        return;

    case OP_FCMP: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_operand(L, n->in0, ft);
        st_operand(L, n->in1, ft);
        st_push(L, ST_FCMP, ft, cc, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
        return;
    }

    case OP_ITOF:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_CONV, type, type == ST_TYPE_F32 ? ST_C_L2F : ST_C_L2D, 0);
        return;

    case OP_UTOF:
        st_operand(L, n->in0, ST_TYPE_I64);
        if (type == ST_TYPE_F32) {
            st_push(L, ST_CONV, ST_TYPE_F32, ST_CONV_UTOF_F, 0);
        } else {
            st_push(L, ST_CONV, ST_TYPE_F64, ST_CONV_UTOF, 0);
        }
        return;

    case OP_FTOI: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_operand(L, n->in0, ft);
        st_push(L, ST_CONV, ST_TYPE_I64, ft == ST_TYPE_F32 ? ST_C_F2L : ST_C_D2L, 0);
        return;
    }

    case OP_FTOU: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_operand(L, n->in0, ft);
        if (ft == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
        st_push(L, ST_CONV, ST_TYPE_I64, ST_CONV_FTOU, 0);
        return;
    }

    case OP_F32_TO_F64:
        st_operand(L, n->in0, ST_TYPE_F32);
        st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
        return;

    case OP_F64_TO_F32:
        st_operand(L, n->in0, ST_TYPE_F64);
        st_push(L, ST_CONV, ST_TYPE_F32, ST_C_D2F, 0);
        return;

    case OP_FFLOP_RD: {
        uint8_t t = st_slot_type(L->core, (uint32_t)n->imm);
        st_push(L, ST_LOAD, t, (uint16_t)st_slot_local((uint32_t)n->imm), 0);
        return;
    }

    case OP_GLOB_ADDR:
        st_const_i64(L, n->imm);
        return;

    case OP_STACK_ADDR:
        st_push(L, ST_FRAME_ADDR, ST_TYPE_I64, 0, (uint32_t)n->imm);
        return;

    case OP_CORE_ADDR:
        st_const_i64(L, n->imm);
        return;

    case OP_LABEL_ADDR: {
        /* One plus the dense label id, so a valid label address is never 0. */
        uint32_t id = st_net_label(L, (uint32_t)n->imm);
        if (L->failed) return;
        L->p->label_addr[id] = 1;
        if ((uint32_t)id + 1 > L->p->addr_max) L->p->addr_max = (uint16_t)(id + 1);
        st_const_i64(L, (int64_t)id + 1);
        return;
    }

    case OP_VA_BASE:
        /* Only the JVM's cursor area exists here; the register targets never
         * reach this backend. */
        if ((uint8_t)n->aux != VA_VARARGS) {
            snprintf(L->err, L->errlen,
                     "core '%s': unsupported va_list area for this target", L->core->name);
            L->failed = true;
            return;
        }
        st_push(L, ST_VA_BASE, ST_TYPE_I64, 0, (uint32_t)n->imm);
        return;

    case OP_STR_ADDR:
        st_const_i64(L, (int64_t)st_string_base() + n->imm);
        return;

    case OP_MEM_LD: {
        uint8_t kind = MEM_AUX_KIND(n->aux);
        int32_t arr = n->in0 != WIRE_NONE ? st_wire_array(n->in0) : -1;
        if (arr >= 0) {
            const StArray *da = st_array_at((uint32_t)arr);
            st_push(L, ST_ARR_BASE, ST_TYPE_REF, (uint16_t)arr, 0);
            int32_t dyn = st_wire_array_index(n->in0);
            if (dyn >= 0) st_operand(L, (uint32_t)dyn, ST_TYPE_I64);
            else if (n->in1 != WIRE_NONE) st_operand(L, n->in1, ST_TYPE_I64);
            else st_const_i64(L, 0);
            int32_t off = st_wire_array_offset(n->in0) + n->imm;
            if (off) {
                st_const_i64(L, off / da->elem_size);
                st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
            }
            st_push(L, ST_CONV, ST_TYPE_I32, ST_C_L2I, 0);
            st_push(L, ST_ARR_LD, st_mem_type(kind), 0, kind);
            return;
        }
        st_address(L, n);
        st_push(L, ST_MEM_LD, st_mem_type(kind), kind, MEM_AUX_SCALE(n->aux));
        return;
    }

    default:
        st_fail(L, n, i);
        return;
    }
}

/* --- Prologue and allocation ---------------------------------------------- */

static bool st_const_string(uint32_t wire, uint32_t *off);

static void st_prologue(Lower *L) {
    const IPCore *core = L->core;
    L->p->num_params = core->num_params;
    if (core->num_locals > MAX_LOCALS) {
        snprintf(L->err, L->errlen, "core '%s': %u flip-flop slots exceed the limit",
                 core->name, core->num_locals);
        L->failed = true;
        return;
    }
    L->slot_count = core->num_locals;
    L->first_temp = 2u * L->slot_count;

    /* Parameters arrive as raw 64-bit values; FP slots are retyped in place. */
    for (uint32_t i = 0; i < core->num_params && i < MAX_CALL_ARGS; i++) {
        uint32_t slot = st_slot_local(i);
        uint8_t type = st_slot_type(core, i);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)slot, 0);
        st_from_bits(L, type);
        st_push(L, ST_STORE, type, (uint16_t)slot, 0);
    }

    /* Self tail calls jump here after storing the new argument values, so the
     * parameters are already in their final (retyped) slots. */
    L->tail_label = st_new_label(L);
    st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)L->tail_label, 0);

    /* Flip-flop slots are read at joins, so every one past the parameters
     * needs a defined value on all paths. */
    for (uint32_t s = core->num_params; s < core->num_locals; s++)
        L->p->local_init[st_slot_local(s)] = 1;
}

/* Assign a recycled local to every materialized value, then compute the local
 * high-water mark. */
static void st_assign_locals(Lower *L) {
    for (uint32_t i = L->start_node; i < L->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        uint32_t idx = i - L->start_node;
        if (st_is_value_op(n->op) && s_mat[idx]) {
            uint8_t type = st_wire_type(n);
            uint16_t temp = (uint16_t)st_alloc_temp(L, type);
            s_local[idx] = temp;
            st_note_temp(L, i, temp, type);
        }
        st_retire_temps(L, i);
    }
    uint32_t max_locals = L->first_temp + 2u * L->max_temp;

    /* Address-taken locals live in a heap frame allocated per activation.
     * alloca() uses the same region: it needs the frame mark so every return
     * rolls the bump pointer back.  Reserve the JVM local that holds its base
     * just above the IR locals. */
    bool has_frame = false, has_alloca = false;
    for (uint32_t i = L->start_node; i < L->end_node; i++) {
        if (g_cf.nodes[i].op == OP_STACK_ADDR) has_frame = true;
        else if (g_cf.nodes[i].op == OP_ALLOCA) has_alloca = true;
    }
    if (has_alloca) has_frame = true;
    if (has_frame) {
        L->p->frame_local = (int32_t)max_locals;
        max_locals += 2;
        L->p->frame_bytes = L->core->local_mem_bytes;
        if (!L->p->frame_bytes) L->p->frame_bytes = 64;
        s_uses_frame = true;
    }

    /* Indirect calls need a scratch cell for the callee, one per argument and
     * one for the result; the emitter stages them there before the switch. */
    uint32_t max_ind_args = 0;
    bool has_atomic = false;
    for (uint32_t i = L->start_node; i < L->end_node; i++) {
        if (g_cf.nodes[i].op == OP_CALL_IND && g_cf.nodes[i].aux > max_ind_args)
            max_ind_args = g_cf.nodes[i].aux;
        if (g_cf.nodes[i].op >= OP_ATOMIC_LD && g_cf.nodes[i].op <= OP_ATOMIC_FENCE)
            has_atomic = true;
    }
    if (max_ind_args) {
        L->p->ind_scratch = (int32_t)max_locals;
        /* callee, one cell per argument, the result, and the vararg area base */
        L->p->ind_slots = 2u * (max_ind_args + 3u);
        max_locals += L->p->ind_slots;
    }
    if (has_atomic) {
        L->p->atomic_tmp = (int32_t)max_locals;   /* address and old value */
        max_locals += 4;
    }

    /* A direct call to a variadic core packs its arguments into a fresh
     * 8-byte-slot area; the base is spilled here while the call runs. */
    bool has_va_call = false;
    for (uint32_t i = L->start_node; i < L->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->op != OP_CORE_CALL && n->op != OP_CORE_TAIL) ||
            n->imm < 0 || (uint32_t)n->imm >= g_cf.core_count)
            continue;
        if (g_cf.cores[n->imm].is_variadic) { has_va_call = true; break; }
    }
    /* printf/snprintf with a runtime format pack their arguments exactly
     * like a variadic call, so they need the same spill cell and heap arena. */
    for (uint32_t i = L->start_node; i < L->end_node && !has_va_call; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op != OP_EXTERN_CALL || n->imm < 0 ||
            (uint32_t)n->imm >= g_cf.extern_count)
            continue;
        const char *name = g_cf.externs[n->imm].name;
        uint32_t fmt_idx;
        if (!strcmp(name, "printf")) fmt_idx = 0;
        else if (!strcmp(name, "snprintf")) fmt_idx = 2;
        else if (!strcmp(name, "sprintf")) fmt_idx = 1;
        else continue;
        uint32_t args[ST_ARG_MAX];
        uint32_t nargs = 0;
        for (uint32_t a = L->start_node; a < L->end_node && nargs < ST_ARG_MAX; a++) {
            if (g_cf.nodes[a].op != OP_ARG) continue;
            if (s_root[a - L->start_node] != i) continue;
            args[nargs++] = g_cf.nodes[a].in0;
        }
        uint32_t off;
        if (fmt_idx < nargs && args[fmt_idx] != WIRE_NONE &&
            !st_const_string(args[fmt_idx], &off))
            has_va_call = true;
    }
    if (has_va_call) {
        L->p->va_tmp = (int32_t)max_locals;
        max_locals += 2;
    }
    /* Variadic calls and variadic cores read and write the same bump arena
     * the address-taken-local frames use, so reserve its 16 MiB region.  A
     * caller may be non-variadic while its callee is not. */
    if (has_va_call || L->core->is_variadic) s_uses_frame = true;

    /* snprintf keeps its buffer and size in two cells while the format
     * arguments (which can contain control flow) are evaluated. */
    bool has_snprintf = false;
    for (uint32_t i = L->start_node; i < L->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op != OP_EXTERN_CALL || n->imm < 0 ||
            (uint32_t)n->imm >= g_cf.extern_count)
            continue;
        const char *nm = g_cf.externs[n->imm].name;
        if (!strcmp(nm, "snprintf") || !strcmp(nm, "sprintf")) { has_snprintf = true; break; }
    }
    if (has_snprintf) {
        L->p->sn_tmp = (int32_t)max_locals;
        max_locals += 4;
    }

    if (max_locals > ST_MAX_LOCALS) {
        snprintf(L->err, L->errlen,
                 "core '%s': %u JVM locals (limit %u)",
                 L->core->name, max_locals, ST_MAX_LOCALS);
        L->failed = true;
        return;
    }
    L->p->max_locals = (uint16_t)max_locals;
}

/* --- libc shim ------------------------------------------------------------ *
 *
 * A C library call becomes a sequence of small `ST_INVOKE` primitives.  The
 * format of `printf` is required to be a string literal: it is parsed here,
 * so the emitted code is a straight-line sequence of PrintStream calls with
 * the Java format derived from the C one.  Everything is exact for integers
 * and C strings; floats go through java.util.Formatter semantics. */
static void st_libc_invoke(Lower *L, uint8_t id) {
    st_push(L, ST_INVOKE, ST_TYPE_VOID, id, 0);
}

/* Append a backend-owned string to the literal pool (with its NUL) and return
 * its pool offset.  The <clinit> copies the pool into the shadow heap, so the
 * offset is directly addressable. */
static uint32_t st_lib_literal(const char *text, size_t n) {
    char buf[64];
    if (n >= sizeof(buf) - 1) n = sizeof(buf) - 1;
    memcpy(buf, text, n);
    buf[n] = 0;
    return cf_store_literal(buf, n + 1);
}

static void st_print_literal(Lower *L, uint32_t pool_off, uint32_t len) {
    if (!len) return;
    st_const_i64(L, (int64_t)st_string_base() + pool_off);
    st_const_i64(L, (int64_t)len);
    st_libc_invoke(L, ST_LIB_PRINT_BYTES);
}

/* The wire must be a string-literal address, possibly through copies. */
static bool st_const_string(uint32_t wire, uint32_t *off) {
    for (int depth = 0; depth < 8; depth++) {
        if (wire == WIRE_NONE || wire >= g_cf.node_count) return false;
        const Node *n = &g_cf.nodes[wire];
        if (n->op == OP_STR_ADDR) { *off = (uint32_t)n->imm; return true; }
        if (n->op != OP_COPY || n->in0 == WIRE_NONE) return false;
        wire = n->in0;
    }
    return false;
}

static void st_libc_fail(Lower *L, const char *what) {
    if (!L->failed) {
        snprintf(L->err, L->errlen, "core '%s': %s", L->core->name, what);
        L->failed = true;
    }
}

static void st_emit_printf_arg(Lower *L, uint32_t wire, char conv, uint32_t bits) {
    uint8_t wt = st_wire_type(&g_cf.nodes[wire]);
    switch (conv) {
    case 'd': case 'i':
        if (wt != ST_TYPE_I64) { st_libc_fail(L, "printf integer conversion on a non-integer argument"); return; }
        st_operand(L, wire, ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_PRINT_I64);
        return;
    case 'u':
        st_operand(L, wire, ST_TYPE_I64);
        if (bits == 32) { st_const_i64(L, 0xFFFFFFFFLL); st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0); }
        st_libc_invoke(L, ST_LIB_PRINT_U64);
        return;
    case 'c':
        st_operand(L, wire, ST_TYPE_I64);
        st_const_i64(L, 0xFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_libc_invoke(L, ST_LIB_PUTCHAR);
        return;
    case 's':
        st_operand(L, wire, ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_PRINT_CSTR);
        return;
    case 'f': case 'e': case 'g': case 'F': case 'E': case 'G': {
        uint8_t t = st_operand(L, wire, 0);
        if (t == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
        else if (t != ST_TYPE_F64) { st_libc_fail(L, "printf float conversion on a non-floating argument"); return; }
        st_libc_invoke(L, ST_LIB_PRINT_DOUBLE);
        return;
    }
    default:
        st_libc_fail(L, "unsupported printf conversion (supported: d i u x X c s f e g)");
        return;
    }
}

/* A format that is only known at run time: pack every argument (already
 * through the C default promotions) into the same 8-byte-slot area a
 * variadic call uses and let the cf_vsnprintf helper parse it.
 *
 * `st_va_call_args(L, nargs, 0)` evaluates each argument once and leaves the
 * area's base on the operand stack, which is what both runtime helpers take. */
static void st_printf_runtime(Lower *L, uint32_t nargs) {
    if (L->p->va_tmp < 0) {
        st_libc_fail(L, "runtime printf without a vararg area");
        return;
    }
    st_va_call_args(L, nargs, 0);
    if (L->failed) return;
    st_libc_invoke(L, ST_LIB_PRINTF_RT);
    st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
}

/* printf's C return value: the runtime path sums the emitted lengths, the
 * literal path reports 0 (as it always has). */

/* Format `nargs` call arguments from index `first` into the current sink.
 * `fmt_idx` is the wire holding the format literal. */
static bool st_printf(Lower *L, uint32_t nargs, uint32_t fmt_idx, uint32_t first) {
    uint32_t foff = 0;
    if (fmt_idx >= nargs || !st_const_string(L->arg_wire[fmt_idx], &foff)) {
        if (nargs == 0 || fmt_idx != 0) {
            st_libc_fail(L, "snprintf format must be a string literal");
            return false;
        }
        st_printf_runtime(L, nargs);
        return true;
    }
    const char *pool = g_cf.str_pool;
    const char *p = pool + foff;
    const char *seg = p;
    uint32_t arg = first;

    while (*p && !L->failed) {
        if (*p != '%') { p++; continue; }
        if (p[1] == '%') {
            st_print_literal(L, (uint32_t)(seg - pool), (uint32_t)(p - seg));
            st_const_i64(L, '%');
            st_libc_invoke(L, ST_LIB_PUTCHAR);
            p += 2;
            seg = p;
            continue;
        }
        st_print_literal(L, (uint32_t)(seg - pool), (uint32_t)(p - seg));

        const char *q = p + 1;
        char jf[40];
        size_t jn = 0;
        jf[jn++] = '%';
        bool fw = false;                 /* flags or width present? */
        int flags = 0;                   /* 1 '-' 2 '+' 4 ' ' 8 '#' 16 '0' */
        while (*q && strchr("-+ #0", *q)) {
            if (jn < sizeof(jf) - 2) jf[jn++] = *q;
            switch (*q) {
            case '-': flags |= 1; break;
            case '+': flags |= 2; break;
            case ' ': flags |= 4; break;
            case '#': flags |= 8; break;
            case '0': flags |= 16; break;
            }
            fw = true;
            q++;
        }
        int width = 0;
        while (*q >= '0' && *q <= '9' && jn < sizeof(jf) - 2) {
            width = width * 10 + (*q - '0');
            jf[jn++] = *q++;
            fw = true;
        }
        int prec = -1;
        if (*q == '.') {
            if (jn < sizeof(jf) - 2) jf[jn++] = *q;
            q++;
            prec = 0;
            while (*q >= '0' && *q <= '9' && jn < sizeof(jf) - 2) {
                prec = prec * 10 + (*q - '0');
                jf[jn++] = *q++;
            }
        }
        uint32_t bits = 32;
        if (q[0] == 'l' && q[1] == 'l') { bits = 64; q += 2; }
        else if (*q == 'l') { bits = 64; q++; }
        else if (*q == 'z' || *q == 'j' || *q == 't') { bits = 64; q++; }
        else if (*q == 'h') { q++; if (*q == 'h') q++; }
        char conv = *q;
        if (!conv) { st_libc_fail(L, "truncated printf conversion"); return false; }
        q++;

        if (arg >= nargs) {
            st_libc_fail(L, "printf format expects more arguments than were passed");
            return false;
        }
        uint32_t wire = L->arg_wire[arg];
        arg++;
        p = q;
        seg = q;

        if (conv == 'd' || conv == 'i' || conv == 'u' ||
            conv == 'x' || conv == 'X' || conv == 'o') {
            /* C's integer precision and %u have no Java Formatter spelling,
             * so every integer conversion goes through the shared C formatter
             * (the same helper vsnprintf uses). */
            if (st_wire_type(&g_cf.nodes[wire]) != ST_TYPE_I64) {
                st_libc_fail(L, "printf integer conversion on a non-integer argument");
                return false;
            }
            int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : 10);
            int is_signed = (conv == 'd' || conv == 'i');
            st_operand(L, wire, ST_TYPE_I64);
            if (bits == 32 && !is_signed) {
                st_const_i64(L, 0xFFFFFFFFLL);
                st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
            }
            st_const_i64(L, base);
            st_const_i64(L, flags);
            st_const_i64(L, width);
            st_const_i64(L, prec < 0 ? 0 : prec);
            st_const_i64(L, prec >= 0 ? 1 : 0);
            st_const_i64(L, is_signed);
            st_const_i64(L, conv == 'X');
            st_libc_invoke(L, ST_LIB_PRINT_INT_FMT);
            continue;
        }
        if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
            conv == 'g' || conv == 'G') {
            if (conv == 'f' && !fw) {
                /* C rounds-half-even on the exact binary value; java.util.
                 * Formatter rounds half-up, so use an exact BigDecimal. */
                uint8_t t = st_operand(L, wire, 0);
                if (t == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
                else if (t != ST_TYPE_F64) {
                    st_libc_fail(L, "printf float conversion on a non-floating argument");
                    return false;
                }
                if (prec > 30) prec = 30;
                st_const_i64(L, (int64_t)(prec < 0 ? 6 : prec));
                st_libc_invoke(L, ST_LIB_PRINT_F64_FIX);
                continue;
            }
            /* Everything else keeps Java's formatting, preceded for %g by an
             * exact significant-digit rounding and followed by the C
             * spellings and the %g trailing-zero trim.  The double is the
             * last parameter, so it is pushed after the longs. */
            jf[jn++] = conv;
            bool is_g = (conv == 'g' || conv == 'G');
            uint32_t fo;
            size_t jlen = jn;
            if (is_g && (flags & 8)) {
                /* Java rejects '#' on %g, and its default already keeps the
                 * trailing zeros that C's '#' asks for. */
                char filtered[40];
                size_t fn = 0;
                for (size_t k = 0; k < jn; k++)
                    if (jf[k] != '#') filtered[fn++] = jf[k];
                fo = st_lib_literal(filtered, fn);
                jlen = fn;
            } else {
                fo = st_lib_literal(jf, jn);
            }
            st_const_i64(L, (int64_t)st_string_base() + fo);
            st_const_i64(L, (int64_t)jlen);
            st_const_i64(L, (int64_t)(prec < 0 ? 6 : (prec > 30 ? 30 : prec)));
            st_const_i64(L, (!is_g || (flags & 8)) ? 1 : 0);   /* keep zeros */
            st_const_i64(L, is_g ? 1 : 0);                     /* round exactly */
            uint8_t t = st_operand(L, wire, 0);
            if (t == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
            else if (t != ST_TYPE_F64) {
                st_libc_fail(L, "printf float conversion on a non-floating argument");
                return false;
            }
            st_libc_invoke(L, ST_LIB_PRINT_FLOAT);
            continue;
        }
        if (conv == 'c' || conv == 's') {
            if (!fw) {
                st_emit_printf_arg(L, wire, conv, bits);
                continue;
            }
            /* Width, '-' or a precision: let Java's Formatter pad it. */
            jf[jn++] = conv;
            uint32_t fo = st_lib_literal(jf, jn);
            st_const_i64(L, (int64_t)st_string_base() + fo);
            st_const_i64(L, (int64_t)jn);
            st_const_i64(L, conv == 's' ? 2 : 3);
            st_operand(L, wire, ST_TYPE_I64);
            st_libc_invoke(L, ST_LIB_PRINT_STR);
            continue;
        }
        st_libc_fail(L, "unsupported printf conversion (supported: d i u x X c s f e g)");
        return false;
    }
    if (!L->failed) st_print_literal(L, (uint32_t)(seg - pool), (uint32_t)(p - seg));
    return false;
}

static int st_extern_call(Lower *L, const Node *n) {
    uint32_t id = n->imm;
    if (id >= g_cf.extern_count) { st_fail(L, n, L->node_index); return 0; }
    const char *name = g_cf.externs[id].name;
    uint32_t nargs = n->aux;

    if (!strcmp(name, "printf")) {
        bool has_value = st_printf(L, nargs, 0, 1);
        if (!has_value && !L->failed)
            st_const_i64(L, 0);          /* printf's int result */
        return 1;
    }
    if (!strcmp(name, "puts")) {
        if (!nargs) { st_libc_fail(L, "puts needs an argument"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_PUTS);
        return 0;
    }
    if (!strcmp(name, "putchar")) {
        if (!nargs) { st_libc_fail(L, "putchar needs an argument"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_const_i64(L, 0xFF);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_libc_invoke(L, ST_LIB_PUTCHAR);
        return 0;
    }
    if (!strcmp(name, "exit") || !strcmp(name, "abort")) {
        if (!nargs) st_const_i64(L, 1);
        else st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_EXIT);
        return 0;
    }
    if (!strcmp(name, "memcpy") || !strcmp(name, "memmove") || !strcmp(name, "memset")) {
        if (nargs < 3) { st_libc_fail(L, "memcpy/memset needs three arguments"); return 0; }
        bool set = name[3] == 's';
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_operand(L, L->arg_wire[2], ST_TYPE_I64);
        st_libc_invoke(L, set ? ST_LIB_MEMSET : ST_LIB_MEMCPY);
        return 0;
    }
    if (!strcmp(name, "strlen")) {
        if (!nargs) { st_libc_fail(L, "strlen needs an argument"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_STRLEN);
        return 1;
    }
    if (!strcmp(name, "strcmp") || !strcmp(name, "strncmp")) {
        if (nargs < 2) { st_libc_fail(L, "strcmp needs two arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_STRCMP);
        return 1;
    }
    if (!strcmp(name, "malloc") || !strcmp(name, "calloc")) s_uses_malloc = true;
    if (!strcmp(name, "malloc")) {
        if (!nargs) { st_libc_fail(L, "malloc needs a size"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_MALLOC);
        return 1;
    }
    if (!strcmp(name, "calloc")) {
        if (nargs < 2) { st_libc_fail(L, "calloc needs two arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MUL, 0);
        st_libc_invoke(L, ST_LIB_MALLOC);
        st_push(L, ST_DUP, ST_TYPE_I64, 0, 0);
        st_const_i64(L, 0);
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_MUL, 0);
        st_libc_invoke(L, ST_LIB_MEMSET);
        return 1;
    }
    if (!strcmp(name, "free")) {
        if (nargs) st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        else st_const_i64(L, 0);
        st_libc_invoke(L, ST_LIB_FREE);
        return 0;
    }
    if (!strcmp(name, "atoi") || !strcmp(name, "atol") || !strcmp(name, "atoll")) {
        if (!nargs) { st_libc_fail(L, "atoi needs an argument"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_ATOI);
        return 1;
    }
    if (!strcmp(name, "getenv")) {
        uint32_t noff = 0;
        if (nargs && st_const_string(L->arg_wire[0], &noff)) {
            /* The environment is not modelled; PATH must look non-NULL, so a
             * constant name that is PATH returns a pointer to its own text. */
            const char *text = g_cf.str_pool + noff;
            if (!strcmp(text, "PATH")) {
                st_const_i64(L, (int64_t)st_string_base() + noff);
                return 1;
            }
        }
        st_const_i64(L, 0);
        return 1;
    }
    if (!strcmp(name, "sin") || !strcmp(name, "cos")) {
        if (!nargs) { st_libc_fail(L, "sin/cos needs an argument"); return 0; }
        uint8_t t = st_operand(L, L->arg_wire[0], 0);
        if (t == ST_TYPE_F32) st_push(L, ST_CONV, ST_TYPE_F64, ST_C_F2D, 0);
        else if (t != ST_TYPE_F64) { st_libc_fail(L, "sin/cos on a non-floating argument"); return 0; }
        st_libc_invoke(L, name[0] == 's' ? ST_LIB_SIN : ST_LIB_COS);
        return 1;
    }
    if (!strcmp(name, "strtol") || !strcmp(name, "strtoll") ||
        !strcmp(name, "strtoul") || !strcmp(name, "strtoull")) {
        if (nargs < 3) { st_libc_fail(L, "strtol needs three arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_operand(L, L->arg_wire[2], ST_TYPE_I64);
        st_libc_invoke(L, (name[5] == 'u') ? ST_LIB_STRTOUL : ST_LIB_STRTOL);
        return 1;
    }
    if (!strcmp(name, "strtod") || !strcmp(name, "atof") ||
        !strcmp(name, "strtof")) {
        bool as_float = !strcmp(name, "strtof");
        if (!nargs) { st_libc_fail(L, "strtod needs a string"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        if (nargs > 1) st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        else st_const_i64(L, 0);
        st_libc_invoke(L, as_float ? ST_LIB_STRTOF : ST_LIB_STRTOD);
        return 1;
    }
    if (!strcmp(name, "memchr")) {
        if (nargs < 3) { st_libc_fail(L, "memchr needs three arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_operand(L, L->arg_wire[2], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_MEMCHR);
        return 1;
    }
    if (!strcmp(name, "strcspn") || !strcmp(name, "strspn") || !strcmp(name, "strpbrk")) {
        if (nargs < 2) { st_libc_fail(L, "strcspn/strspn/strpbrk needs two arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_libc_invoke(L, name[3] == 'c' ? ST_LIB_STRCSPN :
                          name[3] == 's' ? ST_LIB_STRSPN : ST_LIB_STRPBRK);
        return 1;
    }
    if (!strcmp(name, "strncat") || !strcmp(name, "strcat")) {
        if (nargs < 2) { st_libc_fail(L, "strcat needs two arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_push(L, ST_DUP, ST_TYPE_I64, 0, 0);       /* strncat returns dst */
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        if (nargs > 2) st_operand(L, L->arg_wire[2], ST_TYPE_I64);
        else st_const_i64(L, 0x7FFFFFFF);
        st_libc_invoke(L, ST_LIB_STRNCAT);
        return 1;
    }
    if (!strcmp(name, "qsort")) {
        if (nargs < 4) { st_libc_fail(L, "qsort needs four arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        st_operand(L, L->arg_wire[2], ST_TYPE_I64);
        st_operand(L, L->arg_wire[3], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_QSORT);
        s_uses_frame = true;          /* the helper takes its key from the arena */
        return 0;
    }
    if (!strcmp(name, "vsnprintf") || !strcmp(name, "vsprintf")) {
        bool bounded = name[2] == 'n';
        uint32_t fmt_idx = bounded ? 2u : 1u;
        uint32_t ap_idx = fmt_idx + 1u;
        if (nargs < ap_idx + 1u) { st_libc_fail(L, "vsnprintf needs four arguments"); return 0; }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        if (bounded) st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        else st_const_i64(L, 0x7FFFFFFF);
        st_operand(L, L->arg_wire[fmt_idx], ST_TYPE_I64);
        st_operand(L, L->arg_wire[ap_idx], ST_TYPE_I64);
        st_libc_invoke(L, ST_LIB_VSNPRINTF);
        return 1;
    }
    if (!strcmp(name, "snprintf") || !strcmp(name, "sprintf")) {
        bool bounded = name[1] == 'n';
        uint32_t fmt_idx = bounded ? 2u : 1u;
        if (nargs <= fmt_idx) { st_libc_fail(L, "snprintf needs a buffer and a format"); return 0; }
        if (L->p->sn_tmp < 0) { st_libc_fail(L, "snprintf without a scratch cell"); return 0; }
        if (L->sn_depth)
            { st_libc_fail(L, "snprintf nested inside another snprintf's arguments"); return 0; }
        uint32_t foff = 0;
        if (!st_const_string(L->arg_wire[fmt_idx], &foff)) {
            /* Runtime format: vsnprintf writes the buffer itself and returns
             * the full length (the C snprintf contract). */
            if (L->p->va_tmp < 0) { st_libc_fail(L, "snprintf without a vararg area"); return 0; }
            st_operand(L, L->arg_wire[0], ST_TYPE_I64);
            st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)L->p->sn_tmp, 0);
            if (bounded) st_operand(L, L->arg_wire[1], ST_TYPE_I64);
            else st_const_i64(L, 0x7FFFFFFF);
            st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)(L->p->sn_tmp + 2), 0);
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)L->p->sn_tmp, 0);
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(L->p->sn_tmp + 2), 0);
            st_const_i64(L, (int64_t)fmt_idx);
            st_va_call_args(L, nargs, 0);
            if (L->failed) return 0;
            st_libc_invoke(L, ST_LIB_SNPRINTF_RT);
            st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
            return 1;
        }
        st_operand(L, L->arg_wire[0], ST_TYPE_I64);
        st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)L->p->sn_tmp, 0);
        if (bounded) st_operand(L, L->arg_wire[1], ST_TYPE_I64);
        else st_const_i64(L, 0x7FFFFFFF);
        st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)(L->p->sn_tmp + 2), 0);
        st_libc_invoke(L, ST_LIB_SN_BEGIN);
        L->sn_depth++;
        st_printf(L, nargs, fmt_idx, fmt_idx + 1u);
        L->sn_depth--;
        if (L->failed) return 0;
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)L->p->sn_tmp, 0);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(L->p->sn_tmp + 2), 0);
        st_libc_invoke(L, ST_LIB_SN_END);
        return 1;
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "unsupported external function '%s'", name);
    st_libc_fail(L, msg);
    return 0;
}

/* --- Control-flow and effectful nodes ------------------------------------- */

static void st_lower_node(Lower *L, uint32_t i) {
    const Node *n = &g_cf.nodes[i];
    uint8_t type = st_wire_type(n);
    uint8_t cc = n->aux;
    uint32_t idx = i - L->start_node;

    switch (n->op) {
    case OP_NOP:
        return;

    case OP_LABEL:
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_JMP:
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_JMP_IND:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_JMP_IND, ST_TYPE_VOID, 0, 0);
        return;

    case OP_ALLOCA:
        /* The frame prologue marks the arena; the allocation lives until the
         * next return (the emitter rounds the size and the address to 16). */
        if (L->p->frame_local < 0) {
            snprintf(L->err, L->errlen, "core '%s': alloca without a stack frame",
                     L->core->name);
            L->failed = true;
            return;
        }
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_ALLOCA, ST_TYPE_I64, 0, 0);
        st_store_value(L, i, ST_TYPE_I64);
        return;

    case OP_BRZ:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 0);
        return;

    case OP_BRNZ:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)st_net_label(L, (uint32_t)n->imm), 1);
        return;

    case OP_BR_CMP:
        st_operand(L, n->in0, ST_TYPE_I64);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;

    case OP_BR_CMP_IMM: {
        /* The immediate lives in a 16-bit field.  A signed comparison wants
         * the 16-bit pattern sign-extended; an unsigned one compares against
         * the value the C constant denotes (0x8000..0xFFFF stay positive). */
        bool uns = cc == CC_LO || cc == CC_LS || cc == CC_HI || cc == CC_HS;
        int64_t imm = uns ? (int64_t)(uint16_t)n->next : (int64_t)(int16_t)n->next;
        st_operand(L, n->in0, ST_TYPE_I64);
        st_const_i64(L, imm);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;
    }

    case OP_BR_FCMP: {
        uint8_t ft = st_wire_type(&g_cf.nodes[n->in0]);
        st_operand(L, n->in0, ft);
        st_operand(L, n->in1, ft);
        st_push(L, ST_BRCMP, ft, (uint16_t)st_net_label(L, (uint32_t)n->imm), cc);
        return;
    }

    case OP_MUX: {
        /* cond ? in0 : in1, with the destination local as the join. */
        uint32_t l_else = st_new_label(L), l_end = st_new_label(L);
        st_operand(L, n->in2, ST_TYPE_I64);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_operand(L, n->in0, type);
        st_store_value(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_operand(L, n->in1, type);
        st_store_value(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        (void)idx;
        return;
    }

    case OP_MUX_CMP_IMM: {
        /* in0 is the value when `in2 <cc> imm`, in1 otherwise (the native
         * backends' CSEL picks in0 on cc). */
        uint32_t l_else = st_new_label(L), l_end = st_new_label(L);
        st_operand(L, n->in2, ST_TYPE_I64);
        st_const_i64(L, n->imm);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)l_else, cc);
        st_operand(L, n->in1, type);
        st_store_value(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_else, 0);
        st_operand(L, n->in0, type);
        st_store_value(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_MUX_TST1: {
        /* bit0 == 0 -> in0, else in1 + aux (the native backends' CSEL EQ). */
        uint32_t l_even = st_new_label(L), l_end = st_new_label(L);
        st_operand(L, n->in2, ST_TYPE_I64);
        st_const_i64(L, 1);
        st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
        st_push(L, ST_BRZ, ST_TYPE_VOID, (uint16_t)l_even, 0);
        if (n->aux) {
            st_operand(L, n->in1, type);
            st_const_i64(L, n->aux);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
        } else {
            st_operand(L, n->in1, type);
        }
        st_store_value(L, i, type);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_even, 0);
        st_operand(L, n->in0, type);
        st_store_value(L, i, type);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_ATOMIC_LD: {
        uint8_t kind = (uint8_t)n->aux;
        if (st_mem_type(kind) != ST_TYPE_I64) { st_libc_fail(L, "atomic floating-point loads are not supported"); return; }
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_MEM_LD, ST_TYPE_I64, kind, 0);
        st_store_value(L, i, ST_TYPE_I64);
        return;
    }

    case OP_ATOMIC_ST: {
        uint8_t kind = (uint8_t)n->aux;
        if (st_mem_type(kind) != ST_TYPE_I64) { st_libc_fail(L, "atomic floating-point stores are not supported"); return; }
        st_operand(L, n->in1, ST_TYPE_I64);   /* value, then address */
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        return;
    }

    case OP_ATOMIC_FENCE:
        return;                                /* single-threaded target */

    case OP_ATOMIC_ADD:
    case OP_ATOMIC_RMW: {
        /* in0 = address, in1 = addend/operand; returns the old value.  The
         * IR's store convention is [value, address], so the address and the
         * old value go through two spill cells. */
        uint8_t kind = (uint8_t)n->aux;
        uint32_t rmw = n->op == OP_ATOMIC_ADD ? 0u : (uint32_t)n->imm >> 3;
        uint32_t tmp = (uint32_t)L->p->atomic_tmp;   /* addr, old */
        if (st_mem_type(kind) != ST_TYPE_I64) { st_libc_fail(L, "atomic arithmetic on a non-integer object"); return; }
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_push(L, ST_MEM_LD, ST_TYPE_I64, kind, 0);
        st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
        st_operand(L, n->in1, ST_TYPE_I64);
        switch (rmw) {
        case 0: case 1: case 6: case 7:        /* add / sub / C11 add / C11 sub */
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
            break;
        case 2:
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_AND, 0);
            break;
        case 3:
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_OR, 0);
            break;
        case 4:
            st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
            st_push(L, ST_BIN, ST_TYPE_I64, ST_B_XOR, 0);
            break;
        default:                               /* exchange */
            break;
        }
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)(tmp + 2), 0);
        st_store_value(L, i, ST_TYPE_I64);
        return;
    }

    case OP_ATOMIC_CAS: {
        /* in0 = object, in1 = expected pointer, in2 = desired value. */
        uint8_t kind = (uint8_t)n->aux;
        uint32_t tmp = (uint32_t)L->p->atomic_tmp;
        uint32_t l_fail = st_new_label(L), l_end = st_new_label(L);
        if (st_mem_type(kind) != ST_TYPE_I64) { st_libc_fail(L, "atomic compare-and-swap on a non-integer object"); return; }
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_MEM_LD, ST_TYPE_I64, kind, 0);
        st_push(L, ST_STORE, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_MEM_LD, ST_TYPE_I64, kind, 0);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_push(L, ST_BRCMP, ST_TYPE_I64, (uint16_t)l_fail, CC_NE);
        st_operand(L, n->in2, ST_TYPE_I64);
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        st_const_i64(L, 1);
        st_store_value(L, i, ST_TYPE_I64);
        st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)l_end, 0);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_fail, 0);
        st_push(L, ST_LOAD, ST_TYPE_I64, (uint16_t)tmp, 0);
        st_operand(L, n->in1, ST_TYPE_I64);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        st_const_i64(L, 0);
        st_store_value(L, i, ST_TYPE_I64);
        st_push(L, ST_LABEL, ST_TYPE_VOID, (uint16_t)l_end, 0);
        return;
    }

    case OP_MEM_ST: {
        uint8_t kind = MEM_AUX_KIND(n->aux);
        uint8_t vt = st_mem_type(kind);
        int32_t arr = n->in0 != WIRE_NONE ? st_wire_array(n->in0) : -1;
        if (arr >= 0) {
            const StArray *da = st_array_at((uint32_t)arr);
            st_push(L, ST_ARR_BASE, ST_TYPE_REF, (uint16_t)arr, 0);
            int32_t dyn = st_wire_array_index(n->in0);
            if (dyn >= 0) st_operand(L, (uint32_t)dyn, ST_TYPE_I64);
            else if (n->in1 != WIRE_NONE) st_operand(L, n->in1, ST_TYPE_I64);
            else st_const_i64(L, 0);
            int32_t off = st_wire_array_offset(n->in0) + n->imm;
            if (off) {
                st_const_i64(L, off / da->elem_size);
                st_push(L, ST_BIN, ST_TYPE_I64, ST_B_ADD, 0);
            }
            st_push(L, ST_CONV, ST_TYPE_I32, ST_C_L2I, 0);
            st_operand(L, n->in2, vt);
            st_push(L, ST_ARR_ST, ST_TYPE_VOID, 0, kind);
            return;
        }
        st_operand(L, n->in2, vt);
        st_address(L, n);
        st_push(L, ST_MEM_ST, ST_TYPE_VOID, kind, 0);
        return;
    }

    case OP_ARG: {
        /* `aux` is a register index, not the argument position: an integer
         * argument and an FP argument can both be register 0.  The arguments
         * are the ARG nodes in call order, so append positionally. */
        if (n->aux & ARG_QUAD) {
            st_libc_fail(L, "128-bit (SIMD) call arguments are not supported");
            return;
        }
        uint32_t arg = L->nargs;
        if (arg >= ST_ARG_MAX) {
            st_libc_fail(L, "too many call arguments");
            return;
        }
        L->arg_wire[arg] = n->in0;
        L->arg_type[arg] = st_wire_type(&g_cf.nodes[n->in0]);
        L->nargs = arg + 1;
        return;
    }

    case OP_EXTERN_CALL: {
        int has_result = st_extern_call(L, n);
        uint32_t idx = i - L->start_node;
        if (!L->failed && has_result && s_mat[idx])
            st_store_value(L, i, st_wire_type(n));
        for (uint32_t a = 0; a < ST_ARG_MAX; a++) L->arg_wire[a] = WIRE_NONE;
        L->nargs = 0;
        return;
    }

    case OP_CALL_IND: {
        uint32_t nargs = n->aux;
        for (uint32_t a = 0; a < nargs; a++) {
            if (L->arg_wire[a] == WIRE_NONE) {
                if (!L->failed) {
                    snprintf(L->err, L->errlen,
                             "core '%s': indirect call argument %u is missing",
                             L->core->name, a);
                    L->failed = true;
                }
                return;
            }
            st_operand(L, L->arg_wire[a], 0);
            st_to_bits(L, L->arg_type[a]);
            L->arg_wire[a] = WIRE_NONE;
        }
        L->nargs = 0;
        /* The callee id is evaluated last and sits below the arguments. */
        st_operand(L, n->in0, ST_TYPE_I64);
        st_push(L, ST_CALL_IND, ST_TYPE_I64, 0, nargs);
        if (s_mat[i - L->start_node]) {
            st_from_bits(L, st_wire_type(n));
            st_store_value(L, i, st_wire_type(n));
        } else {
            st_push(L, ST_POP, ST_TYPE_I64, 0, 0);   /* void indirect call */
        }
        return;
    }

    case OP_CORE_CALL: {
        uint32_t nargs = n->aux;
        uint32_t callee = (uint32_t)n->imm;
        bool ret_void = cf_core_returns_void(callee);
        bool variadic = callee < g_cf.core_count && g_cf.cores[callee].is_variadic;
        if (variadic) {
            uint32_t named = g_cf.cores[callee].num_params;
            if (nargs < named) {
                snprintf(L->err, L->errlen, "core '%s': variadic call misses named parameters",
                         L->core->name);
                L->failed = true;
                return;
            }
            st_va_call_args(L, nargs, named);
            if (ret_void) {
                st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)callee, named + 1u);
                st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
                return;
            }
            st_push(L, ST_CALL, ST_TYPE_I64, (uint16_t)callee, named + 1u);
            st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
            st_from_bits(L, type);
            st_store_value(L, i, type);
            return;
        }
        for (uint32_t a = 0; a < nargs; a++) {
            if (L->arg_wire[a] == WIRE_NONE) {
                if (!L->failed) {
                    snprintf(L->err, L->errlen, "core '%s': call argument %u is missing",
                             L->core->name, a);
                    L->failed = true;
                }
                return;
            }
            st_operand(L, L->arg_wire[a], 0);
            st_to_bits(L, L->arg_type[a]);
            L->arg_wire[a] = WIRE_NONE;
        }
        L->nargs = 0;
        if (ret_void) {
            st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)n->imm, nargs);
            return;
        }
        /* The ABI returns raw bits in a long; convert after the call. */
        st_push(L, ST_CALL, ST_TYPE_I64, (uint16_t)n->imm, nargs);
        st_from_bits(L, type);
        st_store_value(L, i, type);
        return;
    }

    case OP_CORE_TAIL: {
        uint32_t nargs = n->aux;
        uint32_t callee = (uint32_t)n->imm;
        bool ret_void = cf_core_returns_void(callee);
        bool variadic = callee < g_cf.core_count && g_cf.cores[callee].is_variadic;

        /* A self tail call with exactly the named parameters becomes a loop:
         * store the fresh arguments into the parameter slots (in their typed
         * form) and jump back to the label after the prologue.  A self call
         * that also passes varargs cannot loop (its area would accumulate),
         * so it takes the call path below; other tail calls remain calls. */
        if (callee == (uint32_t)(L->core - g_cf.cores) &&
            nargs == L->core->num_params) {
            for (uint32_t a = 0; a < nargs; a++) {
                if (L->arg_wire[a] == WIRE_NONE) {
                    if (!L->failed) {
                        snprintf(L->err, L->errlen, "core '%s': tail-call argument %u is missing",
                                 L->core->name, a);
                        L->failed = true;
                    }
                    return;
                }
                uint8_t t = st_operand(L, L->arg_wire[a], 0);
                if (t == ST_TYPE_I32) st_push(L, ST_CONV, ST_TYPE_I64, ST_C_I2L, 0);
                st_to_bits(L, t);
                L->arg_wire[a] = WIRE_NONE;
            }
            L->nargs = 0;
            for (uint32_t a = nargs; a-- > 0;) {
                uint8_t t = st_slot_type(L->core, a);
                st_from_bits(L, t);
                st_push(L, ST_STORE, t, (uint16_t)st_slot_local(a), 0);
            }
            st_push(L, ST_JMP, ST_TYPE_VOID, (uint16_t)L->tail_label, 0);
            return;
        }
        if (variadic) {
            uint32_t named = g_cf.cores[callee].num_params;
            if (nargs < named) {
                snprintf(L->err, L->errlen, "core '%s': variadic tail call misses named parameters",
                         L->core->name);
                L->failed = true;
                return;
            }
            st_va_call_args(L, nargs, named);
            if (ret_void) {
                st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)callee, named + 1u);
                st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
                st_push(L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
            } else {
                st_push(L, ST_CALL, ST_TYPE_I64, (uint16_t)callee, named + 1u);
                st_push(L, ST_VA_LEAVE, ST_TYPE_VOID, 0, 0);
                st_push(L, ST_RET, ST_TYPE_I64, 0, 0);
            }
            return;
        }
        for (uint32_t a = 0; a < nargs; a++) {
            if (L->arg_wire[a] == WIRE_NONE) {
                if (!L->failed) {
                    snprintf(L->err, L->errlen, "core '%s': tail-call argument %u is missing",
                             L->core->name, a);
                    L->failed = true;
                }
                return;
            }
            st_operand(L, L->arg_wire[a], 0);
            st_to_bits(L, L->arg_type[a]);
            L->arg_wire[a] = WIRE_NONE;
        }
        L->nargs = 0;

        if (ret_void) {
            st_push(L, ST_CALL, ST_TYPE_VOID, (uint16_t)n->imm, nargs);
            st_push(L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
        } else {
            st_push(L, ST_CALL, ST_TYPE_I64, (uint16_t)n->imm, nargs);
            st_from_bits(L, type);
            st_push(L, ST_RET, ST_TYPE_I64, 0, 0);
        }
        return;
    }

    case OP_RET:
        if (n->in0 == WIRE_NONE) {
            st_push(L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
        } else {
            uint8_t rt = st_wire_type(&g_cf.nodes[n->in0]);
            st_operand(L, n->in0, rt);
            st_to_bits(L, rt);
            st_push(L, ST_RET, ST_TYPE_I64, 0, 0);
        }
        return;

    case OP_FFLOP_WR: {
        uint8_t want = st_slot_type(L->core, (uint32_t)n->imm);
        uint8_t have = st_wire_type(&g_cf.nodes[n->in0]);
        if (want != have) {
            if (!L->failed) {
                snprintf(L->err, L->errlen,
                         "core '%s': flip-flop %d stores a type-%u wire into a type-%u slot",
                         L->core->name, n->imm, have, want);
                L->failed = true;
            }
            return;
        }
        st_operand(L, n->in0, want);
        st_push(L, ST_STORE, want, (uint16_t)st_slot_local((uint32_t)n->imm), 0);
        return;
    }

    default:
        if (cf_safe_getenv("CF_JVM_TRACE_NODES"))
            fprintf(stderr, "  default w%u op=%u %s value=%d mat=%u\n", i, n->op,
                    cf_op_name(n->op), st_is_value_op(n->op), s_mat[idx]);
        if (st_is_value_op(n->op)) {
            if (!s_mat[idx]) return;   /* fused into its single user */
            st_emit_value_op(L, i);
            st_store_value(L, i, type);
            return;
        }
        st_fail(L, n, i);
        return;
    }
}

/* Netlist liveness for the lowering: branches only target labels, so a node
 * is live iff some path from the entry reaches it.  Unreachable instructions
 * have no stack-map frame the JVM can justify (and the frontend does emit
 * them, e.g. an end-of-then jump after a `goto`), so the lowering drops them. */
static uint8_t s_live[ST_MAX_WIRES];

static void st_push_live(uint32_t start, uint32_t nw, uint32_t dst,
                         uint32_t *sp, uint32_t *stack) {
    uint32_t k = dst - start;
    if (dst < start || k >= nw || s_live[k]) return;
    s_live[k] = 1;
    stack[(*sp)++] = dst;
}

static bool st_mark_live(const IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    uint32_t nw = end - start;
    if (nw > ST_MAX_WIRES) { memset(s_live, 1, ST_MAX_WIRES); return true; }
    memset(s_live, 0, nw);
    if (nw == 0) return true;
    uint32_t cap = g_cf.label_count ? g_cf.label_count : 1;
    uint32_t *label_node = malloc((size_t)cap * sizeof(*label_node));
    uint8_t  *addr = calloc((size_t)cap, 1);
    uint32_t *stack = malloc((size_t)nw * sizeof(*stack));
    if (!label_node || !addr || !stack) {
        free(label_node); free(addr); free(stack);
        memset(s_live, 1, nw);       /* no pass: keep the old behaviour */
        return true;
    }
    for (uint32_t k = 0; k < cap; k++) label_node[k] = UINT32_MAX;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op == OP_LABEL && (uint32_t)n->imm < cap)
            label_node[n->imm] = i;
        else if (n->op == OP_LABEL_ADDR && (uint32_t)n->imm < cap)
            addr[n->imm] = 1;
    }

    uint32_t sp = 0;
    s_live[0] = 1;
    stack[sp++] = start;
    while (sp) {
        uint32_t i = stack[--sp];
        const Node *n = &g_cf.nodes[i];
        switch (n->op) {
        case OP_JMP:
            if ((uint32_t)n->imm < cap && label_node[n->imm] != UINT32_MAX)
                st_push_live(start, nw, label_node[n->imm], &sp, stack);
            break;
        case OP_JMP_IND:
            /* Every address-taken label is a possible destination. */
            for (uint32_t k = 0; k < cap; k++)
                if (addr[k] && label_node[k] != UINT32_MAX)
                    st_push_live(start, nw, label_node[k], &sp, stack);
            break;
        case OP_RET:
        case OP_CORE_TAIL:
            break;
        case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
            if ((uint32_t)n->imm < cap && label_node[n->imm] != UINT32_MAX)
                st_push_live(start, nw, label_node[n->imm], &sp, stack);
            if (i + 1 < end) st_push_live(start, nw, i + 1, &sp, stack);
            break;
        case OP_SWITCH_TBL:
            /* Not lowered by this backend; keep everything so its own
             * diagnostic, rather than "unreachable", is reported. */
            memset(s_live, 1, nw);
            sp = 0;
            break;
        default:
            if (i + 1 < end) st_push_live(start, nw, i + 1, &sp, stack);
            break;
        }
    }
    free(label_node);
    free(addr);
    free(stack);
    return true;
}

bool st_lower_core(StProgram *p, const IPCore *core, char *err, size_t errlen) {
    Lower L = {0};
    for (uint32_t a = 0; a < ST_ARG_MAX; a++) L.arg_wire[a] = WIRE_NONE;
    L.p = p;
    L.core = core;
    L.start_node = core->start_node;
    L.end_node = core->end_node;
    L.nw = core->end_node - core->start_node;
    L.err = err;
    L.errlen = errlen;

    if (L.nw > ST_MAX_WIRES) {
        snprintf(err, errlen, "core '%s': %u wires exceed the analysis limit",
                 core->name, L.nw);
        return false;
    }

    st_prologue(&L);
    if (L.failed) return false;

    st_analyze(&L);
    st_assign_locals(&L);
    st_prov_run(core, false);   /* which wires hold which direct-array bases */
    if (L.failed) return false;

    bool trace = cf_safe_getenv("CF_JVM_TRACE_NODES") != NULL;
    if (!st_mark_live(core)) return false;
    for (uint32_t i = core->start_node; i < core->end_node && !L.failed; i++) {
        if (!s_live[i - core->start_node]) continue;
        if (trace) {
            const Node *n = &g_cf.nodes[i];
            fprintf(stderr, "  node w%u %s in=(%d,%d,%d) aux=%u imm=%d mat=%u -> ir %u\n",
                    i, cf_op_name(n->op), n->in0, n->in1, n->in2, n->aux, n->imm,
                    s_mat[i - core->start_node], p->count);
        }
        L.node_index = i;
        st_lower_node(&L, i);
    }
    if (L.failed) return false;

    if (p->count == 0 || (p->ins[p->count - 1].op != ST_RET &&
                          p->ins[p->count - 1].op != ST_RET_VOID &&
                          p->ins[p->count - 1].op != ST_JMP &&
                          p->ins[p->count - 1].op != ST_JMP_IND)) {
        st_push(&L, ST_RET_VOID, ST_TYPE_VOID, 0, 0);
    }
    p->fused_nodes = L.fused;
    /* Fusion evaluates a chain at its user's position, so the bytecode stack
     * can rise above the depth the linear IR model sees.  The emitter adds
     * this slack to p->max_stack. */
    p->fuse_stack = ST_FUSE_SLACK;
    return !L.failed;
}
