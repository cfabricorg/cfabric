/* Translate the 64-bit IMPORT subset of z/OS binder side decks into
 * load-time relocations for CFabric's standalone s390x ELF format. */
#include "link_private.h"
#include "s390x_ebcdic.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct CfLinkImport {
    struct CfLinkImport *next;
    const char *dll;
    uint32_t type, index;
    char name[];
} Import;

bool cf_link_is_side_deck(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && (!strcmp(ext, ".x") || !strcmp(ext, ".b"));
}

static bool deck_name(const char *name) {
    if (!name[0]) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p <= 32 || *p == ',' || *p > 126 || *p == '\'') return false;
    return true;
}

bool cf_link_write_side_deck(const char *dll, const CfLinkSymbol *const *symbols, uint32_t count,
                             const char *path, char *err, size_t errcap) {
    if (!deck_name(dll)) {
        snprintf(err, errcap, "link: invalid side-deck DLL name");
        return false;
    }
    FILE *f = fopen(path, "wb");
    if (!f) { snprintf(err, errcap, "link: cannot open '%s' for writing", path); return false; }
    bool ok = true;
    for (uint32_t i = 0; i < count; i++) {
        const CfLinkSymbol *s = symbols[i];
        if (s->visibility == 1 || s->visibility == 2) continue; /* internal or hidden */
        if (s->type != CF_LINK_FUNC && s->type != CF_LINK_OBJECT && s->type != CF_LINK_COMMON) continue;
        if (!deck_name(s->name)) {
            snprintf(err, errcap, "link: invalid side-deck export '%s'", s->name);
            fclose(f);
            return false;
        }
        if (fprintf(f, " IMPORT %s,'%s','%s'\n", s->type == CF_LINK_FUNC ? "CODE64" : "DATA64",
                    dll, s->name) < 0) { ok = false; break; }
    }
    if (fclose(f) != 0) ok = false;
    if (!ok) snprintf(err, errcap, "link: cannot write side deck '%s'", path);
    return ok;
}

static Import *find_import(const CfLinkImports *in, const char *name) {
    for (Import *s = in->head; s; s = s->next)
        if (!strcmp(name, s->name)) return s;
    return NULL;
}

static char *skip_spaces(char *s) {
    return s + strspn(s, " \t\r");
}

/* One operand, optionally single-quoted. Require a comma between operands. */
static char *operand(char **cursor, bool last) {
    char *start = skip_spaces(*cursor);
    bool quoted = *start == '\'';
    if (quoted) start++;
    char *end = quoted ? strchr(start, '\'') : start + strcspn(start, " \t\r,");
    if (!end || end == start) return NULL;
    char *p = skip_spaces(end + quoted);
    if (*p != (last ? '\0' : ',')) return NULL;
    *cursor = p + !last;
    *end = 0;
    return start;
}

static const char *parse_record(CfLinkImports *in, char *line) {
    char *p = skip_spaces(line);
    if (!*p || *p == '*') return NULL;
    if (strncmp(p, "IMPORT", 6) || (p[6] != ' ' && p[6] != '\t')) return "expected IMPORT";
    p += 6;
    char *kind = operand(&p, false);
    if (!kind || (strcmp(kind, "CODE64") && strcmp(kind, "DATA64")))
        return "expected IMPORT CODE64 or DATA64";
    char *dll = operand(&p, false);
    char *name = dll ? operand(&p, true) : NULL;
    if (!name) return "expected DLL and symbol names without offsets";
    uint32_t type = !strcmp(kind, "CODE64") ? CF_LINK_FUNC : CF_LINK_OBJECT;
    Import *old = find_import(in, name);
    if (old) return old->type == type && !strcmp(old->dll, dll) ? NULL : "conflicting IMPORT";
    size_t n = strlen(name) + 1;
    Import *s = calloc(1, sizeof(*s) + n + strlen(dll) + 1);
    if (!s) return "out of memory";
    memcpy(s->name, name, n);
    s->dll = strcpy(s->name + n, dll);
    s->type = type;
    s->next = in->head;
    in->head = s;
    return NULL;
}

bool cf_link_read_side_deck(CfLinkImports *in, const char *path, char *err, size_t errcap) {
    size_t size;
    uint8_t *bytes = cf_link_read_bytes(path, &size, err, errcap);
    if (!bytes) return false;
    /* The supported names use the ASCII subset of IBM-1047. */
    for (size_t i = 0; i < size; i++) {
        /* Blank and comment-only 1047 records may contain no high bytes. */
        if (bytes[i] < 128 && bytes[i] != 0x15 &&
            !(i == 0 && (bytes[i] == 0x40 || bytes[i] == 0x5c))) continue;
        uint8_t ascii[256] = {0};
        for (unsigned j = 0; j < 128; j++) ascii[cf_s390x_to_ebcdic(j)] = (uint8_t)j;
        ascii[0x25] = '\n'; /* LF as well as NL */
        for (size_t j = 0; j < size; j++) bytes[j] = ascii[bytes[j]];
        break;
    }
    bool fixed = size % 80 == 0 && !memchr(bytes, '\n', size);
    bool ok = false;
    unsigned line = 0;
    for (size_t pos = 0; pos < size;) {
        line++;
        char *start = (char *)bytes + pos;
        char *stop = fixed ? start + 80 : strchr(start, '\n');
        if (!stop) stop = (char *)bytes + size;
        size_t len = (size_t)(stop - start);
        if (memchr(start, 0, len) || (fixed && start[71] != ' ')) {
            snprintf(err, errcap, "%s:%u: invalid or continued IMPORT record", path, line);
            goto done;
        }
        char saved = *stop;
        *stop = 0;
        if (fixed) start[71] = 0; /* skip sequence numbers */
        const char *error = parse_record(in, start);
        if (error) {
            snprintf(err, errcap, "%s:%u: %s", path, line, error);
            goto done;
        }
        *stop = saved;
        pos += len + !fixed;
    }
    ok = true;
done:
    free(bytes);
    return ok;
}

void cf_link_free_imports(CfLinkImports *in) {
    while (in->head) {
        Import *s = in->head;
        in->head = s->next;
        free(s);
    }
    free(in->relocs);
}

bool cf_link_has_import(const CfLinkImports *in, const char *name) {
    return find_import(in, name) != NULL;
}

bool cf_link_import_reloc(CfLinkImports *in, const CfLinkSymbol *sym, const CfLinkReloc *r,
                          uint64_t addr, bool text, char *err, size_t errcap) {
    Import *s = find_import(in, sym->name);
    if (!s) {
        snprintf(err, errcap, "link: undefined symbol '%s'", sym->name);
        return false;
    }
    if (sym->visibility || (sym->type && sym->type != s->type) ||
        (r->type == 20 && s->type != CF_LINK_FUNC)) {
        snprintf(err, errcap, "link: incompatible IMPORT for '%s'", sym->name);
        return false;
    }
    /* Bind direct calls eagerly. With no PLT the loader must use S+A-P
     * directly and check halfword alignment and signed displacement range. */
    uint32_t type = r->type == 20 ? 19 : r->type;
    if (type != 19 && type != 22) {
        snprintf(err, errcap, "link: unsupported IMPORT relocation %u for '%s'", r->type, sym->name);
        return false;
    }
    if (in->nrel == in->capacity) {
        uint32_t cap = in->capacity ? 2 * in->capacity : 16;
        CfLinkReloc *next = realloc(in->relocs, cap * sizeof(*next));
        if (!next) { snprintf(err, errcap, "link: out of memory"); return false; }
        in->relocs = next;
        in->capacity = cap;
    }
    if (!s->index) s->index = ++in->nsym;
    in->textrel |= text;
    in->relocs[in->nrel++] = (CfLinkReloc){
        .offset = addr, .sym = s->index, .type = type, .addend = r->addend
    };
    return true;
}

/* Include a DLL once, and only if a live relocation needs it. */
static bool first_dll(const Import *s) {
    for (const Import *p = s->next; p; p = p->next)
        if (p->index && !strcmp(s->dll, p->dll)) return false;
    return true;
}

static void tag(uint8_t **cursor, uint64_t type, uint64_t value) {
    link_store(*cursor, type, 8, true);
    link_store(*cursor + 8, value, 8, true);
    *cursor += 16;
}

bool cf_link_build_dynamic(const CfLinkImports *in, CfLinkDynamic *out) {
    uint64_t strings = 1, needed = 0;
    for (const Import *s = in->head; s; s = s->next) {
        if (!s->index) continue;
        strings += strlen(s->name) + 1;
        if (first_dll(s)) { needed++; strings += strlen(s->dll) + 1; }
    }
    if (strings > UINT32_MAX) return false;
    uint64_t count = 1ull + in->nsym;
    out->hash = count * 24;
    /* The SysV hash table has no defined symbols to look up. */
    uint32_t buckets = count % 2 ? 1 : 2;
    out->rela = out->hash + (2 + buckets + count) * 8;
    out->dynamic = out->rela + in->nrel * 24ull;
    out->str = out->dynamic + (9 + needed + in->textrel) * 16;
    out->end = out->str + strings;
    if (out->end > SIZE_MAX) return false;
    uint8_t *b = out->bytes = calloc(1, (size_t)out->end);
    if (!b) return false;
    link_store(b + out->hash, buckets, 8, true);
    link_store(b + out->hash + 8, count, 8, true);
    uint8_t *dyn = b + out->dynamic;
    char *str = (char *)b + out->str;
    uint32_t off = 1;
    for (const Import *s = in->head; s; s = s->next) {
        if (!s->index) continue;
        uint8_t *sym = b + s->index * 24ull;
        link_store(sym, off, 4, true);
        sym[4] = (CF_LINK_GLOBAL << 4) | s->type;
        strcpy(str + off, s->name);
        off += strlen(s->name) + 1;
        if (first_dll(s)) {
            tag(&dyn, 1, off); /* DT_NEEDED */
            strcpy(str + off, s->dll);
            off += strlen(s->dll) + 1;
        }
    }
    for (uint32_t i = 0; i < in->nrel; i++) {
        const CfLinkReloc *r = &in->relocs[i];
        uint8_t *rela = b + out->rela + i * 24ull;
        link_store(rela, r->offset, 8, true);
        link_store(rela + 8, r->sym, 4, true);
        link_store(rela + 12, r->type, 4, true);
        link_store(rela + 16, (uint64_t)r->addend, 8, true);
    }
    tag(&dyn, 4, out->addr + out->hash);  /* DT_HASH */
    tag(&dyn, 5, out->addr + out->str);   /* DT_STRTAB */
    tag(&dyn, 6, out->addr);              /* DT_SYMTAB */
    tag(&dyn, 7, out->addr + out->rela);  /* DT_RELA */
    tag(&dyn, 8, out->dynamic - out->rela);
    tag(&dyn, 9, 24);                     /* DT_RELAENT */
    tag(&dyn, 10, strings);               /* DT_STRSZ */
    tag(&dyn, 11, 24);                    /* DT_SYMENT */
    if (in->textrel) tag(&dyn, 22, 0);    /* DT_TEXTREL */
    tag(&dyn, 0, 0);
    return true;
}
