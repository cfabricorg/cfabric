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
    int loc; /* register, negative frame offset or zero (rematerialize) */
} Wire;

typedef struct {
    Insn *code;
    unsigned count, cap;
    Wire *w;
    unsigned *labels;
    unsigned busy[4 + 64];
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
    if (n->in1 != WIRE_NONE) {
        load(b, 2, n->in1);
        if (scale) emit(b, 0x67, 2, 0, 0, scale);
        emit(b, 0x0f, 1, 2, 0, 0);
    }
    int off = n->imm;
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

static void lower(Bpf *b, const Node *n) {
    static const uint8_t alu[OP_COUNT] = {
        [OP_ADD]=0x0f, [OP_SUB]=0x1f, [OP_MUL]=0x2f, [OP_UDIV]=0x3f,
        [OP_OR]=0x4f, [OP_AND]=0x5f, [OP_SHL]=0x6f, [OP_LSR]=0x7f,
        [OP_UMOD]=0x9f, [OP_XOR]=0xaf, [OP_ASR]=0xcf
    };
    if (n->flags & FLAG_FLOAT) cf_die(0, "bpf: floating point is unsupported");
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

static void program(Bpf *b, const IPCore *c) {
    if (c->is_asm || c->is_variadic || c->num_params > 1 ||
        ty_is_float(c->ret_type) || ty_is_struct(c->ret_type) ||
        (c->num_params && !ty_is_ptr_or_arr(g_cf.param_types[c->param_offset])))
        cf_die(0, "bpf: expected an integer program with at most one context pointer");
    if (c->local_mem_bytes > 512 || c->num_locals > (512 - c->local_mem_bytes) / 8)
        cf_die(0, "bpf: frame exceeds 512 bytes");
    b->frame = -8 * (int)(c->num_locals + (c->local_mem_bytes + 7) / 8);
    b->slots = 4 + (512 + b->frame) / 8;
    b->w = calloc(g_cf.node_count + 1, sizeof(Wire));
    b->labels = calloc(g_cf.label_count + 1, sizeof(unsigned));
    if (!b->w || !b->labels) cf_die(0, "bpf: out of memory");
    bool context = false;
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_FFLOP_RD && !n->imm) context = true;
        if (n->in0 != WIRE_NONE) b->w[n->in0].last = i;
        if (n->in1 != WIRE_NONE) b->w[n->in1].last = i;
        if (n->in2 != WIRE_NONE) b->w[n->in2].last = i;
    }
    if (context && c->num_params) emit(b, 0x7b, 10, 1, -8, 0);
    bool open = true;
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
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
        if (!pc || (n->op != OP_JMP && n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP)) continue;
        int delta = (int)b->labels[n->imm] - 1 - (int)pc;
        if (!b->labels[n->imm] || delta != (int16_t)delta) cf_die(0, "bpf: invalid jump target");
        b->code[pc - 1].off = delta;
    }
    free(b->w);
    free(b->labels);
}

typedef struct {
    Elf64_Ehdr hdr;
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
    memcpy(buf + e->hdr.e_shoff, e->sh, tables);
    for (unsigned i = 1; i < e->hdr.e_shnum; i++)
        memcpy(buf + e->sh[i].sh_offset, e->data[i], e->sh[i].sh_size);
    if (!cf_write_file(path, buf, len)) cf_die(0, "bpf: cannot write '%s'", path);
    free(buf);
}

void cf_bpf_write(const char *path) {
    const uint16_t endian = 1;
    if (!*(const uint8_t *)&endian) cf_die(0, "bpf: little-endian host required");
    const IPCore *entry = NULL;
    for (unsigned i = 0; i < g_cf.core_count; i++) {
        const IPCore *c = &g_cf.cores[i];
        if (!cf_core_has_body(c) || c->state == CF_CORE_PRUNED) continue;
        if (entry) cf_die(0, "bpf: expected a single function definition");
        entry = c;
    }
    if (!entry) cf_die(0, "bpf: missing program");
    Bpf b = {0};
    program(&b, entry);
    Image e = {.used=1, .size=sizeof(Elf64_Ehdr), .hdr={
        .e_ident={0x7f,'E','L','F',ELFCLASS64,ELFDATA2LSB,EV_CURRENT},
        .e_type=ET_REL, .e_machine=247, .e_version=EV_CURRENT, .e_ehsize=sizeof(Elf64_Ehdr),
        .e_shentsize=sizeof(Elf64_Shdr), .e_shnum=1}};
    const char *name = entry->section ? g_cf.str_pool + entry->section - 1 : ".text";
    size_t bytes = b.count * sizeof(Insn);
    unsigned text = section(&e, name, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 8, b.code, bytes);
    Elf64_Sym symbols[] = {{0}, {.st_name=string(&e, entry->name), .st_info=(STB_GLOBAL<<4)|STT_FUNC,
                                     .st_shndx=text, .st_size=bytes}};
    unsigned sym = section(&e, ".symtab", SHT_SYMTAB, 0, 8, symbols, sizeof(symbols));
    e.sh[sym].sh_info = 1;
    e.sh[sym].sh_entsize = sizeof(Elf64_Sym);
    e.sh[sym].sh_link = e.hdr.e_shnum;
    write_image(&e, path);
    free(b.code);
}
