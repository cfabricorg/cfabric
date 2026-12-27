/* Native little-endian eBPF. r0-r5 are scratch / call arguments. Values
 * live across calls use r6-r9, then reusable eight-byte stack slots. */
#include "cfabric_ir.h"
#include "cf_elf.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>

typedef struct {
    uint8_t op, regs;
    int16_t off;
    int32_t imm;
} Insn;

typedef struct {
    unsigned last, pc;
    bool reachable;
    int loc; /* register, negative frame offset or zero (rematerialize) */
} Wire;

typedef struct { uint64_t offset, info; } Rel;

typedef struct {
    const GlobalVar *map, *license;
    Rel *rel;
    unsigned nrel, nargs;
    Insn *code;
    unsigned count, cap;
    Wire *w;
    unsigned *labels;
    unsigned busy[4 + 4096/8];
    unsigned slots;
    int frame;
} Bpf;

static void emit(Bpf *b, int op, int dst, int src, int off, int32_t imm) {
    if (b->count == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 128;
        b->code = realloc(b->code, b->cap * sizeof(Insn));
        if (!b->code) cf_die(0, "bpf: out of memory");
    }
    b->code[b->count++] = (Insn){op, dst | (src << 4), off, imm};
}

static void literal(Bpf *b, int r, int64_t val) {
    if (val == (int32_t)val) {
        emit(b, 0xb7, r, 0, 0, val);
    } else {
        emit(b, 0x18, r, 0, 0, val);
        emit(b, 0, 0, 0, 0, (uint64_t)val >> 32);
    }
}

static void load(Bpf *b, int r, uint16_t id) {
    if (id == WIRE_NONE) cf_die(0, "bpf: missing operand");
    const Node *n = &g_cf.nodes[id];
    int loc = b->w[id].loc;
    if (n->op == OP_CONST) literal(b, r, g_cf.consts[n->imm]);
    else if (loc < 0) emit(b, 0x79, r, 10, loc, 0);
    else if (loc) emit(b, 0xbf, r, loc, 0, 0);
    else cf_die(0, "bpf: missing value for wire %u", id);
}

static void save(Bpf *b, unsigned i) {
    Wire *w = &b->w[i];
    if (!w->last) return;
    for (unsigned j = 0; j < b->slots; j++) {
        if (b->busy[j] > i) continue;
        b->busy[j] = w->last;
        if (j < 4) {
            w->loc = 6 + j;
            emit(b, 0xbf, w->loc, 0, 0, 0);
        } else {
            w->loc = b->frame - 8 * ((int)j - 3);
            emit(b, 0x7b, 10, 0, w->loc, 0);
        }
        return;
    }
    cf_die(0, "bpf: spill exceeds stack limit");
}

static int jump(unsigned cc) {
    static const uint8_t ops[] = {0x1d,0x5d,0xcd,0xdd,0x6d,0x7d,0xad,0xbd,0x2d,0x3d};
    if (cc >= sizeof(ops)) cf_die(0, "bpf: unsupported comparison");
    return ops[cc];
}

static void extend(Bpf *b, unsigned bits, bool sign) {
    emit(b, 0x67, 0, 0, 0, 64 - bits);
    emit(b, sign ? 0xc7 : 0x77, 0, 0, 0, 64 - bits);
}

static void memory(Bpf *b, const Node *n) {
    static const int size[] = {0x10,0x10,0x08,0x08,0,0,0x18};
    unsigned k = MEM_AUX_KIND(n->aux), scale = MEM_AUX_SCALE(n->aux);
    if (k > MEM_I64) cf_die(0, "bpf: expected integer memory access");
    load(b, 1, n->in0);
    /* Linux requires direct context accesses through an unmodified base.
     * Fold a constant subscript into the memory instruction when it fits. */
    int off = n->imm;
    bool indexed = n->in1 != WIRE_NONE;
    if (indexed && g_cf.nodes[n->in1].op == OP_CONST) {
        uint64_t index = g_cf.consts[g_cf.nodes[n->in1].imm];
        int64_t folded = (int64_t)((index << scale) + (uint64_t)off);
        if (folded == (int16_t)folded) {
            off = (int)folded;
            indexed = false;
        }
    }
    if (indexed) {
        load(b, 2, n->in1);
        if (scale) emit(b, 0x67, 2, 0, 0, scale);
        emit(b, 0x0f, 1, 2, 0, 0);
    }
    if (off != (int16_t)off) {
        emit(b, 0x07, 1, 0, 0, off);
        off = 0;
    }
    if (n->op == OP_MEM_ST) {
        load(b, 0, n->in2);
        emit(b, 0x63 | size[k], 1, 0, off, 0);
    } else {
        emit(b, 0x61 | size[k], 0, 1, off, 0);
        if (!(k & 1) && k < MEM_I64) extend(b, 8 * cf_mem_width(k), true);
    }
}

static int helper(const char *name, unsigned nargs) {
    static const struct { const char *name; int id, args; } helpers[] = {
        {"bpf_map_lookup_elem", 1, 2}, {"bpf_map_update_elem", 2, 4},
        {"bpf_map_delete_elem", 3, 2}, {"bpf_ktime_get_ns", 5, 0},
        {"bpf_get_prandom_u32", 7, 0}, {"bpf_get_smp_processor_id", 8, 0},
        {"bpf_get_current_pid_tgid", 14, 0}, {"bpf_get_current_uid_gid", 15, 0},
        {"bpf_get_current_comm", 16, 2}, {"bpf_redirect", 23, 2},
        {"bpf_redirect_map", 51, 3}
    };
    for (unsigned i = 0; i < sizeof(helpers)/sizeof(*helpers); i++)
        if (!strcmp(name, helpers[i].name) && nargs == (unsigned)helpers[i].args)
            return helpers[i].id;
    cf_die(0, "bpf: unknown helper or incorrect argument count for '%s'", name);
    return 0;
}

static void lower(Bpf *b, const Node *n) {
    static const uint8_t alu[OP_COUNT] = {
        [OP_ADD]=0x0f, [OP_SUB]=0x1f, [OP_MUL]=0x2f, [OP_UDIV]=0x3f,
        [OP_OR]=0x4f, [OP_AND]=0x5f, [OP_SHL]=0x6f, [OP_LSR]=0x7f,
        [OP_UMOD]=0x9f, [OP_XOR]=0xaf, [OP_ASR]=0xcf
    };
    if (n->op >= OP_COUNT) cf_die(0, "bpf: invalid opcode");
    if (alu[n->op]) {
        load(b, 0, n->in0);
        load(b, 1, n->in1);
        emit(b, alu[n->op], 0, 1, 0, 0);
        return;
    }
    switch (n->op) {
    case OP_NOP: case OP_COMPILER_BARRIER: break;
    case OP_COPY: load(b, 0, n->in0); break;
    case OP_FFLOP_RD: emit(b, 0x79, 0, 10, -8 * (n->imm + 1), 0); break;
    case OP_FFLOP_WR:
        load(b, 0, n->in0);
        emit(b, 0x7b, 10, 0, -8 * (n->imm + 1), 0);
        break;
    case OP_ARG:
        if (b->nargs >= 5) cf_die(0, "bpf: too many arguments");
        load(b, ++b->nargs, n->in0);
        break;
    case OP_EXTERN_CALL:
        if (g_cf.target_arch == ARCH_SBPF) cf_die(0, "sbpf: external calls are unsupported");
        if (n->aux != b->nargs) cf_die(0, "bpf: invalid argument sequence");
        emit(b, 0x85, 0, 0, 0, helper(g_cf.externs[n->imm].name, b->nargs));
        b->nargs = 0;
        break;
    case OP_GLOB_ADDR:
        if (!b->map || b->map->data_off != (unsigned)n->imm)
            cf_die(0, "bpf: expected a .maps reference");
        /* R_BPF_64_64 against the map symbol at index 2. The loader
         * replaces this double-word immediate with a map descriptor. */
        b->rel[b->nrel++] = (Rel){b->count * sizeof(Insn), (2ULL << 32) | 1};
        emit(b, 0x18, 0, 0, 0, 0);
        emit(b, 0, 0, 0, 0, 0);
        break;
    case OP_STACK_ADDR:
        emit(b, 0xbf, 0, 10, 0, 0);
        emit(b, 0x07, 0, 0, 0, b->frame + n->imm);
        break;
    case OP_MEM_LD: case OP_MEM_ST: memory(b, n); break;
    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW:
        load(b, 0, n->in0);
        extend(b, 8u << ((n->op - OP_SXTB) % 3), n->op < OP_UXTB);
        break;
    case OP_NEG: case OP_BITNOT:
        load(b, 0, n->in0);
        if (n->op == OP_NEG) emit(b, 0x87, 0, 0, 0, 0);
        else emit(b, 0xa7, 0, 0, 0, -1);
        break;
    case OP_CMP: case OP_LNOT:
        load(b, 1, n->in0);
        if (n->op == OP_CMP) load(b, 2, n->in1);
        literal(b, 0, 1);
        if (n->op == OP_CMP) emit(b, jump(n->aux), 1, 2, 1, 0);
        else emit(b, 0x15, 1, 0, 1, 0);
        literal(b, 0, 0);
        break;
    case OP_MUX:
        load(b, 1, n->in2);
        load(b, 0, n->in0);
        load(b, 2, n->in1);
        emit(b, 0x55, 1, 0, 1, 0);
        emit(b, 0xbf, 0, 2, 0, 0);
        break;
    case OP_JMP: emit(b, 0x05, 0, 0, 0, 0); break;
    case OP_BRZ: case OP_BRNZ:
        load(b, 0, n->in0);
        emit(b, n->op == OP_BRZ ? 0x15 : 0x55, 0, 0, 0, 0);
        break;
    case OP_BR_CMP:
        load(b, 0, n->in0);
        load(b, 1, n->in1);
        emit(b, jump(n->aux), 0, 1, 0, 0);
        break;
    case OP_RET:
        if (n->in0 == WIRE_NONE) literal(b, 0, 0);
        else load(b, 0, n->in0);
        emit(b, 0x95, 0, 0, 0, 0);
        break;
    default: cf_die(0, "bpf: unsupported operation %s", cf_op_name(n->op));
    }
}

static bool branch(const Node *n) {
    return n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP;
}

/* Linux rejects unreachable instructions, including the frontend's
 * implicit return after an if/else whose arms both exit. Follow backwards
 * edges too, since a loop body may appear before its condition. */
static void mark_reachable(Bpf *b, const IPCore *c) {
    unsigned *work = malloc((c->end_node - c->start_node + 1) * sizeof(*work));
    if (!work) cf_die(0, "bpf: out of memory");
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if ((branch(n) || n->op == OP_LABEL) && (unsigned)n->imm >= g_cf.label_count)
            cf_die(0, "bpf: invalid label");
        if (n->op == OP_LABEL) b->labels[n->imm] = i + 1;
    }
    unsigned count = 0;
    work[count++] = c->start_node;
    while (count) {
        unsigned i = work[--count];
        for (; i < c->end_node && !b->w[i].reachable; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            b->w[i].reachable = true;
            if (branch(n)) {
                if (!b->labels[n->imm]) cf_die(0, "bpf: missing branch label");
                work[count++] = b->labels[n->imm] - 1;
            }
            if (n->op == OP_RET || n->op == OP_JMP) break;
        }
    }
    free(work);
}

static void program(Bpf *b, const IPCore *c) {
    if (c->is_asm || c->is_variadic || c->num_params > 1 ||
        ty_is_float(c->ret_type) || ty_is_struct(c->ret_type) || ty_is_ptr_or_arr(c->ret_type) ||
        c->ret_type.base == TY_VOID || ty_is_quad(c->ret_type) || ty_is_128int(c->ret_type) ||
        (c->num_params && !ty_is_ptr_or_arr(g_cf.param_types[c->param_offset])))
        cf_die(0, "bpf: expected an integer program with at most one context pointer");
    unsigned limit = g_cf.target_arch == ARCH_SBPF ? 4096 : 512;
    if (c->local_mem_bytes > limit || c->num_locals > (limit - c->local_mem_bytes) / 8)
        cf_die(0, "bpf: frame exceeds %u bytes", limit);
    b->frame = -8 * (int)(c->num_locals + (c->local_mem_bytes + 7) / 8);
    b->slots = 4 + (limit + b->frame) / 8;
    if (b->map) {
        b->rel = calloc(c->end_node - c->start_node, sizeof(Rel));
        if (!b->rel) cf_die(0, "bpf: out of memory");
    }
    b->w = calloc(g_cf.node_count + 1, sizeof(Wire));
    b->labels = calloc(g_cf.label_count + 1, sizeof(unsigned));
    if (!b->w || !b->labels) cf_die(0, "bpf: out of memory");
    mark_reachable(b, c);
    bool context = false;
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!b->w[i].reachable) continue;
        if (n->flags & FLAG_FLOAT) cf_die(0, "bpf: floating point is unsupported");
        if (n->op == OP_FFLOP_RD && !n->imm) context = true;
        if (n->in0 != WIRE_NONE) b->w[n->in0].last = i;
        if (n->in1 != WIRE_NONE) b->w[n->in1].last = i;
        if (n->in2 != WIRE_NONE) b->w[n->in2].last = i;
    }
    if (context && c->num_params) emit(b, 0x7b, 10, 1, -8, 0);
    bool open = true;
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!b->w[i].reachable) continue;
        if (n->op == OP_LABEL) {
            b->labels[n->imm] = b->count + 1;
            open = true;
        } else if (open && n->op != OP_CONST) {
            lower(b, n);
            b->w[i].pc = b->count;
            save(b, i);
            open = n->op != OP_RET && n->op != OP_JMP;
        }
    }
    if (open) {
        literal(b, 0, 0);
        emit(b, 0x95, 0, 0, 0, 0);
    }
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        unsigned pc = b->w[i].pc;
        if (!pc || !branch(n)) continue;
        int delta = (int)b->labels[n->imm] - 1 - (int)pc;
        if (!b->labels[n->imm] || delta != (int16_t)delta) cf_die(0, "bpf: invalid jump target");
        b->code[pc - 1].off = delta;
    }
    free(b->w);
    free(b->labels);
}

typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} LoadSegment;

typedef struct {
    Elf64_Ehdr hdr;
    LoadSegment segment;
    Elf64_Shdr sh[12];
    const void *data[12];
    char names[4096];
    unsigned used;
    size_t size;
} Image;

static unsigned string(Image *e, const char *s) {
    unsigned at = e->used;
    size_t n = strlen(s) + 1;
    if (n > sizeof(e->names) - at) cf_die(0, "bpf: string table full");
    memcpy(e->names + at, s, n);
    e->used += n;
    return at;
}

static unsigned section(Image *e, const char *name, unsigned type, unsigned flags,
                        unsigned align, const void *data, size_t size) {
    unsigned i = e->hdr.e_shnum++;
    if (i >= sizeof(e->sh)/sizeof(*e->sh)) cf_die(0, "bpf: too many sections");
    e->size = (e->size + align - 1) & ~(size_t)(align - 1);
    e->sh[i] = (Elf64_Shdr){.sh_name=string(e, name), .sh_type=type, .sh_flags=flags,
        .sh_offset=e->size, .sh_size=size, .sh_addralign=align};
    e->data[i] = data;
    e->size += size;
    return i;
}

static void write_image(Image *e, const char *path) {
    unsigned names = section(e, ".strtab", SHT_STRTAB, 0, 1, e->names, 0);
    e->hdr.e_shstrndx = names;
    e->sh[names].sh_size = e->used;
    e->size += e->used;
    e->hdr.e_shoff = (e->size + 7) & ~(size_t)7;
    size_t tables = e->hdr.e_shnum * sizeof(Elf64_Shdr);
    size_t len = e->hdr.e_shoff + tables;
    uint8_t *buf = calloc(1, len);
    if (!buf) cf_die(0, "bpf: out of memory");
    memcpy(buf, &e->hdr, sizeof(e->hdr));
    if (e->hdr.e_phnum) memcpy(buf + e->hdr.e_phoff, &e->segment, sizeof(e->segment));
    memcpy(buf + e->hdr.e_shoff, e->sh, tables);
    for (unsigned i = 1; i < e->hdr.e_shnum; i++)
        memcpy(buf + e->sh[i].sh_offset, e->data[i], e->sh[i].sh_size);
    if (!cf_write_file(path, buf, len)) cf_die(0, "bpf: cannot write '%s'", path);
    free(buf);
}

static void initializer(const GlobalVar *g, void *data, size_t size) {
    uint32_t count;
    const GlobalInit *inits = cf_global_initializers(&count);
    if (!g->byte_size || g->byte_size > size) cf_die(0, "bpf: invalid size for '%s'", g->name);
    for (unsigned i = 0; i < count; i++) {
        const GlobalInit *v = &inits[i];
        unsigned off = v->data_off - g->data_off;
        if (off >= g->byte_size) continue;
        unsigned width = cf_mem_width(v->mem_kind);
        if (v->sym_kind != INIT_VALUE || width > g->byte_size - off)
            cf_die(0, "bpf: expected scalar initializers for '%s'", g->name);
        memcpy((char *)data + off, &v->val, width);
    }
}

/* libbpf's __uint(field, n) is a pointer to an array of n integers.
 * Encode the four properties as types, leaving the ELF .maps data zeroed. */
static size_t map_btf(const GlobalVar *map, uint32_t *buf) {
    uint32_t props[4] = {0};
    initializer(map, props, sizeof(props));
    if (map->byte_size != sizeof(props) || !props[0] || !props[2] || !props[3])
        cf_die(0, "bpf: expected map type, key size, value size and capacity");
    static const char names[] = "\0int\0type\0key_size\0value_size\0max_entries\0.maps";
    static const unsigned field[] = {5, 10, 19, 30};
    uint32_t *t = buf + 6;
    /* Type 1 is signed int. Types 2..9 are array/pointer pairs. */
    uint32_t integer[] = {1, 1<<24, 4, (1<<24)|32};
    memcpy(t, integer, sizeof(integer));
    t += 4;
    for (unsigned i = 0; i < 4; i++) {
        uint32_t pair[] = {0, 3<<24, 0, 1, 1, props[i], 0, 2<<24, 2 + i*2};
        memcpy(t, pair, sizeof(pair));
        t += 9;
    }
    *t++ = 0; *t++ = (4<<24)|4; *t++ = 32; /* struct, type 10 */
    for (unsigned i = 0; i < 4; i++) {
        *t++ = field[i]; *t++ = 3 + i*2; *t++ = i*64;
    }
    uint32_t tail[] = {sizeof(names), 14<<24, 10, 1, /* global VAR */
                       42, (15<<24)|1, 32, 11, 0, 32}; /* DATASEC */
    memcpy(t, tail, sizeof(tail));
    t += 10;
    unsigned types = (t - buf - 6)*4;
    unsigned strings = sizeof(names) + strlen(map->name) + 1;
    uint32_t header[] = {0x1eb9f, 24, 0, types, types, strings};
    memcpy(buf, header, sizeof(header));
    memcpy(t, names, sizeof(names));
    strcpy((char *)t + sizeof(names), map->name);
    return 24 + types + strings;
}

void cf_bpf_write(const char *path) {
    const uint16_t endian = 1;
    if (!*(const uint8_t *)&endian) cf_die(0, "bpf: little-endian host required");
    const IPCore *entry = NULL;
    for (unsigned i = 0; i < g_cf.core_count; i++) {
        const IPCore *c = &g_cf.cores[i];
        if ((int)i == g_cf.init_core_id) continue;
        if (!cf_core_has_body(c) || c->state == CF_CORE_PRUNED) continue;
        if (entry) cf_die(0, "bpf: expected a single function definition");
        entry = c;
    }
    if (!entry) cf_die(0, "bpf: missing program");
    bool solana = g_cf.target_arch == ARCH_SBPF;
    if (solana && (strcmp(entry->name, "entrypoint") || entry->is_static ||
                   entry->num_params != 1 || entry->ret_type.base != TY_U64 ||
                   ty_is_ptr_or_arr(entry->ret_type) || entry->section || g_cf.global_count))
        cf_die(0, "sbpf: expected unsigned long entrypoint(unsigned char *input) without globals");
    Bpf b = {0};
    for (unsigned i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *g = &g_cf.globals[i];
        const char *sec = g->section ? g_cf.str_pool + g->section - 1 : "";
        if (!strcmp(sec, ".maps") && !b.map) b.map = g;
        else if (!strcmp(sec, "license") && !b.license) b.license = g;
        else cf_die(0, "bpf: unsupported or duplicate global '%s'", g->name);
    }
    program(&b, entry);
    Image e = {.used=1, .size=sizeof(Elf64_Ehdr), .hdr={
        .e_ident={0x7f,'E','L','F',ELFCLASS64,ELFDATA2LSB,EV_CURRENT},
        .e_type=ET_REL, .e_machine=247, .e_version=EV_CURRENT, .e_ehsize=sizeof(Elf64_Ehdr),
        .e_shentsize=sizeof(Elf64_Shdr), .e_shnum=1}};
    if (solana) {
        e.hdr.e_type = 3; /* ET_DYN */
        e.hdr.e_phoff = e.size;
        e.hdr.e_phnum = 1;
        e.hdr.e_phentsize = sizeof(LoadSegment);
        e.size += sizeof(LoadSegment);
    }
    const char *name = entry->section ? g_cf.str_pool + entry->section - 1 : ".text";
    size_t bytes = b.count * sizeof(Insn);
    unsigned text = section(&e, name, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 8, b.code, bytes);
    if (solana) {
        /* The v0 loader maps code at its file offset. No dynamic
         * relocations are needed for a self-contained entrypoint. */
        uint64_t addr = e.sh[text].sh_offset;
        e.hdr.e_entry = e.sh[text].sh_addr = addr;
        e.segment = (LoadSegment){1, 5, addr, addr, addr, bytes, bytes, 8};
    }
    Elf64_Sym symbols[3] = {{0}, {.st_name=string(&e, entry->name), .st_info=(STB_GLOBAL<<4)|STT_FUNC,
                                     .st_shndx=text, .st_value=e.hdr.e_entry, .st_size=bytes}};
    char license[128] = {0};
    if (b.license) {
        initializer(b.license, license, sizeof(license));
        if (!license[0] || license[b.license->byte_size-1]) cf_die(0, "bpf: invalid license");
        section(&e, "license", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 1, license, b.license->byte_size);
    }
    uint32_t btf[128 + CF_IDENT_SIZE];
    uint64_t map[4] = {0};
    unsigned rel = 0;
    if (b.map) {
        unsigned idx = section(&e, ".maps", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 8, map, sizeof(map));
        symbols[2] = (Elf64_Sym){.st_name=string(&e, b.map->name), .st_info=(STB_GLOBAL<<4)|STT_OBJECT,
                                  .st_shndx=idx, .st_size=sizeof(map)};
        section(&e, ".BTF", SHT_PROGBITS, 0, 4, btf, map_btf(b.map, btf));
        if (b.nrel) {
            char relname[256];
            if (snprintf(relname, sizeof(relname), ".rel%s", name) >= (int)sizeof(relname))
                cf_die(0, "bpf: section name too long");
            rel = section(&e, relname, 9, SHF_INFO_LINK, 8, b.rel, b.nrel * sizeof(Rel));
            e.sh[rel].sh_info = text;
            e.sh[rel].sh_entsize = sizeof(Rel);
        }
    }
    unsigned sym = section(&e, ".symtab", SHT_SYMTAB, 0, 8, symbols, (b.map ? 3 : 2)*sizeof(Elf64_Sym));
    if (rel) e.sh[rel].sh_link = sym;
    e.sh[sym].sh_info = 1;
    e.sh[sym].sh_entsize = sizeof(Elf64_Sym);
    e.sh[sym].sh_link = e.hdr.e_shnum;
    write_image(&e, path);
    free(b.rel);
    free(b.code);
}
