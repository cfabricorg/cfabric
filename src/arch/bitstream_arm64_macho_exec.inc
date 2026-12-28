/* Self-contained ARM64 Mach-O executable writer.
 *
 * Links the ARM64 object model built by macho_build_object() into an
 * MH_EXECUTE image: segments and sections are laid out, local relocations are
 * applied in place, undefined symbols become dyld bindings through a GOT, and
 * an ad-hoc code signature is generated in-process.  No external linker,
 * assembler or codesign tool is involved.
 */
#include "util.h"
#include <errno.h>
#include <unistd.h>
#include "frontend/frontend.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "macho_objc.h"

#define MX_PAGE        0x4000u
#define MX_CODE_PAGE   4096u
#define MX_BASE        0x100000000ULL
#define MX_CMDS_SIZE   1144u
#define MX_EXIT_KEY    UINT32_MAX

typedef struct {
    uint8_t *p;
    size_t len, cap;
} MexBuf;

static void mx_reserve(MexBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) cf_die(0, "cannot allocate Mach-O image buffer");
    b->p = p;
    b->cap = cap;
}

static void mx_bytes(MexBuf *b, const void *data, size_t n) {
    mx_reserve(b, n);
    if (n) memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void mx_u8(MexBuf *b, uint8_t v) { mx_bytes(b, &v, 1); }

static void mx_u32(MexBuf *b, uint32_t v) {
    uint8_t x[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    mx_bytes(b, x, 4);
}

static void mx_u64(MexBuf *b, uint64_t v) {
    mx_u32(b, (uint32_t)v);
    mx_u32(b, (uint32_t)(v >> 32));
}

static void mx_be32(MexBuf *b, uint32_t v) {
    uint8_t x[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    mx_bytes(b, x, 4);
}

static void mx_uleb(MexBuf *b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) byte |= 0x80;
        mx_u8(b, byte);
    } while (v);
}

static void mx_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void mx_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static uint64_t mx_align(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}

static void mx_put_cstr(MexBuf *b, const char *s) {
    mx_bytes(b, s, strlen(s) + 1);
}

static void mx_segment_cmd(MexBuf *b, const char *name, uint64_t vmaddr, uint64_t vmsize,
                           uint64_t fileoff, uint64_t filesize, int32_t maxprot, int32_t initprot,
                           uint32_t nsects, uint32_t flags) {
    mx_u32(b, 0x19);
    mx_u32(b, 72 + nsects * 80);
    char seg[16] = {0};
    if (name) strncpy(seg, name, sizeof(seg) - 1);
    mx_bytes(b, seg, 16);
    mx_u64(b, vmaddr);
    mx_u64(b, vmsize);
    mx_u64(b, fileoff);
    mx_u64(b, filesize);
    mx_u32(b, (uint32_t)maxprot);
    mx_u32(b, (uint32_t)initprot);
    mx_u32(b, nsects);
    mx_u32(b, flags);
}

static void mx_section_cmd(MexBuf *b, const char *section, const char *segment,
                           uint64_t addr, uint64_t size, uint32_t offset, uint32_t align,
                           uint32_t flags, uint32_t reserved1, uint32_t reserved2) {
    char sect[16] = {0}, seg[16] = {0};
    strncpy(sect, section, sizeof(sect) - 1);
    strncpy(seg, segment, sizeof(seg) - 1);
    mx_bytes(b, sect, 16);
    mx_bytes(b, seg, 16);
    mx_u64(b, addr);
    mx_u64(b, size);
    mx_u32(b, offset);
    mx_u32(b, align);
    mx_u32(b, 0); /* reloff */
    mx_u32(b, 0); /* nreloc */
    mx_u32(b, flags);
    mx_u32(b, reserved1);
    mx_u32(b, reserved2);
    mx_u32(b, 0); /* reserved3 */
}

static void mx_patch_adrp(uint8_t *p, uint64_t page_delta) {
    uint32_t insn;
    memcpy(&insn, p, 4);
    uint64_t imm = (uint64_t)(page_delta >> 12);
    insn &= ~((0x7ffffu << 5) | (3u << 29));
    insn |= (uint32_t)((imm & 3u) << 29);
    insn |= (uint32_t)(((imm >> 2) & 0x7ffffu) << 5);
    memcpy(p, &insn, 4);
}

static void mx_patch_lo12(uint8_t *p, uint32_t val) {
    uint32_t insn;
    memcpy(&insn, p, 4);
    if ((insn & 0x3B000000u) == 0x39000000u) {
        unsigned scale = (insn >> 30) & 3u;
        insn = (insn & ~(0xfffu << 10)) | (((val >> scale) & 0xfffu) << 10);
    } else {
        insn = (insn & ~(0xfffu << 10)) | ((val & 0xfffu) << 10);
    }
    memcpy(p, &insn, 4);
}

static uint32_t mx_branch26(int64_t delta) {
    if ((delta & 3) || delta < -134217728 || delta >= 134217728)
        cf_die(0, "Mach-O ARM64 branch is unaligned or out of range");
    return (uint32_t)(delta >> 2) & 0x03ffffffu;
}

static void mx_patch_bl(uint8_t *p, int64_t delta) {
    uint32_t insn = 0x94000000u | mx_branch26(delta);
    memcpy(p, &insn, 4);
}

typedef struct {
    uint32_t key;      /* symbol index, or MX_EXIT_KEY */
    uint32_t stub;     /* stub index for imported branches */
} MexGot;

typedef struct {
    uint32_t seg;      /* segment index for dyld info */
    uint32_t off;      /* offset inside segment */
    uint32_t key;      /* undefined symbol index or MX_EXIT_KEY */
} MexBind;

typedef struct {
    uint32_t seg, off;
} MexRebase;

static const char *mx_sym_name(const MachObject *obj, uint32_t key) {
    if (key == MX_EXIT_KEY) return "_exit";
    if (key >= obj->symbol_count) return NULL;
    uint32_t strx = obj->symbols[key].n_un.n_strx;
    if (strx >= obj->strings_size) return NULL;
    return obj->strings + strx;
}

static bool mx_sym_import(const MachObject *obj, uint32_t key) {
    if (key == MX_EXIT_KEY) return true;
    return key < obj->symbol_count && obj->symbols[key].n_sect == 0;
}

static bool mx_weak_import(const MachObject *obj, uint32_t key) {
    return key < obj->symbol_count && (obj->symbols[key].n_desc & N_WEAK_REF);
}

static uint64_t mx_sym_value(const MachObject *obj, uint32_t key, const uint64_t *sec_addr) {
    if (key == MX_EXIT_KEY || key >= obj->symbol_count) return 0;
    const struct nlist_64 *sym = &obj->symbols[key];
    if (!sym->n_sect) return 0;
    return sec_addr[sym->n_sect - 1] + sym->n_value;
}

static int mx_find_sym(const MachObject *obj, const char *name, bool defined) {
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (defined && !sym->n_sect) continue;
        if (!defined && sym->n_sect) continue;
        if (!strcmp(mx_sym_name(obj, i), name)) return (int)i;
    }
    return -1;
}

/* Object-file internal labels are not the owning function or global. */
static bool mx_internal_label(const char *name) {
    return !strcmp(name, "lcf_code") || !strncmp(name, "lcf_code_", 9) ||
           !strcmp(name, "lcf_strings") || !strncmp(name, "lcf_strings_", 12) ||
           !strcmp(name, "lcf_data");
}

/* The defined symbol whose range contains `off` in section `sect` (1-based). */
static int mx_owner(const MachObject *obj, uint8_t sect, uint64_t off) {
    int best = -1;
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (sym->n_sect != sect || sym->n_value > off) continue;
        if (mx_internal_label(mx_sym_name(obj, i))) continue;
        if (best < 0 || sym->n_value > obj->symbols[best].n_value) best = (int)i;
    }
    return best;
}

static uint32_t mx_get_got(MexGot **gots, uint32_t *count, uint32_t *cap,
                           int32_t *map, uint32_t key) {
    uint32_t slot = key == MX_EXIT_KEY ? (uint32_t)-1 : key;
    if (key != MX_EXIT_KEY && map[key] >= 0) return (uint32_t)map[key];
    for (uint32_t i = 0; i < *count; i++)
        if ((*gots)[i].key == key) {
            if (key != MX_EXIT_KEY) map[key] = (int32_t)i;
            return i;
        }
    if (*count == *cap) {
        uint32_t next = *cap ? *cap * 2 : 16;
        MexGot *grown = realloc(*gots, next * sizeof(*grown));
        if (!grown) cf_die(0, "cannot allocate Mach-O GOT");
        *gots = grown;
        *cap = next;
    }
    uint32_t idx = (*count)++;
    (*gots)[idx] = (MexGot){ key, UINT32_MAX };
    if (key != MX_EXIT_KEY) map[key] = (int32_t)idx;
    (void)slot;
    return idx;
}

static uint32_t mx_get_stub(MexGot *gots, uint32_t got_index, uint32_t *stub_count,
                            uint32_t **stubs, uint32_t *stub_cap) {
    if (gots[got_index].stub != UINT32_MAX) return gots[got_index].stub;
    if (*stub_count == *stub_cap) {
        uint32_t next = *stub_cap ? *stub_cap * 2 : 16;
        uint32_t *grown = realloc(*stubs, next * sizeof(*grown));
        if (!grown) cf_die(0, "cannot allocate Mach-O stubs");
        *stubs = grown;
        *stub_cap = next;
    }
    uint32_t idx = (*stub_count)++;
    (*stubs)[idx] = got_index;
    gots[got_index].stub = idx;
    return idx;
}

static void mx_append_bind_name(MexBuf *bind, const char *name, bool weak) {
    mx_u8(bind, 0x10 | mx_ordinal(name)); /* BIND_OPCODE_SET_DYLIB_ORDINAL_IMM */
    mx_u8(bind, weak ? 0x41 : 0x40); /* BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM */
    mx_put_cstr(bind, name);
    mx_u8(bind, 0x50 | 1); /* BIND_OPCODE_SET_TYPE_IMM, pointer */
}

static void mx_add_bind(MexBuf *bind, uint32_t seg, uint32_t off, const char *name,
                        int64_t addend, bool weak) {
    mx_append_bind_name(bind, name, weak);
    /* The dyld addend is sticky, so explicitly encode zero as well. */
    mx_u8(bind, 0x60); /* SET_ADDEND_SLEB */
    for (;;) {
        uint8_t byte = (uint8_t)addend & 0x7f;
        addend >>= 7;
        bool last = addend == ((byte & 0x40) ? -1 : 0);
        mx_u8(bind, last ? byte : byte | 0x80);
        if (last) break;
    }
    mx_u8(bind, (uint8_t)(0x70 | (seg & 0xf))); /* SET_SEGMENT_AND_OFFSET_ULEB */
    mx_uleb(bind, off);
    mx_u8(bind, 0x90); /* DO_BIND */
}

static void mx_add_rebase(MexBuf *reb, uint32_t seg, uint32_t off) {
    mx_u8(reb, 0x10 | 1); /* REBASE_OPCODE_SET_TYPE_IMM, pointer */
    mx_u8(reb, (uint8_t)(0x20 | (seg & 0xf))); /* SET_SEGMENT_AND_OFFSET_ULEB */
    mx_uleb(reb, off);
    mx_u8(reb, 0x50 | 1); /* REBASE_OPCODE_DO_REBASE_IMM_TIMES, 1 */
}

static uint32_t mx_signature_header(uint64_t sig_off, uint64_t text_size,
                                    const char *identifier, bool main_binary, MexBuf *header) {
    uint32_t ident_len = (uint32_t)strlen(identifier) + 1;
    uint32_t nslots = (uint32_t)((sig_off + MX_CODE_PAGE - 1) / MX_CODE_PAGE);
    uint32_t cd_len = 88 + ident_len + nslots * 32;
    uint32_t sig_len = (uint32_t)mx_align(20 + (uint64_t)cd_len, 8);
    MexBuf b = {0};
    mx_reserve(&b, 20 + 88 + ident_len);
    mx_be32(&b, 0xfade0cc0u); /* SuperBlob */
    mx_be32(&b, 20u + cd_len);
    mx_be32(&b, 1);
    mx_be32(&b, 0); /* index type: CodeDirectory */
    mx_be32(&b, 20);
    mx_be32(&b, 0xfade0c02u); /* CodeDirectory */
    mx_be32(&b, cd_len);
    mx_be32(&b, 0x00020400u);
    mx_be32(&b, 0x00020002u); /* CS_ADHOC | CS_LINKER_SIGNED */
    mx_be32(&b, 88u + ident_len);
    mx_be32(&b, 88);
    mx_be32(&b, 0); /* nSpecialSlots */
    mx_be32(&b, nslots);
    mx_be32(&b, (uint32_t)sig_off);
    mx_u8(&b, 32);
    mx_u8(&b, 2); /* SHA-256 */
    mx_u8(&b, 0);
    mx_u8(&b, 12); /* 4096-byte pages */
    mx_be32(&b, 0); /* spare2 */
    mx_be32(&b, 0); /* scatterOffset */
    mx_be32(&b, 0); /* teamOffset */
    mx_be32(&b, 0); /* spare3 */
    mx_be32(&b, 0); /* codeLimit64 low */
    mx_be32(&b, 0); /* codeLimit64 high */
    mx_be32(&b, 0); /* execSegBase low */
    mx_be32(&b, 0); /* execSegBase high */
    mx_be32(&b, (uint32_t)(text_size >> 32));
    mx_be32(&b, (uint32_t)text_size);
    mx_be32(&b, 0);
    mx_be32(&b, main_binary ? 1u : 0u);
    mx_bytes(&b, identifier, ident_len);
    *header = b;
    return sig_len;
}

static void mx_sign_pages(uint8_t *file, uint64_t sig_off, uint8_t *hash) {
    for (uint64_t start = 0; start < sig_off; start += MX_CODE_PAGE) {
        size_t len = sig_off - start < MX_CODE_PAGE ? (size_t)(sig_off - start) : MX_CODE_PAGE;
        cf_sha256(file + start, len, hash);
        hash += 32;
    }
}

/* --- Dyld export trie ---------------------------------------------------- */
typedef struct MexTrie {
    struct MexTrie *child, *sibling;
    char ch;
    bool terminal;
    uint8_t flags;
    uint64_t addr, offset;
} MexTrie;

static MexTrie *mx_trie_insert(MexTrie *node, char ch) {
    MexTrie **link = &node->child;
    while (*link && (*link)->ch < ch) link = &(*link)->sibling;
    if (*link && (*link)->ch == ch) return *link;
    MexTrie *n = calloc(1, sizeof(*n));
    if (!n) cf_die(0, "out of memory");
    n->ch = ch;
    n->sibling = *link;
    *link = n;
    return n;
}

static void mx_trie_free(MexTrie *n) {
    while (n) {
        MexTrie *next = n->sibling;
        mx_trie_free(n->child);
        free(n);
        n = next;
    }
}

static void mx_trie_node(MexTrie *n, MexBuf *out, bool *changed) {
    if (n->offset != out->len) {
        n->offset = out->len;
        *changed = true;
    }
    if (n->terminal) {
        MexBuf term = {0};
        mx_uleb(&term, n->flags);
        mx_uleb(&term, n->addr);
        mx_uleb(out, term.len);
        mx_bytes(out, term.p, term.len);
        free(term.p);
    } else {
        mx_u8(out, 0);
    }
    uint32_t count = 0;
    for (MexTrie *c = n->child; c; c = c->sibling) count++;
    mx_uleb(out, count);
    for (MexTrie *c = n->child; c; c = c->sibling) {
        mx_u8(out, (uint8_t)c->ch);
        mx_u8(out, 0);
        mx_uleb(out, c->offset);
    }
    for (MexTrie *c = n->child; c; c = c->sibling) mx_trie_node(c, out, changed);
}

static void mx_build_export_trie(MexBuf *out, const MachObject *obj, const uint64_t *sec_addr,
                                 const bool *live, uint64_t base) {
    MexTrie root = {0};
    if (base) {
        MexTrie *n = &root;
        for (const char *p = "__mh_execute_header"; *p; p++) n = mx_trie_insert(n, *p);
        n->terminal = true;
        n->flags = 0;
        n->addr = 0;
    }
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || !(sym->n_type & N_EXT) || (sym->n_type & N_PEXT)) continue;
        if (live && !live[i]) continue;
        const char *name = mx_sym_name(obj, i);
        MexTrie *n = &root;
        for (const char *p = name; *p; p++) n = mx_trie_insert(n, *p);
        n->terminal = true;
        n->flags = (sym->n_desc & N_WEAK_DEF) ? 0x04 : 0;
        if (sym->n_sect == M_TLV + 1) n->flags |= 0x01; /* per-thread */
        n->addr = mx_sym_value(obj, i, sec_addr) - base;
    }
    for (int pass = 0; pass < 16; pass++) {
        MexBuf next = {0};
        bool changed = false;
        mx_trie_node(&root, &next, &changed);
        free(out->p);
        *out = next;
        if (!changed) break;
    }
    mx_trie_free(root.child);
}

static uint8_t mx_final_sect(uint8_t s) {
    switch (s) {
    case M_TEXT + 1: return 1;  /* __TEXT,__text */
    case M_CONST + 1: return 3; /* __TEXT,__const */
    case M_DATA + 1: return 5;  /* __DATA,__data */
    case M_BSS + 1: return 6;   /* __DATA,__bss */
    case M_TLV + 1: return 7;   /* __DATA,__thread_vars */
    case M_TLS + 1: return 8;   /* __DATA,__thread_data */
    default: return s;
    }
}

static bool macho_link_image(MachObject *obj, const char *path, const char *identifier,
                             bool dylib, const char *install_name, CfDwarf *dbg,
                             bool emit_debug, bool want_uuid, char *stage) {
    uint32_t syms = obj->symbol_count;
    int32_t *got_map = malloc((syms ? syms : 1) * sizeof(*got_map));
    if (!got_map) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) got_map[i] = -1;
    MexGot *gots = NULL;
    uint32_t ngot = 0, got_cap = 0;
    uint32_t *stubs = NULL, nstub = 0, stub_cap = 0;

    /* First pass: decide which symbols need GOT slots and import stubs. */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc &&
                sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (!r.r_extern) continue;
            if (r.r_symbolnum >= obj->symbol_count) {
                fprintf(stderr, "cfabric: invalid Mach-O relocation symbol\n");
                return false;
            }
            uint32_t key = r.r_symbolnum;
            bool imp = mx_sym_import(obj, key);
            if (!imp) continue;
            if (r.r_type == ARM64_RELOC_BRANCH26) {
                uint32_t gi = mx_get_got(&gots, &ngot, &got_cap, got_map, key);
                mx_get_stub(gots, gi, &nstub, &stubs, &stub_cap);
            } else if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGE21 ||
                       r.r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12) {
                mx_get_got(&gots, &ngot, &got_cap, got_map, key);
            } else if (r.r_type == ARM64_RELOC_UNSIGNED) {
                /* Pointer-only imports also need an undefined nlist entry. */
                mx_get_got(&gots, &ngot, &got_cap, got_map, key);
            } else if (si == M_TEXT && (r.r_type == ARM64_RELOC_PAGE21 ||
                                        r.r_type == ARM64_RELOC_PAGEOFF12 ||
                                        r.r_type == ARM64_RELOC_TLVP_LOAD_PAGE21 ||
                                        r.r_type == ARM64_RELOC_TLVP_LOAD_PAGEOFF12)) {
                fprintf(stderr, "cfabric: direct reference to undefined Mach-O symbol '%s'\n",
                        mx_sym_name(obj, key));
                return false;
            }
        }
    }
    /* The executable entry stub always exits through libc. */
    uint32_t exit_got = 0, exit_stub = 0;
    if (!dylib) {
        exit_got = mx_get_got(&gots, &ngot, &got_cap, got_map, MX_EXIT_KEY);
        exit_stub = mx_get_stub(gots, exit_got, &nstub, &stubs, &stub_cap);
    }

    int main_id = dylib ? -1 : mx_find_sym(obj, "_main", true);
    if (!dylib && main_id < 0) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return false;
    }
    bool has_init = !dylib && g_cf.init_core_id >= 0;
    bool has_tls = obj->sections[M_TLV].header.size || obj->sections[M_TLS].header.size;
    uint32_t entry_size = dylib ? 0u : (has_init ? 36u : 32u);
    uint64_t base = dylib ? 0 : MX_BASE;
    uint64_t data_size = obj->sections[M_DATA].header.size;
    uint64_t bss_size = obj->sections[M_BSS].header.size;
    bool has_data = data_size != 0 || bss_size != 0 || has_tls;
    uint64_t id_cmd_size = dylib ? 24u + mx_align(strlen(install_name ? install_name : "") + 1u, 8u) : 0u;
    /* Omit the __DATA segment (command + __data + __bss) when it is empty;
     * small executables then need only two 16 KiB pages (__TEXT and
     * __DATA_CONST) plus link-edit metadata. */
    uint64_t cmds_size = (dylib ? 1016u + id_cmd_size : MX_CMDS_SIZE) -
                         (has_data ? 0u : 232u) + (has_tls ? 160u : 0u);
    uint32_t seg_bias = dylib ? 1u : 0u;
    uint64_t extra_cmds = want_uuid ? (24u + 72u + DW_SECTIONS * 80u) : 0u;
    cmds_size += mx_objc_size();
    uint64_t reserved_cmds = cmds_size + extra_cmds;
    uint64_t debug_rel[DW_SECTIONS] = {0};
    uint64_t debug_total = 0;
    if (emit_debug && dbg) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            debug_rel[i] = debug_total;
            debug_total += dbg->section[i].size;
        }
    }
    uint64_t debug_vmsize = emit_debug ? mx_align(debug_total, MX_PAGE) : 0u;
    if (emit_debug && !debug_vmsize) debug_vmsize = MX_PAGE;

    uint64_t text_off = mx_align(32u + reserved_cmds, 16);
    uint64_t text_sec_size = obj->sections[M_TEXT].header.size + entry_size;
    uint64_t stubs_off = mx_align(text_off + text_sec_size, 4);
    uint64_t stubs_size = (uint64_t)nstub * 12u;
    uint64_t const_off = mx_align(stubs_off + stubs_size, 16);
    uint64_t const_size = obj->sections[M_CONST].header.size;
    uint64_t text_end = const_off + const_size;
    uint64_t text_vmsize = mx_align(text_end, MX_PAGE);

    uint64_t got_size = (uint64_t)ngot * 8u;
    uint64_t dc_off = text_vmsize;
    uint64_t dc_vmsize = mx_align(got_size ? got_size : 1, MX_PAGE);

    uint64_t data_off = dc_off + dc_vmsize;
    uint64_t tv_size = obj->sections[M_TLV].header.size;
    uint64_t td_size = obj->sections[M_TLS].header.size;
    uint64_t tv_off_rel = mx_align(data_size, 8);
    uint32_t td_align = 1u << (obj->sections[M_TLS].header.align & 15u);
    if (td_align < 4u) td_align = 4u;
    uint64_t td_off_rel = mx_align(tv_off_rel + tv_size, td_align);
    uint64_t bss_off_rel = mx_align(td_off_rel + td_size, 16);
    uint64_t data_vmsize = has_data ? mx_align(bss_off_rel + bss_size, MX_PAGE) : 0u;
    if (has_data && !data_vmsize) data_vmsize = MX_PAGE;
    uint64_t data_filesize = has_data ? mx_align(td_off_rel + td_size, MX_PAGE) : 0u;

    uint64_t debug_off = 0;
    uint64_t linkedit_off;
    if (emit_debug) {
        debug_off = data_off + data_vmsize;
        linkedit_off = debug_off + debug_vmsize;
    } else {
        linkedit_off = data_off + data_filesize;
    }
    uint64_t got_addr = base + dc_off;
    uint64_t stubs_addr = base + stubs_off;
    uint64_t data_addr = base + data_off;
    uint64_t sec_addr[M_SECTION_COUNT] = {0};
    sec_addr[M_TEXT] = base + text_off;
    sec_addr[M_CONST] = base + const_off;
    sec_addr[M_DATA] = data_addr;
    sec_addr[M_BSS] = data_addr + bss_off_rel;
    if (has_tls) {
        sec_addr[M_TLV] = data_addr + tv_off_rel;
        sec_addr[M_TLS] = data_addr + td_off_rel;
    }

    /* Collect dyld rebases and binds. */
    MexBuf rebase = {0}, bind = {0};
    for (uint32_t gi = 0; gi < ngot; gi++) {
        const char *name = mx_sym_name(obj, gots[gi].key);
        if (!name) {
            fprintf(stderr, "cfabric: invalid Mach-O import\n");
            return false;
        }
        if (!strcmp(name, "__tlv_bootstrap")) continue; /* bound at descriptors */
        mx_add_bind(&bind, 2u - seg_bias, gi * 8u, name, 0, mx_weak_import(obj, gots[gi].key));
    }
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc &&
                sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (r.r_type != ARM64_RELOC_UNSIGNED || !r.r_extern) continue;
            uint32_t key = r.r_symbolnum;
            if (key >= obj->symbol_count) continue;
            uint32_t site = (uint32_t)r.r_address;
            uint64_t rel = site + (si == M_TLV ? tv_off_rel : si == M_TLS ? td_off_rel : 0);
            if (mx_sym_import(obj, key)) {
                if (si != M_DATA && si != M_TLV && si != M_TLS) {
                    fprintf(stderr, "cfabric: cannot bind an undefined pointer in a read-only section\n");
                    return false;
                }
                if (site > sec->header.size || sec->header.size - site < 8)
                    cf_die(0, "Mach-O pointer outside section");
                int64_t field;
                memcpy(&field, sec->contents + site, sizeof(field));
                mx_add_bind(&bind, 3u - seg_bias, (uint32_t)rel, mx_sym_name(obj, key), field,
                            mx_weak_import(obj, key));
            } else if (si == M_DATA || si == M_TLS) {
                mx_add_rebase(&rebase, 3u - seg_bias, (uint32_t)rel);
            } else if (si == M_TLV) {
                /* The descriptor's third word is converted to a TLS-template
                 * offset when relocations are applied. */
            } else {
                fprintf(stderr, "cfabric: absolute pointer relocation in section %u is not supported\n", si);
                return false;
            }
        }
    }
    mx_u8(&rebase, 0);
    mx_u8(&bind, 0);

    /* Dead-strip exported symbols for --gc-functions directly from the
     * object's own relocation graph (main plus explicit roots are live). */
    bool gc = !dylib && (g_cf.cli_flags & CLI_GC_FUNCTIONS) != 0;
    bool *live = NULL;
    if (gc) {
        live = calloc(syms ? syms : 1, sizeof(*live));
        uint32_t *queue = malloc((syms ? syms : 1) * sizeof(*queue));
        if (!live || !queue) cf_die(0, "out of memory");
        uint32_t head = 0, tail = 0;
        #define MX_MARK(id) do { \
            if ((id) >= 0 && (uint32_t)(id) < syms && obj->symbols[(id)].n_sect && !live[(id)]) { \
                live[(id)] = true; \
                queue[tail++] = (uint32_t)(id); \
            } \
        } while (0)
        MX_MARK(main_id);
        for (uint32_t ri = 0; ; ri++) {
            const char *root = cf_function_gc_root(ri);
            if (!root) break;
            char base[CF_IDENT_SIZE + 2];
            snprintf(base, sizeof(base), "_%s", root);
            int id = mx_find_sym(obj, base, true);
            if (id < 0) id = mx_find_sym(obj, root, true);
            MX_MARK(id);
        }
        while (head < tail) {
            uint32_t id = queue[head++];
            const struct nlist_64 *sym = &obj->symbols[id];
            if (!sym->n_sect) continue;
            unsigned sect = sym->n_sect - 1;
            uint64_t start = sym->n_value;
            uint64_t end = obj->sections[sect].header.size;
            for (uint32_t j = 0; j < syms; j++) {
                const struct nlist_64 *other = &obj->symbols[j];
                if (other->n_sect != sym->n_sect || other->n_value <= start) continue;
                if (mx_internal_label(mx_sym_name(obj, j))) continue;
                if (other->n_value < end) end = other->n_value;
            }
            MachSection *sec = &obj->sections[sect];
            for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
                struct relocation_info r = sec->relocs[ri];
                if ((uint32_t)r.r_address < start || (uint32_t)r.r_address >= end) continue;
                if (!r.r_extern || r.r_symbolnum >= syms) continue;
                if (!obj->symbols[r.r_symbolnum].n_sect) continue;
                int owner = mx_owner(obj, obj->symbols[r.r_symbolnum].n_sect,
                                     obj->symbols[r.r_symbolnum].n_value);
                MX_MARK(owner);
            }
        }
        #undef MX_MARK
        free(queue);
    }

    /* Symbol table: local TLS symbols, external definitions, then imports.
     * dyld associates __thread_vars descriptors with their __thread_data
     * template through these local symbols. */
    uint32_t nlocal = 0, nextdef = 0;
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect) continue;
        bool tls_sym = sym->n_sect == M_TLV + 1 || sym->n_sect == M_TLS + 1;
        if (tls_sym && !(sym->n_type & N_EXT)) nlocal++;
        if ((sym->n_type & N_EXT) && (!live || live[i])) nextdef++;
    }
    uint32_t nundef = ngot;
    uint32_t nsyms = nlocal + nextdef + nundef;
    MexBuf nlist = {0}, strtab = {0};
    mx_u8(&strtab, 0);
    uint32_t *undef_idx = malloc((ngot ? ngot : 1) * sizeof(*undef_idx));
    if (!undef_idx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || (sym->n_type & N_EXT)) continue;
        if (sym->n_sect != M_TLV + 1 && sym->n_sect != M_TLS + 1) continue;
        const char *name = mx_sym_name(obj, i);
        uint32_t strx = (uint32_t)strtab.len;
        mx_put_cstr(&strtab, name);
        uint64_t value = mx_sym_value(obj, i, sec_addr);
        mx_u32(&nlist, strx);
        mx_u8(&nlist, (uint8_t)(sym->n_type | N_SECT));
        mx_u8(&nlist, mx_final_sect(sym->n_sect));
        mx_bytes(&nlist, "\0\0", 2);
        mx_u64(&nlist, value);
    }
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || !(sym->n_type & N_EXT)) continue;
        if (live && !live[i]) continue;
        const char *name = mx_sym_name(obj, i);
        uint32_t strx = (uint32_t)strtab.len;
        mx_put_cstr(&strtab, name);
        uint64_t value = mx_sym_value(obj, i, sec_addr);
        mx_u32(&nlist, strx);
        mx_u8(&nlist, (uint8_t)((sym->n_type & (N_EXT | N_PEXT)) | N_SECT));
        mx_u8(&nlist, mx_final_sect(sym->n_sect));
        uint16_t desc = sym->n_desc & (N_WEAK_DEF | N_WEAK_REF);
        uint8_t d[2] = {(uint8_t)desc, (uint8_t)(desc >> 8)};
        mx_bytes(&nlist, d, 2);
        mx_u64(&nlist, value);
    }
    bool binds_weak = false;
    for (uint32_t gi = 0; gi < ngot; gi++) {
        const char *name = mx_sym_name(obj, gots[gi].key);
        uint32_t strx = (uint32_t)strtab.len;
        mx_put_cstr(&strtab, name);
        undef_idx[gi] = nlocal + nextdef + gi;
        mx_u32(&nlist, strx);
        mx_u8(&nlist, N_UNDF | N_EXT);
        mx_u8(&nlist, 0);
        bool weak = mx_weak_import(obj, gots[gi].key);
        binds_weak |= weak;
        mx_u8(&nlist, weak ? N_WEAK_REF : 0);
        mx_u8(&nlist, mx_ordinal(name));
        mx_u64(&nlist, 0);
    }
    (void)nundef;

    /* Indirect symbol table: stubs first, then GOT slots. */
    MexBuf indirect = {0};
    for (uint32_t si = 0; si < nstub; si++)
        mx_u32(&indirect, undef_idx[stubs[si]]);
    for (uint32_t gi = 0; gi < ngot; gi++)
        mx_u32(&indirect, undef_idx[gi]);

    MexBuf exports = {0};
    mx_build_export_trie(&exports, obj, sec_addr, live, base);
    uint64_t rebase_off = mx_align(linkedit_off, 8);
    uint64_t bind_off = mx_align(rebase_off + rebase.len, 8);
    uint64_t export_off = mx_align(bind_off + bind.len, 8);
    uint64_t symoff = mx_align(export_off + exports.len, 8);
    uint64_t stroff = symoff + nlist.len;
    uint64_t indirect_off = mx_align(stroff + strtab.len, 8);
    uint64_t sig_off = mx_align(indirect_off + indirect.len, 16);
    MexBuf sig;
    uint64_t sig_size = mx_signature_header(sig_off, text_sec_size, identifier, !dylib, &sig);
    uint64_t linkedit_filesize = sig_off + sig_size - linkedit_off;
    uint64_t file_size = sig_off + sig_size;
    uint64_t data_const_addr = base + dc_off;
    uint64_t debug_addr = emit_debug ? base + debug_off : 0;
    uint64_t linkedit_addr = emit_debug ? base + linkedit_off : data_addr + data_vmsize;
    uint64_t data_vm_end = data_vmsize;

    /* Build load commands. */
    MexBuf cmds = {0};
    if (!dylib) mx_segment_cmd(&cmds, "__PAGEZERO", 0, MX_BASE, 0, 0, 0, 0, 0, 0);
    mx_segment_cmd(&cmds, "__TEXT", base, text_vmsize, 0, text_vmsize, 5, 5, 3, 0);
    mx_section_cmd(&cmds, "__text", "__TEXT", base + text_off, text_sec_size,
                   (uint32_t)text_off, 3, 0x80000400u, 0, 0);
    mx_section_cmd(&cmds, "__stubs", "__TEXT", stubs_addr, stubs_size, (uint32_t)stubs_off,
                   2, 0x80000408u, 0, 12);
    mx_section_cmd(&cmds, "__const", "__TEXT", base + const_off, const_size,
                   (uint32_t)const_off, 4, 0, 0, 0);
    mx_segment_cmd(&cmds, "__DATA_CONST", data_const_addr, dc_vmsize, dc_off, dc_vmsize, 3, 3, 1, 0x10);
    mx_section_cmd(&cmds, "__got", "__DATA_CONST", data_const_addr, got_size,
                   (uint32_t)dc_off, 3, 0x6, nstub, 0);
    if (has_data) {
        mx_segment_cmd(&cmds, "__DATA", data_addr, data_vm_end, data_off, data_filesize, 3, 3,
                       has_tls ? 4 : 2, 0);
        mx_section_cmd(&cmds, "__data", "__DATA", data_addr, data_size, (uint32_t)data_off,
                       3, 0, 0, 0);
        mx_section_cmd(&cmds, "__bss", "__DATA", data_addr + bss_off_rel, bss_size, 0,
                       3, 0x1, 0, 0);
        if (has_tls) {
            uint32_t td_align_log = obj->sections[M_TLS].header.align & 15u;
            if (td_align_log < 2u) td_align_log = 2u;
            mx_section_cmd(&cmds, "__thread_vars", "__DATA", sec_addr[M_TLV], tv_size,
                           (uint32_t)(data_off + tv_off_rel), 3, 0x13, 0, 0);
            mx_section_cmd(&cmds, "__thread_data", "__DATA", sec_addr[M_TLS], td_size,
                           (uint32_t)(data_off + td_off_rel), td_align_log, 0x11, 0, 0);
        }
    }
    if (emit_debug && dbg) {
        mx_segment_cmd(&cmds, "__DWARF", debug_addr, debug_vmsize, debug_off,
                       debug_vmsize, 3, 3, DW_SECTIONS, 0x4);
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            char sect[16];
            snprintf(sect, sizeof(sect), "__%s", cf_dwarf_names[i] + 1);
            mx_section_cmd(&cmds, sect, "__DWARF", debug_addr + debug_rel[i],
                           dbg->section[i].size, (uint32_t)(debug_off + debug_rel[i]),
                           0, 0, 0, 0);
        }
    }
    mx_segment_cmd(&cmds, "__LINKEDIT", linkedit_addr, mx_align(linkedit_filesize, MX_PAGE),
                   linkedit_off, linkedit_filesize, 1, 1, 0, 0);
    mx_u32(&cmds, 0x80000022u); /* LC_DYLD_INFO_ONLY */
    mx_u32(&cmds, 48);
    mx_u32(&cmds, (uint32_t)rebase_off);
    mx_u32(&cmds, (uint32_t)rebase.len);
    mx_u32(&cmds, (uint32_t)bind_off);
    mx_u32(&cmds, (uint32_t)bind.len);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, (uint32_t)export_off);
    mx_u32(&cmds, (uint32_t)exports.len);
    mx_u32(&cmds, 2); /* LC_SYMTAB */
    mx_u32(&cmds, 24);
    mx_u32(&cmds, (uint32_t)symoff);
    mx_u32(&cmds, nsyms);
    mx_u32(&cmds, (uint32_t)stroff);
    mx_u32(&cmds, (uint32_t)strtab.len);
    mx_u32(&cmds, 0xb); /* LC_DYSYMTAB */
    mx_u32(&cmds, 80);
    mx_u32(&cmds, 0); mx_u32(&cmds, nlocal);
    mx_u32(&cmds, nlocal); mx_u32(&cmds, nextdef);
    mx_u32(&cmds, nlocal + nextdef); mx_u32(&cmds, nundef);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, (uint32_t)indirect_off);
    mx_u32(&cmds, nstub + ngot);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    if (dylib) {
        mx_u32(&cmds, 0xd); /* LC_ID_DYLIB */
        mx_u32(&cmds, (uint32_t)id_cmd_size);
        mx_u32(&cmds, 24);
        mx_u32(&cmds, 2);
        mx_u32(&cmds, 0x10000);
        mx_u32(&cmds, 0x10000);
        mx_put_cstr(&cmds, install_name ? install_name : "");
        while (cmds.len & 7) mx_u8(&cmds, 0);
    } else {
        mx_u32(&cmds, 0xe); /* LC_LOAD_DYLINKER */
        mx_u32(&cmds, 32);
        mx_u32(&cmds, 12);
        mx_put_cstr(&cmds, "/usr/lib/dyld");
        while (cmds.len & 7) mx_u8(&cmds, 0);
    }
    mx_u32(&cmds, 0x32); /* LC_BUILD_VERSION */
    mx_u32(&cmds, 24);
    mx_u32(&cmds, 1); /* platform macOS */
    mx_u32(&cmds, 0x000b0000u); /* minos 11.0 */
    mx_u32(&cmds, 0x000b0000u);
    mx_u32(&cmds, 0);
    if (!dylib) {
        mx_u32(&cmds, 0x80000028u); /* LC_MAIN */
        mx_u32(&cmds, 24);
        mx_u64(&cmds, text_off + obj->sections[M_TEXT].header.size);
        mx_u64(&cmds, 0);
    }
    mx_u32(&cmds, 0xc); /* LC_LOAD_DYLIB */
    mx_u32(&cmds, 56);
    mx_u32(&cmds, 24);
    mx_u32(&cmds, 2);
    mx_u32(&cmds, 0x05070000u);
    mx_u32(&cmds, 0x00010000u);
    mx_put_cstr(&cmds, "/usr/lib/libSystem.B.dylib");
    while (cmds.len & 7) mx_u8(&cmds, 0);
    for (unsigned j = 0; j < mx_objc_count(); j++) {
        mx_u32(&cmds, 0xc);
        mx_u32(&cmds, mx_objc_command(j));
        mx_u32(&cmds, 24);
        mx_u32(&cmds, 2);
        mx_u32(&cmds, 0);
        mx_u32(&cmds, 0);
        mx_put_cstr(&cmds, mx_objc_paths[j]);
        while (cmds.len & 7) mx_u8(&cmds, 0);
    }
    if (want_uuid) {
        uint8_t hash[32] = {0};
        cf_sha256(obj->sections[M_TEXT].contents, obj->sections[M_TEXT].header.size, hash);
        if (identifier) {
            size_t n = strlen(identifier);
            for (size_t i = 0; i < n; i++) hash[i & 15] ^= (uint8_t)identifier[i];
        }
        hash[6] = (uint8_t)((hash[6] & 0x0f) | 0x40);
        hash[8] = (uint8_t)((hash[8] & 0x3f) | 0x80);
        mx_u32(&cmds, 0x1b); /* LC_UUID */
        mx_u32(&cmds, 24);
        mx_bytes(&cmds, hash, 16);
    }
    mx_u32(&cmds, 0x1d); /* LC_CODE_SIGNATURE */
    mx_u32(&cmds, 16);
    mx_u32(&cmds, (uint32_t)sig_off);
    mx_u32(&cmds, (uint32_t)sig_size);
    uint64_t expected_cmds = reserved_cmds -
        ((emit_debug && dbg) ? 0u : (72u + DW_SECTIONS * 80u));
    if (!want_uuid && !emit_debug) expected_cmds = cmds_size;
    if (cmds.len != expected_cmds) {
        fprintf(stderr, "cfabric: internal Mach-O load-command size mismatch (%zu != %llu)\n",
                cmds.len, (unsigned long long)expected_cmds);
        return false;
    }

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate Mach-O image");
    /* Header */
    mx_put32(file + 0, 0xfeedfacfu);
    mx_put32(file + 4, 0x0100000cu);
    mx_put32(file + 8, 0);
    mx_put32(file + 12, dylib ? 6u : 2u);
    mx_put32(file + 16, (dylib ? 10u : 12u) + mx_objc_count() + (has_data ? 1u : 0u) +
                         (want_uuid ? 1u : 0u) +
                         ((emit_debug && dbg) ? 1u : 0u));
    mx_put32(file + 20, (uint32_t)cmds.len);
    mx_put32(file + 24, (dylib ? 0x00100085u : 0x00200085u) |
                         (binds_weak ? 0x00010000u : 0u) | /* MH_BINDS_TO_WEAK */
                         (has_tls ? 0x00800000u : 0u)); /* MH_HAS_TLV_DESCRIPTORS */
    mx_put32(file + 28, 0);
    memcpy(file + 32, cmds.p, cmds.len);
    memcpy(file + text_off, obj->sections[M_TEXT].contents, obj->sections[M_TEXT].header.size);
    if (const_size) memcpy(file + const_off, obj->sections[M_CONST].contents, (size_t)const_size);
    if (data_size) memcpy(file + data_off, obj->sections[M_DATA].contents, (size_t)data_size);
    if (tv_size && obj->sections[M_TLV].contents)
        memcpy(file + data_off + tv_off_rel, obj->sections[M_TLV].contents, (size_t)tv_size);
    if (td_size && obj->sections[M_TLS].contents)
        memcpy(file + data_off + td_off_rel, obj->sections[M_TLS].contents, (size_t)td_size);
    if (rebase.len) memcpy(file + rebase_off, rebase.p, rebase.len);
    if (bind.len) memcpy(file + bind_off, bind.p, bind.len);
    if (exports.len) memcpy(file + export_off, exports.p, exports.len);
    memcpy(file + symoff, nlist.p, nlist.len);
    memcpy(file + stroff, strtab.p, strtab.len);
    memcpy(file + indirect_off, indirect.p, indirect.len);

    /* Entry stub at the end of __text (executables only). */
    if (!dylib) {
        uint8_t *entry = file + text_off + obj->sections[M_TEXT].header.size;
        uint32_t insns[9];
        unsigned ninsn = 0;
        insns[ninsn++] = 0xD10083FFu; /* sub sp, sp, #32 */
        insns[ninsn++] = 0xA90007E0u; /* stp x0, x1, [sp] */
        insns[ninsn++] = 0xF9000BE2u; /* str x2, [sp, #16] */
        unsigned init_pos = 0;
        if (has_init) { init_pos = ninsn++; insns[init_pos] = 0x94000000u; }
        insns[ninsn++] = 0xA94007E0u; /* ldp x0, x1, [sp] */
        insns[ninsn++] = 0xF9400BE2u; /* ldr x2, [sp, #16] */
        insns[ninsn++] = 0x910083FFu; /* add sp, sp, #32 */
        unsigned main_pos = ninsn++;
        insns[main_pos] = 0x94000000u;
        unsigned exit_pos = ninsn++;
        insns[exit_pos] = 0x94000000u;
        uint64_t entry_va = sec_addr[M_TEXT] + obj->sections[M_TEXT].header.size;
        for (unsigned i = 0; i < ninsn; i++) mx_put32(entry + i * 4, insns[i]);
        if (has_init) {
            uint64_t init_va = sec_addr[M_TEXT] + g_cf.cores[g_cf.init_core_id].jit_offset;
            mx_patch_bl(entry + init_pos * 4, (int64_t)init_va - (int64_t)(entry_va + init_pos * 4));
        }
        uint64_t main_va = mx_sym_value(obj, (uint32_t)main_id, sec_addr);
        mx_patch_bl(entry + main_pos * 4, (int64_t)main_va - (int64_t)(entry_va + main_pos * 4));
        uint64_t exit_va = stubs_addr + (uint64_t)exit_stub * 12u;
        mx_patch_bl(entry + exit_pos * 4, (int64_t)exit_va - (int64_t)(entry_va + exit_pos * 4));
    }

    /* Import stubs: adrp x16, page(got); ldr x16, [x16, #off]; br x16. */
    for (uint32_t si = 0; si < nstub; si++) {
        uint32_t gi = stubs[si];
        uint64_t slot = got_addr + (uint64_t)gi * 8u;
        uint64_t stub_va = stubs_addr + (uint64_t)si * 12u;
        uint8_t *p = file + stubs_off + (uint64_t)si * 12u;
        uint32_t adrp = 0x90000000u | 16u;
        mx_put32(p, adrp);
        uint32_t ldr = 0xF9400210u | (uint32_t)(((slot & 0xfffu) >> 3) << 10);
        mx_put32(p + 4, ldr);
        mx_put32(p + 8, 0xD61F0200u);
        (void)stub_va;
        /* adrp immediate */
        uint64_t delta = (slot & ~0xfffULL) - ((stub_va) & ~0xfffULL);
        mx_patch_adrp(p, delta);
        (void)adrp;
    }

    /* TLV descriptors: keep __tlv_bootstrap as a dyld bind, and replace the
     * initial-value pointer with its offset in the TLS template. */
    if (has_tls) {
        MachSection *sec = &obj->sections[M_TLV];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (r.r_type != ARM64_RELOC_UNSIGNED || !r.r_extern) continue;
            uint32_t key = r.r_symbolnum;
            if (key >= obj->symbol_count) return false;
            if (mx_sym_import(obj, key)) continue; /* dyld bind at word 0 */
            if (obj->symbols[key].n_sect != M_TLS + 1) {
                fprintf(stderr, "cfabric: unsupported TLS descriptor initializer symbol '%s'\n",
                        mx_sym_name(obj, key));
                return false;
            }
            uint64_t init = mx_sym_value(obj, key, sec_addr);
            uint64_t off = init - sec_addr[M_TLS];
            mx_put64(file + data_off + tv_off_rel + (uint32_t)r.r_address, off);
        }
    }

    /* Apply relocations in each data section. */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        if (si == M_BSS) continue;
        uint64_t file_base = si == M_TEXT ? text_off :
                             si == M_CONST ? const_off :
                             si == M_DATA ? data_off :
                             si == M_TLS ? data_off + td_off_rel : 0;
        if (si == M_TLV || !file_base) continue;
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            int64_t addend = 0;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) {
                addend = (int32_t)((uint32_t)sec->relocs[ri + 1].r_symbolnum << 8) >> 8;
                ri++;
            }
            uint32_t addr = (uint32_t)r.r_address;
            uint8_t *loc = file + file_base + addr;
            uint64_t P = sec_addr[si] + addr;
            bool have_sym = r.r_extern != 0;
            uint32_t key = have_sym ? r.r_symbolnum : 0;
            bool imp = have_sym && mx_sym_import(obj, key);
            uint64_t S = 0;
            if (have_sym && !imp) {
                S = mx_sym_value(obj, key, sec_addr);
            } else if (!have_sym) {
                if (r.r_symbolnum == 0 || r.r_symbolnum > M_SECTION_COUNT) {
                    fprintf(stderr, "cfabric: bad local Mach-O relocation\n");
                    return false;
                }
                S = sec_addr[r.r_symbolnum - 1];
            }
            switch (r.r_type) {
            case ARM64_RELOC_UNSIGNED: {
                uint64_t field = 0;
                if (!imp) memcpy(&field, loc, 8);
                uint64_t val = imp ? 0 : S + field + (uint64_t)addend;
                mx_put64(loc, val);
                break;
            }
            case ARM64_RELOC_BRANCH26: {
                uint64_t target;
                if (imp) {
                    int32_t gi = got_map[key];
                    if (gi < 0) {
                        fprintf(stderr, "cfabric: missing Mach-O GOT entry\n");
                        return false;
                    }
                    uint32_t si2 = gots[gi].stub;
                    if (si2 == UINT32_MAX) {
                        fprintf(stderr, "cfabric: missing Mach-O import stub\n");
                        return false;
                    }
                    target = stubs_addr + (uint64_t)si2 * 12u;
                } else {
                    target = S + (uint64_t)addend;
                }
                int64_t delta = (int64_t)target - (int64_t)P;
                uint32_t insn;
                memcpy(&insn, loc, 4);
                insn = (insn & 0xfc000000u) | mx_branch26(delta);
                memcpy(loc, &insn, 4);
                break;
            }
            case ARM64_RELOC_PAGE21:
            case ARM64_RELOC_GOT_LOAD_PAGE21: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGE21) {
                    if (imp) {
                        int32_t gi = got_map[key];
                        if (gi < 0) {
                            fprintf(stderr, "cfabric: missing Mach-O GOT entry\n");
                            return false;
                        }
                        target = got_addr + (uint64_t)gi * 8u;
                    } else {
                        target = S + (uint64_t)addend;
                        /* Turn the GOT load into a direct ADRP+ADD pair. */
                        uint32_t ldr;
                        memcpy(&ldr, loc + 4, 4);
                        uint32_t rd = ldr & 31u;
                        uint32_t add = 0x91000000u | (rd << 5) | rd;
                        memcpy(loc + 4, &add, 4);
                    }
                } else {
                    target = S + (uint64_t)addend;
                }
                mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                break;
            }
            case ARM64_RELOC_PAGEOFF12:
            case ARM64_RELOC_GOT_LOAD_PAGEOFF12: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12) {
                    if (imp) {
                        int32_t gi = got_map[key];
                        if (gi < 0) {
                            fprintf(stderr, "cfabric: missing Mach-O GOT entry\n");
                            return false;
                        }
                        target = got_addr + (uint64_t)gi * 8u;
                    } else {
                        target = S + (uint64_t)addend;
                    }
                } else {
                    target = S + (uint64_t)addend;
                }
                mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            case ARM64_RELOC_TLVP_LOAD_PAGE21: {
                if (imp) {
                    fprintf(stderr, "cfabric: external Mach-O TLS variable '%s' is not supported\n",
                            mx_sym_name(obj, key));
                    return false;
                }
                uint64_t target = S + (uint64_t)addend;
                mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                break;
            }
            case ARM64_RELOC_TLVP_LOAD_PAGEOFF12: {
                if (imp) {
                    fprintf(stderr, "cfabric: external Mach-O TLS variable '%s' is not supported\n",
                            mx_sym_name(obj, key));
                    return false;
                }
                uint64_t target = S + (uint64_t)addend;
                uint32_t insn;
                memcpy(&insn, loc, 4);
                uint32_t rd = insn & 31u;
                uint32_t add = 0x91000000u | (rd << 5) | rd;
                memcpy(loc, &add, 4);
                mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            default:
                fprintf(stderr, "cfabric: unsupported ARM64 Mach-O relocation type %u\n", r.r_type);
                return false;
            }
        }
    }

    if (emit_debug && dbg) {
        cf_dwarf_add_text_base(dbg, sec_addr[M_TEXT]);
        uint64_t off = debug_off;
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            if (dbg->section[i].size)
                memcpy(file + off, dbg->section[i].bytes, dbg->section[i].size);
            off += dbg->section[i].size;
        }
    }

    /* The CodeDirectory is already laid out. Fill its page hashes directly
     * in the finished image, immediately after the terminated identifier. */
    memcpy(file + sig_off, sig.p, sig.len);
    free(sig.p);
    mx_sign_pages(file, sig_off, file + sig_off + sig.len);

    /* A staged executable already has a descriptor and a contiguous image. */
    int fd = -1;
    bool ok = false;
    if (stage) {
        fd = mkstemp(stage);
        if (fd >= 0) {
            size_t done = 0;
            while (done < file_size) {
                ssize_t n = write(fd, file + done, (size_t)file_size - done);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                done += (size_t)n;
            }
            ok = done == file_size && fchmod(fd, 0755) == 0;
            if (close(fd) != 0) ok = false;
        }
    } else {
        FILE *out = fopen(path, "wb");
        if (out) {
            ok = fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size;
            if (fclose(out) != 0) ok = false;
        }
    }
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s': %s\n", path, strerror(errno));
        if (fd >= 0) unlink(stage);
    }
    free(file);
    free(cmds.p);
    free(nlist.p);
    free(strtab.p);
    free(indirect.p);
    free(rebase.p);
    free(bind.p);
    free(exports.p);
    free(undef_idx);
    free(stubs);
    free(gots);
    free(got_map);
    free(live);
    return ok;
}

static bool macho_link_with_debug(MachObject *obj, const char *path, const char *identifier,
                                  bool dylib, const char *install_name, CfDwarf *dbg) {
    const char *dpath = cf_debug_file_path();
    if (dbg && dpath && *dpath) {
        return macho_link_image(obj, path, identifier, dylib, install_name, NULL, false, true, NULL) &&
               macho_link_image(obj, dpath, identifier, dylib, install_name, dbg, true, true, NULL);
    }
    return macho_link_image(obj, path, identifier, dylib, install_name,
                            dbg, dbg != NULL, dbg != NULL, NULL);
}

static bool macho_write_image(MachObject *obj, const char *path, const char *identifier,
                              bool dylib, const char *install_name) {
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    if (debug) cf_dwarf_build(&dbg, 0);
    bool ok = macho_link_with_debug(obj, path, identifier, dylib, install_name,
                                    debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    return ok;
}

bool cf_arm64_stage_macho_executable(const char *path, const char *identifier, char *stage) {
    MachObject obj;
    bool ok = macho_build_object(&obj) &&
              macho_link_image(&obj, path, identifier, false, NULL, NULL, false, false, stage);
    macho_free_object(&obj);
    return ok;
}

bool cf_arm64_write_macho_executable(const char *path, const char *identifier) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return false;
    }
    bool ok = macho_write_image(&obj, path, identifier, false, NULL);
    macho_free_object(&obj);
    return ok;
}

bool cf_arm64_write_macho_dylib(const char *path, const char *identifier,
                                const char *install_name) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return false;
    }
    bool ok = macho_write_image(&obj, path, identifier, true, install_name);
    macho_free_object(&obj);
    return ok;
}

/* --- Multi-TU Mach-O linking --------------------------------------------- *
 * Each C translation unit is compiled with the hosted-object pipeline and its
 * MachObject is merged into one aggregate object: sections concatenated with
 * alignment, external symbols unified, undefined references bound to the
 * defining TU, and relocations rebased to the merged section offsets.  The
 * existing image writer then produces the final executable or dylib. */

static void mx_merge_init(MachObject *obj) {
    memset(obj, 0, sizeof(*obj));
    obj->sections[M_TEXT].header = (struct section_64){ .sectname = "__text", .segname = "__TEXT",
        .align = 3, .flags = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS };
    obj->sections[M_CONST].header = (struct section_64){ .sectname = "__const", .segname = "__TEXT",
        .align = 4 };
    obj->sections[M_DATA].header = (struct section_64){ .sectname = "__data", .segname = "__DATA" };
    if (arm64_elf_tls_target()) {
        obj->sections[M_TLS].header = (struct section_64){ .sectname = "__tdata", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_REGULAR };
        obj->sections[M_TLV].header = (struct section_64){ .sectname = "__tbss", .segname = "__DATA",
            .flags = S_ZEROFILL };
    } else {
        obj->sections[M_TLV].header = (struct section_64){ .sectname = "__thread_vars", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_VARIABLES };
        obj->sections[M_TLS].header = (struct section_64){ .sectname = "__thread_data", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_REGULAR };
    }
    obj->sections[M_BSS].header = (struct section_64){ .sectname = "__bss", .segname = "__DATA",
        .flags = S_ZEROFILL };
    obj->strings = malloc(1);
    if (!obj->strings) cf_die(0, "out of memory");
    obj->strings[0] = 0;
    obj->strings_size = 1;
    obj->strings_cap = 1;
}

static void mx_merge_free(MachObject *obj) {
    for (unsigned i = 0; i < M_SECTION_COUNT; i++) {
        free(obj->sections[i].contents);
        free(obj->sections[i].relocs);
    }
    free(obj->symbols);
    free(obj->strings);
    memset(obj, 0, sizeof(*obj));
}

static uint32_t mx_merge_name(MachObject *obj, const char *name) {
    uint32_t off = obj->strings_size;
    size_t n = strlen(name) + 1;
    obj->strings = object_reserve(obj->strings, &obj->strings_cap, off + n, 1);
    memcpy(obj->strings + off, name, n);
    obj->strings_size += (uint32_t)n;
    return off;
}

static const char *mx_merge_sym_name(const MachObject *obj, uint32_t id) {
    if (id >= obj->symbol_count) return "";
    return obj->strings + obj->symbols[id].n_un.n_strx;
}

static int mx_merge_find(const MachObject *obj, const char *name, bool defined) {
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        if ((obj->symbols[i].n_sect != 0) != defined) continue;
        if (!strcmp(mx_merge_sym_name(obj, i), name)) return (int)i;
    }
    return -1;
}

static uint32_t mx_merge_add_sym(MachObject *obj, const char *name) {
    uint32_t id = obj->symbol_count++;
    struct nlist_64 *grown = realloc(obj->symbols, (size_t)obj->symbol_count * sizeof(*grown));
    if (!grown) cf_die(0, "out of memory");
    obj->symbols = grown;
    memset(&obj->symbols[id], 0, sizeof(obj->symbols[id]));
    obj->symbols[id].n_un.n_strx = mx_merge_name(obj, name);
    return id;
}

static void mx_merge_resize(MachObject *obj, unsigned si, uint32_t new_size) {
    MachSection *sec = &obj->sections[si];
    uint32_t old = (uint32_t)sec->header.size;
    if (new_size > old && sec->header.flags != S_ZEROFILL) {
        sec->contents = object_reserve(sec->contents, &sec->contents_cap, new_size, 1);
        memset(sec->contents + old, 0, new_size - old);
    }
    sec->header.size = new_size;
}

static bool mx_merge_append(MachObject *acc, const MachObject *tu, uint32_t *out_text_base) {
    uint32_t base[M_SECTION_COUNT] = {0};
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        uint32_t align = 1u << (tu->sections[si].header.align & 15u);
        uint32_t cur = (uint32_t)acc->sections[si].header.size;
        base[si] = (cur + align - 1u) & ~(align - 1u);
        if (tu->sections[si].header.align > acc->sections[si].header.align)
            acc->sections[si].header.align = tu->sections[si].header.align;
    }
    if (out_text_base) *out_text_base = base[M_TEXT];
    bool elf_tls = arm64_elf_tls_target();
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        uint32_t sz = (uint32_t)tu->sections[si].header.size;
        mx_merge_resize(acc, si, base[si] + sz);
        bool copy = elf_tls ? (si != M_BSS && si != M_TLV) : (si != M_BSS);
        if (sz && copy && tu->sections[si].contents)
            memcpy(acc->sections[si].contents + base[si], tu->sections[si].contents, sz);
    }
    uint32_t *sym_map = calloc(tu->symbol_count ? tu->symbol_count : 1, sizeof(*sym_map));
    if (!sym_map) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < tu->symbol_count; i++) {
        const struct nlist_64 *sym = &tu->symbols[i];
        const char *name = tu->strings + sym->n_un.n_strx;
        if (sym->n_sect) {
            bool ext = (sym->n_type & N_EXT) != 0;
            int existing = ext ? mx_merge_find(acc, name, true) : -1;
            if (existing >= 0 && (sym->n_desc & N_WEAK_DEF)) {
                sym_map[i] = (uint32_t)existing;
                continue;
            }
            if (existing >= 0 && !(acc->symbols[existing].n_desc & N_WEAK_DEF)) {
                fprintf(stderr, "cfabric: duplicate symbol '%s' across objects\n", name);
                free(sym_map);
                return false;
            }
            /* A definition arriving after an earlier object's undefined
             * reference reuses that symbol entry so already-recorded
             * relocations become bound to this definition. */
            int pending = existing >= 0 ? existing :
                          ext ? mx_merge_find(acc, name, false) : -1;
            uint32_t id;
            if (pending >= 0) {
                id = (uint32_t)pending;
            } else {
                id = mx_merge_add_sym(acc, name);
            }
            struct nlist_64 *dst = &acc->symbols[id];
            dst->n_type = (uint8_t)((sym->n_type & (N_EXT | N_PEXT)) | N_SECT);
            dst->n_sect = sym->n_sect;
            dst->n_desc = sym->n_desc;
            dst->n_value = base[sym->n_sect - 1] + sym->n_value;
            sym_map[i] = id;
        } else {
            int id = mx_merge_find(acc, name, true);
            if (id < 0) id = mx_merge_find(acc, name, false);
            if (id < 0) {
                id = (int)mx_merge_add_sym(acc, name);
                acc->symbols[id].n_type = N_UNDF | N_EXT;
                acc->symbols[id].n_desc = sym->n_desc & N_WEAK_REF;
            } else if (!acc->symbols[id].n_sect && !(sym->n_desc & N_WEAK_REF)) {
                acc->symbols[id].n_desc &= ~N_WEAK_REF;
            }
            sym_map[i] = (uint32_t)id;
        }
    }
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        const MachSection *src = &tu->sections[si];
        MachSection *dst = &acc->sections[si];
        for (uint32_t ri = 0; ri < src->header.nreloc; ri++) {
            struct relocation_info r = src->relocs[ri];
            r.r_address = (int32_t)(base[si] + (uint32_t)r.r_address);
            if (r.r_type != ARM64_RELOC_ADDEND && r.r_extern &&
                (uint32_t)r.r_symbolnum < tu->symbol_count)
                r.r_symbolnum = sym_map[r.r_symbolnum];
            uint32_t at = dst->header.nreloc++;
            dst->relocs = object_reserve(dst->relocs, &dst->reloc_cap,
                                         at + 1, sizeof(*dst->relocs));
            dst->relocs[at] = r;
        }
    }
    free(sym_map);
    return true;
}

/* --- Read a CFabric-generated AArch64 ELF relocatable object ----------- */
static uint16_t mxrd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t mxrd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t mxrd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static const char *mx_obj_shname(const uint8_t *file, uint64_t shoff, uint16_t shentsize,
                                 uint32_t idx, uint32_t shstr_off, uint64_t shstr_size) {
    const uint8_t *sh = file + shoff + (uint64_t)idx * shentsize;
    uint32_t name = mxrd32(sh + 0);
    if (name >= shstr_size) return "";
    return (const char *)(file + shstr_off + name);
}

static void mx_merge_addend_reloc(MachSection *section, uint32_t offset, uint32_t symbol,
                                  unsigned type, unsigned length, bool pcrel, int64_t addend) {
    uint32_t i = section->header.nreloc++;
    section->relocs = object_reserve(section->relocs, &section->reloc_cap, i + 1,
                                     sizeof(*section->relocs));
    section->relocs[i] = (struct relocation_info){
        .r_address = offset, .r_symbolnum = symbol, .r_pcrel = pcrel,
        .r_length = length, .r_extern = true, .r_type = type,
    };
    if (addend && type != ARM64_RELOC_UNSIGNED) {
        if (addend < -(1 << 23) || addend >= (1 << 23)) {
            fprintf(stderr, "cfabric: AArch64 object relocation addend out of range\n");
        }
        uint32_t j = section->header.nreloc++;
        section->relocs = object_reserve(section->relocs, &section->reloc_cap, j + 1,
                                         sizeof(*section->relocs));
        section->relocs[j] = (struct relocation_info){
            .r_address = offset, .r_symbolnum = (uint32_t)addend & 0xffffffu,
            .r_pcrel = false, .r_length = 2, .r_extern = false,
            .r_type = ARM64_RELOC_ADDEND,
        };
    }
}

static bool elf_arm64_load_object(const char *path, MachObject *tu) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cfabric: cannot open '%s'\n", path); return false; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long lsize = ftell(f);
    if (lsize < 64 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    size_t fsize = (size_t)lsize;
    uint8_t *file = malloc(fsize);
    if (!file || fread(file, 1, fsize, f) != fsize) { fclose(f); free(file); return false; }
    fclose(f);
    if (memcmp(file, "\x7f""ELF", 4) != 0 || file[4] != 2 || file[5] != 1 ||
        mxrd16(file + 16) != 1 || mxrd16(file + 18) != 183) {
        fprintf(stderr, "cfabric: '%s' is not an AArch64 ELF relocatable object\n", path);
        free(file); return false;
    }
    uint64_t shoff = mxrd64(file + 40);
    uint16_t shentsize = mxrd16(file + 58), shnum = mxrd16(file + 60), shstrndx = mxrd16(file + 62);
    if (!shoff || shentsize < 64 || shstrndx >= shnum ||
        shoff + (uint64_t)shnum * shentsize > fsize) {
        fprintf(stderr, "cfabric: malformed ELF object '%s'\n", path);
        free(file); return false;
    }
    const uint8_t *shstr = file + shoff + (uint64_t)shstrndx * shentsize;
    uint32_t shstr_off = (uint32_t)mxrd64(shstr + 24);
    uint64_t shstr_size = mxrd64(shstr + 32);
    if ((uint64_t)shstr_off + shstr_size > fsize) {
        fprintf(stderr, "cfabric: malformed ELF object string table '%s'\n", path);
        free(file); return false;
    }
    int sym_sec = -1, str_sec = -1;
    int *sec_mach = malloc(shnum * sizeof(*sec_mach));
    uint32_t *sec_base = calloc(shnum, sizeof(*sec_base));
    if (!sec_mach || !sec_base) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < shnum; i++) sec_mach[i] = -1;
    #define MX_SH(i_) (file + shoff + (uint64_t)(i_) * shentsize)
    mx_merge_init(tu);
    for (uint32_t i = 0; i < shnum; i++) {
        uint32_t type = mxrd32(MX_SH(i) + 4);
        uint64_t flags = mxrd64(MX_SH(i) + 8);
        const char *name = mx_obj_shname(file, shoff, shentsize, i, shstr_off, shstr_size);
        if (!strcmp(name, ".symtab")) sym_sec = (int)i;
        else if (!strcmp(name, ".strtab")) str_sec = (int)i;
        int kind = cf_object_section_class(name, type, flags);
        if (kind == CF_OSEC_SKIP) continue;
        bool is_tbss = kind == CF_OSEC_TLS && type == 8u;
        unsigned ms = kind == CF_OSEC_TEXT ? M_TEXT :
                      kind == CF_OSEC_RO ? M_CONST :
                      kind == CF_OSEC_TLS ? (is_tbss ? M_TLV : M_TLS) :
                      kind == CF_OSEC_DATA ? M_DATA : M_BSS;
        uint64_t off64 = mxrd64(MX_SH(i) + 24);
        uint64_t size64 = mxrd64(MX_SH(i) + 32);
        uint64_t align = mxrd64(MX_SH(i) + 48);
        if (size64 > UINT32_MAX || off64 + size64 > fsize) {
            fprintf(stderr, "cfabric: truncated ELF object '%s'\n", path);
            free(sec_mach); free(sec_base); free(file); return false;
        }
        if (align > 1) {
            unsigned power = 0;
            while ((1u << power) < align && power < 15) power++;
            if (power > tu->sections[ms].header.align) tu->sections[ms].header.align = power;
        }
        uint32_t ab = 1u << (tu->sections[ms].header.align & 15u);
        uint32_t cur = (uint32_t)tu->sections[ms].header.size;
        uint32_t at = (cur + ab - 1u) & ~(ab - 1u);
        uint32_t size = (uint32_t)size64;
        mx_merge_resize(tu, ms, at + size);
        if (size && kind != CF_OSEC_BSS && !is_tbss)
            memcpy(tu->sections[ms].contents + at, file + (size_t)off64, size);
        sec_mach[i] = (int)ms;
        sec_base[i] = at;
    }
    if (sym_sec < 0 || str_sec < 0) {
        fprintf(stderr, "cfabric: '%s' has no .symtab/.strtab sections\n", path);
        free(sec_mach); free(sec_base); free(file); return false;
    }
    uint32_t sym_off = (uint32_t)mxrd64(MX_SH(sym_sec) + 24);
    uint64_t sym_size64 = mxrd64(MX_SH(sym_sec) + 32);
    uint32_t str_off = (uint32_t)mxrd64(MX_SH(str_sec) + 24);
    uint64_t str_size64 = mxrd64(MX_SH(str_sec) + 32);
    if ((uint64_t)sym_off + sym_size64 > fsize || (uint64_t)str_off + str_size64 > fsize ||
        sym_size64 % 24u || str_size64 > UINT32_MAX) {
        fprintf(stderr, "cfabric: malformed ELF symbol table in '%s'\n", path);
        free(sec_mach); free(sec_base); free(file); return false;
    }
    uint32_t str_size = (uint32_t)str_size64;
    uint32_t sym_count = (uint32_t)(sym_size64 / 24u);
    uint32_t *mach_map = malloc((sym_count ? sym_count : 1) * sizeof(*mach_map));
    if (!mach_map) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < sym_count; i++) {
        mach_map[i] = UINT32_MAX;
        const uint8_t *se = file + sym_off + (uint64_t)i * 24u;
        uint32_t st_name = mxrd32(se + 0);
        uint8_t info = se[4];
        uint8_t other = se[5];
        uint16_t shndx = mxrd16(se + 6);
        uint64_t value = mxrd64(se + 8);
        int bind = info >> 4, type = info & 0xf;
        const char *name = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
        if (i == 0) continue;
        if (shndx == 0) {
            uint32_t id = mx_merge_add_sym(tu, name);
            struct nlist_64 *dst = &tu->symbols[id];
            dst->n_type = N_UNDF | N_EXT;
            dst->n_sect = 0;
            dst->n_value = 0;
            dst->n_desc = (bind == 2) ? N_WEAK_REF : 0;
            mach_map[i] = id;
            continue;
        }
        if (shndx >= shnum || sec_mach[shndx] < 0) {
            /* Symbols in non-alloc sections (debug/notes) are not needed. */
            continue;
        }
        char syn[48];
        const char *symname = name;
        if (type == 3) { /* STT_SECTION: synthesize a local symbol with its base */
            snprintf(syn, sizeof(syn), ".Lcf_sec_%u", i);
            symname = syn;
            bind = 0;
        }
        uint32_t id = mx_merge_add_sym(tu, symname);
        struct nlist_64 *dst = &tu->symbols[id];
        dst->n_type = (uint8_t)(N_SECT | ((bind == 1 || bind == 2) ? N_EXT : 0));
        if ((bind == 1 || bind == 2) && (other == 2 || other == 1)) dst->n_type |= N_PEXT;
        dst->n_sect = (uint8_t)(sec_mach[shndx] + 1);
        dst->n_value = sec_base[shndx] + value;
        dst->n_desc = (bind == 2) ? N_WEAK_DEF : 0;
        mach_map[i] = id;
    }
    /* Every RELA section whose target was accepted. */
    for (uint32_t rs = 0; rs < shnum; rs++) {
        if (mxrd32(MX_SH(rs) + 4) != 4u) continue;
        uint32_t tgt = mxrd32(MX_SH(rs) + 44);
        if (tgt >= shnum || sec_mach[tgt] < 0) continue;
        uint32_t roff = (uint32_t)mxrd64(MX_SH(rs) + 24);
        uint64_t rsize64 = mxrd64(MX_SH(rs) + 32);
        if ((uint64_t)roff + rsize64 > fsize || rsize64 > UINT32_MAX) {
            fprintf(stderr, "cfabric: malformed relocation section in '%s'\n", path);
            free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
        }
        uint32_t rsize = (uint32_t)rsize64;
        unsigned ms = (unsigned)sec_mach[tgt];
        MachSection *msec = &tu->sections[ms];
        bool code = ms == M_TEXT;
        for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
            const uint8_t *re = file + roff + off;
            uint64_t r_offset = mxrd64(re + 0);
            uint64_t r_info = mxrd64(re + 8);
            int64_t r_addend = (int64_t)mxrd64(re + 16);
            uint32_t symidx = (uint32_t)(r_info >> 32);
            uint32_t etype = (uint32_t)r_info;
            if (symidx >= sym_count) {
                fprintf(stderr, "cfabric: bad relocation symbol in '%s'\n", path);
                free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
            }
            uint32_t mach_sym = mach_map[symidx];
            bool ext = true;
            if (mach_sym == UINT32_MAX) {
                /* Local symbol with no Mach symbol mapping: synthesize a name. */
                const uint8_t *se = file + sym_off + (uint64_t)symidx * 24u;
                uint16_t shndx = mxrd16(se + 6);
                if (shndx >= shnum || sec_mach[shndx] < 0) continue;
                uint32_t st_name = mxrd32(se + 0);
                uint8_t info = se[4];
                uint64_t value = mxrd64(se + 8);
                char syn[48];
                const char *nm = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
                if (!nm[0] || (info & 0xf) == 3) {
                    snprintf(syn, sizeof(syn), ".Lcf_loc_%u_%u", rs, symidx);
                    nm = syn;
                }
                uint32_t id = mx_merge_add_sym(tu, nm);
                struct nlist_64 *dst = &tu->symbols[id];
                dst->n_type = N_SECT | (((info >> 4) == 1 || (info >> 4) == 2) ? N_EXT : 0);
                dst->n_sect = (uint8_t)(sec_mach[shndx] + 1);
                dst->n_value = sec_base[shndx] + value;
                dst->n_desc = ((info >> 4) == 2) ? N_WEAK_DEF : 0;
                mach_sym = id;
            }
            uint32_t rel_off = sec_base[tgt] + (uint32_t)r_offset;
            if (code) {
                unsigned mtype = 0, length = 2;
                bool pcrel = false;
                switch (etype) {
                case 275: case 311: mtype = ARM64_RELOC_PAGE21; pcrel = true; break;
                case 277: case 278: case 284: case 285: case 286: case 287:
                    mtype = ARM64_RELOC_PAGEOFF12; break;
                case 312: mtype = ARM64_RELOC_GOT_LOAD_PAGEOFF12; break;
                case 541: mtype = CF_ARM64_RELOC_TLSIE_PAGE21; pcrel = true; break;
                case 542: mtype = CF_ARM64_RELOC_TLSIE_PAGEOFF12; break;
                case 513: mtype = CF_ARM64_RELOC_TLSGD_PAGE21; pcrel = true; break;
                case 514: mtype = CF_ARM64_RELOC_TLSGD_PAGEOFF12; break;
                case 562:
                    if (g_cf.target_os == CF_OS_OPENBSD) {
                        fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD ('%s')\n", path);
                        free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                    }
                    mtype = CF_ARM64_RELOC_TLSDESC; pcrel = true; break;
                case 563:
                    if (g_cf.target_os == CF_OS_OPENBSD) {
                        fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD ('%s')\n", path);
                        free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                    }
                    mtype = CF_ARM64_RELOC_TLSDESC; break;
                case 564:
                    if (g_cf.target_os == CF_OS_OPENBSD) {
                        fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD ('%s')\n", path);
                        free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                    }
                    mtype = CF_ARM64_RELOC_TLSDESC; length = 3; break;
                case 569:
                    continue; /* marker on blr x1; descriptor pointer is already in x0 */
                case 282: case 283: mtype = ARM64_RELOC_BRANCH26; pcrel = true; break;
                case 257: mtype = ARM64_RELOC_UNSIGNED; length = 3; break;
                default:
                    fprintf(stderr, "cfabric: unsupported AArch64 relocation type %u in '%s'\n",
                            etype, path);
                    free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                }
                if ((etype == 311 || etype == 312) && (mach_sym >= tu->symbol_count ||
                    tu->symbols[mach_sym].n_sect != 0)) {
                    /* GOT relocations use the GOT_LOAD type when the symbol is
                     * external; local symbols are relaxed by the object writer. */
                }
                if (etype == 311) mtype = ARM64_RELOC_GOT_LOAD_PAGE21;
                if (mtype == ARM64_RELOC_UNSIGNED) {
                    if (rel_off + 8u > msec->header.size) {
                        fprintf(stderr, "cfabric: text relocation out of range in '%s'\n", path);
                        free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                    }
                    uint64_t field = (uint64_t)r_addend;
                    memcpy(msec->contents + rel_off, &field, 8);
                    uint32_t i2 = msec->header.nreloc++;
                    msec->relocs = object_reserve(msec->relocs, &msec->reloc_cap, i2 + 1,
                                                  sizeof(*msec->relocs));
                    msec->relocs[i2] = (struct relocation_info){
                        .r_address = rel_off, .r_symbolnum = mach_sym,
                        .r_pcrel = false, .r_length = 3, .r_extern = true,
                        .r_type = ARM64_RELOC_UNSIGNED,
                    };
                } else {
                    if (rel_off + 4u > msec->header.size) {
                        fprintf(stderr, "cfabric: text relocation out of range in '%s'\n", path);
                        free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                    }
                    mx_merge_addend_reloc(msec, rel_off, mach_sym, mtype, length, pcrel, r_addend);
                }
            } else {
                if (etype != 257u && etype != 258u) {
                    fprintf(stderr, "cfabric: unsupported AArch64 data relocation type %u in '%s'\n",
                            etype, path);
                    free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                }
                unsigned width = etype == 257u ? 8u : 4u;
                if (rel_off + width > msec->header.size) {
                    fprintf(stderr, "cfabric: data relocation out of range in '%s'\n", path);
                    free(mach_map); free(sec_mach); free(sec_base); free(file); return false;
                }
                if (width == 8) {
                    uint64_t field = (uint64_t)r_addend;
                    memcpy(msec->contents + rel_off, &field, 8);
                } else {
                    uint32_t field = (uint32_t)r_addend;
                    memcpy(msec->contents + rel_off, &field, 4);
                }
                uint32_t i2 = msec->header.nreloc++;
                msec->relocs = object_reserve(msec->relocs, &msec->reloc_cap, i2 + 1,
                                              sizeof(*msec->relocs));
                msec->relocs[i2] = (struct relocation_info){
                    .r_address = rel_off, .r_symbolnum = mach_sym,
                    .r_pcrel = false, .r_length = (uint8_t)(width == 8 ? 3 : 2),
                    .r_extern = true, .r_type = ARM64_RELOC_UNSIGNED,
                };
            }
            (void)ext;
        }
    }
    #undef MX_SH
    free(mach_map);
    free(sec_mach);
    free(sec_base);
    free(file);
    return true;
}

static bool elf_arm64_archive_cb(void *ctx, const char *path) {
    MachObject *acc = ctx;
    MachObject tu;
    if (!elf_arm64_load_object(path, &tu)) return false;
    uint32_t tu_text_base = 0;
    bool ok = mx_merge_append(acc, &tu, &tu_text_base);
    mx_merge_free(&tu);
    return ok;
}

static bool cf_link_path_is_cpp(const char *p) {
    static const char *exts[] = {".cc", ".cpp", ".cxx", ".c++", ".cp", ".C"};
    size_t n = strlen(p);
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t m = strlen(exts[i]);
        if (n > m && !strcmp(p + n - m, exts[i])) return true;
    }
    return false;
}
static bool cf_link_path_is_c(const char *p) {
    size_t n = strlen(p);
    return n >= 2 && (!strcmp(p + n - 2, ".c") || !strcmp(p + n - 2, ".i"));
}

static int mx_merge_compile_files(const char *const *paths, int count, MachObject *acc,
                                  CfDwarf *dbg, bool allow_objects) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (allow_objects && n >= 2 && (!strcmp(paths[i] + n - 2, ".o") ||
                                        !strcmp(paths[i] + n - 2, ".a"))) continue;
        if (!cf_link_path_is_c(paths[i]) && !cf_link_path_is_cpp(paths[i]))
            cf_die(0, "self-contained linking supports C sources%s ('%s')",
                   allow_objects ? ", ELF objects or archives" : "", paths[i]);
    }
    mx_merge_init(acc);
    cf_dwarf_init(dbg);
    /* Linking object files without compiling a source TU must not inherit
     * a zero-initialized/stale init core id: that would call text offset 0. */
    g_cf.init_core_id = -1;
    g_cf.main_core_id = -1;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    for (int i = 0; i < count; i++) {
        size_t plen = strlen(paths[i]);
        bool is_obj = allow_objects && plen >= 2 && !strcmp(paths[i] + plen - 2, ".o");
        bool is_arc = allow_objects && plen >= 2 && !strcmp(paths[i] + plen - 2, ".a");
        if (is_arc) {
            if (!cf_object_load_archive(acc, elf_arm64_archive_cb, paths[i])) {
                cf_dwarf_free(dbg);
                mx_merge_free(acc);
                return 1;
            }
            continue;
        }
        if (is_obj) {
            MachObject tu;
            if (!elf_arm64_load_object(paths[i], &tu)) {
                cf_dwarf_free(dbg);
                mx_merge_free(acc);
                return 1;
            }
            uint32_t tu_text_base = 0;
            bool merged = mx_merge_append(acc, &tu, &tu_text_base);
            mx_merge_free(&tu);
            if (!merged) {
                cf_dwarf_free(dbg);
                mx_merge_free(acc);
                return 1;
            }
            continue;
        }
        if (debug) cf_debug_begin(paths[i]);
        const char *source = cf_load_source(paths[i]);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            if (debug) cf_debug_end();
            cf_dwarf_free(dbg);
            mx_merge_free(acc);
            return 1;
        }
        cf_frontend_compile(cf_link_path_is_cpp(paths[i]) ? CF_LANG_CPP : CF_LANG_C, source, paths[i]);
        MachObject tu;
        if (!macho_build_object(&tu)) {
            macho_free_object(&tu);
            if (debug) cf_debug_end();
            cf_dwarf_free(dbg);
            mx_merge_free(acc);
            return 1;
        }
        uint32_t tu_text_base = 0;
        bool merged = mx_merge_append(acc, &tu, &tu_text_base);
        macho_free_object(&tu);
        if (merged && debug) {
            CfDwarf unit;
            cf_dwarf_build(&unit, tu_text_base);
            cf_dwarf_merge(dbg, &unit);
        }
        if (debug) cf_debug_end();
        if (!merged) {
            cf_dwarf_free(dbg);
            mx_merge_free(acc);
            return 1;
        }
    }
    return 0;
}

int cf_arm64_link_files(const char *const *paths, int count, const char *out_path,
                        bool shared) {
    MachObject acc;
    CfDwarf dbg;
    if (mx_merge_compile_files(paths, count, &acc, &dbg, false)) return 1;
    const char *ident = strrchr(out_path, '/');
    ident = ident ? ident + 1 : out_path;
    if (!ident[0]) ident = "a.out";
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    bool ok = macho_link_with_debug(&acc, out_path, ident, shared, out_path,
                                    debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    mx_merge_free(&acc);
    if (ok) chmod(out_path, 0755);
    return ok ? 0 : 1;
}

/* --- AArch64 ELF64 executable writer (Linux and BSD) ----------------------- *
 * Uses the same relocatable object model as the Mach-O writer: the image is a
 * fixed-address ET_EXEC (no PIE relocations needed), with a libc dynamic
 * dependency and GOT slots filled by R_AARCH64_GLOB_DAT relocations.  Linux
 * entry stubs hand main() to __libc_start_main; FreeBSD, NetBSD and OpenBSD
 * replicate their crt1 startup and libc entry helpers directly. */

static void elf_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

static void elf_phdr(uint8_t *p, uint32_t type, uint32_t flags, uint64_t off,
                     uint64_t vaddr, uint64_t filesz, uint64_t memsz, uint64_t align) {
    memset(p, 0, 56);
    mx_put32(p + 0, type);
    mx_put32(p + 4, flags);
    mx_put64(p + 8, off);
    mx_put64(p + 16, vaddr);
    mx_put64(p + 24, vaddr);
    mx_put64(p + 32, filesz);
    mx_put64(p + 40, memsz);
    mx_put64(p + 48, align);
}

/* Small AArch64 instruction emitters for the ELF entry stubs. */
static void elf_a64_mov_imm(uint32_t *w, unsigned *n, unsigned rd, uint64_t val) {
    for (unsigned hw = 0; hw < 4; hw++) {
        uint32_t imm = (uint32_t)((val >> (hw * 16)) & 0xffffu);
        if (hw == 0)
            w[(*n)++] = 0xD2800000u | ((hw & 3u) << 21) | (imm << 5) | (rd & 31u);
        else if (imm)
            w[(*n)++] = 0xF2800000u | ((hw & 3u) << 21) | (imm << 5) | (rd & 31u);
    }
}
static void elf_a64_mov_reg(uint32_t *w, unsigned *n, unsigned rd, unsigned rm) {
    w[(*n)++] = 0xAA0003E0u | ((rm & 31u) << 16) | (rd & 31u);
}
static void elf_a64_add_imm(uint32_t *w, unsigned *n, unsigned rd, unsigned rn, unsigned imm) {
    w[(*n)++] = 0x91000000u | ((imm & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}
static void elf_a64_add_lsl3(uint32_t *w, unsigned *n, unsigned rd, unsigned rn, unsigned rm) {
    w[(*n)++] = 0x8B000000u | ((rm & 31u) << 16) | (3u << 10) |
                ((rn & 31u) << 5) | (rd & 31u);
}
static void elf_a64_ldr_x(uint32_t *w, unsigned *n, unsigned rt, unsigned rn, unsigned off) {
    w[(*n)++] = 0xF9400000u | (((off / 8u) & 0xfffu) << 10) |
                ((rn & 31u) << 5) | (rt & 31u);
}
static void elf_a64_ldr_w(uint32_t *w, unsigned *n, unsigned rt, unsigned rn, unsigned off) {
    w[(*n)++] = 0xB9400000u | (((off / 4u) & 0xfffu) << 10) |
                ((rn & 31u) << 5) | (rt & 31u);
}
static void elf_a64_str_x(uint32_t *w, unsigned *n, unsigned rt, unsigned rn, unsigned off) {
    w[(*n)++] = 0xF9000000u | (((off / 8u) & 0xfffu) << 10) |
                ((rn & 31u) << 5) | (rt & 31u);
}
static unsigned elf_a64_cbz_x(uint32_t *w, unsigned *n, unsigned rt) {
    unsigned at = *n;
    w[(*n)++] = 0xB4000000u | (rt & 31u);
    return at;
}
static void elf_a64_patch_cbz(uint32_t *w, unsigned at, unsigned target) {
    w[at] |= (((target - at) & 0x7ffffu) << 5);
}
static void elf_a64_bl(uint32_t *w, unsigned *n, uint64_t entry_va, uint64_t target) {
    int64_t delta = (int64_t)target - (int64_t)(entry_va + (uint64_t)(*n) * 4u);
    w[(*n)++] = 0x94000000u | ((uint32_t)(delta >> 2) & 0x03ffffffu);
}

static int elf_arm64_write_object(MachObject *obj, const char *path, bool shared,
                                  const char *soname, CfDwarf *dbg) {
    if (obj->sections[M_TLS].header.nreloc || obj->sections[M_TLV].header.nreloc) {
        fprintf(stderr, "cfabric: unsupported relocation in AArch64 ELF TLS template\n");
        return 1;
    }
    uint32_t syms = obj->symbol_count;
    int32_t *sym_import = malloc((syms ? syms : 1) * sizeof(*sym_import));
    if (!sym_import) cf_die(0, "out of memory");
    enum { LOCAL_ATEXIT = -2 };
    int cxa_atexit_idx = -1;
    for (uint32_t i = 0; i < syms; i++) sym_import[i] = -1;
    typedef struct { char name[CF_IDENT_SIZE]; bool stub, tls_ie, tls_gd, tls_desc; uint32_t stub_off; } ElfImport;
    ElfImport *imports = calloc(64, sizeof(*imports));
    uint32_t nimports = 0, imp_cap = 64;
    if (!imports) cf_die(0, "out of memory");

#define ELF_IMPORT(name_, symid_) ({ \
        const char *_nm = (name_); \
        int _idx = -1; \
        for (uint32_t _i = 0; _i < nimports; _i++) \
            if (!strcmp(imports[_i].name, _nm)) { _idx = (int)_i; break; } \
        if (_idx < 0) { \
            if (nimports == imp_cap) { \
                imp_cap *= 2; \
                ElfImport *g = realloc(imports, imp_cap * sizeof(*g)); \
                if (!g) cf_die(0, "out of memory"); \
                imports = g; \
            } \
            _idx = (int)nimports++; \
            memset(&imports[_idx], 0, sizeof(imports[_idx])); \
            snprintf(imports[_idx].name, CF_IDENT_SIZE, "%s", _nm); \
        } \
        if ((uint32_t)(symid_) < syms) sym_import[(symid_)] = _idx; \
        _idx; \
    })
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (!r.r_extern || r.r_symbolnum >= syms) continue;
            uint32_t key = r.r_symbolnum;
            if (obj->symbols[key].n_sect) continue;
            const char *nm = mx_sym_name(obj, key);
            /* glibc supplies atexit in libc_nonshared.a. Resolve calls and
             * address references to the same executable-local wrapper. */
            if (!shared && g_cf.target_os == CF_OS_LINUX && !strcmp(nm, "atexit")) {
                cxa_atexit_idx = ELF_IMPORT("__cxa_atexit", -1);
                imports[cxa_atexit_idx].stub = true;
                sym_import[key] = LOCAL_ATEXIT;
                continue;
            }
            if (si == M_DATA && r.r_type == ARM64_RELOC_UNSIGNED) {
                fprintf(stderr, "cfabric: external data pointer imports are not supported in ELF executables\n");
                free(sym_import); free(imports);
                return 1;
            }
            if (r.r_type == CF_ARM64_RELOC_TLSIE_PAGE21 ||
                r.r_type == CF_ARM64_RELOC_TLSIE_PAGEOFF12) {
                int idx = ELF_IMPORT(nm, key);
                imports[idx].tls_ie = true;
                continue;
            }
            if (r.r_type == CF_ARM64_RELOC_TLSGD_PAGE21 ||
                r.r_type == CF_ARM64_RELOC_TLSGD_PAGEOFF12) {
                int idx = ELF_IMPORT(nm, key);
                imports[idx].tls_gd = true;
                continue;
            }
            if (r.r_type == CF_ARM64_RELOC_TLSDESC) {
                int idx = ELF_IMPORT(nm, key);
                imports[idx].tls_desc = true;
                continue;
            }
            int idx = ELF_IMPORT(nm, key);
            if (r.r_type == ARM64_RELOC_BRANCH26) imports[idx].stub = true;
            else if (r.r_type != ARM64_RELOC_GOT_LOAD_PAGE21 &&
                     r.r_type != ARM64_RELOC_GOT_LOAD_PAGEOFF12) {
                fprintf(stderr, "cfabric: direct reference to undefined ELF symbol '%s'\n", nm);
                free(sym_import); free(imports);
                return 1;
            }
        }
    }
    bool direct_entry = cf_elf_direct_entry();
    bool freebsd_entry = !shared && g_cf.target_os == CF_OS_FREEBSD;
    bool netbsd_entry = !shared && g_cf.target_os == CF_OS_NETBSD;
    bool openbsd_entry = !shared && g_cf.target_os == CF_OS_OPENBSD;
    if (openbsd_entry) {
        for (uint32_t i = 0; i < nimports; i++) {
            if (!imports[i].tls_ie && !imports[i].tls_gd && !imports[i].tls_desc) continue;
            fprintf(stderr, "cfabric: OpenBSD executable cannot import TLS symbol '%s'\n",
                    imports[i].name);
            free(sym_import); free(imports);
            return 1;
        }
    }
    bool bsd_startup = freebsd_entry || netbsd_entry || openbsd_entry;
    int start_idx = -1, exit_idx = -1, atexit_idx = -1;
    if (!shared) {
        if (freebsd_entry) {
            start_idx = ELF_IMPORT("__libc_start1", -1);
            imports[start_idx].stub = true;
        } else if (netbsd_entry) {
            start_idx = ELF_IMPORT("_libc_init", -1);
            imports[start_idx].stub = true;
            exit_idx = ELF_IMPORT("exit", -1);
            imports[exit_idx].stub = true;
            atexit_idx = ELF_IMPORT("atexit", -1);
            imports[atexit_idx].stub = true;
        } else if (openbsd_entry) {
            start_idx = ELF_IMPORT("_csu_finish", -1);
            imports[start_idx].stub = true;
            exit_idx = ELF_IMPORT("exit", -1);
            imports[exit_idx].stub = true;
        } else if (direct_entry) {
            exit_idx = ELF_IMPORT("exit", -1);
            imports[exit_idx].stub = true;
        } else {
            start_idx = ELF_IMPORT("__libc_start_main", -1);
            imports[start_idx].stub = true;
        }
    }
#undef ELF_IMPORT

    /* TLS metadata: ELF .tdata is M_TLS and .tbss is M_TLV. */
    uint32_t tls_tdata_size = (uint32_t)obj->sections[M_TLS].header.size;
    uint32_t tls_tbss_size = (uint32_t)obj->sections[M_TLV].header.size;
    uint32_t tls_align = 1;
    for (unsigned si = M_TLV; si <= M_TLS; si++) {
        uint32_t a = 1u << (obj->sections[si].header.align & 15u);
        if (a > tls_align) tls_align = a;
    }
    uint32_t tls_tbss_base = mx_align(tls_tdata_size, tls_align);
    uint32_t tls_memsz = tls_tbss_base + tls_tbss_size;
    bool has_tls_block = tls_memsz > 0;
    int32_t *tls_slot = malloc((syms ? syms : 1) * sizeof(*tls_slot));
    int32_t *tlsgd_slot = malloc((syms ? syms : 1) * sizeof(*tlsgd_slot));
    int32_t *tlsdesc_slot = malloc((syms ? syms : 1) * sizeof(*tlsdesc_slot));
    uint32_t *tls_extra_keys = calloc(syms ? syms : 1, sizeof(*tls_extra_keys));
    uint32_t *tlsgd_keys = calloc(syms ? syms : 1, sizeof(*tlsgd_keys));
    uint32_t *tlsdesc_keys = calloc(syms ? syms : 1, sizeof(*tlsdesc_keys));
    if (!tls_slot || !tlsgd_slot || !tlsdesc_slot || !tls_extra_keys ||
        !tlsgd_keys || !tlsdesc_keys) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++)
        tls_slot[i] = tlsgd_slot[i] = tlsdesc_slot[i] = -1;
    for (uint32_t key = 0; key < syms; key++)
        if (sym_import[key] >= 0 && imports[sym_import[key]].tls_ie)
            tls_slot[key] = sym_import[key];
    uint32_t ntls_extra = 0, ntlsgd = 0, ntlsdesc = 0;
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (r.r_type == CF_ARM64_RELOC_TLSDESC) {
                if (!r.r_extern || r.r_symbolnum >= syms) continue;
                uint32_t key = r.r_symbolnum;
                if (tlsdesc_slot[key] < 0) {
                    tlsdesc_slot[key] = (int32_t)ntlsdesc;
                    tlsdesc_keys[ntlsdesc++] = key;
                }
                continue;
            }
            if (r.r_type == CF_ARM64_RELOC_TLSGD_PAGE21 ||
                r.r_type == CF_ARM64_RELOC_TLSGD_PAGEOFF12) {
                if (!r.r_extern || r.r_symbolnum >= syms) continue;
                uint32_t key = r.r_symbolnum;
                if (tlsgd_slot[key] < 0) {
                    tlsgd_slot[key] = (int32_t)ntlsgd;
                    tlsgd_keys[ntlsgd++] = key;
                }
                continue;
            }
            if (r.r_type != CF_ARM64_RELOC_TLSIE_PAGE21 &&
                r.r_type != CF_ARM64_RELOC_TLSIE_PAGEOFF12) continue;
            if (!r.r_extern || r.r_symbolnum >= syms) continue;
            uint32_t key = r.r_symbolnum;
            if (!obj->symbols[key].n_sect) continue;
            if (tls_slot[key] < 0) {
                tls_slot[key] = (int32_t)(nimports + ntls_extra);
                tls_extra_keys[ntls_extra++] = key;
            }
        }
    }
    bool has_ie_tls_refs = ntls_extra > 0;
    for (uint32_t i = 0; i < nimports; i++) if (imports[i].tls_ie) has_ie_tls_refs = true;
    uint32_t got_gd_base = mx_align((nimports + ntls_extra) * 8u, 16u);
    uint32_t got_desc_base = mx_align(got_gd_base + ntlsgd * 16u, 16u);

    uint32_t *exp_sym = calloc(syms ? syms : 1, sizeof(*exp_sym));
    uint32_t nexports = 0;
    if (!exp_sym) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || !(sym->n_type & N_EXT) || (sym->n_type & N_PEXT)) continue;
        exp_sym[nexports++] = i;
    }
    uint32_t nvars = freebsd_entry ? 2u : (netbsd_entry ? 3u : 0u);
    int32_t *key_dynsym = calloc(syms ? syms : 1, sizeof(*key_dynsym));
    uint32_t *local_tls_keys = calloc(syms ? syms : 1, sizeof(*local_tls_keys));
    uint32_t *local_tls_name_off = calloc(syms ? syms : 1, sizeof(*local_tls_name_off));
    if (!key_dynsym || !local_tls_keys || !local_tls_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++) {
        uint32_t symid = exp_sym[i];
        if (obj->symbols[symid].n_sect == M_TLS + 1 ||
            obj->symbols[symid].n_sect == M_TLV + 1)
            key_dynsym[symid] = (int32_t)(1u + nimports + i);
    }
    uint32_t tls_local_base = 1u + nimports + nexports + nvars;
    uint32_t ntls_locals = 0;
    for (uint32_t key = 0; key < syms; key++) {
        bool need = (tls_slot[key] >= 0 || tlsgd_slot[key] >= 0 ||
                     tlsdesc_slot[key] >= 0) &&
                    obj->symbols[key].n_sect != 0;
        if (!need || key_dynsym[key] != 0) continue;
        key_dynsym[key] = (int32_t)(tls_local_base + ntls_locals);
        local_tls_keys[ntls_locals++] = key;
    }
    uint32_t nrelative = 0;
    if (shared) {
        MachSection *dsec = &obj->sections[M_DATA];
        for (uint32_t ri = 0; ri < dsec->header.nreloc; ri++) {
            struct relocation_info r = dsec->relocs[ri];
            if (r.r_type != ARM64_RELOC_UNSIGNED || !r.r_extern) continue;
            if (r.r_symbolnum < syms && obj->symbols[r.r_symbolnum].n_sect) nrelative++;
        }
    }

    uint32_t stub_size = 0;
    for (uint32_t i = 0; i < nimports; i++) {
        if (!imports[i].stub) continue;
        if ((int)i == cxa_atexit_idx) stub_size += 8u;
        imports[i].stub_off = stub_size;
        stub_size += 12u;
    }

    uint32_t code_size = (uint32_t)obj->sections[M_TEXT].header.size;
    uint32_t entry_rel = (code_size + 3u) & ~3u;
    uint32_t entry_size = shared ? 0u : (bsd_startup ? 256u : 48u);
    uint32_t stubs_rel = (entry_rel + entry_size + 3u) & ~3u;
    uint32_t text_size = stubs_rel + stub_size;
    uint32_t const_size = (uint32_t)obj->sections[M_CONST].header.size;
    uint32_t data_size = (uint32_t)obj->sections[M_DATA].header.size;
    uint32_t bss_size = (uint32_t)obj->sections[M_BSS].header.size;
    const uint64_t base = shared ? 0 : 0x400000ULL, page = 0x1000u;
    const char *interp = cf_elf_interp_path();
    uint32_t interp_size = (uint32_t)strlen(interp) + 1;
    uint32_t note_size = freebsd_entry ? 72u :
                         ((netbsd_entry || openbsd_entry) ? 24u : 0u);
    uint32_t phnum = (shared ? 4u : (note_size ? 7u : 5u)) + (has_tls_block ? 1u : 0u);
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t note_off = mx_align(interp_off + interp_size, 4);
    uint32_t text_off_file = shared ? mx_align(hdr_size, 16)
                                    : mx_align(note_off + note_size, 16);
    uint64_t text_va = base + text_off_file;
    if (dbg) cf_dwarf_add_text_base(dbg, text_va);
    const char *dpath = cf_debug_file_path();
    bool debug_split = dbg && dpath && *dpath;
    uint64_t entry_va = text_va + entry_rel;
    uint64_t stubs_va = text_va + stubs_rel;
    uint32_t const_off_file = mx_align(text_off_file + text_size, 16);
    uint64_t const_va = base + const_off_file;

    /* Dynamic string/symbol/hash/relocation tables. */
    bool add_libm = false;
    for (uint32_t i = 0; i < nimports; i++)
        if (cf_elf_symbol_needs_libm(imports[i].name)) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    MexBuf dynstr = {0};
    mx_u8(&dynstr, 0);
    uint32_t needed_off = (uint32_t)dynstr.len;
    mx_put_cstr(&dynstr, cf_elf_libc_soname());
    uint32_t libm_needed_off = 0;
    if (add_libm) {
        libm_needed_off = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, libm_name);
    }
    uint32_t soname_off = 0;
    if (shared) {
        soname_off = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, soname && *soname ? soname : "libcfabric.so");
    }
    uint32_t *name_off = calloc(nimports ? nimports : 1, sizeof(*name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!name_off || !exp_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nimports; i++) {
        name_off[i] = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, imports[i].name);
    }
    for (uint32_t i = 0; i < nexports; i++) {
        exp_name_off[i] = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, mx_sym_name(obj, exp_sym[i]));
    }
    static const char *const var_names[3] = {"environ", "__progname", "__ps_strings"};
    uint32_t var_name_off[3] = {0, 0, 0};
    for (uint32_t i = 0; i < nvars; i++) {
        var_name_off[i] = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, var_names[i]);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        local_tls_name_off[i] = (uint32_t)dynstr.len;
        mx_put_cstr(&dynstr, mx_sym_name(obj, local_tls_keys[i]));
    }
    uint32_t dynstr_off = mx_align(const_off_file + const_size, 8);
    uint32_t dynsym_off = mx_align(dynstr_off + (uint32_t)dynstr.len, 8);
    uint32_t nglobal_syms = nimports + nexports + nvars;
    uint32_t nsyms = 1u + nglobal_syms + ntls_locals;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nglobal_syms ? nglobal_syms : 1;
    uint32_t hash_off = mx_align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = mx_align(hash_off + hash_size, 8);
    uint32_t rela_entries = nrelative + 2u * ntlsgd + ntlsdesc;
    for (uint32_t i = 0; i < nimports; i++) {
        if ((imports[i].tls_gd || imports[i].tls_desc) && !imports[i].tls_ie) continue;
        if (openbsd_entry && imports[i].tls_ie) continue;
        rela_entries++;
    }
    if (!openbsd_entry) rela_entries += ntls_extra;
    uint32_t rela_size = rela_entries * 24u;
    uint32_t rx_seg_end = mx_align(rela_off + rela_size, 16);

    uint32_t data_off_file = mx_align(rx_seg_end, page);
    uint32_t got_size = got_desc_base + ntlsdesc * 16u;
    uint32_t data_rel = mx_align(got_size, 8);
    uint32_t exvars_rel = mx_align(data_rel + data_size, 8);
    uint32_t tls_place_align = tls_align > 8 ? tls_align : 8;
    uint32_t tls_rel = mx_align(exvars_rel + nvars * 8u, tls_place_align);
    uint32_t dynamic_rel = mx_align(tls_rel + tls_tdata_size, 8);
    bool needs_static_tls = has_ie_tls_refs ||
        (shared && g_cf.target_os == CF_OS_OPENBSD && has_tls_block);
    uint32_t dynamic_size = ((shared ? 11u : 10u) + (add_libm ? 1u : 0u) +
        ((shared && needs_static_tls) ? 1u : 0u)) * 16u;
    uint32_t bss_rel = mx_align(dynamic_rel + dynamic_size, 16);
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_used = bss_rel + bss_size;
    if (tls_rel + tls_memsz > rw_used) rw_used = tls_rel + tls_memsz;
    uint32_t rw_memsz = mx_align(rw_used, page);
    if (rw_memsz < rw_file_size) rw_memsz = mx_align(rw_file_size, page);
    uint64_t rw_va = base + data_off_file;
    uint64_t got_va = rw_va;
    uint64_t data_va = rw_va + data_rel;
    uint64_t exvars_va = rw_va + exvars_rel;
    uint64_t tls_va = rw_va + tls_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t bss_va = rw_va + bss_rel;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;
    uint64_t dynstr_va = base + dynstr_off, dynsym_va = base + dynsym_off;
    uint64_t hash_va = base + hash_off, rela_va = base + rela_off;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate ELF image");
    if (!shared) memcpy(file + interp_off, interp, interp_size);
    if (freebsd_entry) {
        static const uint32_t note_types[3] = {1u, 4u, 2u};
        static const uint32_t note_descs[3] = {1405000u, 0u, 0u};
        for (unsigned ni = 0; ni < 3; ni++) {
            uint8_t *nt = file + note_off + ni * 24u;
            mx_put32(nt + 0, 8u);
            mx_put32(nt + 4, 4u);
            mx_put32(nt + 8, note_types[ni]);
            memcpy(nt + 12, "FreeBSD", 8);
            mx_put32(nt + 20, note_descs[ni]);
        }
    } else if (netbsd_entry) {
        uint8_t *nt = file + note_off;
        mx_put32(nt + 0, 7u);
        mx_put32(nt + 4, 4u);
        mx_put32(nt + 8, 1u);
        memcpy(nt + 12, "NetBSD", 7);
        mx_put32(nt + 20, 1002000000u);
    } else if (openbsd_entry) {
        uint8_t *nt = file + note_off;
        mx_put32(nt + 0, 8u);
        mx_put32(nt + 4, 4u);
        mx_put32(nt + 8, 1u);
        memcpy(nt + 12, "OpenBSD", 8);
        mx_put32(nt + 20, 0u);
    }
    memcpy(file + text_off_file, obj->sections[M_TEXT].contents, code_size);
    if (const_size) memcpy(file + const_off_file, obj->sections[M_CONST].contents, const_size);
    if (data_size) memcpy(file + data_off_file + data_rel, obj->sections[M_DATA].contents, data_size);
    if (tls_tdata_size) memcpy(file + data_off_file + tls_rel, obj->sections[M_TLS].contents, tls_tdata_size);
    memcpy(file + dynstr_off, dynstr.p, dynstr.len);
    for (uint32_t i = 0; i < nvars; i++) {
        uint64_t initv = (i == 1u) ? (base + dynstr_off) : 0u;
        mx_put64(file + data_off_file + exvars_rel + i * 8u, initv);
    }

    uint64_t sec_addr[M_SECTION_COUNT] = {0};
    sec_addr[M_TEXT] = text_va;
    sec_addr[M_CONST] = const_va;
    sec_addr[M_DATA] = data_va;
    sec_addr[M_BSS] = bss_va;
    uint64_t *rel_offset = calloc(nrelative ? nrelative : 1, sizeof(*rel_offset));
    uint64_t *rel_addend = calloc(nrelative ? nrelative : 1, sizeof(*rel_addend));
    uint32_t rel_next = 0;
    if (!rel_offset || !rel_addend) cf_die(0, "out of memory");

    bool ok = false;
    /* Apply local relocations in all file-backed sections. */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        if (si == M_BSS || si == M_TLV || si == M_TLS) continue;
        uint64_t fbase = si == M_TEXT ? text_off_file :
                         si == M_CONST ? const_off_file :
                         si == M_DATA ? data_off_file + data_rel : 0;
        if (!fbase) continue;
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            int64_t addend = 0;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) {
                addend = (int32_t)((uint32_t)sec->relocs[ri + 1].r_symbolnum << 8) >> 8;
                ri++;
            }
            uint8_t *loc = file + fbase + (uint32_t)r.r_address;
            uint64_t P = sec_addr[si] + (uint32_t)r.r_address;
            bool have_sym = r.r_extern != 0;
            uint32_t key = r.r_symbolnum;
            bool imp = have_sym && key < syms && obj->symbols[key].n_sect == 0;
            uint64_t S = 0;
            if (have_sym && !imp) S = mx_sym_value(obj, key, sec_addr);
            else if (!have_sym) {
                if (!r.r_symbolnum || r.r_symbolnum > M_SECTION_COUNT) {
                    fprintf(stderr, "cfabric: bad local ELF relocation\n");
                    goto done;
                }
                S = sec_addr[r.r_symbolnum - 1];
            }
            int32_t imp_idx = (imp && have_sym) ? sym_import[key] : -1;
            if (imp_idx == LOCAL_ATEXIT) {
                S = stubs_va + imports[cxa_atexit_idx].stub_off - 8u;
                imp = false;
            }
            switch (r.r_type) {
            case ARM64_RELOC_UNSIGNED: {
                uint64_t field = 0;
                if (!imp) memcpy(&field, loc, 8);
                uint64_t val = imp ? 0 : S + field + (uint64_t)addend;
                if (shared && si == M_DATA && !imp && rel_next < nrelative) {
                    rel_offset[rel_next] = P;
                    rel_addend[rel_next] = val - base;
                    rel_next++;
                    val = 0;
                }
                mx_put64(loc, val);
                break;
            }
            case ARM64_RELOC_BRANCH26: {
                uint64_t target;
                if (imp) {
                    if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ELF import\n"); goto done; }
                    target = stubs_va + imports[imp_idx].stub_off;
                } else target = S + (uint64_t)addend;
                int64_t delta = (int64_t)target - (int64_t)P;
                if (delta & 3) {
                    fprintf(stderr, "cfabric: unaligned ELF branch relocation\n");
                    goto done;
                }
                uint32_t insn;
                memcpy(&insn, loc, 4);
                insn = (insn & 0xfc000000u) | ((uint32_t)(delta >> 2) & 0x03ffffffu);
                memcpy(loc, &insn, 4);
                break;
            }
            case ARM64_RELOC_PAGE21:
            case ARM64_RELOC_GOT_LOAD_PAGE21: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGE21) {
                    if (imp) {
                        if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ELF GOT entry\n"); goto done; }
                        target = got_va + (uint32_t)imp_idx * 8u;
                    } else {
                        target = S + (uint64_t)addend;
                    }
                } else target = S + (uint64_t)addend;
                mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                break;
            }
            case ARM64_RELOC_PAGEOFF12:
            case ARM64_RELOC_GOT_LOAD_PAGEOFF12: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12 && imp) {
                    if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ELF GOT entry\n"); goto done; }
                    target = got_va + (uint32_t)imp_idx * 8u;
                } else {
                    target = S + (uint64_t)addend;
                    if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12) {
                        uint32_t insn;
                        memcpy(&insn, loc, 4);
                        uint32_t rt = insn & 31u;
                        uint32_t rn = (insn >> 5) & 31u;
                        uint32_t add = 0x91000000u | (rn << 5) | rt;
                        memcpy(loc, &add, 4);
                    }
                }
                mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            case CF_ARM64_RELOC_TLSIE_PAGE21:
            case CF_ARM64_RELOC_TLSIE_PAGEOFF12: {
                if (!have_sym || key >= syms || tls_slot[key] < 0) {
                    fprintf(stderr, "cfabric: missing ELF TLS GOT entry\n");
                    goto done;
                }
                uint64_t target = got_va + (uint32_t)tls_slot[key] * 8u;
                if (r.r_type == CF_ARM64_RELOC_TLSIE_PAGE21)
                    mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                else
                    mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            case CF_ARM64_RELOC_TLSGD_PAGE21:
            case CF_ARM64_RELOC_TLSGD_PAGEOFF12: {
                if (!have_sym || key >= syms || tlsgd_slot[key] < 0) {
                    fprintf(stderr, "cfabric: missing ELF TLS GD GOT entry\n");
                    goto done;
                }
                uint64_t target = got_va + got_gd_base + (uint32_t)tlsgd_slot[key] * 16u;
                if (r.r_type == CF_ARM64_RELOC_TLSGD_PAGE21)
                    mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                else
                    mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            case CF_ARM64_RELOC_TLSDESC: {
                if (!have_sym || key >= syms || tlsdesc_slot[key] < 0) {
                    fprintf(stderr, "cfabric: missing ELF TLSDESC GOT entry\n");
                    goto done;
                }
                uint64_t target = got_va + got_desc_base + (uint32_t)tlsdesc_slot[key] * 16u;
                if (r.r_pcrel)
                    mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                else
                    mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            default:
                fprintf(stderr, "cfabric: unsupported ELF relocation type %u\n", r.r_type);
                goto done;
            }
        }
    }

    /* Entry stubs: Linux hands off to __libc_start_main, BSD replicates crt1
     * startup and calls the OS-specific libc entry helper. */
    if (!shared) {
        int main_id = mx_find_sym(obj, "main", true);
        if (main_id < 0) {
            fprintf(stderr, "cfabric: --exe requires main()\n");
            goto done;
        }
        uint64_t main_va = mx_sym_value(obj, (uint32_t)main_id, sec_addr);
        uint8_t *entry = file + text_off_file + entry_rel;
        uint32_t words[64];
        for (unsigned i = 0; i < 64; i++) words[i] = 0xD4200000u; /* brk #0 */
        unsigned w = 0;
        if (freebsd_entry) {
            /* FreeBSD arm64 entry: x0 = stack/ap, x2 = cleanup.
             * __libc_start1(argc, argv, envp, cleanup, main). */
            elf_a64_mov_reg(words, &w, 19, 0);
            elf_a64_mov_reg(words, &w, 20, 2);
            bool has_init = g_cf.init_core_id >= 0;
            if (has_init) {
                uint64_t init_va = text_va + g_cf.cores[g_cf.init_core_id].jit_offset;
                elf_a64_bl(words, &w, entry_va, init_va);
            }
            elf_a64_ldr_x(words, &w, 0, 19, 0);
            elf_a64_add_imm(words, &w, 1, 19, 8);
            elf_a64_add_lsl3(words, &w, 2, 1, 0);
            elf_a64_add_imm(words, &w, 2, 2, 8);
            elf_a64_mov_reg(words, &w, 3, 20);
            elf_a64_mov_imm(words, &w, 4, main_va);
            uint64_t start_va = stubs_va + imports[start_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, start_va);
        } else if (netbsd_entry) {
            /* NetBSD arm64 entry: x2 = ps_strings, x0 = cleanup. */
            elf_a64_mov_reg(words, &w, 19, 2);
            elf_a64_mov_reg(words, &w, 20, 0);
            bool has_init = g_cf.init_core_id >= 0;
            if (has_init) {
                uint64_t init_va = text_va + g_cf.cores[g_cf.init_core_id].jit_offset;
                elf_a64_bl(words, &w, entry_va, init_va);
            }
            elf_a64_ldr_x(words, &w, 21, 19, 0);   /* argv */
            elf_a64_ldr_w(words, &w, 22, 19, 8);   /* argc */
            elf_a64_ldr_x(words, &w, 23, 19, 16);  /* envp */
            elf_a64_mov_imm(words, &w, 9, exvars_va);
            elf_a64_str_x(words, &w, 23, 9, 0);    /* environ */
            elf_a64_mov_imm(words, &w, 10, base + dynstr_off);
            elf_a64_ldr_x(words, &w, 11, 21, 0);
            unsigned cbz_argv0 = elf_a64_cbz_x(words, &w, 11);
            elf_a64_mov_reg(words, &w, 10, 11);
            elf_a64_patch_cbz(words, cbz_argv0, w);
            elf_a64_str_x(words, &w, 10, 9, 8);    /* __progname */
            elf_a64_str_x(words, &w, 19, 9, 16);   /* __ps_strings */
            uint64_t start_va = stubs_va + imports[start_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, start_va);
            unsigned cbz_cleanup = elf_a64_cbz_x(words, &w, 20);
            elf_a64_mov_reg(words, &w, 0, 20);
            uint64_t atexit_va = stubs_va + imports[atexit_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, atexit_va);
            elf_a64_patch_cbz(words, cbz_cleanup, w);
            elf_a64_mov_reg(words, &w, 0, 22);
            elf_a64_mov_reg(words, &w, 1, 21);
            elf_a64_mov_reg(words, &w, 2, 23);
            elf_a64_bl(words, &w, entry_va, main_va);
            uint64_t exit_va = stubs_va + imports[exit_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, exit_va);
        } else if (openbsd_entry) {
            /* OpenBSD arm64 entry: sp = argc/argv/envp, x2 = cleanup.
             * _csu_finish(argv, envp, cleanup) returns &environ. */
            elf_a64_mov_reg(words, &w, 19, 2);
            bool has_init = g_cf.init_core_id >= 0;
            if (has_init) {
                uint64_t init_va = text_va + g_cf.cores[g_cf.init_core_id].jit_offset;
                elf_a64_bl(words, &w, entry_va, init_va);
            }
            elf_a64_ldr_x(words, &w, 20, 31, 0);   /* argc */
            elf_a64_add_imm(words, &w, 21, 31, 8); /* argv */
            elf_a64_add_lsl3(words, &w, 22, 21, 20);
            elf_a64_add_imm(words, &w, 22, 22, 8); /* envp */
            elf_a64_mov_reg(words, &w, 0, 21);
            elf_a64_mov_reg(words, &w, 1, 22);
            elf_a64_mov_reg(words, &w, 2, 19);
            uint64_t csu_va = stubs_va + imports[start_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, csu_va);
            elf_a64_ldr_x(words, &w, 2, 0, 0);     /* *environp */
            elf_a64_mov_reg(words, &w, 0, 20);
            elf_a64_mov_reg(words, &w, 1, 21);
            elf_a64_bl(words, &w, entry_va, main_va);
            uint64_t exit_va = stubs_va + imports[exit_idx].stub_off;
            elf_a64_bl(words, &w, entry_va, exit_va);
        } else {
            elf_a64_mov_imm(words, &w, 0, main_va);
            elf_a64_ldr_x(words, &w, 1, 31, 0);    /* argc */
            elf_a64_add_imm(words, &w, 2, 31, 8);  /* argv */
            if (direct_entry) {
                elf_a64_add_lsl3(words, &w, 3, 2, 1);
                elf_a64_add_imm(words, &w, 3, 3, 8); /* envp */
                elf_a64_bl(words, &w, entry_va, main_va);
                uint64_t exit_va = stubs_va + imports[exit_idx].stub_off;
                elf_a64_bl(words, &w, entry_va, exit_va);
            } else {
                elf_a64_mov_imm(words, &w, 3, 0);
                elf_a64_mov_imm(words, &w, 4, 0);
                elf_a64_mov_imm(words, &w, 5, 0);
                elf_a64_mov_reg(words, &w, 6, 31);
                uint64_t start_va = stubs_va + imports[start_idx].stub_off;
                elf_a64_bl(words, &w, entry_va, start_va);
            }
        }
        unsigned entry_words = entry_size / 4u;
        for (unsigned i = 0; i < entry_words; i++)
            mx_put32(entry + i * 4u, i < w ? words[i] : 0xD4200000u);
    }

    /* Import stubs. */
    for (uint32_t i = 0; i < nimports; i++) {
        if (!imports[i].stub) continue;
        uint64_t slot = got_va + i * 8u;
        uint64_t stub_va = stubs_va + imports[i].stub_off;
        uint8_t *p = file + text_off_file + stubs_rel + imports[i].stub_off;
        if ((int)i == cxa_atexit_idx) {
            /* atexit(fn) falls through to __cxa_atexit(fn, NULL, NULL).
             * Direct __cxa_atexit calls enter at the ordinary stub. */
            mx_put32(p - 8, 0xD2800001u); /* mov x1, #0 */
            mx_put32(p - 4, 0xD2800002u); /* mov x2, #0 */
        }
        mx_put32(p, 0x90000000u | 16u); /* adrp x16 */
        mx_put32(p + 4, 0xF9400210u | (uint32_t)(((slot & 0xfffu) >> 3) << 10));
        mx_put32(p + 8, 0xD61F0200u); /* br x16 */
        mx_patch_adrp(p, (slot & ~0xfffULL) - (stub_va & ~0xfffULL));
    }

    /* Dynamic symbol table, hash and relocations. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *se = file + dynsym_off + (i + 1u) * 24u;
        mx_put32(se + 0, name_off[i]);
        se[4] = (imports[i].tls_ie || imports[i].tls_gd || imports[i].tls_desc) ? 0x16 : 0x10; /* STT_TLS or STT_NOTYPE */
        se[5] = 0;
        elf_put16(se + 6, 0);
        mx_put64(se + 8, 0);
        mx_put64(se + 16, 0);
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint32_t symid = exp_sym[i];
        const struct nlist_64 *sym = &obj->symbols[symid];
        uint8_t *se = file + dynsym_off + (1u + nimports + i) * 24u;
        mx_put32(se + 0, exp_name_off[i]);
        if (sym->n_sect == M_TLS + 1 || sym->n_sect == M_TLV + 1) {
            se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
            se[5] = 0;
            elf_put16(se + 6, 1);
            uint64_t val = sym->n_sect == M_TLS + 1 ? sym->n_value
                                                    : (uint64_t)tls_tbss_base + sym->n_value;
            mx_put64(se + 8, val);
            mx_put64(se + 16, 0);
        } else {
            se[4] = (uint8_t)(0x10 | (sym->n_sect == M_TEXT + 1 ? 2 : 1)); /* FUNC/Object */
            se[5] = 0;
            elf_put16(se + 6, sym->n_sect);
            mx_put64(se + 8, mx_sym_value(obj, symid, sec_addr));
            mx_put64(se + 16, 0);
        }
    }
    for (uint32_t i = 0; i < nvars; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        mx_put32(se + 0, var_name_off[i]);
        se[4] = 0x11; /* STB_GLOBAL | STT_OBJECT */
        se[5] = 0;
        elf_put16(se + 6, 1);
        mx_put64(se + 8, exvars_va + i * 8u);
        mx_put64(se + 16, 8);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        const struct nlist_64 *sym = &obj->symbols[local_tls_keys[i]];
        uint8_t *se = file + dynsym_off + (tls_local_base + i) * 24u;
        mx_put32(se + 0, local_tls_name_off[i]);
        se[4] = 0x06; /* STB_LOCAL | STT_TLS */
        se[5] = 0;
        elf_put16(se + 6, 1);
        uint64_t val = sym->n_sect == M_TLS + 1 ? sym->n_value
                                                : (uint64_t)tls_tbss_base + sym->n_value;
        mx_put64(se + 8, val);
        mx_put64(se + 16, 0);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nglobal_syms; idx++) {
        const char *nm;
        if (idx <= nimports) {
            nm = imports[idx - 1].name;
        } else if (idx <= nimports + nexports) {
            nm = mx_sym_name(obj, exp_sym[idx - 1 - nimports]);
        } else {
            nm = var_names[idx - 1 - nimports - nexports];
        }
        uint32_t h = 0;
        for (const char *q = nm; *q; q++) {
            h = (h << 4) + (uint8_t)*q;
            uint32_t g = h & 0xf0000000u;
            if (g) h ^= g >> 24;
            h &= ~g;
        }
        uint32_t b = h % nbucket;
        chains[idx] = buckets[b];
        buckets[b] = idx;
    }
    mx_put32(file + hash_off, nbucket);
    mx_put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) mx_put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        mx_put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    uint32_t rela_idx = 0;
    for (uint32_t i = 0; i < nimports; i++) {
        /* OpenBSD ld.so has no dynamic TLS relocations; those GOT slots are
         * filled statically (or remain zero for unresolved imports).  A
         * dynamic-only TLS import has no IE GOT slot relocation. */
        if (openbsd_entry && imports[i].tls_ie) continue;
        if ((imports[i].tls_gd || imports[i].tls_desc) && !imports[i].tls_ie) continue;
        uint8_t *re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, got_va + i * 8u);
        mx_put64(re + 8, ((uint64_t)(i + 1) << 32) |
                         (imports[i].tls_ie ? 1030u : 1025u)); /* TLS_TPREL64 or GLOB_DAT */
        mx_put64(re + 16, 0);
        rela_idx++;
    }
    for (uint32_t i = 0; i < nrelative; i++) {
        uint8_t *re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, rel_offset[i]);
        mx_put64(re + 8, 1027u); /* R_AARCH64_RELATIVE */
        mx_put64(re + 16, rel_addend[i]);
        rela_idx++;
    }
    for (uint32_t i = 0; i < ntls_extra; i++) {
        uint32_t key = tls_extra_keys[i];
        if (openbsd_entry) {
            const struct nlist_64 *sym = &obj->symbols[key];
            uint64_t val = sym->n_sect == M_TLS + 1 ? sym->n_value
                                                    : (uint64_t)tls_tbss_base + sym->n_value;
            /* OpenBSD variant-1 executable TLS begins 16 bytes after TP. */
            mx_put64(file + data_off_file + (nimports + i) * 8u, val + 16u);
            continue;
        }
        uint8_t *re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, got_va + (nimports + i) * 8u);
        mx_put64(re + 8, ((uint64_t)(uint32_t)key_dynsym[key] << 32) | 1030u);
        mx_put64(re + 16, 0);
        rela_idx++;
    }
    /* NetBSD's AArch64 elf_machdep.h swaps DTPREL64 (1028) and DTPMOD64
     * (1029) relative to the Arm ELF ABI used by Linux and the other BSDs. */
    uint32_t dtpmod_rel = g_cf.target_os == CF_OS_NETBSD ? 1029u : 1028u;
    uint32_t dtprel_rel = g_cf.target_os == CF_OS_NETBSD ? 1028u : 1029u;
    for (uint32_t i = 0; i < ntlsgd; i++) {
        uint32_t key = tlsgd_keys[i];
        uint32_t symidx = sym_import[key] >= 0
                        ? (uint32_t)sym_import[key] + 1u
                        : (uint32_t)key_dynsym[key];
        if (openbsd_entry) continue;
        uint64_t pair = got_va + got_gd_base + (uint64_t)i * 16u;
        uint8_t *re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, pair);
        mx_put64(re + 8, ((uint64_t)symidx << 32) | dtpmod_rel);
        mx_put64(re + 16, 0);
        rela_idx++;
        re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, pair + 8u);
        mx_put64(re + 8, ((uint64_t)symidx << 32) | dtprel_rel);
        mx_put64(re + 16, 0);
        rela_idx++;
    }
    for (uint32_t i = 0; i < ntlsdesc; i++) {
        uint32_t key = tlsdesc_keys[i];
        uint32_t symidx = sym_import[key] >= 0
                        ? (uint32_t)sym_import[key] + 1u
                        : (uint32_t)key_dynsym[key];
        if (openbsd_entry) goto done;
        uint64_t desc = got_va + got_desc_base + (uint64_t)i * 16u;
        uint8_t *re = file + rela_off + rela_idx * 24u;
        mx_put64(re + 0, desc);
        mx_put64(re + 8, ((uint64_t)symidx << 32) | 1031u); /* R_AARCH64_TLSDESC */
        mx_put64(re + 16, 0);
        rela_idx++;
    }

    /* Dynamic table. */
    uint8_t *dyn = file + data_off_file + dynamic_rel;
    uint64_t dynvals[14][2];
    unsigned ndyn = 0;
    dynvals[ndyn][0] = 1; dynvals[ndyn++][1] = needed_off;
    if (add_libm) { dynvals[ndyn][0] = 1; dynvals[ndyn++][1] = libm_needed_off; }
    if (shared) { dynvals[ndyn][0] = 14; dynvals[ndyn++][1] = soname_off; }
    dynvals[ndyn][0] = 4; dynvals[ndyn++][1] = hash_va;
    dynvals[ndyn][0] = 5; dynvals[ndyn++][1] = dynstr_va;
    dynvals[ndyn][0] = 6; dynvals[ndyn++][1] = dynsym_va;
    dynvals[ndyn][0] = 10; dynvals[ndyn++][1] = dynstr.len;
    dynvals[ndyn][0] = 11; dynvals[ndyn++][1] = 24;
    dynvals[ndyn][0] = 7; dynvals[ndyn++][1] = rela_va;
    dynvals[ndyn][0] = 8; dynvals[ndyn++][1] = rela_size;
    dynvals[ndyn][0] = 9; dynvals[ndyn++][1] = 24;
    if (shared && needs_static_tls) {
        dynvals[ndyn][0] = 30; dynvals[ndyn++][1] = 0x10; /* DF_STATIC_TLS */
    }
    dynvals[ndyn][0] = 0; dynvals[ndyn++][1] = 0;
    for (unsigned i = 0; i < ndyn; i++) {
        mx_put64(dyn + i * 16, dynvals[i][0]);
        mx_put64(dyn + i * 16 + 8, dynvals[i][1]);
    }

    /* Program headers and ELF header. */
    /* Padding to the next page is not BSS. Loaders cannot zero-fill RX pages. */
    if (shared) {
        elf_phdr(file + 64 + 0 * 56, 1, 5, 0, 0, rx_seg_end, rx_seg_end, page);
        elf_phdr(file + 64 + 1 * 56, 1, 6, data_off_file, rw_va, rw_file_size,
                 rw_memsz, page);
        elf_phdr(file + 64 + 2 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
                 dynamic_size, dynamic_size, 8);
        elf_phdr(file + 64 + 3 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
        if (has_tls_block)
            elf_phdr(file + 64 + 4 * 56, 7, 4, data_off_file + tls_rel, tls_va,
                     tls_tdata_size, tls_memsz, tls_align);
    } else {
        unsigned pi = 0;
        if (note_size) {
            elf_phdr(file + 64 + pi++ * 56, 6, 4, 64, base + 64,
                     phnum * 56u, phnum * 56u, 8);
        }
        elf_phdr(file + 64 + pi++ * 56, 3, 4, interp_off, base + interp_off,
                 interp_size, interp_size, 1);
        elf_phdr(file + 64 + pi++ * 56, 1, 5, 0, base, rx_seg_end, rx_seg_end, page);
        elf_phdr(file + 64 + pi++ * 56, 1, 6, data_off_file, rw_va, rw_file_size,
                 rw_memsz, page);
        elf_phdr(file + 64 + pi++ * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
                 dynamic_size, dynamic_size, 8);
        elf_phdr(file + 64 + pi++ * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
        if (note_size) {
            elf_phdr(file + 64 + pi++ * 56, 4, 4, note_off, base + note_off,
                     note_size, note_size, 4);
        }
        if (has_tls_block)
            elf_phdr(file + 64 + pi++ * 56, 7, 4, data_off_file + tls_rel, tls_va,
                     tls_tdata_size, tls_memsz, tls_align);
    }
    uint8_t *eh = file;
    static const uint8_t ident[16] = { 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(eh, ident, 16);
    eh[7] = cf_elf_osabi_byte();
    elf_put16(eh + 16, shared ? 3 : 2); /* ET_DYN / ET_EXEC */
    elf_put16(eh + 18, 183); /* EM_AARCH64 */
    mx_put32(eh + 20, 1);
    mx_put64(eh + 24, shared ? 0 : entry_va);
    mx_put64(eh + 32, 64);
    mx_put64(eh + 40, 0);
    mx_put32(eh + 48, 0);
    elf_put16(eh + 52, 64);
    elf_put16(eh + 54, 56);
    elf_put16(eh + 56, (uint16_t)phnum);
    elf_put16(eh + 58, 0);
    elf_put16(eh + 60, 0);
    elf_put16(eh + 62, 0);

    if (dbg && !debug_split) {
        size_t length = (size_t)file_size;
        CfElfSectionInfo base_sec[9];
        unsigned nbase = 0;
        memset(base_sec, 0, sizeof(base_sec));
        base_sec[nbase++] = (CfElfSectionInfo){0};
        if (!shared)
            base_sec[nbase++] = (CfElfSectionInfo){
                ".interp", 1, 2, base + interp_off, interp_off, interp_size, 1, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".text", 1, 6, text_va, text_off_file, text_size, 16, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".rodata", 1, 2, const_va, const_off_file, const_size, 16, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".dynamic", 6, 3, dynamic_va, data_off_file + dynamic_rel, dynamic_size, 8, 16, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".got", 1, 3, got_va, data_off_file, got_size, 8, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".data", 1, 3, data_va, data_off_file + data_rel, data_size, 8, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".bss", 8, 3, bss_va, data_off_file + rw_file_size, bss_size, 16, 0, 0, 0};
        uint64_t shoff = 0;
        uint16_t shnum = 0, shstr = 0;
        cf_dwarf_elf_append(dbg, &file, &length, base_sec, nbase, true, false,
                            &shoff, &shnum, &shstr);
        file_size = length;
        eh = file;
        mx_put64(eh + 40, shoff);
        elf_put16(eh + 58, 64);
        elf_put16(eh + 60, shnum);
        elf_put16(eh + 62, shstr);
    }
    ok = cf_write_file(path, file, (size_t)file_size);
    if (ok && debug_split)
        ok = cf_dwarf_elf_companion(dpath, dbg, true, false, 183, shared ? 3 : 2,
                                    text_va, text_size) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
done:
    free(file);
    free(sym_import);
    free(imports);
    free(tls_slot);
    free(tlsgd_slot);
    free(tlsdesc_slot);
    free(tls_extra_keys);
    free(tlsgd_keys);
    free(tlsdesc_keys);
    free(key_dynsym);
    free(local_tls_keys);
    free(local_tls_name_off);
    free(name_off);
    free(exp_sym);
    free(exp_name_off);
    free(rel_offset);
    free(rel_addend);
    free(dynstr.p);
    return ok ? 0 : 1;
}

int cf_arm64_write_elf_executable(const char *path) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return 1;
    }
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    if (debug) cf_dwarf_build(&dbg, 0);
    int rc = elf_arm64_write_object(&obj, path, false, NULL, debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    macho_free_object(&obj);
    return rc;
}

int cf_arm64_write_elf_shared(const char *path, const char *soname) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return 1;
    }
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    if (debug) cf_dwarf_build(&dbg, 0);
    int rc = elf_arm64_write_object(&obj, path, true, soname, debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    macho_free_object(&obj);
    return rc;
}

int cf_arm64_link_elf_files(const char *const *paths, int count, const char *out_path,
                            bool shared) {
    MachObject acc;
    CfDwarf dbg;
    uint32_t saved = g_cf.cli_flags;
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    if (mx_merge_compile_files(paths, count, &acc, &dbg, true)) {
        g_cf.cli_flags = saved;
        return 1;
    }
    g_cf.cli_flags = saved;
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    int rc = elf_arm64_write_object(&acc, out_path, shared, out_path,
                                    debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    mx_merge_free(&acc);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}

#include "bitstream_arm64_pe.inc"

/* Capture the current frontend compilation as a heap-owned aggregate object.
 * The text/const sections in a freshly built MachObject alias the live CFabric
 * slab and string pool, so merge immediately into a private object before the
 * caller compiles another unit (for example the CORE runtime). */
void *cf_arm64_capture_object(void) {
    MachObject source;
    if (!macho_build_object(&source)) {
        macho_free_object(&source);
        return NULL;
    }
    MachObject *obj = calloc(1, sizeof(*obj));
    if (!obj) cf_die(0, "cannot allocate hosted object");
    mx_merge_init(obj);
    bool ok = mx_merge_append(obj, &source, NULL);
    macho_free_object(&source);
    if (!ok) {
        mx_merge_free(obj);
        free(obj);
        return NULL;
    }
    return obj;
}

void cf_arm64_release_object(void *object) {
    if (!object) return;
    MachObject *obj = (MachObject *)object;
    mx_merge_free(obj);
    free(obj);
}

/* Merge captured arm64 Mach-O/ELF object aggregates into one image. The ELF
 * path writes an ELF64 object/executable through the shared writer; the Darwin
 * path writes a Mach-O executable or dylib with the normal relocations and
 * ad-hoc signature handling. */
int cf_arm64_link_objects(void *const *objects, int count, const char *out_path,
                          const char *identifier, bool shared, bool elf, CfDwarf *dbg) {
    if (!out_path || count <= 0) {
        fprintf(stderr, "cfabric: no hosted objects to link for '%s'\n",
                out_path ? out_path : "");
        return 1;
    }
    MachObject acc;
    mx_merge_init(&acc);
    for (int i = 0; i < count; i++) {
        if (!objects[i]) {
            fprintf(stderr, "cfabric: missing hosted object %d\n", i);
            mx_merge_free(&acc);
            return 1;
        }
        if (!mx_merge_append(&acc, (const MachObject *)objects[i], NULL)) {
            mx_merge_free(&acc);
            return 1;
        }
    }
    int rc;
    if (elf) {
        rc = elf_arm64_write_object(&acc, out_path, shared, shared ? out_path : NULL, dbg);
    } else {
        const char *ident = identifier;
        if (!ident || !*ident) {
            ident = strrchr(out_path, '/');
            ident = ident ? ident + 1 : out_path;
            if (!ident[0]) ident = "a.out";
        }
        bool ok = macho_link_with_debug(&acc, out_path, ident, shared,
                                        shared ? out_path : NULL, dbg);
        rc = ok ? 0 : 1;
    }
    mx_merge_free(&acc);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}
