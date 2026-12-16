/* Self-contained ARM64 Mach-O executable writer.
 *
 * Links the ARM64 object model built by macho_build_object() into an
 * MH_EXECUTE image: segments and sections are laid out, local relocations are
 * applied in place, undefined symbols become dyld bindings through a GOT, and
 * an ad-hoc code signature is generated in-process.  No external linker,
 * assembler or codesign tool is involved.
 */
#include "util.h"
#include "frontend/frontend.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static void mx_patch_bl(uint8_t *p, int64_t delta) {
    uint32_t insn = 0x94000000u | ((uint32_t)(delta >> 2) & 0x03ffffffu);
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

static void mx_append_bind_name(MexBuf *bind, const char *name) {
    mx_u8(bind, 0x10 | 1); /* BIND_OPCODE_SET_DYLIB_ORDINAL_IMM, libSystem */
    mx_u8(bind, 0x40); /* BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM */
    mx_put_cstr(bind, name);
    mx_u8(bind, 0x50 | 1); /* BIND_OPCODE_SET_TYPE_IMM, pointer */
}

static void mx_add_bind(MexBuf *bind, uint32_t seg, uint32_t off, const char *name) {
    mx_append_bind_name(bind, name);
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

static uint32_t mx_codesign(uint8_t *file, uint64_t sig_off, uint64_t text_size,
                            const char *identifier, bool main_binary, uint8_t **out) {
    uint32_t ident_len = (uint32_t)strlen(identifier) + 1;
    uint32_t nslots = (uint32_t)((sig_off + MX_CODE_PAGE - 1) / MX_CODE_PAGE);
    uint32_t cd_len = 88 + ident_len + nslots * 32;
    uint32_t sig_len = (uint32_t)mx_align(20 + (uint64_t)cd_len, 8);
    uint8_t *sig = calloc(1, sig_len);
    if (!sig) cf_die(0, "cannot allocate Mach-O code signature");
    MexBuf b = { .p = sig, .len = 0, .cap = sig_len };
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
    for (uint32_t i = 0; i < nslots; i++) {
        uint64_t start = (uint64_t)i * MX_CODE_PAGE;
        uint64_t end = start + MX_CODE_PAGE;
        if (end > sig_off) end = sig_off;
        uint8_t hash[32] = {0};
        if (file) cf_sha256(file + start, (size_t)(end - start), hash);
        mx_bytes(&b, hash, sizeof(hash));
    }
    *out = sig;
    return sig_len;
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
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || !(sym->n_type & N_EXT) || (sym->n_type & N_PEXT)) continue;
        if (live && !live[i]) continue;
        const char *name = mx_sym_name(obj, i);
        MexTrie *n = &root;
        for (const char *p = name; *p; p++) n = mx_trie_insert(n, *p);
        n->terminal = true;
        n->flags = (sym->n_desc & N_WEAK_DEF) ? 0x04 : 0;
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

static bool macho_link_image(MachObject *obj, const char *path, const char *identifier,
                             bool dylib, const char *install_name) {
    if (obj->sections[M_TLV].header.size || obj->sections[M_TLS].header.size) {
        fprintf(stderr, "cfabric: thread-local storage is not supported in self-contained Mach-O images\n");
        return false;
    }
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
            } else if (si == M_TEXT && (r.r_type == ARM64_RELOC_PAGE21 ||
                                        r.r_type == ARM64_RELOC_PAGEOFF12)) {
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
    uint32_t entry_size = dylib ? 0u : (has_init ? 36u : 32u);
    uint64_t base = dylib ? 0 : MX_BASE;
    uint64_t id_cmd_size = dylib ? 24u + mx_align(strlen(install_name ? install_name : "") + 1u, 8u) : 0u;
    uint64_t cmds_size = dylib ? 1016u + id_cmd_size : MX_CMDS_SIZE;
    uint32_t seg_bias = dylib ? 1u : 0u;

    uint64_t text_off = mx_align(32u + cmds_size, 16);
    uint64_t text_sec_size = obj->sections[M_TEXT].header.size + entry_size;
    uint64_t stubs_off = mx_align(text_off + text_sec_size, 4);
    uint64_t stubs_size = (uint64_t)nstub * 12u;
    uint64_t const_off = mx_align(stubs_off + stubs_size, 16);
    uint64_t const_size = obj->sections[M_CONST].header.size;
    uint64_t text_end = const_off + const_size;
    uint64_t text_vmsize = mx_align(text_end, MX_PAGE);

    uint64_t got_size = (uint64_t)ngot * 8u;
    uint64_t dc_off = text_vmsize;
    uint64_t dc_vmsize = MX_PAGE;

    uint64_t data_off = dc_off + dc_vmsize;
    uint64_t data_size = obj->sections[M_DATA].header.size;
    uint64_t bss_off_rel = mx_align(data_size, 16);
    uint64_t bss_size = obj->sections[M_BSS].header.size;
    uint64_t data_vmsize = mx_align(bss_off_rel + bss_size, MX_PAGE);
    if (!data_vmsize) data_vmsize = MX_PAGE;
    uint64_t data_filesize = MX_PAGE;

    uint64_t linkedit_off = data_off + data_filesize;
    uint64_t got_addr = base + dc_off;
    uint64_t stubs_addr = base + stubs_off;
    uint64_t data_addr = base + data_off;
    uint64_t sec_addr[M_SECTION_COUNT] = {0};
    sec_addr[M_TEXT] = base + text_off;
    sec_addr[M_CONST] = base + const_off;
    sec_addr[M_DATA] = data_addr;
    sec_addr[M_BSS] = data_addr + bss_off_rel;

    /* Collect dyld rebases and binds. */
    MexBuf rebase = {0}, bind = {0};
    for (uint32_t gi = 0; gi < ngot; gi++) {
        const char *name = mx_sym_name(obj, gots[gi].key);
        if (!name) {
            fprintf(stderr, "cfabric: invalid Mach-O import\n");
            return false;
        }
        mx_add_bind(&bind, 2u - seg_bias, gi * 8u, name);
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
            if (mx_sym_import(obj, key)) {
                if (si != M_DATA) {
                    fprintf(stderr, "cfabric: cannot bind an undefined pointer in a read-only section\n");
                    return false;
                }
                mx_add_bind(&bind, 3u - seg_bias, r.r_address, mx_sym_name(obj, key));
            } else if (si == M_DATA) {
                mx_add_rebase(&rebase, 3u - seg_bias, r.r_address);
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

    /* Symbol table: external definitions followed by used imports. */
    uint32_t nextdef = 0;
    for (uint32_t i = 0; i < syms; i++)
        if (obj->symbols[i].n_sect && (obj->symbols[i].n_type & N_EXT) &&
            (!live || live[i])) nextdef++;
    uint32_t nundef = ngot;
    uint32_t nsyms = nextdef + nundef;
    MexBuf nlist = {0}, strtab = {0};
    mx_u8(&strtab, 0);
    uint32_t *undef_idx = malloc((ngot ? ngot : 1) * sizeof(*undef_idx));
    if (!undef_idx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect || !(sym->n_type & N_EXT)) continue;
        if (live && !live[i]) continue;
        const char *name = mx_sym_name(obj, i);
        uint32_t strx = (uint32_t)strtab.len;
        mx_put_cstr(&strtab, name);
        uint32_t value = (uint32_t)mx_sym_value(obj, i, sec_addr);
        mx_u32(&nlist, strx);
        mx_u8(&nlist, (uint8_t)((sym->n_type & (N_EXT | N_PEXT)) | N_SECT));
        mx_u8(&nlist, sym->n_sect);
        uint16_t desc = sym->n_desc & (N_WEAK_DEF | N_WEAK_REF);
        uint8_t d[2] = {(uint8_t)desc, (uint8_t)(desc >> 8)};
        mx_bytes(&nlist, d, 2);
        mx_u64(&nlist, value);
    }
    for (uint32_t gi = 0; gi < ngot; gi++) {
        const char *name = mx_sym_name(obj, gots[gi].key);
        uint32_t strx = (uint32_t)strtab.len;
        mx_put_cstr(&strtab, name);
        undef_idx[gi] = nextdef + gi;
        mx_u32(&nlist, strx);
        mx_u8(&nlist, N_UNDF | N_EXT);
        mx_u8(&nlist, 0);
        mx_u8(&nlist, 0);
        mx_u8(&nlist, 0);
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
    if (dylib) mx_build_export_trie(&exports, obj, sec_addr, live, base);
    uint64_t rebase_off = mx_align(linkedit_off, 8);
    uint64_t bind_off = mx_align(rebase_off + rebase.len, 8);
    uint64_t export_off = mx_align(bind_off + bind.len, 8);
    uint64_t symoff = mx_align(export_off + exports.len, 8);
    uint64_t stroff = symoff + nlist.len;
    uint64_t indirect_off = mx_align(stroff + strtab.len, 8);
    uint64_t sig_off = mx_align(indirect_off + indirect.len, 16);
    uint8_t *sig = NULL;
    uint64_t sig_size = mx_codesign(NULL, sig_off, text_sec_size, identifier, !dylib, &sig);
    uint64_t linkedit_filesize = sig_off + sig_size - linkedit_off;
    uint64_t file_size = sig_off + sig_size;
    uint64_t data_const_addr = base + dc_off;
    uint64_t linkedit_addr = data_addr + data_vmsize;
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
    mx_segment_cmd(&cmds, "__DATA", data_addr, data_vm_end, data_off, data_filesize, 3, 3, 2, 0);
    mx_section_cmd(&cmds, "__data", "__DATA", data_addr, data_size, (uint32_t)data_off,
                   3, 0, 0, 0);
    mx_section_cmd(&cmds, "__bss", "__DATA", data_addr + bss_off_rel, bss_size, 0,
                   3, 0x1, 0, 0);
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
    mx_u32(&cmds, dylib ? (uint32_t)export_off : 0u);
    mx_u32(&cmds, dylib ? (uint32_t)exports.len : 0u);
    mx_u32(&cmds, 2); /* LC_SYMTAB */
    mx_u32(&cmds, 24);
    mx_u32(&cmds, (uint32_t)symoff);
    mx_u32(&cmds, nsyms);
    mx_u32(&cmds, (uint32_t)stroff);
    mx_u32(&cmds, (uint32_t)strtab.len);
    mx_u32(&cmds, 0xb); /* LC_DYSYMTAB */
    mx_u32(&cmds, 80);
    mx_u32(&cmds, 0); mx_u32(&cmds, 0);
    mx_u32(&cmds, 0); mx_u32(&cmds, nextdef);
    mx_u32(&cmds, nextdef); mx_u32(&cmds, nundef);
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
    mx_u32(&cmds, 0x1d); /* LC_CODE_SIGNATURE */
    mx_u32(&cmds, 16);
    mx_u32(&cmds, (uint32_t)sig_off);
    mx_u32(&cmds, (uint32_t)sig_size);
    if (cmds.len != cmds_size) {
        fprintf(stderr, "cfabric: internal Mach-O load-command size mismatch (%zu)\n", cmds.len);
        return false;
    }

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate Mach-O image");
    /* Header */
    mx_put32(file + 0, 0xfeedfacfu);
    mx_put32(file + 4, 0x0100000cu);
    mx_put32(file + 8, 0);
    mx_put32(file + 12, dylib ? 6u : 2u);
    mx_put32(file + 16, dylib ? 11u : 13u);
    mx_put32(file + 20, (uint32_t)cmds_size);
    mx_put32(file + 24, dylib ? 0x00100085u : 0x00200085u);
    mx_put32(file + 28, 0);
    memcpy(file + 32, cmds.p, cmds.len);
    memcpy(file + text_off, obj->sections[M_TEXT].contents, obj->sections[M_TEXT].header.size);
    if (const_size) memcpy(file + const_off, obj->sections[M_CONST].contents, (size_t)const_size);
    if (data_size) memcpy(file + data_off, obj->sections[M_DATA].contents, (size_t)data_size);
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

    /* Apply relocations in each data section. */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        if (si == M_BSS) continue;
        uint64_t file_base = si == M_TEXT ? text_off :
                             si == M_CONST ? const_off :
                             si == M_DATA ? data_off : 0;
        if (si == M_TLV || si == M_TLS || !file_base) continue;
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
                if (delta & 3) {
                    fprintf(stderr, "cfabric: unaligned Mach-O branch relocation\n");
                    return false;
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
            default:
                fprintf(stderr, "cfabric: unsupported ARM64 Mach-O relocation type %u\n", r.r_type);
                return false;
            }
        }
    }

    /* Code signature over the finished image. */
    uint8_t *sig2 = NULL;
    uint64_t sig2_size = mx_codesign(file, sig_off, text_sec_size, identifier, !dylib, &sig2);
    if (sig2_size != sig_size) {
        fprintf(stderr, "cfabric: internal Mach-O signature size mismatch\n");
        return false;
    }
    memcpy(file + sig_off, sig2, (size_t)sig2_size);
    free(sig);
    free(sig2);

    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        return false;
    }
    bool ok = fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size;
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: short write to '%s'\n", path);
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

bool cf_arm64_write_macho_executable(const char *path, const char *identifier) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return false;
    }
    bool ok = macho_link_image(&obj, path, identifier, false, NULL);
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
    bool ok = macho_link_image(&obj, path, identifier, true, install_name);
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
    obj->sections[M_TLV].header = (struct section_64){ .sectname = "__thread_vars", .segname = "__DATA",
        .flags = S_THREAD_LOCAL_VARIABLES };
    obj->sections[M_TLS].header = (struct section_64){ .sectname = "__thread_data", .segname = "__DATA",
        .flags = S_THREAD_LOCAL_REGULAR };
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

static bool mx_merge_append(MachObject *acc, const MachObject *tu) {
    uint32_t base[M_SECTION_COUNT] = {0};
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        uint32_t align = 1u << (tu->sections[si].header.align & 15u);
        uint32_t cur = (uint32_t)acc->sections[si].header.size;
        base[si] = (cur + align - 1u) & ~(align - 1u);
        if (tu->sections[si].header.align > acc->sections[si].header.align)
            acc->sections[si].header.align = tu->sections[si].header.align;
    }
    if (tu->sections[M_TLV].header.size || tu->sections[M_TLS].header.size) {
        fprintf(stderr, "cfabric: thread-local storage is not supported in self-contained Mach-O links\n");
        return false;
    }
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        uint32_t sz = (uint32_t)tu->sections[si].header.size;
        mx_merge_resize(acc, si, base[si] + sz);
        if (sz && si != M_BSS && si != M_TLV && si != M_TLS && tu->sections[si].contents)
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
            if (existing >= 0) {
                fprintf(stderr, "cfabric: duplicate symbol '%s' across objects\n", name);
                free(sym_map);
                return false;
            }
            uint32_t id = mx_merge_add_sym(acc, name);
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

int cf_arm64_link_files(const char *const *paths, int count, const char *out_path,
                        bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i"))))
            cf_die(0, "self-contained Mach-O linking supports C sources only ('%s')", paths[i]);
    }
    MachObject acc;
    mx_merge_init(&acc);
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    for (int i = 0; i < count; i++) {
        const char *source = cf_load_source(paths[i]);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            mx_merge_free(&acc);
            return 1;
        }
        cf_frontend_compile(CF_LANG_C, source, paths[i]);
        MachObject tu;
        if (!macho_build_object(&tu)) {
            macho_free_object(&tu);
            mx_merge_free(&acc);
            return 1;
        }
        bool merged = mx_merge_append(&acc, &tu);
        macho_free_object(&tu);
        if (!merged) {
            mx_merge_free(&acc);
            return 1;
        }
    }
    const char *ident = strrchr(out_path, '/');
    ident = ident ? ident + 1 : out_path;
    if (!ident[0]) ident = "a.out";
    bool ok = macho_link_image(&acc, out_path, ident, shared, out_path);
    mx_merge_free(&acc);
    if (ok) chmod(out_path, 0755);
    return ok ? 0 : 1;
}
