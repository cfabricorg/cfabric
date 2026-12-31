/* ============================================================================
 * CFabric - Universal linker: symbol resolution, layout, relocation driver
 *
 * The driver is target-independent.  Inputs are CfLinkModules (ELF objects or
 * archive members); the per-target CfLinkTarget supplies only the relocation
 * applier.  Output is a static ELF executable image.
 * ========================================================================== */
#include "link.h"
#include "policy.h"
#include "link_private.h"
#include "cfabric_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool place(uint64_t *cursor, uint64_t alignment, uint64_t size, uint64_t *addr) {
    uint64_t mask = alignment ? alignment - 1 : 0;
    if ((alignment & mask) || *cursor > UINT64_MAX - mask) return false;
    uint64_t start = (*cursor + mask) & ~mask;
    if (size > UINT64_MAX - start) return false;
    if (addr) *addr = start;
    *cursor = start + size;
    return true;
}

static bool sec_kept(const CfLinkSection *s) {
    return !s->discarded && (s->flags & CF_LINK_ALLOC);
}
static bool sec_is_text(const CfLinkSection *s) {
    return (s->flags & CF_LINK_EXEC) || !(s->flags & CF_LINK_WRITE);
}

/* --- Global symbol table --------------------------------------------------- */
typedef struct {
    const char *name;
    int         module;
    int         sym;
    int         rank;     /* 0 undef, 1 common, 2 weak def, 3 strong def */
    bool        common;
    bool        is_defsym;
    int         defsym_expr;
    uint64_t    defsym_value;
    uint64_t    size, alignv;
    uint64_t    addr;     /* resolved address */
    bool        resolvable;
} GlobalEnt;

static GlobalEnt *g_glob;
static uint32_t   g_nglob, g_cap;
static int       *g_glob_ht;
static uint32_t   g_glob_ht_cap;

static uint32_t glob_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}
static void glob_ht_rehash(uint32_t ncap) {
    int *nt = malloc(ncap * sizeof(*nt));
    if (!nt) return;
    for (uint32_t i = 0; i < ncap; i++) nt[i] = -1;
    for (uint32_t i = 0; i < g_nglob; i++) {
        uint32_t sl = glob_hash(g_glob[i].name) & (ncap - 1);
        while (nt[sl] >= 0) sl = (sl + 1) & (ncap - 1);
        nt[sl] = (int)i;
    }
    free(g_glob_ht);
    g_glob_ht = nt;
    g_glob_ht_cap = ncap;
}
static int glob_find(const char *name) {
    if (!g_glob_ht_cap) return -1;
    uint32_t mask = g_glob_ht_cap - 1;
    for (uint32_t sl = glob_hash(name) & mask;; sl = (sl + 1) & mask) {
        int idx = g_glob_ht[sl];
        if (idx < 0) return -1;
        if (strcmp(g_glob[idx].name, name) == 0) return idx;
    }
}
static GlobalEnt *glob_get(const char *name) {
    int i = glob_find(name);
    if (i >= 0) return &g_glob[i];
    if (g_nglob == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 256;
        GlobalEnt *np = realloc(g_glob, g_cap * sizeof(*np));
        if (!np) return NULL;
        g_glob = np;
    }
    if (!g_glob_ht_cap || (g_nglob + 1) * 10 >= g_glob_ht_cap * 7)
        glob_ht_rehash(g_glob_ht_cap ? g_glob_ht_cap * 2 : 512);
    uint32_t idx = g_nglob++;
    GlobalEnt *e = &g_glob[idx];
    memset(e, 0, sizeof(*e));
    e->name = name;
    e->module = -1;
    e->sym = -1;
    if (g_glob_ht_cap) {
        uint32_t sl = glob_hash(name) & (g_glob_ht_cap - 1);
        while (g_glob_ht[sl] >= 0) sl = (sl + 1) & (g_glob_ht_cap - 1);
        g_glob_ht[sl] = (int)idx;
    }
    return e;
}
static void glob_reset(void) {
    free(g_glob); g_glob = NULL; g_nglob = g_cap = 0;
    free(g_glob_ht); g_glob_ht = NULL; g_glob_ht_cap = 0;
}

/* --- Archive member selection ---------------------------------------------
 * A linker pulls an archive member only when it defines a symbol that is
 * referenced but not yet defined.  Pulling every member (as a naive reader
 * does) links all of libgcc and hits duplicate helpers like
 * __x86.get_pc_thunk.cx.  This fixpoint keeps the standard semantics.
 */
typedef struct { const char **keys; uint32_t cap, used; } NameSet;

static uint32_t nhash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}
static bool nset_has(const NameSet *h, const char *k) {
    if (!h->cap) return false;
    for (uint32_t i = nhash(k) & (h->cap - 1);; i = (i + 1) & (h->cap - 1)) {
        const char *e = h->keys[i];
        if (!e) return false;
        if (strcmp(e, k) == 0) return true;
    }
}
static void nset_add(NameSet *h, const char *k) {
    if (h->cap && (h->used + 1) * 10 < h->cap * 7) {
        for (uint32_t i = nhash(k) & (h->cap - 1);; i = (i + 1) & (h->cap - 1)) {
            if (!h->keys[i]) { h->keys[i] = k; h->used++; return; }
            if (strcmp(h->keys[i], k) == 0) return;
        }
    }
    uint32_t ncap = h->cap ? h->cap * 2 : 256;
    const char **nk = calloc(ncap, sizeof(*nk));
    if (!nk) return;
    for (uint32_t i = 0; i < h->cap; i++) {
        const char *e = h->keys[i];
        if (!e) continue;
        uint32_t j = nhash(e) & (ncap - 1);
        while (nk[j]) j = (j + 1) & (ncap - 1);
        nk[j] = e;
    }
    free(h->keys);
    h->keys = nk; h->cap = ncap;
    nset_add(h, k);
}


static void select_archive_members(CfLinkModule **mods_p, uint32_t *count_p, const char *entry) {
    CfLinkModule *mods = *mods_p;
    uint32_t n = *count_p;
    bool *inc = calloc(n ? n : 1, sizeof(*inc));
    if (!inc) return;
    NameSet defined = {0}, needed = {0};
    if (entry) nset_add(&needed, entry);
    for (uint32_t i = 0; i < n; i++) {
        inc[i] = !mods[i].from_archive;
        if (!inc[i]) continue;
        for (uint32_t s = 0; s < mods[i].symbol_count; s++) {
            CfLinkSymbol *y = &mods[i].symbols[s];
            if (y->bind == CF_LINK_LOCAL || !y->name[0]) continue;
            if (y->shndx == CF_LINK_SHN_UNDEF) {
                if (y->bind == CF_LINK_GLOBAL) nset_add(&needed, y->name);
            } else {
                nset_add(&defined, y->name);
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 0; i < n; i++) {
            if (inc[i]) continue;
            bool pull = false;
            for (uint32_t s = 0; s < mods[i].symbol_count && !pull; s++) {
                CfLinkSymbol *y = &mods[i].symbols[s];
                if (y->bind == CF_LINK_LOCAL || y->shndx == CF_LINK_SHN_UNDEF || !y->name[0]) continue;
                if (nset_has(&needed, y->name) && !nset_has(&defined, y->name)) pull = true;
            }
            if (!pull) continue;
            inc[i] = true;
            changed = true;
            for (uint32_t s = 0; s < mods[i].symbol_count; s++) {
                CfLinkSymbol *y = &mods[i].symbols[s];
                if (y->bind == CF_LINK_LOCAL || !y->name[0]) continue;
                if (y->shndx == CF_LINK_SHN_UNDEF) {
                    if (y->bind == CF_LINK_GLOBAL) nset_add(&needed, y->name);
                } else {
                    nset_add(&defined, y->name);
                }
            }
        }
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (inc[i]) { if (w != i) mods[w] = mods[i]; w++; }
        else cf_link_free_module(&mods[i]);
    }
    *count_p = w;
    free(defined.keys);
    free(needed.keys);
    free(inc);
}

void cf_link_select_archive_members(CfLinkModule **mods, uint32_t *count) {
    select_archive_members(mods, count, NULL);
}

/* --- Driver ---------------------------------------------------------------- */
bool cf_link_run(CfLinkModule *mods, uint32_t count, const CfLinkOptions *opts,
                 const char *out_path, char *err, size_t errcap) {
    bool ok = false;
    if (!count) { snprintf(err, errcap, "link: no input objects"); return false; }

    uint16_t machine = mods[0].machine;
    for (uint32_t i = 1; i < count; i++) {
        if (mods[i].machine != machine) {
            snprintf(err, errcap, "link: mixed architectures (%u vs %u)",
                     machine, mods[i].machine);
            return false;
        }
    }
    const CfLinkTarget *target = cf_link_target_for_machine(machine);
    if (!target || !target->apply) {
        snprintf(err, errcap, "link: no relocation support for ELF machine %u", machine);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (mods[i].is64 != target->is64 || mods[i].big_endian != target->big_endian) {
            snprintf(err, errcap, "link: %s: wrong ELF class or byte order for %s",
                     mods[i].name, target->name);
            return false;
        }
    }

    glob_reset();

    /* 1. Collect global definitions.  Strong beats weak beats common. */
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t si = 0; si < m->symbol_count; si++) {
            CfLinkSymbol *s = &m->symbols[si];
            if (s->bind == CF_LINK_LOCAL || !s->name[0]) continue;
            if (s->shndx == CF_LINK_SHN_UNDEF) continue;
            int rank;
            if (s->shndx == CF_LINK_SHN_COMMON) rank = 1;
            else if (s->bind == CF_LINK_GLOBAL) rank = 3;
            else rank = 2;
            GlobalEnt *e = glob_get(s->name);
            if (!e) { snprintf(err, errcap, "link: out of memory"); return false; }
            if (e->module < 0) {
                e->module = (int)mi; e->sym = (int)si; e->rank = rank;
                e->common = rank == 1; e->size = s->size; e->alignv = s->value ? s->value : 1;
            } else if (rank > e->rank) {
                e->module = (int)mi; e->sym = (int)si; e->rank = rank;
                e->common = rank == 1; e->size = s->size; e->alignv = s->value ? s->value : 1;
            } else if (rank == 1 && e->common) {
                if (s->size > e->size) e->size = s->size;
                if (s->value > e->alignv) e->alignv = s->value;
            } else if (rank == e->rank && rank == 3) {
                snprintf(err, errcap, "link: multiple definition of '%s'", s->name);
                glob_reset();
                return false;
            }
        }
    }

    /* A provider's deck describes every externally visible definition.
     * It needs neither a program entry nor a final memory layout. */
    if (opts->export_dll) {
        const CfLinkSymbol **symbols = calloc(g_nglob ? g_nglob : 1, sizeof(*symbols));
        if (symbols) {
            for (uint32_t i = 0; i < g_nglob; i++)
                symbols[i] = &mods[g_glob[i].module].symbols[g_glob[i].sym];
            ok = cf_link_write_side_deck(opts->export_dll, symbols, g_nglob, out_path, err, errcap);
            free(symbols);
        } else snprintf(err, errcap, "link: out of memory");
        glob_reset();
        return ok;
    }

    /* 2. Optional garbage collection: drop sections unreachable from the entry. */
    if (opts->gc) {
        const char *entry = opts->entry_name ? opts->entry_name : "_start";
        int root = glob_find(entry);
        if (root >= 0) {
            int start_m = g_glob[root].module, start_s = g_glob[root].sym;
            /* worklist of (module, section) */
            uint32_t cap = 64, n = 0;
            uint64_t *wl = malloc(cap * sizeof(*wl));
            #define MARK(mi, sec) do { \
                if (wl && !mods[mi].sections[sec].discarded) { \
                    mods[mi].sections[sec].discarded = true; /* temporarily: marked */ \
                    if (n == cap) { cap *= 2; wl = realloc(wl, cap * sizeof(*wl)); } \
                    wl[n++] = ((uint64_t)(mi) << 32) | (uint32_t)(sec); \
                } } while (0)
            /* Explicit roots: sections the caller asked to keep by name. */
            for (uint32_t mi = 0; mi < count; mi++)
                for (uint32_t s = 0; s < mods[mi].section_count; s++) {
                    if (!(mods[mi].sections[s].flags & CF_LINK_ALLOC)) continue;
                    for (uint32_t k = 0; k < opts->nkeep; k++) {
                        const char *want = opts->keep_sections[k];
                        if (strncmp(mods[mi].sections[s].name, want, strlen(want)) == 0) {
                            MARK(mi, s);
                            break;
                        }
                    }
                }
            /* Use a separate "keep" pass: first mark entry section. */
            uint16_t es = mods[start_m].symbols[start_s].shndx;
            if (es < mods[start_m].section_count && (mods[start_m].sections[es].flags & CF_LINK_ALLOC))
                MARK(start_m, es);
            while (n) {
                uint64_t item = wl[--n];
                uint32_t mi = (uint32_t)(item >> 32), sec = (uint32_t)item;
                CfLinkModule *m = &mods[mi];
                for (uint32_t r = 0; r < m->reloc_count; r++) {
                    CfLinkReloc *rl = &m->relocs[r];
                    if (rl->sect != sec) continue;
                    if (rl->sym >= m->symbol_count) continue;
                    CfLinkSymbol *sy = &m->symbols[rl->sym];
                    uint16_t ts = sy->shndx;
                    if (sy->bind == CF_LINK_LOCAL) {
                        if (ts < m->section_count && (m->sections[ts].flags & CF_LINK_ALLOC))
                            MARK(mi, ts);
                    } else {
                        int gi = glob_find(sy->name);
                        if (gi >= 0 && g_glob[gi].module >= 0 && !g_glob[gi].common) {
                            int tm = g_glob[gi].module;
                            uint16_t tsec = mods[tm].symbols[g_glob[gi].sym].shndx;
                            if (tsec < mods[tm].section_count && (mods[tm].sections[tsec].flags & CF_LINK_ALLOC))
                                MARK(tm, tsec);
                        }
                    }
                }
            }
            #undef MARK
            /* Everything marked had discarded flipped to true; everything else
             * alloc is unreachable. */
            for (uint32_t mi = 0; mi < count; mi++)
                for (uint32_t s = 0; s < mods[mi].section_count; s++) {
                    CfLinkSection *sc = &mods[mi].sections[s];
                    if (!(sc->flags & CF_LINK_ALLOC)) continue;
                    /* Reachable sections were marked (discarded=true); flip the
                     * convention back: keep marked, drop unmarked. */
                    sc->discarded = !sc->discarded;
                }
            free(wl);
        }
    }

    /* 3. Layout: RX then RW (PROGBITS, then NOBITS, then COMMON). */
    uint64_t text_base = opts->text_base ? opts->text_base : 0x100000;
    if (!place(&text_base, 0x1000, 0, NULL)) goto bad_layout;
    uint64_t tcur = text_base;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || !sec_is_text(sc) || sc->type == CF_LINK_SEC_NOBITS) continue;
            if (!place(&tcur, sc->align, sc->size, &sc->out_addr)) goto bad_layout;
        }
    uint64_t text_end = tcur;
    uint64_t data_base = opts->data_base ? opts->data_base : text_end;
    if (!place(&data_base, 0x1000, 0, NULL)) goto bad_layout;
    uint64_t dcur = data_base;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sec_is_text(sc) || sc->type == CF_LINK_SEC_NOBITS) continue;
            if (!place(&dcur, sc->align, sc->size, &sc->out_addr)) goto bad_layout;
        }
    /* The s390x writer advertises 16-byte alignment for the output .bss. */
    if (machine == CF_LINK_EM_S390 && !place(&dcur, 16, 0, NULL)) goto bad_layout;
    uint64_t data_progbits_end = dcur;
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sec_is_text(sc) || sc->type != CF_LINK_SEC_NOBITS) continue;
            if (!place(&dcur, sc->align, sc->size, &sc->out_addr)) goto bad_layout;
        }
    /* Common symbols go after the bss sections. */
    for (uint32_t i = 0; i < g_nglob; i++) {
        GlobalEnt *e = &g_glob[i];
        if (!e->common) continue;
        if (!place(&dcur, e->alignv, e->size, &e->addr)) goto bad_layout;
    }
    uint64_t bss_start = data_progbits_end;
    uint64_t image_end = dcur;
    /* If bss sections/commons left a gap after the progbits, the segment's
     * file image ends at data_progbits_end and the rest is zero-fill. */
    uint64_t data_file_size = data_progbits_end - data_base;
    uint64_t bss_size = image_end > bss_start ? image_end - bss_start : 0;

    /* 3b. Linker-defined symbols (--defsym), resolved after layout. */
    for (uint32_t i = 0; i < opts->ndefsyms; i++) {
        const CfLinkDefSym *ds = &opts->defsyms[i];
        int gi = glob_find(ds->name);
        if (gi >= 0 && g_glob[gi].module >= 0 && !g_glob[gi].is_defsym) {
            snprintf(err, errcap, "link: multiple definition of '%s' (--defsym)", ds->name);
            glob_reset();
            return false;
        }
        GlobalEnt *e = glob_get(ds->name);
        if (!e) { snprintf(err, errcap, "link: out of memory"); glob_reset(); return false; }
        e->module = -2;
        e->is_defsym = true;
        e->defsym_expr = ds->expr;
        e->defsym_value = ds->value;
        e->rank = 4;
    }

    /* 4. Resolve every symbol. */
    for (uint32_t i = 0; i < g_nglob; i++) {
        GlobalEnt *e = &g_glob[i];
        if (e->is_defsym) {
            switch (e->defsym_expr) {
            case CF_LINK_DEFSYM_TEXT: e->addr = text_base; break;
            case CF_LINK_DEFSYM_DATA: e->addr = data_base; break;
            case CF_LINK_DEFSYM_BSS:  e->addr = bss_start; break;
            case CF_LINK_DEFSYM_END:  e->addr = image_end; break;
            default:                  e->addr = e->defsym_value; break;
            }
            e->resolvable = true;
            continue;
        }
        if (e->common) { e->resolvable = true; continue; }
        CfLinkSymbol *s = &mods[e->module].symbols[e->sym];
        if (s->shndx == CF_LINK_SHN_ABS) {
            e->addr = s->value;
            e->resolvable = true;
            continue;
        }
        CfLinkSection *sc = (s->shndx < mods[e->module].section_count)
                          ? &mods[e->module].sections[s->shndx] : NULL;
        if (!sc || sc->discarded) { e->resolvable = false; continue; }
        e->addr = sc->out_addr + s->value;
        e->resolvable = true;
    }
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t si = 0; si < m->symbol_count; si++) {
            CfLinkSymbol *s = &m->symbols[si];
            s->defined = false;
            s->resolved = 0;
            if (s->shndx == CF_LINK_SHN_ABS) { s->defined = true; s->resolved = s->value; continue; }
            if (s->bind == CF_LINK_LOCAL) {
                if (s->shndx == CF_LINK_SHN_UNDEF) continue;
                if (s->shndx >= m->section_count) continue;
                CfLinkSection *sc = &m->sections[s->shndx];
                if (sc->discarded) continue;
                s->defined = true;
                s->resolved = sc->out_addr + s->value;
                continue;
            }
            int gi = glob_find(s->name);
            if (gi >= 0 && g_glob[gi].resolvable) {
                s->defined = true;
                s->resolved = g_glob[gi].addr;
            } else if (s->shndx != CF_LINK_SHN_UNDEF && s->shndx != CF_LINK_SHN_COMMON &&
                       s->shndx < m->section_count && !m->sections[s->shndx].discarded) {
                s->defined = true;
                s->resolved = m->sections[s->shndx].out_addr + s->value;
            }
            /* weak undefined stays zero; strong undefined is caught at reloc. */
        }
    }

    /* 5. Materialize segment images. */
    uint64_t text_size = text_end - text_base;
    if (text_size > SIZE_MAX || data_file_size > SIZE_MAX) goto bad_layout;
    uint8_t *text = calloc(text_size ? (size_t)text_size : 1, 1);
    uint8_t *data = calloc(data_file_size ? (size_t)data_file_size : 1, 1);
    if (!text || !data) { snprintf(err, errcap, "link: out of memory"); free(text); free(data); glob_reset(); return false; }
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t s = 0; s < mods[mi].section_count; s++) {
            CfLinkSection *sc = &mods[mi].sections[s];
            if (!sec_kept(sc) || sc->type == CF_LINK_SEC_NOBITS || !sc->size) continue;
            bool rx = sec_is_text(sc);
            uint64_t base = rx ? text_base : data_base;
            uint64_t capacity = rx ? text_size : data_file_size;
            uint64_t offset = sc->out_addr - base;
            if (sc->out_addr < base || offset > capacity || sc->size > capacity - offset) {
                free(text);
                free(data);
                goto bad_layout;
            }
            uint8_t *dst = (rx ? text : data) + offset;
            memcpy(dst, sc->data, (size_t)sc->size);
        }

    /* 6. Apply relocations. */
    for (uint32_t mi = 0; mi < count; mi++) {
        CfLinkModule *m = &mods[mi];
        for (uint32_t r = 0; r < m->reloc_count; r++) {
            CfLinkReloc *rl = &m->relocs[r];
            if (rl->sect >= m->section_count) continue;
            CfLinkSection *sc = &m->sections[rl->sect];
            if (!sec_kept(sc) || !rl->type) continue;
            if (rl->sym >= m->symbol_count) {
                snprintf(err, errcap, "link: %s: relocation references symbol %u out of range",
                         m->name, rl->sym);
                goto done;
            }
            CfLinkSymbol *sy = &m->symbols[rl->sym];
            bool relative = machine == CF_LINK_EM_S390 && rl->type == 12;
            if (relative && rl->sym != 0) {
                snprintf(err, errcap, "link: %s: R_390_RELATIVE requires symbol zero", m->name);
                goto done;
            }
            uint64_t need = target->field_size ? target->field_size(rl->type) : (target->is64 ? 8u : 4u);
            if (!need) {
                snprintf(err, errcap, "link: %s: unsupported %s relocation type %u",
                         m->name, target->name, rl->type);
                goto done;
            }
            if (sc->type == CF_LINK_SEC_NOBITS || rl->offset > sc->size || need > sc->size - rl->offset) {
                snprintf(err, errcap, "link: %s: relocation at %llu outside section",
                         m->name, (unsigned long long)rl->offset);
                goto done;
            }
            uint64_t P = sc->out_addr + rl->offset;
            if (!relative && !sy->defined &&
                (sy->bind != CF_LINK_WEAK || (opts->imports && cf_link_has_import(opts->imports, sy->name)))) {
                if (opts->imports && (sy->bind == CF_LINK_GLOBAL || sy->bind == CF_LINK_WEAK)) {
                    if (!cf_link_import_reloc(opts->imports, sy, rl, P, sec_is_text(sc),
                                              err, errcap)) goto done;
                    continue;
                }
                snprintf(err, errcap, "link: %s: undefined symbol '%s'",
                         m->name, sy->name[0] ? sy->name : "?");
                goto done;
            }
            uint8_t *loc = (sec_is_text(sc) ? text + (sc->out_addr - text_base)
                                           : data + (sc->out_addr - data_base)) + rl->offset;
            if (cf_safe_getenv("CF_LINK_DEBUG"))
                fprintf(stderr, "[rel] %s sec=%u off=%llu sym=%u(%s) type=%u addend=%lld P=0x%llx S=0x%llx\n",
                        m->name, rl->sect, (unsigned long long)rl->offset, rl->sym,
                        sy->name, rl->type, (long long)rl->addend,
                        (unsigned long long)P, (unsigned long long)sy->resolved);
            if (!target->apply(loc, rl->type, relative ? text_base : sy->resolved, rl->addend, P)) {
                snprintf(err, errcap, "link: %s: %s %s relocation type %u",
                         m->name, target->field_size ? "misaligned or out-of-range" : "unsupported",
                         target->name, rl->type);
                goto done;
            }
        }
    }

    /* 7. Entry point. */
    uint64_t entry = 0;
    {
        const char *cands[5]; int nc = 0;
        if (opts->entry_name) cands[nc++] = opts->entry_name;
        else { cands[nc++] = "_start"; cands[nc++] = "kmain"; cands[nc++] = "main"; }
        for (int c = 0; c < nc && !entry; c++) {
            int gi = glob_find(cands[c]);
            if (gi >= 0 && g_glob[gi].resolvable) entry = g_glob[gi].addr;
        }
        if (!entry && opts->entry_name) {
            snprintf(err, errcap, "link: entry symbol '%s' not found", opts->entry_name);
            goto done;
        }
    }

    /* 8. Symbol table for the output (locals first, then globals). */
    CfLinkOutSym *outs = NULL; uint32_t nouts = 0, couts = 0;
    #define ADD_OUT(nm, ad, sz, bd, ty, vis, absval) do { \
        if (nouts == couts) { couts = couts ? couts * 2 : 64; outs = realloc(outs, couts * sizeof(*outs)); } \
        outs[nouts].name = (nm); outs[nouts].addr = (ad); outs[nouts].size = (sz); \
        outs[nouts].bind = (bd); outs[nouts].type = (ty); outs[nouts].visibility = (vis); outs[nouts].absolute = (absval); nouts++; } while (0)
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t si = 0; si < mods[mi].symbol_count; si++) {
            CfLinkSymbol *s = &mods[mi].symbols[si];
            if (s->bind != CF_LINK_LOCAL || !s->defined || !s->name[0]) continue;
            if (s->type == CF_LINK_SECTION || s->type == CF_LINK_FILE) continue;
            ADD_OUT(s->name, s->resolved, s->size, s->bind, s->type, s->visibility, s->shndx == CF_LINK_SHN_ABS);
        }
    for (uint32_t mi = 0; mi < count; mi++)
        for (uint32_t si = 0; si < mods[mi].symbol_count; si++) {
            CfLinkSymbol *s = &mods[mi].symbols[si];
            if (s->bind == CF_LINK_LOCAL || !s->defined || !s->name[0]) continue;
            if (machine == CF_LINK_EM_S390) {
                int gi = glob_find(s->name);
                if (gi >= 0 && g_glob[gi].module == (int)mi && g_glob[gi].sym == (int)si)
                    ADD_OUT(s->name, s->resolved, g_glob[gi].size, s->bind, s->type, s->visibility, s->shndx == CF_LINK_SHN_ABS);
                continue;
            }
            int winner = glob_find(s->name);
            if (winner >= 0 && (g_glob[winner].is_defsym ||
                g_glob[winner].module != (int)mi || g_glob[winner].sym != (int)si)) continue;
            bool dup = false;
            for (uint32_t k = 0; k < nouts; k++)
                if (outs[k].bind != CF_LINK_LOCAL && strcmp(outs[k].name, s->name) == 0) { dup = true; break; }
            if (!dup) ADD_OUT(s->name, s->resolved, s->size, s->bind, s->type, s->visibility, s->shndx == CF_LINK_SHN_ABS);
        }
    for (uint32_t i = 0; i < opts->ndefsyms; i++) {
        int gi = glob_find(opts->defsyms[i].name);
        if (gi >= 0 && g_glob[gi].resolvable)
            ADD_OUT(opts->defsyms[i].name, g_glob[gi].addr, 0, CF_LINK_GLOBAL, CF_LINK_NOTYPE, 0, true);
    }
    #undef ADD_OUT

    CfLinkImage img;
    memset(&img, 0, sizeof(img));
    img.target = target;
    if (machine == CF_LINK_EM_S390) {
        img.osabi = mods[0].osabi;
        for (uint32_t mi = 0; mi < count; mi++) img.flags |= mods[mi].flags;
    }
    img.entry = entry;
    img.text_addr = text_base; img.text = text; img.text_size = text_size;
    img.data_addr = data_base; img.data = data; img.data_file_size = data_file_size;
    img.bss_addr = bss_start; img.bss_size = bss_size;
    img.syms = outs; img.nsyms = nouts;
    if (opts->imports && opts->imports->nrel) img.imports = opts->imports;
    ok = cf_link_write_elf_image(&img, out_path, err, errcap);
    free(outs);
    goto done;

bad_layout:
    snprintf(err, errcap, "link: invalid section alignment or layout overflow");
    glob_reset();
    return false;

done:
    free(text); free(data);
    glob_reset();
    return ok;
}

/* --- Developer CLI --------------------------------------------------------- */
int cf_link_objects_cli(char *const inputs[], int count, const char *out_path) {
    char err[512] = {0};
    CfLinkModule *mods = NULL; uint32_t nmods = 0;
    CfLinkImports imports = {0};
    bool ok = false, side_decks = false;
    CfLinkDefSym defs[32];
    char defnames[32][128];
    uint32_t ndefs = 0;
    const char *keeps[32];
    char keepnames[32][128];
    uint32_t nkeeps = 0;
    bool gc_sections = false, nostdlib = false;
    const char *entry = NULL, *export_dll = NULL;
    for (int i = 0; i < count; i++) {
        if (!inputs[i]) continue;
        if (!strncmp(inputs[i], "--side-deck=", 12)) { export_dll = inputs[i] + 12; continue; }
        if (!strcmp(inputs[i], "-nostdlib")) { nostdlib = true; continue; }
        if (!strncmp(inputs[i], "--entry=", 8)) { entry = inputs[i] + 8; continue; }
        if (!strcmp(inputs[i], "--entry") && i + 1 < count) { entry = inputs[++i]; continue; }
        if (!strcmp(inputs[i], "--gc-sections")) { gc_sections = true; continue; }
        if (strncmp(inputs[i], "--keep-section=", 15) == 0 && nkeeps < 32) {
            snprintf(keepnames[nkeeps], sizeof(keepnames[nkeeps]), "%s", inputs[i] + 15);
            keeps[nkeeps] = keepnames[nkeeps];
            nkeeps++;
            continue;
        }
        if (strncmp(inputs[i], "--defsym=", 9) == 0) {
            const char *spec = inputs[i] + 9;
            const char *eq = strchr(spec, '=');
            if (!eq || ndefs >= 32) continue;
            size_t nlen = (size_t)(eq - spec);
            if (nlen >= sizeof(defnames[0])) nlen = sizeof(defnames[0]) - 1;
            memcpy(defnames[ndefs], spec, nlen);
            defnames[ndefs][nlen] = '\0';
            const char *v = eq + 1;
            CfLinkDefSym *d = &defs[ndefs];
            d->name = defnames[ndefs];
            if (!strcmp(v, ".text"))      d->expr = CF_LINK_DEFSYM_TEXT;
            else if (!strcmp(v, ".data")) d->expr = CF_LINK_DEFSYM_DATA;
            else if (!strcmp(v, ".bss"))  d->expr = CF_LINK_DEFSYM_BSS;
            else if (!strcmp(v, ".end"))  d->expr = CF_LINK_DEFSYM_END;
            else { d->expr = CF_LINK_DEFSYM_VALUE; d->value = strtoull(v, NULL, 0); }
            ndefs++;
            continue;
        }
        if (inputs[i][0] == '-') continue;
        size_t ilen = strlen(inputs[i]);
        if ((ilen > 3 && !strcmp(inputs[i] + ilen - 3, ".ld")) ||
            (ilen > 4 && !strcmp(inputs[i] + ilen - 4, ".lds")) ||
            (ilen > 4 && !strcmp(inputs[i] + ilen - 4, ".map"))) continue;
        if (cf_link_is_side_deck(inputs[i])) {
            side_decks = true;
            if (!cf_link_read_side_deck(&imports, inputs[i], err, sizeof(err))) goto done;
        } else if (!cf_link_read_file(inputs[i], &mods, &nmods, err, sizeof(err))) goto done;
    }
    if (!nmods) {
        snprintf(err, sizeof(err), "--linker=cfabric: no object inputs");
        goto done;
    }
    const char *root = entry;
    if (mods[0].machine == CF_LINK_EM_S390)
        root = cf_link_s390x_archive_root(mods, nmods, entry, nostdlib);
    if (!export_dll) select_archive_members(&mods, &nmods, root);
    if (!nmods) {
        snprintf(err, sizeof(err), "--linker=cfabric: no object inputs after archive selection");
        goto done;
    }
    if (g_cf.target_arch == ARCH_S390X && mods[0].machine != CF_LINK_EM_S390) {
        snprintf(err, sizeof(err), "link: expected an s390x object, got ELF machine %u", mods[0].machine);
        goto done;
    }
    if (cf_safe_getenv("CF_LINK_DEBUG"))
        for (uint32_t i = 0; i < nmods; i++)
            fprintf(stderr, "[mod] %s: sections=%u symbols=%u relocs=%u\n",
                    mods[i].name, mods[i].section_count, mods[i].symbol_count, mods[i].reloc_count);
    CfLinkOptions opts;
    memset(&opts, 0, sizeof(opts));
    switch (mods[0].machine) {
    case 3:   opts.text_base = 0x00100000; break;   /* EM_386   */
    case CF_LINK_EM_S390: opts.text_base = 0x01000000; break;
    case 183: opts.text_base = 0x40000000; break;   /* EM_AARCH64 */
    case 243: opts.text_base = 0x80000000; break;   /* EM_RISCV */
    default:
        snprintf(err, sizeof(err), "--linker=cfabric: unsupported ELF machine %u", mods[0].machine);
        goto done;
    }
    opts.gc = gc_sections || (g_cf.cli_flags & CLI_GC_FUNCTIONS) != 0;
    opts.entry_name = entry;
    opts.defsyms = defs;
    opts.ndefsyms = ndefs;
    opts.keep_sections = keeps;
    opts.nkeep = nkeeps;
    if (side_decks || export_dll) {
        if (mods[0].machine != CF_LINK_EM_S390 || mods[0].osabi != CF_LINK_OSABI_STANDALONE) {
            snprintf(err, sizeof(err), "link: side decks require s390x-zos objects");
            goto done;
        }
        if (side_decks && export_dll) {
            snprintf(err, sizeof(err), "link: --side-deck expects provider objects or archives");
            goto done;
        }
        if (side_decks) opts.imports = &imports;
        opts.export_dll = export_dll;
    }
    if (mods[0].machine == CF_LINK_EM_S390) {
        bool zos = g_cf.target_arch == ARCH_S390X ? g_cf.target_os == CF_OS_ZOS
                                                  : mods[0].osabi == CF_LINK_OSABI_STANDALONE;
        ok = cf_link_s390x(mods, nmods, &opts, zos, nostdlib, out_path, err, sizeof(err));
    } else {
        ok = cf_link_run(mods, nmods, &opts, out_path, err, sizeof(err));
    }
done:
    if (!ok) fprintf(stderr, "cfabric: %s\n", err);
    cf_link_free_imports(&imports);
    cf_link_free_modules(mods, nmods);
    return ok ? 0 : 1;
}
