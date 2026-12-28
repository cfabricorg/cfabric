#ifndef CF_X64_ELF_H
#define CF_X64_ELF_H

#include "cfabric_ir.h"
#include "cf_elf.h"
#include "cf_vec.h"
#include "cf_names.h"

typedef CF_VEC(char) X64Strings;

/* glibc's atexit is normally linked from libc_nonshared.a. An executable
 * has a null DSO handle. Keep fn in rdi and tail-call the real libc entry. */
enum { X64_ATEXIT_SIZE = 9 };
static inline void x64_elf_atexit(uint8_t *text, uint32_t off, uint32_t cxa_stub) {
    uint8_t *p = text + off;
    p[0] = 0x31; p[1] = 0xf6; /* xor esi, esi */
    p[2] = 0x31; p[3] = 0xd2; /* xor edx, edx */
    p[4] = 0xe9;              /* jmp __cxa_atexit */
    uint32_t disp = cxa_stub - (off + X64_ATEXIT_SIZE);
    memcpy(p + 5, &disp, sizeof(disp));
}

/* ELF stores 32-bit offsets. Keep them valid across buffer growth. */
static inline uint32_t x64_string(X64Strings *table, const char *name) {
    size_t n = strlen(name) + 1;
    if (n > UINT32_MAX - table->count) cf_die(0, "ELF string table overflow");
    char *data = cf_vec_reserve(table->data, &table->capacity, table->count + n, 1);
    if (!data) cf_die(0, "cannot allocate ELF string table");
    table->data = data;
    uint32_t off = (uint32_t)table->count;
    memcpy(data + off, name, n);
    table->count += n;
    return off;
}

/* Shared objects and TLS imports are not subject to the executable
 * thunk limit. Keep borrowed names in first-reference order. */
typedef struct {
    CfNames index;
    const char **names;
    size_t capacity;
    uint32_t count;
} X64ElfNames;

static inline uint32_t x64_elf_intern(X64ElfNames *list, const char *name) {
    if (list->count == UINT32_MAX) cf_die(0, "too many ELF imports");
    uint32_t id = cf_names_add(&list->index, 0, name, list->count);
    if (id == list->count) {
        const char **names = cf_vec_reserve(list->names, &list->capacity, id + 1, sizeof(*names));
        if (!names) cf_die(0, "cannot allocate ELF imports");
        list->names = names;
        names[list->count++] = name;
    }
    return id;
}

typedef struct {
    uint32_t off, target, sym_idx, got_off;
    uint8_t kind; /* 1 initial-exec, 2 general-dynamic, 3 TLSDESC */
    bool is_import, is_leader;
} X64TlsRel;

typedef struct {
    X64ElfNames imports;
    CF_VEC(X64TlsRel) refs;
    uint32_t rela_count;
    bool needs_static;
} X64TlsLayout;

static inline void x64_tls_free_layout(X64TlsLayout *layout) {
    cf_names_free(&layout->imports.index);
    free(layout->imports.names);
    free(layout->refs.data);
}

static inline void x64_tls_record(X64TlsLayout *layout, uint32_t off, uint8_t kind,
                                  uint32_t target, const char *external) {
    if (layout->refs.count >= UINT32_MAX) cf_die(0, "too many x86-64 TLS references");
    X64TlsRel *refs = cf_vec_reserve(layout->refs.data, &layout->refs.capacity,
                                     layout->refs.count + 1, sizeof(*refs));
    if (!refs) cf_die(0, "cannot allocate x86-64 TLS references");
    layout->refs.data = refs;
    if (external) target = x64_elf_intern(&layout->imports, external);
    refs[layout->refs.count++] = (X64TlsRel){.off = off, .kind = kind, .target = target,
                                             .is_import = external != NULL};
    if (kind == 1) layout->needs_static = true;
}

/* Once dynsym numbering is final, (symbol, TLS kind) uniquely identifies
 * a GOT entry. Store only first-reference indices in the temporary table. */
static inline uint32_t x64_tls_assign_got(X64TlsLayout *layout, uint32_t size,
                                          uint32_t import_base, const uint32_t *dynsym) {
    cf_names_free(&layout->imports.index);
    size_t n = layout->refs.count;
    if (!n) return size;
    size_t capacity = n + n / 2 + 1;
    uint32_t *slots = calloc(capacity, sizeof(*slots));
    if (!slots) cf_die(0, "cannot index x86-64 TLS references");
    X64TlsRel *refs = layout->refs.data;
    for (uint32_t i = 0; i < n; i++) {
        X64TlsRel *r = &refs[i];
        r->sym_idx = r->is_import ? import_base + r->target : dynsym[r->target];
        if (!r->sym_idx) cf_die(0, "missing TLS symbol for relocation");
        size_t slot = (r->sym_idx * 2654435761u + r->kind) % capacity;
        while (slots[slot]) {
            const X64TlsRel *p = &refs[slots[slot] - 1];
            if (p->sym_idx == r->sym_idx && p->kind == r->kind) break;
            if (++slot == capacity) slot = 0;
        }
        if (slots[slot]) {
            r->got_off = refs[slots[slot] - 1].got_off;
        } else {
            slots[slot] = i + 1;
            r->is_leader = true;
            r->got_off = size;
            unsigned width = r->kind == 1 ? 8u : 16u;
            if (width > UINT32_MAX - size) cf_die(0, "x86-64 GOT too large");
            size += width;
            layout->rela_count += r->kind == 2 ? 2u : 1u;
        }
    }
    free(slots);
    return size;
}

/* Only the first reference owns relocations. General-dynamic uses
 * two adjacent GOT words, one each for the module and offset. */
static inline uint32_t x64_tls_emit_rela(uint8_t *out, uint64_t got_va, const X64TlsRel *r) {
    uint32_t type = r->kind == 2 ? R_X86_64_DTPMOD64 :
                    r->kind == 3 ? R_X86_64_TLSDESC : R_X86_64_TPOFF64;
    Elf64_Rela entry = {got_va + r->got_off, ELF64_R_INFO(r->sym_idx, type), 0};
    memcpy(out, &entry, sizeof(entry));
    if (r->kind != 2) return 1;
    entry.r_offset += 8;
    entry.r_info = ELF64_R_INFO(r->sym_idx, R_X86_64_DTPOFF64);
    memcpy(out + sizeof(entry), &entry, sizeof(entry));
    return 2;
}

#endif
