/* Windows x64 COFF relocatable objects. */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    COFF_TEXT, COFF_RDATA, COFF_DATA, COFF_BASE_SECTIONS
};

enum {
    COFF_ADDR64 = 0x0001, COFF_REL32 = 0x0004,
    COFF_COMDAT = 0x00001000, COFF_RELOC_OVERFLOW = 0x01000000
};

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t value, index, fallback;
    uint16_t section, type;
    uint8_t storage, aux;
} CoffSym;

typedef struct {
    uint32_t offset, symbol;
    uint16_t type;
} CoffReloc;

typedef struct {
    char name[24];
    uint8_t *data;
    uint32_t size, characteristics, symbol;
    uint32_t raw_offset, reloc_offset;
    CoffReloc *relocs;
    uint32_t reloc_count, reloc_capacity;
} CoffSection;

typedef struct {
    uint32_t offset, size, section;
} CoffRange;

typedef struct {
    CoffSection *sections;
    CoffSym *symbols;
    uint32_t section_count, symbol_count, symbol_entries, symbol_capacity;
} CoffObject;

static uint8_t *s_string_table;
static size_t   s_string_len, s_string_cap;
static uint32_t s_name_cache_n;
static char     s_name_cache[CF_IDENT_SIZE];
static uint32_t s_name_cache_off;

static void string_table_reset(void) {
    free(s_string_table);
    s_string_table = NULL;
    s_string_len = s_string_cap = 0;
    s_name_cache_n = 0;
    s_name_cache_off = 0;
}

static uint32_t string_table_add(const char *name) {
    size_t n = strlen(name) + 1;
    if (s_string_len + n > s_string_cap) {
        size_t next = s_string_cap ? s_string_cap : 256;
        while (next < s_string_len + n) next *= 2;
        uint8_t *p = realloc(s_string_table, next);
        if (!p) cf_die(0, "cannot grow COFF string table");
        s_string_table = p;
        s_string_cap = next;
    }
    uint32_t off = (uint32_t)s_string_len;
    memcpy(s_string_table + s_string_len, name, n);
    s_string_len += n;
    return off;
}

/* COFF long names store the offset relative to the start of the string table,
 * whose first four bytes are the total size. */
static uint32_t string_table_offset(const char *name) {
    if (s_name_cache_n && !strcmp(s_name_cache, name)) return s_name_cache_off;
    snprintf(s_name_cache, sizeof(s_name_cache), "%s", name);
    s_name_cache_n = 1;
    s_name_cache_off = 4u + string_table_add(name);
    return s_name_cache_off;
}

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

static void write_symbol_name(uint8_t *entry, const char *name) {
    size_t n = strlen(name);
    memset(entry, 0, 8);
    if (n <= 8) {
        memcpy(entry, name, n);
    } else {
        put32(entry, 0);
        put32(entry + 4, string_table_offset(name));
    }
}

static uint32_t add_symbol(CoffObject *obj, const char *name, uint32_t value,
                           uint16_t section, uint16_t type, uint8_t storage, uint8_t aux) {
    if (obj->symbol_count == obj->symbol_capacity) {
        uint32_t capacity = obj->symbol_capacity ? obj->symbol_capacity * 2u : 64u;
        CoffSym *symbols = realloc(obj->symbols, (size_t)capacity * sizeof(*symbols));
        if (!symbols) cf_die(0, "cannot allocate COFF symbols");
        obj->symbols = symbols;
        obj->symbol_capacity = capacity;
    }
    uint32_t id = obj->symbol_count++;
    CoffSym *symbol = &obj->symbols[id];
    *symbol = (CoffSym){.value = value, .index = obj->symbol_entries, .section = section,
                        .type = type, .storage = storage, .aux = aux};
    snprintf(symbol->name, sizeof(symbol->name), "%s", name);
    obj->symbol_entries += 1u + aux;
    return id;
}

static uint32_t add_section(CoffObject *obj, const char *name, uint8_t *data,
                            uint32_t size, uint32_t characteristics) {
    if (obj->section_count == INT16_MAX)
        cf_die(0, "too many COFF sections");
    uint32_t id = obj->section_count++;
    CoffSection *section = &obj->sections[id];
    *section = (CoffSection){.data = data, .size = size, .characteristics = characteristics};
    if (characteristics & COFF_COMDAT)
        snprintf(section->name, sizeof(section->name), "%s$%u", name, id);
    else
        snprintf(section->name, sizeof(section->name), "%s", name);
    section->symbol = add_symbol(obj, section->name, 0, (uint16_t)(id + 1), 0, 3, 1);
    return id;
}

/* A weak external names an alternate symbol via its auxiliary record.
 * Undefined references default to absolute zero. Definitions keep a
 * section-relative fallback in this object. */
static uint32_t coff_binding(CoffObject *obj, const char *name, uint32_t value,
                             uint16_t section, uint16_t type, bool local, bool weak) {
    if (local || !weak) return add_symbol(obj, name, value, section, type, local ? 3 : 2, 0);
    char alternate[48];
    snprintf(alternate, sizeof(alternate), ".weak.%u", obj->symbol_count);
    uint32_t fallback = add_symbol(obj, alternate, value, section ? section : UINT16_MAX, type, 3, 0);
    uint32_t id = add_symbol(obj, name, 0, 0, type, 105, 1);
    obj->symbols[id].fallback = fallback;
    return id;
}

static uint32_t extern_symbol(CoffObject *obj, uint32_t *symbols, uint32_t id) {
    if (symbols[id] == UINT32_MAX) {
        const ExternFn *ext = &g_cf.externs[id];
        const char *name = ext->asm_label ? g_cf.str_pool + ext->asm_label - 1 : ext->name;
        symbols[id] = coff_binding(obj, name, 0, 0, 0, false, ext->weak || ext->weak_undefined);
    }
    return symbols[id];
}

static void add_reloc(CoffObject *obj, uint32_t section, uint32_t offset,
                      uint32_t target, uint16_t type) {
    CoffSection *out = &obj->sections[section];
    if (out->reloc_count == out->reloc_capacity) {
        uint32_t capacity = out->reloc_capacity ? out->reloc_capacity * 2u : 4u;
        CoffReloc *relocs = realloc(out->relocs, (size_t)capacity * sizeof(*relocs));
        if (!relocs) cf_die(0, "cannot allocate COFF relocations");
        out->relocs = relocs;
        out->reloc_capacity = capacity;
    }
    out->relocs[out->reloc_count++] = (CoffReloc){offset, target, type};
}

static int compare_ranges(const void *left, const void *right) {
    uint32_t a = ((const CoffRange *)left)->offset, b = ((const CoffRange *)right)->offset;
    return (a > b) - (a < b);
}

static uint32_t section_at(const CoffRange *ranges, uint32_t count,
                           uint32_t *offset, uint32_t fallback) {
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (ranges[middle].offset <= *offset) low = middle + 1;
        else high = middle;
    }
    if (low && *offset - ranges[low - 1].offset < ranges[low - 1].size) {
        *offset -= ranges[low - 1].offset;
        return ranges[low - 1].section;
    }
    return fallback;
}

static uint32_t coff_alignment(uint32_t align) {
    unsigned code = 1;
    while (align > 1) {
        align >>= 1;
        code++;
    }
    if (code > 14) cf_die(0, "COFF section alignment exceeds 8192 bytes");
    return (uint32_t)code << 20;
}

static void write_reloc(FILE *out, uint32_t offset, uint32_t symbol, uint16_t type) {
    uint8_t bytes[10];
    put32(bytes, offset);
    put32(bytes + 4, symbol);
    put16(bytes + 8, type);
    fwrite(bytes, 1, sizeof(bytes), out);
}

static void write_object(CoffObject *obj, const char *path) {
    /* Relocations retain logical IDs until the final on-disk order is known. */
    uint32_t *order = malloc(obj->symbol_count * sizeof(*order));
    if (!order) cf_die(0, "cannot order COFF symbols");
    uint32_t count = 0, index = 0;
    for (unsigned pass = 0; pass < 2; pass++) {
        for (uint32_t id = 0; id < obj->symbol_count; id++) {
            CoffSym *sym = &obj->symbols[id];
            if ((sym->storage != 3) != pass) continue;
            order[count++] = id;
            sym->index = index;
            index += 1 + sym->aux;
        }
    }
    uint32_t offset = 20u + obj->section_count * 40u;
    for (uint32_t i = 0; i < obj->section_count; i++) {
        CoffSection *section = &obj->sections[i];
        if (!section->size) continue;
        section->raw_offset = offset;
        offset += align_up(section->size, 4);
    }
    for (uint32_t i = 0; i < obj->section_count; i++) {
        CoffSection *section = &obj->sections[i];
        if (!section->reloc_count) continue;
        section->reloc_offset = offset;
        offset += section->reloc_count * 10u;
        if (section->reloc_count > UINT16_MAX) {
            section->characteristics |= COFF_RELOC_OVERFLOW;
            offset += 10;
        }
    }
    uint32_t symbol_offset = align_up(offset, 4);
    FILE *out = fopen(path, "wb");
    if (!out) cf_die(0, "cannot create '%s'", path);
    uint8_t header[20] = {0};
    put16(header, 0x8664);
    put16(header + 2, (uint16_t)obj->section_count);
    put32(header + 8, symbol_offset);
    put32(header + 12, obj->symbol_entries);
    fwrite(header, 1, sizeof(header), out);
    for (uint32_t i = 0; i < obj->section_count; i++) {
        const CoffSection *section = &obj->sections[i];
        uint8_t bytes[40] = {0};
        if (strlen(section->name) <= 8) {
            memcpy(bytes, section->name, strlen(section->name));
        } else {
            uint32_t name = string_table_offset(section->name);
            if (name > 9999999) cf_die(0, "COFF section name offset too large");
            snprintf((char *)bytes, 9, "/%u", name);
        }
        put32(bytes + 16, align_up(section->size, 4));
        put32(bytes + 20, section->raw_offset);
        put32(bytes + 24, section->reloc_offset);
        put16(bytes + 32, section->reloc_count > UINT16_MAX ? UINT16_MAX : (uint16_t)section->reloc_count);
        put32(bytes + 36, section->characteristics);
        fwrite(bytes, 1, sizeof(bytes), out);
    }
    for (uint32_t i = 0; i < obj->section_count; i++) {
        const CoffSection *section = &obj->sections[i];
        if (!section->size) continue;
        fwrite(section->data, 1, section->size, out);
        cf_write_zeros(out, align_up(section->size, 4) - section->size);
    }
    for (uint32_t i = 0; i < obj->section_count; i++) {
        const CoffSection *section = &obj->sections[i];
        if (section->characteristics & COFF_RELOC_OVERFLOW)
            write_reloc(out, section->reloc_count + 1, 0, 0);
        for (uint32_t j = 0; j < section->reloc_count; j++) {
            const CoffReloc *reloc = &section->relocs[j];
            write_reloc(out, reloc->offset, obj->symbols[reloc->symbol].index, reloc->type);
        }
    }
    cf_write_zeros(out, symbol_offset - offset);
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const CoffSym *sym = &obj->symbols[order[i]];
        uint8_t bytes[18] = {0};
        write_symbol_name(bytes, sym->name);
        put32(bytes + 8, sym->value);
        put16(bytes + 12, sym->section);
        put16(bytes + 14, sym->type);
        bytes[16] = sym->storage;
        bytes[17] = sym->aux;
        fwrite(bytes, 1, sizeof(bytes), out);
        if (sym->storage == 105) {
            memset(bytes, 0, sizeof(bytes));
            put32(bytes, obj->symbols[sym->fallback].index);
            put32(bytes + 4, 3); /* IMAGE_WEAK_EXTERN_SEARCH_ALIAS */
            fwrite(bytes, 1, sizeof(bytes), out);
        } else if (sym->aux) {
            const CoffSection *section = &obj->sections[sym->section - 1];
            memset(bytes, 0, sizeof(bytes));
            put32(bytes, align_up(section->size, 4));
            put16(bytes + 4, section->reloc_count > UINT16_MAX ? UINT16_MAX : (uint16_t)section->reloc_count);
            put16(bytes + 12, sym->section);
            if (section->characteristics & COFF_COMDAT) bytes[14] = 1; /* NoDuplicates */
            fwrite(bytes, 1, sizeof(bytes), out);
        }
    }
    free(order);
    uint8_t string_size[4];
    put32(string_size, (uint32_t)s_string_len + 4u);
    fwrite(string_size, 1, sizeof(string_size), out);
    if (s_string_len) fwrite(s_string_table, 1, s_string_len, out);
    bool ok = !ferror(out);
    if (fclose(out) || !ok) cf_die(0, "cannot finish '%s'", path);
}

static int compare_functions(const void *a, const void *b) {
    uint32_t x = g_cf.cores[*(const uint32_t *)a].jit_offset;
    uint32_t y = g_cf.cores[*(const uint32_t *)b].jit_offset;
    return (x > y) - (x < y);
}

int cf_coff_x64_write(const char *path) {
    string_table_reset();
    bool split = (g_cf.cli_flags & CLI_GC_FUNCTIONS) && g_cf.core_count &&
                 !cf_standalone_asm();
    uint32_t text_size = g_cf.jit_len, data_size = g_cf.data_used;
    uint8_t *text = malloc(text_size ? text_size : 1);
    uint8_t *data = malloc(data_size ? data_size : 1);
    CoffObject obj = {0};
    size_t capacity = COFF_BASE_SECTIONS + (split ? (size_t)g_cf.core_count + g_cf.global_count : 0);
    obj.sections = calloc(capacity, sizeof(*obj.sections));
    if (!text || !data || !obj.sections) cf_die(0, "cannot allocate COFF sections");
    if (text_size) memcpy(text, g_cf.jit_buf, text_size);
    if (data_size) memcpy(data, g_cf.data_arena, data_size);
    const uint32_t code_flags = 0x60000020u, data_flags = 0xc0000040u;
    uint32_t code_align = coff_alignment(g_cf.cli_flags & CLI_DENSITY ? 4u : 16u);
    add_section(&obj, ".text", text, text_size, code_flags | code_align);
    add_section(&obj, ".rdata", (uint8_t *)g_cf.str_pool, g_cf.str_used, 0x40000040u);
    add_section(&obj, ".data", data, split ? 0u : data_size, data_flags);

    CoffRange *code = calloc(g_cf.core_count + 1u, sizeof(*code));
    CoffRange *globals = calloc(g_cf.global_count + 1u, sizeof(*globals));
    uint32_t *core_symbols = calloc(g_cf.core_count + 1u, sizeof(*core_symbols));
    uint32_t *global_sections = calloc(g_cf.global_count + 1u, sizeof(*global_sections));
    uint32_t *externs = malloc((g_cf.extern_count + 1u) * sizeof(*externs));
    if (!code || !globals || !core_symbols || !global_sections || !externs)
        cf_die(0, "cannot allocate COFF section indexes");
    memset(externs, 0xff, (g_cf.extern_count + 1u) * sizeof(*externs));
    uint32_t code_count = 0, global_count = 0;
    uint32_t *defined = calloc(g_cf.core_count + 1u, sizeof(*defined));
    if (!defined) cf_die(0, "cannot allocate COFF function index");
    uint32_t ndefined = 0;
    for (uint32_t id = 0; id < g_cf.core_count; id++)
        if (g_cf.cores[id].is_defined && g_cf.cores[id].jit_offset != UINT32_MAX) {
            if (g_cf.cores[id].jit_offset > text_size) cf_die(0, "COFF function outside text");
            defined[ndefined++] = id;
        }
    qsort(defined, ndefined, sizeof(*defined), compare_functions);
    if (split && ndefined) obj.sections[COFF_TEXT].size = g_cf.cores[defined[0]].jit_offset;
    for (uint32_t i = 0; i < ndefined; i++) {
        uint32_t id = defined[i];
        const IPCore *core = &g_cf.cores[id];
        uint32_t section = COFF_TEXT, offset = core->jit_offset;
        if (split) {
            uint32_t end = i + 1 < ndefined ? g_cf.cores[defined[i + 1]].jit_offset : text_size;
            section = add_section(&obj, ".text", text + offset, end - offset,
                                  code_flags | code_align | COFF_COMDAT);
            code[code_count++] = (CoffRange){offset, end - offset, section};
            offset = 0;
        }
        char local[32];
        snprintf(local, sizeof(local), "__cf_s_%u", id);
        core_symbols[id] = coff_binding(&obj, (core->is_static || core->extern_inline) ? local : core->name, offset,
                                      (uint16_t)(section + 1), 0x20, (uint8_t)(core->is_static || core->extern_inline), core->weak);
    }
    free(defined);
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        uint32_t section = COFF_DATA, offset = var->data_off;
        if (split && var->byte_size) {
            uint32_t align = var->alignment ? var->alignment : cf_type_align(var->type);
            if (offset > data_size || var->byte_size > data_size - offset)
                cf_die(0, "COFF global outside data");
            section = add_section(&obj, ".data", data + offset, var->byte_size,
                                  data_flags | coff_alignment(align) | COFF_COMDAT);
            globals[global_count++] = (CoffRange){offset, var->byte_size, section};
            offset = 0;
        }
        char local[32];
        snprintf(local, sizeof(local), "__cf_g_%u", i);
        global_sections[i] = section;
        coff_binding(&obj, var->is_static ? local : var->name, offset,
                   (uint16_t)(section + 1), 0, var->is_static, var->weak);
    }
    qsort(globals, global_count, sizeof(*globals), compare_ranges);
    /* Unowned bytes can be referenced by compiler-generated data offsets.
     * Keep the original data section when the ranges do not cover a reference. */
    for (uint32_t i = 0; i < cf_x64_fixup_count(); i++) {
        uint32_t off, kind, target;
        cf_x64_fixup_get(i, &off, &kind, &target);
        uint32_t source = section_at(code, code_count, &off, COFF_TEXT);
        uint32_t symbol;
        uint64_t addend = 0;
        switch (kind) {
        case CF_X64_FIX_CORE_REL32:
            if (!split || obj.symbols[core_symbols[target]].section == source + 1) continue;
            memset(obj.sections[source].data + off, 0, 4);
            add_reloc(&obj, source, off, core_symbols[target], COFF_REL32);
            continue;
        case CF_X64_FIX_CORE_ABS64:
            symbol = core_symbols[target];
            break;
        case CF_X64_FIX_ABS_DATA: {
            uint32_t section = section_at(globals, global_count, &target, COFF_DATA);
            if (section == COFF_DATA) obj.sections[COFF_DATA].size = data_size;
            symbol = obj.sections[section].symbol;
            addend = target;
            break;
        }
        case CF_X64_FIX_ABS_STRING:
            symbol = obj.sections[COFF_RDATA].symbol;
            addend = target;
            break;
        case CF_X64_FIX_ABS_EXTERN:
            if (target >= g_cf.extern_count) continue;
            symbol = extern_symbol(&obj, externs, target);
            break;
        default:
            continue;
        }
        memcpy(obj.sections[source].data + off, &addend, sizeof(addend));
        add_reloc(&obj, source, off, symbol, COFF_ADDR64);
    }

    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        uint32_t off = init->data_off, width = cf_mem_width(init->mem_kind);
        if (off > data_size || width > data_size - off) continue;
        uint32_t section = section_at(globals, global_count, &off, COFF_DATA);
        if (section == COFF_DATA) obj.sections[COFF_DATA].size = data_size;
        uint8_t *site = data + init->data_off;
        if (init->sym_kind == INIT_VALUE) {
            for (uint32_t b = 0; b < width; b++) site[b] = (uint8_t)((uint64_t)init->val >> (b * 8));
            continue;
        }
        if (init->sym_kind == INIT_MASKED_BYTE) {
            *site = (uint8_t)((*site & ~init->sym_id) | init->val);
            continue;
        }
        if (width != 8) continue;
        uint32_t symbol;
        uint64_t addend = (uint64_t)init->val;
        switch (init->sym_kind) {
        case INIT_CORE:
            symbol = core_symbols[init->sym_id];
            break;
        case INIT_GLOBAL: {
            uint32_t id = cf_global_definition(init->sym_id);
            const GlobalVar *target = &g_cf.globals[id];
            uint32_t target_section = global_sections[id];
            if (target_section == COFF_DATA) {
                obj.sections[COFF_DATA].size = data_size;
                addend += target->data_off;
            }
            symbol = obj.sections[target_section].symbol;
            break;
        }
        case INIT_EXTERN:
            if (init->sym_id >= g_cf.extern_count) continue;
            symbol = extern_symbol(&obj, externs, init->sym_id);
            break;
        case INIT_STRING:
            symbol = obj.sections[COFF_RDATA].symbol;
            break;
        case INIT_LABEL: {
            uint32_t label = cf_x64_label_offset(init->sym_id);
            uint32_t target = section_at(code, code_count, &label, COFF_TEXT);
            symbol = obj.sections[target].symbol;
            addend += label;
            break;
        }
        default:
            continue;
        }
        memcpy(site, &addend, sizeof(addend));
        add_reloc(&obj, section, off, symbol, COFF_ADDR64);
    }

    write_object(&obj, path);
    for (uint32_t i = 0; i < obj.section_count; i++) free(obj.sections[i].relocs);
    free(obj.symbols);
    free(obj.sections);
    free(externs);
    free(global_sections);
    free(core_symbols);
    free(globals);
    free(code);
    free(data);
    free(text);
    string_table_reset();
    return 0;
}
