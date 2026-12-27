#include "object.h"
#include "policy.h"
#include "dwarf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef CF_EMBED
#include <unistd.h>
#endif

/* Preserve source order for writes to the same aligned word, including
 * repeated designators. Every supported scalar fits in a single word. */
static int compare_init_word(const void *ap, const void *bp) {
    const GlobalInit *a = *(const GlobalInit *const *)ap;
    const GlobalInit *b = *(const GlobalInit *const *)bp;
    uint32_t wa = a->data_off / 8, wb = b->data_off / 8;
    if (wa != wb) return wa < wb ? -1 : 1;
    return (a > b) - (a < b);
}

/* Batches emit functions in body order, not core-id order, so text sections
 * are walked by their final code offset. */
static int compare_core_offset(const void *ap, const void *bp) {
    const IPCore *a = *(const IPCore *const *)ap;
    const IPCore *b = *(const IPCore *const *)bp;
    if (a->jit_offset != b->jit_offset) return a->jit_offset < b->jit_offset ? -1 : 1;
    return (a > b) - (a < b);
}

static int compare_object_offset(const void *ap, const void *bp) {
    const GlobalVar *a = *(const GlobalVar *const *)ap;
    const GlobalVar *b = *(const GlobalVar *const *)bp;
    if (a->data_off != b->data_off) return a->data_off < b->data_off ? -1 : 1;
    return (a > b) - (a < b);
}

bool cf_object_write_globals(void *ctx, const CfObjectGlobals *writer) {
    uint32_t count, next = 0;
    const GlobalInit *inits = cf_global_initializers(&count);
    const GlobalInit **ordered = malloc((count ? count : 1) * sizeof(*ordered));
    if (!ordered) cf_die(0, "cannot sort global initializers");
    bool sorted = true;
    for (uint32_t i = 0; i < count; i++) {
        ordered[i] = &inits[i];
        if (i && inits[i - 1].data_off / 8 > inits[i].data_off / 8) sorted = false;
    }
    if (!sorted) qsort(ordered, count, sizeof(*ordered), compare_init_word);

    /* Walk each word backwards. For each byte remember the furthest end
     * of a single later write covering it. Adjacent partial writes must
     * not count as one override of a pointer. */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ) {
        uint32_t first = i, word = ordered[i]->data_off / 8;
        do { i++; } while (i < count && ordered[i]->data_off / 8 == word);
        if (i == first + 1) {
            ordered[kept++] = ordered[first];
            continue;
        }
        uint8_t end_at[8] = {0};
        for (uint32_t j = i; j > first; ) {
            const GlobalInit *init = ordered[--j];
            unsigned start = init->data_off % 8;
            unsigned end = start + cf_mem_width(init->mem_kind);
            if (init->sym_kind != INIT_VALUE && init->sym_kind != INIT_MASKED_BYTE &&
                end_at[start] >= end) ordered[j] = NULL;
            for (unsigned b = start; b < end && b < 8; b++)
                if (end_at[b] < end) end_at[b] = (uint8_t)end;
        }
        for (uint32_t j = first; j < i; j++)
            if (ordered[j]) ordered[kept++] = ordered[j];
    }
    count = kept;

    const GlobalVar **objects = malloc((g_cf.global_count ? g_cf.global_count : 1) * sizeof(*objects));
    if (!objects) {
        free(ordered);
        cf_die(0, "cannot sort global objects");
    }
    uint32_t object_count = 0;
    bool by_offset = true;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        if (object_count && objects[object_count - 1]->data_off > var->data_off) by_offset = false;
        objects[object_count++] = var;
    }
    if (!by_offset) qsort(objects, object_count, sizeof(objects[0]), compare_object_offset);
    if (g_cf.static_bss_size > 0 && writer->static_bss)
        writer->static_bss(ctx, g_cf.static_bss_size);
    for (uint32_t i = 0; i < object_count; i++) {
        const GlobalVar *var = objects[i];
        if (var->in_static_bss) continue;
        uint32_t off = var->data_off, end = off + var->byte_size;
        writer->begin(ctx, var, next < count && ordered[next]->data_off < end);

        while (next < count && ordered[next]->data_off < end) {
            uint32_t word = ordered[next]->data_off & ~7u;
            uint32_t stop = word + 8 < end ? word + 8 : end;
            if (off < word) {
                writer->zeros(ctx, word - off);
                off = word;
            }
            /* One word can hold several scalars: on ILP32 two 4-byte
             * pointers share an 8-byte word.  Emit them in source order
             * instead of keeping only the last pointer of the word (the
             * mons[] month table lost every other entry that way). */
            uint8_t bytes[8] = {0};
            uint32_t run = off;        /* start of the pending byte run */
            bool have_bytes = false;
            do {
                const GlobalInit *init = ordered[next++];
                uint32_t width = cf_mem_width(init->mem_kind);
                /* A pointer initializer may span the word window (packed
                 * structs, e.g. desc_ptr.address): extend the window to
                 * cover it.  Value initializers are pre-split to fit. */
                if (init->sym_kind != INIT_VALUE && init->sym_kind != INIT_MASKED_BYTE &&
                    init->data_off + width > stop)
                    stop = init->data_off + width;
                if (init->data_off < off || width > stop - init->data_off) {
                    fprintf(stderr, "cfabric: invalid initializer layout for '%s'\n", var->name);
                    free(objects);
                    free(ordered);
                    return false;
                }
                if (init->sym_kind == INIT_VALUE || init->sym_kind == INIT_MASKED_BYTE) {
                    if (!have_bytes) { memset(bytes, 0, sizeof(bytes)); have_bytes = true; }
                    if (init->sym_kind == INIT_VALUE) {
                        bool be = cf_target_big_endian();
                        for (uint32_t b = 0; b < width; b++)
                            bytes[init->data_off - run + b] =
                                (uint8_t)((uint64_t)init->val >>
                                          ((be ? (width - 1u - b) : b) * 8));
                    } else {
                        uint8_t *byte = &bytes[init->data_off - run];
                        *byte = (uint8_t)((*byte & ~init->sym_id) | init->val);
                    }
                } else {
                    if (have_bytes) {
                        writer->bytes(ctx, bytes, init->data_off - run);
                        have_bytes = false;
                    }
                    writer->pointer(ctx, init);
                    run = init->data_off + width;
                }
            } while (next < count && ordered[next]->data_off < stop);
            if (have_bytes) writer->bytes(ctx, bytes, stop - run);
            off = stop;
        }
        if (off < end) writer->zeros(ctx, end - off);
        if (writer->end) writer->end(ctx, var);
    }
    free(objects);
    free(ordered);
    return true;
}

/* The native assembler encodes the ELF and Mach-O relocation records for
 * x86-64 and RV64. All other bytes come directly from the CFabric backend. */
typedef struct {
    uint32_t offset, target;
    enum CfObjectTarget kind;
    unsigned reg;
    int64_t addend;
} ObjectRef;

static ObjectRef *s_refs;
static size_t s_ref_count, s_ref_capacity;

void cf_object_reset_refs(void) {
    s_ref_count = 0;
}

void cf_object_add_ref_ex(uint32_t offset, enum CfObjectTarget kind, uint32_t target,
                            unsigned reg, int64_t addend) {
    if (s_ref_count == s_ref_capacity) {
        size_t capacity = s_ref_capacity ? s_ref_capacity * 2 : 128;
        ObjectRef *refs = realloc(s_refs, capacity * sizeof(*refs));
        if (!refs) cf_die(0, "cannot allocate native object references");
        s_refs = refs;
        s_ref_capacity = capacity;
    }
    s_refs[s_ref_count++] = (ObjectRef){offset, target, kind, reg, addend};
}

void cf_object_add_ref(uint32_t offset, enum CfObjectTarget kind, uint32_t target, unsigned reg) {
    cf_object_add_ref_ex(offset, kind, target, reg, 0);
}

size_t cf_object_ref_count(void) { return s_ref_count; }

void cf_object_ref_get_ex(size_t index, uint32_t *offset, enum CfObjectTarget *kind,
                           uint32_t *target, unsigned *reg, int64_t *addend) {
    if (index >= s_ref_count) {
        if (offset) *offset = 0;
        if (kind) *kind = CF_OBJ_CORE;
        if (target) *target = 0;
        if (reg) *reg = 0;
        if (addend) *addend = 0;
        return;
    }
    if (offset) *offset = s_refs[index].offset;
    if (kind) *kind = s_refs[index].kind;
    if (target) *target = s_refs[index].target;
    if (reg) *reg = s_refs[index].reg;
    if (addend) *addend = s_refs[index].addend;
}

void cf_object_ref_get(size_t index, uint32_t *offset, enum CfObjectTarget *kind,
                       uint32_t *target, unsigned *reg) {
    cf_object_ref_get_ex(index, offset, kind, target, reg, NULL);
}

typedef struct {
    FILE *out;
    const GlobalVar **globals;
    uint32_t global_count;
    bool macho, risc_v, split;
} ObjectAsm;

static void asm_bytes(FILE *out, const uint8_t *bytes, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (i % 16 == 0) fputs("\t.byte ", out);
        fprintf(out, "0x%02x", bytes[i]);
        fputc(i % 16 == 15 || i + 1 == count ? '\n' : ',', out);
    }
}

static void core_name(const ObjectAsm *obj, uint32_t id, char name[CF_IDENT_SIZE + 2]) {
    const IPCore *core = &g_cf.cores[id];
    if (core->is_static && !core->is_asm)
        snprintf(name, CF_IDENT_SIZE + 2, "cf.static.fn.%u", id);
    else
        snprintf(name, CF_IDENT_SIZE + 2, "%s%s", obj->macho && !core->is_asm ? "_" : "", core->name);
}

static void global_name(const ObjectAsm *obj, const GlobalVar *var, char name[CF_IDENT_SIZE + 2]) {
    if (var->is_static)
        snprintf(name, CF_IDENT_SIZE + 2, "cf.static.data.%u", (unsigned)(var - g_cf.globals));
    else
        snprintf(name, CF_IDENT_SIZE + 2, "%s%s", obj->macho ? "_" : "", var->name);
}

static void extern_name(const ObjectAsm *obj, const ExternFn *symbol, char name[CF_IDENT_SIZE + 2]) {
    const char *spelling = symbol->name;
    if (symbol->asm_label) spelling = g_cf.str_pool + symbol->asm_label - 1;
    else if (obj->macho && symbol->is_var) {
        if (!strcmp(spelling, "stdin")) spelling = "__stdinp";
        else if (!strcmp(spelling, "stdout")) spelling = "__stdoutp";
        else if (!strcmp(spelling, "stderr")) spelling = "__stderrp";
    }
    snprintf(name, CF_IDENT_SIZE + 2, "%s%s", obj->macho && !symbol->asm_label ? "_" : "", spelling);
}

static void symbol_definition(const ObjectAsm *obj, const char *name, bool local,
                              bool weak, unsigned visibility, bool function, bool tls) {
    FILE *out = obj->out;
    if (!local) {
        fprintf(out, "\t.globl %s\n", name);
        if (weak) fprintf(out, "\t%s %s\n", obj->macho ? ".weak_definition" : ".weak", name);
        if (visibility >= VIS_HIDDEN) {
            if (obj->macho) fprintf(out, "\t.private_extern %s\n", name);
            else {
                const char *dir = visibility == VIS_PROTECTED ? ".protected" :
                                  visibility == VIS_INTERNAL ? ".internal" : ".hidden";
                fprintf(out, "\t%s %s\n", dir, name);
            }
        }
    }
    if (!obj->macho)
        fprintf(out, "\t.type %s,@%s\n", name,
                function ? "function" : tls ? "tls_object" : "object");
    fprintf(out, "%s:\n", name);
}

static const GlobalVar *asm_global_at(const ObjectAsm *obj, uint32_t off) {
    uint32_t low = 0, high = obj->global_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (obj->globals[middle]->data_off <= off) low = middle + 1;
        else high = middle;
    }
    if (low && off - obj->globals[low - 1]->data_off < obj->globals[low - 1]->byte_size)
        return obj->globals[low - 1];
    cf_die(0, "native object: no global at data offset %u", off);
    return NULL;
}

static void asm_address(const ObjectAsm *obj, const ObjectRef *ref) {
    static const char *const x64_registers[] = {
        "%rax", "%rcx", "%rdx", "%rbx", "%rsp", "%rbp", "%rsi", "%rdi",
        "%r8", "%r9", "%r10", "%r11", "%r12", "%r13", "%r14", "%r15"
    };
    char name[CF_IDENT_SIZE + 2];
    uint32_t addend = 0;
    bool got = false, tls = false, tlsgd = false;
    switch (ref->kind) {
    case CF_OBJ_CORE:
        core_name(obj, ref->target, name);
        got = cf_preemptible_function(&g_cf.cores[ref->target]);
        break;
    case CF_OBJ_GLOBAL: {
        const GlobalVar *var = asm_global_at(obj, ref->target);
        global_name(obj, var, name);
        addend = ref->target - var->data_off;
        if (!obj->macho && !var->is_static && var->visibility <= VIS_DEFAULT)
            snprintf(name, sizeof(name), ".Lcf_data_%u", (unsigned)(var - g_cf.globals));
        break;
    }
    case CF_OBJ_STRING:
        snprintf(name, sizeof(name), "%scf_strings", obj->macho ? "L" : ".L");
        addend = ref->target;
        break;
    case CF_OBJ_EXTERN:
        extern_name(obj, &g_cf.externs[ref->target], name);
        got = true;
        break;
    case CF_OBJ_TLS_GLOBAL:
        global_name(obj, &g_cf.globals[ref->target], name);
        tls = true;
        break;
    case CF_OBJ_TLS_EXTERN:
        extern_name(obj, &g_cf.externs[ref->target], name);
        tls = true;
        break;
    case CF_OBJ_TLSGD_GLOBAL:
        global_name(obj, &g_cf.globals[ref->target], name);
        tlsgd = true;
        break;
    case CF_OBJ_TLSGD_EXTERN:
        extern_name(obj, &g_cf.externs[ref->target], name);
        tlsgd = true;
        break;
    case CF_OBJ_CORE_ABS64:
    case CF_OBJ_GLOBAL_ABS64:
    case CF_OBJ_EXTERN_ABS64:
        cf_die(0, "native assembly output does not support absolute 64-bit references");
        break;
    case CF_OBJ_TLSDESC_GLOBAL:
    case CF_OBJ_TLSDESC_EXTERN:
        cf_die(0, "native assembly output does not support TLSDESC");
        break;
    case CF_OBJ_PLT_EXTERN:
    case CF_OBJ_PC32_EXTERN:
    case CF_OBJ_ABS32_EXTERN:
        cf_die(0, "native assembly output does not support label references");
        break;
    }
    FILE *out = obj->out;
    if (tlsgd) {
        /* General-dynamic TLS: pass a GOT tls_index pointer to
         * __tls_get_addr; the caller emits the call after this LEA. */
        fprintf(out, "\tleaq %s@tlsgd(%%rip), %s\n", name, x64_registers[ref->reg]);
    } else if (tls) {
        /* Initial-exec TLS: load the thread-pointer offset from the GOT and
         * add it to the thread pointer (%fs:0) emitted by the backend. */
        fprintf(out, "\tmovq %s@gottpoff(%%rip), %s\n", name, x64_registers[ref->reg]);
    } else if (obj->risc_v) {
        /* The two instructions must remain eight bytes even with RVC enabled. */
        fprintf(out, ".Lcf_hi_%u:\n", ref->offset);
        fprintf(out, "\tauipc x%u, %%%s(%s+%u)\n", ref->reg,
                got ? "got_pcrel_hi" : "pcrel_hi", name, addend);
        if (got)
            fprintf(out, "\tld x%u, %%pcrel_lo(.Lcf_hi_%u)(x%u)\n", ref->reg, ref->offset, ref->reg);
        else
            fprintf(out, "\taddi x%u, x%u, %%pcrel_lo(.Lcf_hi_%u)\n", ref->reg, ref->reg, ref->offset);
    } else {
        fprintf(out, "\t%s %s%s+%u(%%rip), %s\n", got ? "movq" : "leaq", name,
                got ? "@GOTPCREL" : "", addend, x64_registers[ref->reg]);
    }
}

static void asm_text(const ObjectAsm *obj, uint32_t from, uint32_t end, size_t *next) {
    uint32_t size = obj->risc_v ? 8u : 7u;
    while (*next < s_ref_count && s_refs[*next].offset < end) {
        const ObjectRef *ref = &s_refs[(*next)++];
        if (ref->offset < from || ref->offset + size > end)
            cf_die(0, "native object: reference at %u outside [%u,%u)",
                   ref->offset, from, end);
        asm_bytes(obj->out, g_cf.jit_buf + from, ref->offset - from);
        asm_address(obj, ref);
        from = ref->offset + size;
    }
    if (from > end)
        cf_die(0, "native object: text range ends at %u before %u", end, from);
    asm_bytes(obj->out, g_cf.jit_buf + from, end - from);
}

static void asm_global_begin(void *ctx, const GlobalVar *var, bool initialized) {
    const ObjectAsm *obj = ctx;
    FILE *out = obj->out;
    unsigned id = (unsigned)(var - g_cf.globals);
    unsigned align = var->alignment ? var->alignment : cf_type_align(var->type);
    bool tls = var->thread_local;
    if (tls && obj->macho) cf_die(0, "TLS is unsupported in this native Mach-O object backend");
    if (obj->macho) fputs("\t.data\n", out);
    else if (tls) {
        const char *section = initialized ? ".tdata" : ".tbss";
        if (obj->split)
            fprintf(out, "\t.section %s.cf.%u,\"awT\",@%s\n",
                    section, id, initialized ? "progbits" : "nobits");
        else
            fprintf(out, "\t.section %s,\"awT\",@%s\n",
                    section, initialized ? "progbits" : "nobits");
    } else {
        const char *section = initialized ? ".data" : ".bss";
        if (obj->split)
            fprintf(out, "\t.section %s.cf.%u,\"aw\",@%s\n",
                    section, id, initialized ? "progbits" : "nobits");
        else
            fprintf(out, "\t%s\n", section);
    }
    fprintf(out, "\t.balign %u\n", align);
    char name[CF_IDENT_SIZE + 2];
    global_name(obj, var, name);
    if (!obj->macho && !tls) fprintf(out, ".Lcf_data_%u:\n", id);
    symbol_definition(obj, name, var->is_static, var->weak, var->visibility, false, tls);
    if (!obj->macho) fprintf(out, "\t.size %s,%u\n", name, var->byte_size);
}

static void asm_zeros(void *ctx, uint32_t count) {
    const ObjectAsm *obj = ctx;
    fprintf(obj->out, "\t.zero %u\n", count);
}

static void asm_data_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    const ObjectAsm *obj = ctx;
    asm_bytes(obj->out, bytes, count);
}

static void asm_init_pointer(void *ctx, const GlobalInit *init) {
    const ObjectAsm *obj = ctx;
    char name[CF_IDENT_SIZE + 2];
    int64_t addend = init->val;
    uint32_t id = init->sym_id;
    switch (init->sym_kind) {
    case INIT_CORE:
        core_name(obj, id, name);
        break;
    case INIT_GLOBAL:
        global_name(obj, &g_cf.globals[cf_global_definition(id)], name);
        break;
    case INIT_EXTERN:
        extern_name(obj, &g_cf.externs[id], name);
        break;
    case INIT_STRING:
        snprintf(name, sizeof(name), "%scf_strings", obj->macho ? "L" : ".L");
        break;
    case INIT_LABEL: {
        uint32_t label = obj->risc_v ? cf_rv64_label_offset(id) : cf_x64_label_offset(id);
        uint32_t owner = cf_code_owner(label);
        if (owner == UINT32_MAX) cf_die(0, "native object: label outside a function");
        core_name(obj, owner, name);
        addend += label - g_cf.cores[owner].jit_offset;
        break;
    }
    default:
        cf_die(0, "invalid symbolic initializer");
        return;
    }
    fprintf(obj->out, "\t.quad %s%+lld\n", name, (long long)addend);
}

/* The assembler can introduce alignment between bodies. Reference the
 * actual labels instead of assuming that it preserves slab offsets. */
#ifndef CF_EMBED
static void asm_debug(ObjectAsm *obj) {
    CfDwarf dw;
    cf_dwarf_build(&dw, 0);
    FILE *out = obj->out;
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *s = &dw.section[i];
        if (obj->macho) fprintf(out, "\t.section __DWARF,__%s,regular,debug\n", cf_dwarf_names[i] + 1);
        else fprintf(out, "\t.section %s,\"\",@progbits\n.Lcf_debug_%u:\n", cf_dwarf_names[i], i);
        unsigned pos = 0;
        for (unsigned j = 0; j < s->count; j++) {
            DwarfRef ref = s->refs[j];
            if (ref.target != DW_TEXT && obj->macho) continue;
            asm_bytes(out, s->bytes + pos, ref.offset - pos);
            if (ref.target == DW_TEXT) {
                char name[CF_IDENT_SIZE + 2];
                core_name(obj, ref.core, name);
                fprintf(out, "\t.quad %s+%u\n", name, ref.addend);
                pos = ref.offset + 8;
            } else {
                fprintf(out, "\t.long .Lcf_debug_%u\n", ref.target);
                pos = ref.offset + 4;
            }
        }
        asm_bytes(out, s->bytes + pos, s->size - pos);
    }
    cf_dwarf_free(&dw);
}
#endif


int cf_object_section_class(const char *name, uint32_t type, uint64_t flags) {
    /* ELF SHF_ALLOC=2, SHF_WRITE=1, SHF_EXECINSTR=4, SHF_TLS=0x400; SHT_NOBITS=8. */
    if (!(flags & 0x2u)) return CF_OSEC_SKIP;
    if (flags & 0x4u) return CF_OSEC_TEXT;
    if (flags & 0x400u) return CF_OSEC_TLS;
    if (!strncmp(name, ".eh_frame", 9) || !strncmp(name, ".gcc_except_table", 17))
        return CF_OSEC_SKIP;
    if (type == 8u) return CF_OSEC_BSS;
    if (flags & 0x1u) return CF_OSEC_DATA;
    return CF_OSEC_RO;
}

#ifndef CF_EMBED
bool cf_object_load_archive(void *ctx, CfObjectFileLoader loader, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cfabric: cannot open '%s'\n", path); return false; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long lsize = ftell(f);
    if (lsize < 8 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    size_t size = (size_t)lsize;
    uint8_t *buf = malloc(size);
    if (!buf || fread(buf, 1, size, f) != size) { fclose(f); free(buf); return false; }
    fclose(f);
    if (memcmp(buf, "!<arch>\n", 8) != 0) {
        fprintf(stderr, "cfabric: '%s' is not an ar archive\n", path);
        free(buf);
        return false;
    }
    size_t pos = 8;
    bool loaded = false;
    while (pos + 60 <= size) {
        const uint8_t *h = buf + pos;
        if (h[58] != '`' || h[59] != '\n') {
            fprintf(stderr, "cfabric: malformed ar member header in '%s'\n", path);
            free(buf);
            return false;
        }
        char szbuf[11];
        memcpy(szbuf, h + 48, 10);
        szbuf[10] = 0;
        char *endp = NULL;
        long msize = strtol(szbuf, &endp, 10);
        if (msize < 0 || endp == szbuf || (size_t)msize > size - pos - 60) {
            fprintf(stderr, "cfabric: truncated ar member in '%s'\n", path);
            free(buf);
            return false;
        }
        const uint8_t *member = h + 60;
        size_t mlen = (size_t)msize;
        /* BSD ar stores long names at the start of the member data. */
        if (h[0] == '#' && h[1] == '1' && h[2] == '/') {
            char lbuf[12];
            memcpy(lbuf, h + 3, 9);
            lbuf[9] = 0;
            long nlen = strtol(lbuf, NULL, 10);
            if (nlen < 0 || (size_t)nlen > mlen) {
                fprintf(stderr, "cfabric: malformed ar name in '%s'\n", path);
                free(buf);
                return false;
            }
            member += nlen;
            mlen -= (size_t)nlen;
        }
        if (mlen >= 4 && !memcmp(member, "\x7f""ELF", 4)) {
            char tmpl[128];
            const char *tmpdir = cf_safe_getenv("TMPDIR");
            if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
            snprintf(tmpl, sizeof(tmpl), "%s/cf-obj-XXXXXX", tmpdir);
            int fd = mkstemp(tmpl);
            if (fd < 0) {
                fprintf(stderr, "cfabric: cannot create archive member temp file\n");
                free(buf);
                return false;
            }
            size_t written = 0;
            while (written < mlen) {
                ssize_t n = write(fd, member + written, mlen - written);
                if (n <= 0) break;
                written += (size_t)n;
            }
            if (close(fd) != 0 || written != mlen) {
                unlink(tmpl);
                fprintf(stderr, "cfabric: cannot write archive member from '%s'\n", path);
                free(buf);
                return false;
            }
            bool ok = loader(ctx, tmpl);
            unlink(tmpl);
            if (!ok) { free(buf); return false; }
            loaded = true;
        }
        size_t step = 60 + (size_t)msize;
        if (step & 1u) step++;
        if (step > size - pos) {
            free(buf);
            return false;
        }
        pos += step;
    }
    free(buf);
    if (!loaded) {
        fprintf(stderr, "cfabric: archive '%s' contains no ELF objects\n", path);
        return false;
    }
    return true;
}
#endif

bool cf_object_write_asm(FILE *out, bool macho) {
    bool asm_input = cf_standalone_asm();
    ObjectAsm obj = {.out = out, .macho = macho, .risc_v = g_cf.target_arch == ARCH_RV64,
                     .split = !asm_input && (g_cf.cli_flags & CLI_GC_FUNCTIONS)};
    const GlobalVar **globals = malloc((g_cf.global_count + 1u) * sizeof(*globals));
    if (!globals) cf_die(0, "cannot allocate object data index");
    obj.globals = globals;
    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (!g_cf.globals[i].replacement && !g_cf.globals[i].in_static_bss && g_cf.globals[i].byte_size)
            globals[obj.global_count++] = &g_cf.globals[i];
    qsort(globals, obj.global_count, sizeof(*globals), compare_object_offset);
    if (obj.risc_v) fputs("\t.option norelax\n\t.option norvc\n", out);
    for (uint32_t i = 0; i < g_cf.extern_count; i++) {
        if (!g_cf.externs[i].weak_undefined) continue;
        char name[CF_IDENT_SIZE + 2];
        extern_name(&obj, &g_cf.externs[i], name);
        fprintf(out, "\t%s %s\n", macho ? ".weak_reference" : ".weak", name);
    }
    fputs("\t.text\n", out);
    if (asm_input) {
        /* Labels can share offsets and the assembly can fall through them. */
        for (uint32_t off = 0; off <= g_cf.jit_len; off++) {
            for (uint32_t i = 0; i < g_cf.core_count; i++) {
                const IPCore *core = &g_cf.cores[i];
                if (core->jit_offset != off) continue;
                char name[CF_IDENT_SIZE + 2];
                core_name(&obj, i, name);
                symbol_definition(&obj, name, core->is_static, false, VIS_DEFAULT, true, false);
            }
            if (off < g_cf.jit_len) asm_bytes(out, g_cf.jit_buf + off, 1);
        }
    } else {
        size_t next_ref = 0;
        const IPCore **cores = malloc((g_cf.core_count + 1u) * sizeof(*cores));
        if (!cores) cf_die(0, "cannot allocate native object core order");
        uint32_t count = 0;
        for (uint32_t i = 0; i < g_cf.core_count; i++)
            if (g_cf.cores[i].is_defined && g_cf.cores[i].jit_offset != UINT32_MAX)
                cores[count++] = &g_cf.cores[i];
        qsort(cores, count, sizeof(*cores), compare_core_offset);
        for (uint32_t k = 0; k < count; k++) {
            const IPCore *core = cores[k];
            uint32_t id = (uint32_t)(core - g_cf.cores);
            uint32_t end = k + 1 < count ? cores[k + 1]->jit_offset : g_cf.jit_len;
            char name[CF_IDENT_SIZE + 2];
            core_name(&obj, id, name);
            if (obj.split && !macho)
                fprintf(out, "\t.section .text.cf.%u,\"ax\",@progbits\n", id);
            fprintf(out, "\t.balign %u\n", obj.risc_v ? 8u : (g_cf.cli_flags & CLI_DENSITY ? 4u : 16u));
            symbol_definition(&obj, name, core->is_static, core->weak, core->visibility, true, false);
            asm_text(&obj, core->jit_offset, end, &next_ref);
            if (!macho) fprintf(out, "\t.size %s,.-%s\n", name, name);
        }
        free(cores);
    }
    if (g_cf.str_used) {
        fputs(macho ? "\t.section __TEXT,__const\nLcf_strings:\n"
                    : "\t.section .rodata\n.Lcf_strings:\n", out);
        asm_bytes(out, (const uint8_t *)g_cf.str_pool, g_cf.str_used);
    }
    if (macho && !asm_input) fputs("\t.subsections_via_symbols\n", out);
    if (!macho) fputs("\t.section .note.GNU-stack,\"\",@progbits\n", out);
    const CfObjectGlobals writer = { .begin = asm_global_begin, .zeros = asm_zeros,
                                      .bytes = asm_data_bytes, .pointer = asm_init_pointer };
#ifndef CF_EMBED
    if (CF_DEBUG) asm_debug(&obj);
#endif
    bool ok = cf_object_write_globals(&obj, &writer) && !ferror(out);
    free(globals);
    return ok;
}

#ifdef CF_EMBED
#include "embed/image_x64.inc"
#endif
