/* Module/crate graph scanning and name resolution support for the Rust
 * frontend. Included by parse.c so it can reuse the lexer and macro expander.
 *
 * All strings and arrays owned by the graph live in the RsModule arena and are
 * released with the module. Fixed limits are intentional: this frontend is a
 * small single-process compiler and reports clear errors when they are hit. */

extern bool s_mb_export_all_current;
extern int s_mb_expand_module;
#define RS_MG_MAX_MODULES 4096
#define RS_MG_MAX_ITEMS 32768
#define RS_MG_MAX_USES 32768
#define RS_MG_MAX_CRATES 64
#define RS_MG_MAX_PATH 16

enum {
    RS_MG_ITEM_FN = 1,
    RS_MG_ITEM_STRUCT,
    RS_MG_ITEM_ENUM,
    RS_MG_ITEM_CONST,
    RS_MG_ITEM_TRAIT,
    RS_MG_ITEM_MODULE,
    RS_MG_ITEM_ALIAS,
    RS_MG_ITEM_MACRO,
    RS_MG_ITEM_BUILTIN,
    RS_MG_ITEM_PRIMITIVE
};

enum {
    RS_MG_VIS_PRIVATE = 0,
    RS_MG_VIS_CRATE = 1,
    RS_MG_VIS_PUB = 2,
    RS_MG_VIS_RESTRICTED = 3
};

typedef struct {
    const char *name;
    size_t len;
    const char *mangled;
    size_t mlen;
    int kind;
    unsigned vis;
    int home_module;
    int target_module; /* for modules and imported module aliases */
    int vis_target_module; /* visibility-restriction target for pub(in/super) */
    int origin;        /* 0 declared, 1 imported alias */
    int extern_crate_alias; /* `extern crate foo as bar` binding */
    int line;
    int col;
} RsMgItem;

typedef struct {
    int module;
    unsigned pub_vis;
    int vis_target_module;
    int is_glob;
    const char *segs[RS_MG_MAX_PATH];
    size_t lens[RS_MG_MAX_PATH];
    size_t seg_count;
    const char *alias;
    size_t alias_len;
    int line;
    int col;
    int resolved;
    int target_module;
    int builtin_glob;
    const char *enum_glob;
    size_t enum_glob_len;
} RsMgUse;

typedef struct {
    const char *name;
    size_t name_len;
    char *dir;
    char *path;
    const char *source;
    const char *original_source;
    const int *line_map;
    int line_map_count;
    int parent;
    int crate;
    int mangle_id; /* stable module id derived from crate + module path */
    int parsed;
    int disabled;
} RsMgModule;

typedef struct {
    const char *name;
    size_t name_len;
    int root_module;
    const char *import_name;
    unsigned long deps_mask;
    int trusted;
    bool no_core, no_std, no_implicit_prelude, coherence_core;
    int prelude_use; /* one-based index of the crate prelude glob */
} RsMgCrate;

typedef struct {
    int module_count;
    int item_count;
    int use_count;
    int crate_count;
    int root_crate;
    int root_module;
    int order[RS_MG_MAX_CRATES];
    int lower_crate; /* -1 lowers every non-trusted crate */
    int lower_mask_for; /* cached lower_crate for dependency-closure masks */
    unsigned long lower_deps_mask;
    unsigned long lower_consumers_mask;
    RsMgModule modules[RS_MG_MAX_MODULES];
    RsMgItem items[RS_MG_MAX_ITEMS];
    RsMgUse uses[RS_MG_MAX_USES];
    RsMgCrate crates[RS_MG_MAX_CRATES];
    char *status_path;
    int proc_macro_count;
    char proc_macro_names[128][64];
    int env_count;
    struct {
        char crate_name[64];
        char name[128];
        const char *value;
    } envs[512];
} RsMgGraph;

typedef struct {
    int kind;
    const char *mangled;
    size_t mlen;
    int target_module;
    int home_module;
} RsMgResolved;

/* Enum variants recorded at scan time for glob re-export lookup
 * (`pub use Bar::*`): variants are not module items. */
typedef struct {
    int module;
    unsigned vis;
    const char *enum_name;
    size_t enum_len;
    const char *var_name;
    size_t var_len;
} RsMgVariant;
static RsMgVariant s_mg_variants[8192];
static size_t s_mg_variant_count;

static RsMgGraph s_mg;
static int s_parse_module_id;

#define RS_MG_ITEM_BUCKETS 65536
static int s_mg_item_buckets[RS_MG_ITEM_BUCKETS];
static int s_mg_item_tails[RS_MG_ITEM_BUCKETS];
static int s_mg_item_next[RS_MG_MAX_ITEMS];
static int s_mg_item_indexed;
static int s_mg_mod_use_head[RS_MG_MAX_MODULES];
static int s_mg_mod_use_tail[RS_MG_MAX_MODULES];
static int s_mg_use_next[RS_MG_MAX_USES];
static int s_mg_use_indexed;

static inline unsigned mg_item_bucket(int mod_id, const char *name, size_t len) {
    unsigned long long h = 1469598103934665603ULL ^ (unsigned long long)(unsigned)mod_id;
    h *= 1099511628211ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)name[i];
        h *= 1099511628211ULL;
    }
    return (unsigned)(h & (RS_MG_ITEM_BUCKETS - 1));
}

static inline void mg_item_index_sync(void) {
    if (s_mg_item_indexed == s_mg.item_count) return;
    if (s_mg_item_indexed > s_mg.item_count) {
        memset(s_mg_item_buckets, -1, sizeof(s_mg_item_buckets));
        memset(s_mg_item_tails, -1, sizeof(s_mg_item_tails));
        s_mg_item_indexed = 0;
    }
    for (int i = s_mg_item_indexed; i < s_mg.item_count; i++) {
        const RsMgItem *item = &s_mg.items[i];
        unsigned b = mg_item_bucket(item->home_module, item->name, item->len);
        s_mg_item_next[i] = -1;
        if (s_mg_item_tails[b] >= 0) s_mg_item_next[s_mg_item_tails[b]] = i;
        else s_mg_item_buckets[b] = i;
        s_mg_item_tails[b] = i;
    }
    s_mg_item_indexed = s_mg.item_count;
}

static inline void mg_use_index_sync(void) {
    if (s_mg_use_indexed == s_mg.use_count) return;
    if (s_mg_use_indexed > s_mg.use_count) {
        memset(s_mg_mod_use_head, -1, sizeof(s_mg_mod_use_head));
        memset(s_mg_mod_use_tail, -1, sizeof(s_mg_mod_use_tail));
        s_mg_use_indexed = 0;
    }
    for (int i = s_mg_use_indexed; i < s_mg.use_count; i++) {
        int m = s_mg.uses[i].module;
        s_mg_use_next[i] = -1;
        if (m >= 0 && m < RS_MG_MAX_MODULES) {
            if (s_mg_mod_use_tail[m] >= 0) s_mg_use_next[s_mg_mod_use_tail[m]] = i;
            else s_mg_mod_use_head[m] = i;
            s_mg_mod_use_tail[m] = i;
        }
    }
    s_mg_use_indexed = s_mg.use_count;
}
static int mg_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int mg_hex_decode(const char *hex, char *out, size_t out_size) {
    size_t n = strlen(hex);
    if ((n & 1) || n / 2 >= out_size) return -1;
    for (size_t i = 0; i < n; i += 2) {
        int hi = mg_hex_nibble(hex[i]);
        int lo = mg_hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i / 2] = (char)((hi << 4) | lo);
    }
    out[n / 2] = '\0';
    return 0;
}

static int mg_env_lookup_crate(const char *crate, const char *name,
                               size_t name_len, const char **out) {
    if (!crate) return 0;
    for (int i = 0; i < s_mg.env_count; i++) {
        if (strcmp(s_mg.envs[i].crate_name, crate) == 0 &&
            rs_slice_eq(s_mg.envs[i].name, strlen(s_mg.envs[i].name),
                        name, name_len)) {
            *out = s_mg.envs[i].value;
            return 1;
        }
    }
    return 0;
}

static int mg_env_lookup_module(int module_id, const char *name,
                                size_t name_len, const char **out) {
    if (module_id < 0 || module_id >= s_mg.module_count) return 0;
    int ci = s_mg.modules[module_id].crate;
    if (ci < 0 || ci >= s_mg.crate_count || !s_mg.crates[ci].name) return 0;
    return mg_env_lookup_crate(s_mg.crates[ci].name, name, name_len, out);
}


static const char *s_crate_graph_file;

static char *mg_arena_copy(RsArena *arena, const char *text, size_t length) {
    char *copy = (char *)rs_alloc(arena, length + 1);
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static int mg_text_eq(const char *text, size_t length, const char *literal) {
    size_t lit_len = strlen(literal);
    return rs_slice_eq(text, length, literal, lit_len);
}

static char *mg_path_dirname(RsArena *arena, const char *path) {
    if (!path || !path[0]) return mg_arena_copy(arena, ".", 1);
    const char *slash = strrchr(path, '/');
    if (!slash) return mg_arena_copy(arena, ".", 1);
    if (slash == path) return mg_arena_copy(arena, "/", 1);
    return mg_arena_copy(arena, path, (size_t)(slash - path));
}

static char *mg_path_join(RsArena *arena, const char *left, const char *right,
                          size_t right_len) {
    size_t left_len = strlen(left);
    int slash = left_len > 0 && left[left_len - 1] != '/';
    char *joined = (char *)rs_alloc(arena, left_len + (size_t)slash + right_len + 1);
    size_t used = 0;
    if (left_len) {
        memcpy(joined, left, left_len);
        used = left_len;
    }
    if (slash) joined[used++] = '/';
    memcpy(joined + used, right, right_len);
    joined[used + right_len] = '\0';
    return joined;
}

typedef struct {
    int module;
    const char *alias;
    size_t alias_len;
    const char *enum_name;
    size_t enum_len;
    const char *var_name;
    size_t var_len;
} RsMgVarAlias;

static RsMgVarAlias s_mg_var_aliases[128];
static int s_mg_var_alias_count = 0;

/* `extern crate self as name;` makes `name` another path to this crate root. */
typedef struct {
    const char *name;
    size_t len;
    int module;
} RsMgModAlias;

static RsMgModAlias s_mg_mod_aliases[16];
static int s_mg_mod_alias_count = 0;

static int mg_find_mod_alias(const char *name, size_t len) {
    for (int i = 0; i < s_mg_mod_alias_count; i++)
        if (rs_slice_eq(s_mg_mod_aliases[i].name, s_mg_mod_aliases[i].len, name, len))
            return s_mg_mod_aliases[i].module;
    return -1;
}

static const RsMgVarAlias *mg_find_var_alias(int module_id, const char *name, size_t len) {
    for (int i = 0; i < s_mg_var_alias_count; i++) {
        if (s_mg_var_aliases[i].module == module_id &&
            rs_slice_eq(s_mg_var_aliases[i].alias, s_mg_var_aliases[i].alias_len, name, len))
            return &s_mg_var_aliases[i];
    }
    return NULL;
}

static void mg_reset(void) {
    s_mg_variant_count = 0;
    s_mg_var_alias_count = 0;
    s_mg_mod_alias_count = 0;
    memset(&s_mg, 0, sizeof(s_mg));
    memset(s_mg_item_buckets, -1, sizeof(s_mg_item_buckets));
    memset(s_mg_item_tails, -1, sizeof(s_mg_item_tails));
    s_mg_item_indexed = 0;
    memset(s_mg_mod_use_head, -1, sizeof(s_mg_mod_use_head));
    memset(s_mg_mod_use_tail, -1, sizeof(s_mg_mod_use_tail));
    s_mg_use_indexed = 0;
    s_mg.root_crate = 0;
    s_mg.root_module = 0;
    s_mg.lower_crate = -1;
    s_mg.lower_mask_for = -2;
    s_parse_module_id = 0;
}

static char *mg_read_file(RsArena *arena, const char *path, int line, int col,
                          const char *what, int *ok) {
    if (ok) *ok = 0;
    FILE *file = cf_safe_fopen(path);
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *buffer = (char *)rs_alloc(arena, (size_t)size + 1);
    size_t got = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    if (got != (size_t)size) return NULL;
    buffer[got] = '\0';
    (void)line;
    (void)col;
    (void)what;
    if (ok) *ok = 1;
    return buffer;
}

static int mg_find_crate(const char *name, size_t len) {
    for (int i = 0; i < s_mg.crate_count; i++) {
        if (rs_slice_eq(s_mg.crates[i].name, s_mg.crates[i].name_len, name, len))
            return i;
    }
    return -1;
}

/* A versioned graph ID can have the same Rust spelling as another
 * crate. Resolve that spelling only within the caller's dependency set. */
static int mg_find_import(int owner, const char *name, size_t len) {
    if (owner >= 0 && owner < s_mg.crate_count) {
        for (int i = 0; i < s_mg.crate_count; i++) {
            const char *alias = s_mg.crates[i].import_name;
            if (alias && (s_mg.crates[owner].deps_mask & (1UL << i)) &&
                rs_slice_eq(alias, strlen(alias), name, len)) return i;
        }
    }
    return mg_find_crate(name, len);
}

static int mg_module_crate(int module) {
    if (module < 0 || module >= s_mg.module_count) return 0;
    return s_mg.modules[module].crate;
}

static int mg_crate_root_module(int crate) {
    if (crate < 0 || crate >= s_mg.crate_count) return -1;
    return s_mg.crates[crate].root_module;
}

static int mg_is_descendant(int child, int ancestor) {
    int current = child;
    while (current >= 0 && current < s_mg.module_count) {
        if (current == ancestor) return 1;
        current = s_mg.modules[current].parent;
    }
    return 0;
}

static char *mg_expand_bitflags(RsArena *arena, const char *src);
static char *mg_expand_includes(RsArena *arena, const char *src,
                                const char *cur_path, const char *crate_name,
                                int depth);

typedef struct {
    const char *p;
    size_t len;
    unsigned long hash;
} MgSourceLine;

static size_t mg_split_source_lines(const char *src, MgSourceLine **out) {
    size_t cap = 32, count = 0;
    MgSourceLine *lines = (MgSourceLine *)malloc(cap * sizeof(*lines));
    if (!lines) return 0;
    const char *p = src ? src : "";
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        size_t len = (size_t)(e - p);
        while (len > 0 && p[len - 1] == '\r') len--;
        unsigned long h = 1469598103934665603ULL;
        for (size_t i = 0; i < len; i++) {
            h ^= (unsigned char)p[i];
            h *= 1099511628211ULL;
        }
        if (count == cap) {
            cap *= 2;
            MgSourceLine *grown = (MgSourceLine *)realloc(lines, cap * sizeof(*lines));
            if (!grown) { free(lines); return 0; }
            lines = grown;
        }
        lines[count++] = (MgSourceLine){p, len, h};
        if (*e == '\n') {
            p = e + 1;
            if (!*p) {
                if (count == cap) {
                    cap *= 2;
                    MgSourceLine *grown = (MgSourceLine *)realloc(lines, cap * sizeof(*lines));
                    if (!grown) { free(lines); return 0; }
                    lines = grown;
                }
                lines[count++] = (MgSourceLine){p, 0, 1469598103934665603ULL};
                break;
            }
        } else break;
    }
    *out = lines;
    return count;
}

static bool mg_source_line_eq(const MgSourceLine *a, const MgSourceLine *b) {
    return a->len == b->len &&
           (a->len == 0 || memcmp(a->p, b->p, a->len) == 0);
}

/* Build a conservative line map from expanded source back to the original
 * source. Unique unchanged lines are anchors; lines inserted by macro
 * expansion map proportionally across the original span they replaced. */
static const int *mg_build_line_map(RsArena *arena, const char *orig_src,
                                    const char *expanded_src, int *out_count) {
    *out_count = 0;
    if (!orig_src || !expanded_src) return NULL;
    MgSourceLine *orig = NULL, *exp = NULL;
    size_t no = mg_split_source_lines(orig_src, &orig);
    size_t ne = mg_split_source_lines(expanded_src, &exp);
    if (!no || !ne) { free(orig); free(exp); return NULL; }
    typedef struct {
        unsigned long hash;
        int idx;
        bool dup;
    } MgHashSlot;
    size_t hsize = 1;
    while (hsize < no * 2 + 8) hsize <<= 1;
    MgHashSlot *table = (MgHashSlot *)malloc(hsize * sizeof(*table));
    if (!table) { free(orig); free(exp); return NULL; }
    for (size_t i = 0; i < hsize; i++) {
        table[i].hash = 0;
        table[i].idx = -1;
        table[i].dup = false;
    }
    for (size_t i = 0; i < no; i++) {
        if (orig[i].len == 0) continue;
        size_t slot = (size_t)orig[i].hash & (hsize - 1);
        for (size_t probe = 0; probe < hsize; probe++) {
            MgHashSlot *hs = &table[slot];
            if (hs->idx == -1) {
                hs->hash = orig[i].hash;
                hs->idx = (int)i;
                hs->dup = false;
                break;
            }
            if (hs->hash == orig[i].hash &&
                mg_source_line_eq(&orig[hs->idx], &orig[i])) {
                hs->dup = true;
                break;
            }
            slot = (slot + 1) & (hsize - 1);
        }
    }
    typedef struct { long ei; long oi; } MgAnchor;
    MgAnchor *anchors = (MgAnchor *)malloc((ne + 2) * sizeof(*anchors));
    if (!anchors) { free(table); free(orig); free(exp); return NULL; }
    size_t ac = 0;
    anchors[ac++] = (MgAnchor){-1, -1};
    long last_oi = -1;
    for (size_t ei = 0; ei < ne; ei++) {
        if (exp[ei].len == 0) continue;
        size_t slot = (size_t)exp[ei].hash & (hsize - 1);
        int found = -1;
        for (size_t probe = 0; probe < hsize; probe++) {
            const MgHashSlot *hs = &table[slot];
            if (hs->idx == -1) break;
            if (!hs->dup && hs->hash == exp[ei].hash &&
                mg_source_line_eq(&orig[hs->idx], &exp[ei])) {
                found = hs->idx;
                break;
            }
            slot = (slot + 1) & (hsize - 1);
        }
        if (found >= 0 && found > last_oi) {
            anchors[ac++] = (MgAnchor){(long)ei, found};
            last_oi = found;
        }
    }
    anchors[ac++] = (MgAnchor){(long)ne, (long)no};
    int *map = (int *)rs_alloc(arena, ne * sizeof(*map));
    if (!map) { free(anchors); free(table); free(orig); free(exp); return NULL; }
    for (size_t ai = 0; ai + 1 < ac; ai++) {
        long pe = anchors[ai].ei, po = anchors[ai].oi;
        long ce = anchors[ai + 1].ei, co = anchors[ai + 1].oi;
        if (ce <= pe) continue;
        if (po >= 0 && ce - pe == 1 && co - po == 1) {
            map[pe] = (int)(po + 1);
            continue;
        }
        long e_first = pe + 1;
        long e_last = ce - 1;
        long e_count = ce - e_first;
        long o_first = po + 1;
        long o_count = co - o_first;
        for (long ei = e_first; ei <= e_last; ei++) {
            long rel = ei - e_first;
            long oi;
            if (o_count > 0)
                oi = o_first + (e_count > 0 ? (rel * o_count) / e_count : 0);
            else if (po >= 0)
                oi = po;
            else if (co < (long)no)
                oi = co;
            else
                oi = no > 0 ? (long)no - 1 : 0;
            if (oi < 0) oi = 0;
            if (oi >= (long)no) oi = (long)no - 1;
            map[ei] = (int)(oi + 1);
        }
        if (ce < (long)ne) map[ce] = (int)(co + 1);
    }
    free(anchors); free(table); free(orig); free(exp);
    *out_count = (int)ne;
    return map;
}

static void mg_register_source_maps(RsModule *mod) {
    if (!mod) return;
    for (int i = 0; i < s_mg.module_count; i++) {
        RsMgModule *m = &s_mg.modules[i];
        if (!m->original_source || !m->source || m->line_map) continue;
        if (!strcmp(m->original_source, m->source)) continue;
        int count = 0;
        const int *map = mg_build_line_map(&mod->arena, m->original_source,
                                           m->source, &count);
        if (!map || count <= 0) continue;
        m->line_map = map;
        m->line_map_count = count;
        cf_diag_register_source_map(m->path, m->source, m->original_source,
                                    map, count);
    }
}

static unsigned mg_hash_mix(unsigned h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}
static int mg_module_stable_id(RsModule *mod, int parent, int crate,
                               const char *name, size_t name_len) {
    unsigned h = 2166136261u;
    if (parent >= 0 && parent < s_mg.module_count) {
        unsigned pid = (unsigned)s_mg.modules[parent].mangle_id;
        unsigned char tag = 'M';
        h = mg_hash_mix(h, &tag, 1);
        h = mg_hash_mix(h, &pid, sizeof(pid));
    } else {
        const char *crate_name = (crate >= 0 && crate < s_mg.crate_count &&
                                  s_mg.crates[crate].name)
                                     ? s_mg.crates[crate].name : "main";
        unsigned char tag = 'R';
        h = mg_hash_mix(h, &tag, 1);
        h = mg_hash_mix(h, crate_name, strlen(crate_name));
    }
    h = mg_hash_mix(h, name ? name : "", name_len);
    h &= 0x7fffffffu;
    return (int)(h ? h : 1u);
}
static int mg_new_module(RsModule *mod, int parent, int crate,
                         const char *name, size_t name_len, const char *dir,
                         const char *path, const char *source,
                         const char *original_source, int line, int col) {
    if (s_mg.module_count >= RS_MG_MAX_MODULES)
        cf_micro_diag_error_at(line, col, "too many modules (max %d)",
                               RS_MG_MAX_MODULES);
    int id = s_mg.module_count++;
    RsMgModule *m = &s_mg.modules[id];
    memset(m, 0, sizeof(*m));
    m->name = mg_arena_copy(&mod->arena, name, name_len);
    m->name_len = name_len;
    m->dir = mg_arena_copy(&mod->arena, dir, strlen(dir));
    m->path = mg_arena_copy(&mod->arena, path ? path : "", path ? strlen(path) : 0);
    const char *crate_name = (crate >= 0 && crate < s_mg.crate_count &&
                              s_mg.crates[crate].name)
                                 ? s_mg.crates[crate].name : NULL;
    const char *with_inc = (path && path[0])
        ? mg_expand_includes(&mod->arena, source ? source : "", path,
                             crate_name, 0)
        : (source ? source : "");
    m->source = mg_expand_bitflags(&mod->arena, with_inc);
    m->original_source = original_source;
    m->parent = parent;
    m->crate = crate;
    m->mangle_id = mg_module_stable_id(mod, parent, crate, name, name_len);
    m->parsed = 0;
    return id;
}

static char *mg_mangle_decl(RsModule *mod, int module, const char *name,
                            size_t len, size_t *out_len) {
    if (module == s_mg.root_module) {
        char *copy = mg_arena_copy(&mod->arena, name, len);
        *out_len = len;
        return copy;
    }
    char prefix[32];
    int mid = (module >= 0 && module < s_mg.module_count)
                  ? s_mg.modules[module].mangle_id : module;
    int n = snprintf(prefix, sizeof(prefix), "_rs_m%d__", mid);
    size_t mlen = (size_t)n + len;
    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, prefix, (size_t)n);
    memcpy(mangled + n, name, len);
    mangled[mlen] = '\0';
    *out_len = mlen;
    return mangled;
}

static bool s_mg_rescan = false;
static int s_mg_scan_current_module = -1;
static int s_mg_vis_target_module = -1;
static int mg_lookup_path(int from_module, const char *const *segs,
                          const size_t *lens, size_t count,
                          RsMgResolved *out, char *err, size_t errsz);
static void mg_add_decl(RsModule *mod, int module, const char *name, size_t len,
                        int kind, unsigned vis, int line, int col,
                        int target_module) {
    if (s_mg.item_count >= RS_MG_MAX_ITEMS)
        cf_micro_diag_error_at(line, col, "too many module items (max %d)",
                               RS_MG_MAX_ITEMS);
    int new_ns = kind == RS_MG_ITEM_MACRO ? 2 :
                 (kind == RS_MG_ITEM_FN || kind == RS_MG_ITEM_CONST) ? 1 : 0;
    mg_item_index_sync();
    unsigned decl_b = mg_item_bucket(module, name, len);
    for (int i = s_mg_item_buckets[decl_b]; i >= 0; i = s_mg_item_next[i]) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module == module && item->origin == 0 &&
            rs_slice_eq(item->name, item->len, name, len)) {
            int old_ns = item->kind == RS_MG_ITEM_MACRO ? 2 :
                         (item->kind == RS_MG_ITEM_FN ||
                          item->kind == RS_MG_ITEM_CONST) ? 1 : 0;
            /* Rust type, value and macro namespaces are separate. */
            /* A module and a type may share a name (2015-era rustc
             * accepted `mod Foo {}` alongside `struct Foo;`). */
            if ((kind == RS_MG_ITEM_MODULE ||

                 item->kind == RS_MG_ITEM_MODULE) &&

                kind != item->kind)

                continue;

            if (new_ns != old_ns) {
                bool ctor_clash =
                    (item->kind == RS_MG_ITEM_STRUCT &&
                     item->target_module == -2 &&
                     (kind == RS_MG_ITEM_FN || kind == RS_MG_ITEM_CONST)) ||
                    (kind == RS_MG_ITEM_STRUCT && target_module == -2 &&
                     (item->kind == RS_MG_ITEM_FN ||
                      item->kind == RS_MG_ITEM_CONST));
                if (!ctor_clash) continue;
                if (s_mg_rescan) return;
                cf_micro_diag_error_at(line, col,
                                       "the name '%.*s' is defined multiple times in this module",
                                       (int)len, name);
            }
            if (s_mg_rescan) return;
            cf_micro_diag_error_at(line, col,
                                   "the name '%.*s' is defined multiple times in this module",
                                   (int)len, name);
        }
    }
    int vis_target = -1;
    if (vis == RS_MG_VIS_RESTRICTED) {
        vis_target = s_mg_vis_target_module;
        if (kind != RS_MG_ITEM_MODULE && target_module >= 0)
            vis_target = target_module;
        if (kind != RS_MG_ITEM_MODULE && target_module < 0)
            target_module = vis_target;
    }
    RsMgItem *item = &s_mg.items[s_mg.item_count++];
    memset(item, 0, sizeof(*item));
    item->name = mg_arena_copy(&mod->arena, name, len);
    item->len = len;
    item->kind = kind;
    item->vis = vis;
    item->home_module = module;
    item->target_module = target_module;
    item->vis_target_module = vis_target;
    item->origin = 0;
    item->line = line;
    item->col = col;
    if (kind != RS_MG_ITEM_MODULE) {
        item->mangled = mg_mangle_decl(mod, module, name, len, &item->mlen);
    }
}

static void mg_record_use(RsModule *mod, int module, unsigned pub_vis,
                          int is_glob, const char *const *segs,
                          const size_t *lens, size_t count, const char *alias,
                          size_t alias_len, int line, int col) {

    mg_use_index_sync();
    if (module >= 0 && module < RS_MG_MAX_MODULES) {
        for (int i = s_mg_mod_use_head[module]; i >= 0; i = s_mg_use_next[i]) {
            const RsMgUse *old = &s_mg.uses[i];
            if (old->module == module && old->is_glob == is_glob &&
                old->seg_count == count && old->alias_len == alias_len &&
                !memcmp(old->alias, alias ? alias : "", alias_len)) {
                bool same = true;
                for (size_t j = 0; j < count; j++)
                    if (old->lens[j] != lens[j] ||
                        memcmp(old->segs[j], segs[j], lens[j]))
                        same = false;
                if (same) return;
            }
        }
    }
    if (s_mg.use_count >= RS_MG_MAX_USES)
        cf_micro_diag_error_at(line, col, "too many use declarations (max %d)",
                               RS_MG_MAX_USES);
    RsMgUse *use = &s_mg.uses[s_mg.use_count++];
    memset(use, 0, sizeof(*use));
    use->module = module;
    use->pub_vis = pub_vis;
    use->vis_target_module = pub_vis == RS_MG_VIS_RESTRICTED ? s_mg_vis_target_module : -1;
    use->is_glob = is_glob;
    use->seg_count = count;
    for (size_t i = 0; i < count; i++) {
        use->segs[i] = mg_arena_copy(&mod->arena, segs[i], lens[i]);
        use->lens[i] = lens[i];
    }
    use->alias = mg_arena_copy(&mod->arena, alias ? alias : "", alias_len);
    use->alias_len = alias_len;
    use->line = line;
    use->col = col;
}

/* ------------------------------------------------------------------ */
/* Prescan token helpers                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *segs[RS_MG_MAX_PATH];
    size_t lens[RS_MG_MAX_PATH];
    size_t count;
} MgPath;

static RsTok *mcur(RsLexer *lex) {
    return &lex->cur;
}

static void madv(RsLexer *lex) {
    rs_lex_next(lex);
}

static int mmatch(RsLexer *lex, RsTokKind kind) {
    if (mcur(lex)->kind == kind) {
        madv(lex);
        return 1;
    }
    return 0;
}

static RsTok mexpect_tok(RsLexer *lex, RsTokKind kind, const char *what) {
    RsTok tok = *mcur(lex);
    if (tok.kind != kind)
        cf_micro_diag_error_at(tok.span.line, tok.span.col, "expected %s, got %s",
                               what, rs_tok_name(tok.kind));
    madv(lex);
    return tok;
}

static void mskip_braces(RsLexer *lex);
static void mskip_to_semi(RsLexer *lex);
static void mskip_item(RsLexer *lex);

static int mskip_attributes_ex(RsLexer *lex, const char **path_attr,
                               size_t *path_attr_len, int *macro_export,
                               int *prelude, int inner_only) {
    int enabled = 1;
    if (path_attr) *path_attr = NULL;
    if (path_attr_len) *path_attr_len = 0;
    if (macro_export) *macro_export = 0;
    if (prelude) *prelude = 0;
    while (mcur(lex)->kind == RS_TOK_HASH) {
        if (inner_only) {
            RsLexer probe = *lex;
            madv(&probe);
            if (mcur(&probe)->kind != RS_TOK_BANG) break;
        }
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_BANG) madv(lex);
        if (mcur(lex)->kind != RS_TOK_LBRACKET)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "expected '[' after '#'");
        madv(lex);
        RsTok toks[1024];
        size_t count = 0;
        int depth = 1;
        while (depth > 0) {
            if (mcur(lex)->kind == RS_TOK_EOF)
                cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                       "unterminated attribute");
            if (mcur(lex)->kind == RS_TOK_LBRACKET) depth++;
            else if (mcur(lex)->kind == RS_TOK_RBRACKET) {
                depth--;
                if (depth == 0) {
                    madv(lex);
                    break;
                }
            }
            if (depth > 0 && count < sizeof(toks) / sizeof(toks[0]))
                toks[count++] = *mcur(lex);
            madv(lex);
        }
        if (count >= 2 && toks[0].kind == RS_TOK_ID &&
            mg_text_eq(toks[0].text, toks[0].text_len, "cfg")) {
            if (!rs_cfg_eval_tokens(toks + 1, count - 1)) enabled = 0;
        }
        size_t attr_start = 0;
        size_t attr_end = count;
        if (count >= 4 && toks[0].kind == RS_TOK_ID &&
            mg_text_eq(toks[0].text, toks[0].text_len, "cfg_attr") &&
            toks[1].kind == RS_TOK_LPAREN) {
            int depth = 0;
            size_t comma = count;
            for (size_t ti = 1; ti < count; ti++) {
                if (toks[ti].kind == RS_TOK_LPAREN ||
                    toks[ti].kind == RS_TOK_LBRACKET)
                    depth++;
                else if (toks[ti].kind == RS_TOK_RPAREN ||
                         toks[ti].kind == RS_TOK_RBRACKET) {
                    depth--;
                    if (depth == 0) break;
                } else if (toks[ti].kind == RS_TOK_COMMA && depth == 1) {
                    comma = ti;
                    break;
                }
            }
            if (comma < count - 1) {
                RsTok wrapped[1024];
                size_t wn = 0;
                if (comma - 2 + 2 < 1024) {
                    memset(&wrapped[0], 0, sizeof(wrapped[0]));
                    wrapped[wn++].kind = RS_TOK_LPAREN;
                    for (size_t ti = 2; ti < comma && wn < 1023; ti++)
                        wrapped[wn++] = toks[ti];
                    memset(&wrapped[wn], 0, sizeof(wrapped[wn]));
                    wrapped[wn++].kind = RS_TOK_RPAREN;
                    if (rs_cfg_eval_tokens(wrapped, wn)) {
                        attr_start = comma + 1;
                        attr_end = count;
                        if (attr_end > attr_start &&
                            toks[attr_end - 1].kind == RS_TOK_RPAREN)
                            attr_end--;
                    } else {
                        attr_start = attr_end = 0;
                    }
                }
            }
            if (attr_start == 0) {
                /* Condition false: no nested attribute to apply. */
            }
        }
        if (attr_end > attr_start && toks[attr_start].kind == RS_TOK_ID) {
            const RsTok *at = toks + attr_start;
            size_t an = attr_end - attr_start;
            if (an >= 3 && mg_text_eq(at[0].text, at[0].text_len, "path") &&
                at[1].kind == RS_TOK_EQ && at[2].kind == RS_TOK_STR) {
                if (path_attr) *path_attr = at[2].text;
                if (path_attr_len) *path_attr_len = at[2].text_len;
            }
            if (mg_text_eq(at[0].text, at[0].text_len, "macro_export") ||
                mg_text_eq(at[0].text, at[0].text_len, "macro_use")) {
                if (macro_export) *macro_export = 1;
            }
            if (prelude && an == 1 &&
                mg_text_eq(at[0].text, at[0].text_len, "prelude_import"))
                *prelude = 1;
            if (an >= 2 && mg_text_eq(at[0].text, at[0].text_len, "cfg")) {
                if (!rs_cfg_eval_tokens(at + 1, an - 1)) enabled = 0;
            }
        }
    }
    return enabled;
}

static int mskip_attributes(RsLexer *lex, const char **path_attr,
                            size_t *path_attr_len, int *macro_export,
                            int *prelude) {
    return mskip_attributes_ex(lex, path_attr, path_attr_len, macro_export,
                               prelude, 0);
}

static int mskip_inner_attributes(RsLexer *lex) {
    const char *path_attr = NULL;
    size_t path_attr_len = 0;
    int macro_export = 0;
    int prelude = 0;
    return mskip_attributes_ex(lex, &path_attr, &path_attr_len,
                               &macro_export, &prelude, 1);
}

static void mskip_angle_args(RsLexer *lex) {
    if (mcur(lex)->kind != RS_TOK_LT) return;
    int adepth = 1;
    madv(lex);
    while (adepth > 0 && mcur(lex)->kind != RS_TOK_EOF) {
        RsTokKind kk = mcur(lex)->kind;
        if (kk == RS_TOK_LT || kk == RS_TOK_LBRACE ||
            kk == RS_TOK_LPAREN || kk == RS_TOK_LBRACKET) adepth++;
        else if (kk == RS_TOK_GT) adepth--;
        else if (kk == RS_TOK_SHR) adepth -= 2;
        else if (kk == RS_TOK_RBRACE || kk == RS_TOK_RPAREN ||
                 kk == RS_TOK_RBRACKET) adepth--;
        madv(lex);
    }
}
static void mskip_disabled_item(RsLexer *lex, RsTokKind kind) {
    if (kind == RS_TOK_MOD) {
        madv(lex);
        (void)mexpect_tok(lex, RS_TOK_ID, "module name");
        if (mmatch(lex, RS_TOK_SEMI)) return;
        if (mcur(lex)->kind == RS_TOK_LBRACE) {
            mskip_braces(lex);
            return;
        }
        cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                               "expected ';' or '{' after module name");
    }
    if (kind == RS_TOK_USE) {
        madv(lex);
        mskip_to_semi(lex);
        return;
    }
    /* Disabled item with leading modifiers, e.g.
     * `pub unsafe extern "C" fn ... { ... }` or `const fn ...`. */
    if (kind == RS_TOK_ID || kind == RS_TOK_CONST) {
        RsLexer probe = *lex;
        int saw_mod = 0;
        for (;;) {
            RsTok t = *mcur(&probe);
            if (t.kind == RS_TOK_CONST ||
                (t.kind == RS_TOK_ID &&
                 (mg_text_eq(t.text, t.text_len, "unsafe") ||
                  mg_text_eq(t.text, t.text_len, "async") ||
                  mg_text_eq(t.text, t.text_len, "const")))) {
                madv(&probe);
                saw_mod = 1;
                continue;
            }
            if (t.kind == RS_TOK_ID &&
                mg_text_eq(t.text, t.text_len, "extern")) {
                madv(&probe);
                saw_mod = 1;
                if (mcur(&probe)->kind == RS_TOK_STR) madv(&probe);
                continue;
            }
            break;
        }
        if (saw_mod) {
            RsTokKind k = mcur(&probe)->kind;
            if (k == RS_TOK_FN || k == RS_TOK_STRUCT || k == RS_TOK_ENUM ||
                k == RS_TOK_TRAIT || k == RS_TOK_IMPL) {
                *lex = probe;
                madv(lex);
                if (mcur(lex)->kind == RS_TOK_ID) madv(lex);
                mskip_angle_args(lex);
                mskip_item(lex);
                return;
            }
            if (k == RS_TOK_LBRACE) {
                *lex = probe;
                mskip_braces(lex);
                return;
            }
        }
    }
    if (kind == RS_TOK_FN || kind == RS_TOK_STRUCT || kind == RS_TOK_ENUM ||
        kind == RS_TOK_TRAIT || kind == RS_TOK_IMPL) {
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_ID) madv(lex);
        mskip_angle_args(lex);
        mskip_item(lex);
        return;
    }
    if (kind == RS_TOK_ID && mcur(lex)->text_len == 6 &&
        memcmp(mcur(lex)->text, "unsafe", 6) == 0) {
        madv(lex);
        kind = mcur(lex)->kind;
        if (kind == RS_TOK_FN || kind == RS_TOK_STRUCT ||
            kind == RS_TOK_ENUM || kind == RS_TOK_TRAIT ||
            kind == RS_TOK_IMPL) {
            madv(lex);
            if (mcur(lex)->kind == RS_TOK_ID) madv(lex);
            mskip_angle_args(lex);
            mskip_item(lex);
            return;
        }
    }
    if (kind == RS_TOK_ID && mcur(lex)->text_len == 5 &&
        memcmp(mcur(lex)->text, "async", 5) == 0) {
        madv(lex);
        while (mcur(lex)->kind == RS_TOK_ID &&
               ((mcur(lex)->text_len == 6 &&
                 memcmp(mcur(lex)->text, "unsafe", 6) == 0) ||
                (mcur(lex)->text_len == 5 &&
                 memcmp(mcur(lex)->text, "async", 5) == 0) ||
                (mcur(lex)->text_len == 5 &&
                 memcmp(mcur(lex)->text, "const", 5) == 0) ||
                (mcur(lex)->text_len == 6 &&
                 memcmp(mcur(lex)->text, "extern", 6) == 0)))
            madv(lex);
        if (mcur(lex)->kind == RS_TOK_STR) madv(lex);
        if (mcur(lex)->kind == RS_TOK_FN) {
            madv(lex);
            mskip_item(lex);
            return;
        }
    }
    if (kind == RS_TOK_CONST) {
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_FN) {
            madv(lex);
            mskip_item(lex);
        } else {
            mskip_to_semi(lex);
        }
        return;
    }
    if (kind == RS_TOK_ID &&
        (mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "static") ||
         mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "type"))) {
        madv(lex);
        mskip_to_semi(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "extern")) {
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_STR) madv(lex);
        if (mcur(lex)->kind == RS_TOK_LBRACE) mskip_braces(lex);
        else mskip_to_semi(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "macro_rules")) {
        madv(lex);
        if (mmatch(lex, RS_TOK_BANG)) {
            if (mcur(lex)->kind == RS_TOK_ID) madv(lex);
        }
        mskip_item(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "union")) {
        madv(lex);
        mskip_item(lex);
        return;
    }
    if (kind == RS_TOK_ID) {
        /* Disabled macro invocation item, e.g. compile_error!(...). */
        RsTok name = *mcur(lex);
        madv(lex);
        while (mmatch(lex, RS_TOK_COLONCOLON)) {
            if (mcur(lex)->kind != RS_TOK_ID) break;
            madv(lex);
        }
        if (mmatch(lex, RS_TOK_BANG)) {
            mskip_item(lex);
            return;
        }
        cf_micro_diag_error_at(name.span.line, name.span.col,
                               "unexpected token identifier at module scope");
    }
    if (kind == RS_TOK_SEMI) {
        madv(lex);
        return;
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unexpected token %s at module scope",
                           rs_tok_name(kind));
}

static unsigned mparse_visibility(RsLexer *lex) {
    if (!mmatch(lex, RS_TOK_PUB)) return RS_MG_VIS_PRIVATE;
    if (mmatch(lex, RS_TOK_LPAREN)) {
        RsTok scope;
        if (mcur(lex)->kind == RS_TOK_IN) {
            scope = *mcur(lex);
            madv(lex);
        } else {
            scope = mexpect_tok(lex, RS_TOK_ID, "visibility scope");
        }
        unsigned vis = RS_MG_VIS_CRATE;
        s_mg_vis_target_module = -1;
        if (mg_text_eq(scope.text, scope.text_len, "crate"))
            vis = RS_MG_VIS_CRATE;
        else if (mg_text_eq(scope.text, scope.text_len, "super")) {
            vis = RS_MG_VIS_RESTRICTED;
            int cur = s_mg_scan_current_module;
            s_mg_vis_target_module = cur >= 0 ? s_mg.modules[cur].parent : -1;
        }
        else if (mg_text_eq(scope.text, scope.text_len, "self"))
            vis = RS_MG_VIS_PRIVATE;
        else if (mg_text_eq(scope.text, scope.text_len, "in")) {
            vis = RS_MG_VIS_RESTRICTED;
            s_mg_vis_target_module = -2; /* resolved below from path tokens */
        }
        else
            cf_micro_diag_error_at(scope.span.line, scope.span.col,
                                   "unsupported visibility 'pub(%.*s)'",
                                   (int)scope.text_len, scope.text);
        if (vis == RS_MG_VIS_RESTRICTED && s_mg_vis_target_module == -2) {
            const char *segs[16];
            size_t lens[16];
            size_t nseg = 0;
            while (mcur(lex)->kind != RS_TOK_RPAREN &&
                   mcur(lex)->kind != RS_TOK_EOF) {
                if (mcur(lex)->kind == RS_TOK_ID ||
                    mcur(lex)->kind == RS_TOK_IN) {
                    if (nseg < 16) {
                        segs[nseg] = mcur(lex)->text;
                        lens[nseg] = mcur(lex)->text_len;
                        nseg++;
                    }
                }
                madv(lex);
            }
            s_mg_vis_target_module = -1;
            if (nseg > 0 && s_mg_scan_current_module >= 0) {
                RsMgResolved res;
                char err[192];
                err[0] = '\0';
                if (mg_lookup_path(s_mg_scan_current_module, segs, lens, nseg,
                                   &res, err, sizeof(err)) > 0 &&
                    res.kind == RS_MG_ITEM_MODULE)
                    s_mg_vis_target_module = res.target_module;
            }
            if (s_mg_vis_target_module < 0)
                vis = RS_MG_VIS_CRATE;
        } else {
            while (mcur(lex)->kind != RS_TOK_RPAREN &&
                   mcur(lex)->kind != RS_TOK_EOF)
                madv(lex);
        }
        mexpect_tok(lex, RS_TOK_RPAREN, "')' after visibility");
        return vis;
    }
    return RS_MG_VIS_PUB;
}

static void mskip_braces(RsLexer *lex) {
    if (mcur(lex)->kind != RS_TOK_LBRACE) {
        fprintf(stderr, "TRACE BADBRACE scanmod=%d path=%s line=%d col=%d tok=%s\n",
                s_mg_scan_current_module,
                (s_mg_scan_current_module >= 0 && s_mg_scan_current_module < s_mg.module_count &&
                 s_mg.modules[s_mg_scan_current_module].path)
                    ? s_mg.modules[s_mg_scan_current_module].path : "?",
                mcur(lex)->span.line, mcur(lex)->span.col,
                rs_tok_name(mcur(lex)->kind));
        fflush(stderr);
    }
    RsTok open = mexpect_tok(lex, RS_TOK_LBRACE, "'{'");
    (void)open;
    int depth = 1;
    while (depth > 0) {
        if (mcur(lex)->kind == RS_TOK_EOF)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "unterminated block");
        if (mcur(lex)->kind == RS_TOK_LBRACE) depth++;
        else if (mcur(lex)->kind == RS_TOK_RBRACE) depth--;
        madv(lex);
    }
}

/* Skip a function/struct/enum/trait/impl item: stop after its body block or
 * trailing semicolon. */
static void mskip_item(RsLexer *lex) {
    int paren = 0, bracket = 0;
    while (mcur(lex)->kind != RS_TOK_EOF) {
        RsTokKind k = mcur(lex)->kind;
        if (paren == 0 && bracket == 0 && k == RS_TOK_LBRACE) {
            mskip_braces(lex);
            return;
        }
        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {
            madv(lex);
            return;
        }
        if (k == RS_TOK_LPAREN) paren++;
        else if (k == RS_TOK_RPAREN) paren--;
        else if (k == RS_TOK_LBRACKET) bracket++;
        else if (k == RS_TOK_RBRACKET) bracket--;
        madv(lex);
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unterminated item");
}

static void mskip_to_semi(RsLexer *lex) {
    int paren = 0, bracket = 0;
    while (mcur(lex)->kind != RS_TOK_EOF) {
        RsTokKind k = mcur(lex)->kind;
        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {
            madv(lex);
            return;
        }
        if (paren == 0 && bracket == 0 && k == RS_TOK_LBRACE) {
            mskip_braces(lex);
            continue;
        }
        if (k == RS_TOK_LPAREN) paren++;
        else if (k == RS_TOK_RPAREN) paren--;
        else if (k == RS_TOK_LBRACKET) bracket++;
        else if (k == RS_TOK_RBRACKET) bracket--;
        madv(lex);
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unterminated declaration");
}

static void mg_scan_module(RsModule *mod, int module_id);

static int mg_find_child_module(int parent, const char *name, size_t len);
static void mg_scan_module(RsModule *mod, int module_id);

static void mg_parse_use_branch(RsModule *mod, RsLexer *lex, int module,
                                unsigned use_vis, MgPath *prefix,
                                int use_line, int use_col) {
    for (;;) {
        if (mcur(lex)->kind == RS_TOK_LBRACE) {
            madv(lex);
            for (;;) {
                if (mcur(lex)->kind == RS_TOK_RBRACE) break;
                size_t saved_count = prefix->count;
                mg_parse_use_branch(mod, lex, module, use_vis, prefix,
                                    use_line, use_col);
                prefix->count = saved_count;
                if (!mmatch(lex, RS_TOK_COMMA)) break;
            }
            mexpect_tok(lex, RS_TOK_RBRACE, "'}' after use group");
            return;
        }
        if (mcur(lex)->kind == RS_TOK_STAR) {
            if (prefix->count == 0)
                cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                       "wildcard import needs a module path");
            mg_record_use(mod, module, use_vis, 1, prefix->segs, prefix->lens,
                          prefix->count, NULL, 0, use_line, use_col);
            madv(lex);
            return;
        }
        if (prefix->count == 0 && mmatch(lex, RS_TOK_COLONCOLON)) {
            continue;
        }
        RsTok seg = mexpect_tok(lex, RS_TOK_ID, "identifier in use path");
        if (prefix->count >= RS_MG_MAX_PATH)
            cf_micro_diag_error_at(seg.span.line, seg.span.col,
                                   "use path is too long (max %d segments)",
                                   RS_MG_MAX_PATH);
        prefix->segs[prefix->count] = seg.text;
        prefix->lens[prefix->count] = seg.text_len;
        prefix->count++;
        if (!mmatch(lex, RS_TOK_COLONCOLON)) break;
        if (mcur(lex)->kind == RS_TOK_STAR) {
            mg_record_use(mod, module, use_vis, 1, prefix->segs, prefix->lens,
                          prefix->count, NULL, 0, use_line, use_col);
            madv(lex);
            return;
        }
        if (mcur(lex)->kind == RS_TOK_LBRACE) {
            madv(lex);
            for (;;) {
                if (mcur(lex)->kind == RS_TOK_RBRACE) break;
                if (mcur(lex)->kind == RS_TOK_STAR) {
                    mg_record_use(mod, module, use_vis, 1, prefix->segs,
                                  prefix->lens, prefix->count, NULL, 0,
                                  use_line, use_col);
                    madv(lex);
                } else {
                    size_t saved_count = prefix->count;
                    mg_parse_use_branch(mod, lex, module, use_vis, prefix,
                                        use_line, use_col);
                    prefix->count = saved_count;
                }
                if (!mmatch(lex, RS_TOK_COMMA)) break;
                if (mcur(lex)->kind == RS_TOK_RBRACE) break;
            }
            mexpect_tok(lex, RS_TOK_RBRACE, "'}' after use group");
            return;
        }
        if (mcur(lex)->kind != RS_TOK_ID)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "expected identifier after '::'");
    }
    size_t use_count = prefix->count;
    const char *alias = prefix->segs[use_count - 1];
    size_t alias_len = prefix->lens[use_count - 1];
    if (use_count >= 2 && mg_text_eq(alias, alias_len, "self")) {
        use_count--;
        alias = prefix->segs[use_count - 1];
        alias_len = prefix->lens[use_count - 1];
    }
    if (mmatch(lex, RS_TOK_AS)) {
        RsTok at = mexpect_tok(lex, RS_TOK_ID, "alias identifier");
        alias = at.text;
        alias_len = at.text_len;
    }
    /* `_` imports still resolve (and must exist), but create no name. */
    mg_record_use(mod, module, use_vis, 0, prefix->segs, prefix->lens,
                  use_count, alias, alias_len, use_line, use_col);
}

static int mg_find_child_module(int parent, const char *name, size_t len);

static void mg_scan_handle_mod(RsModule *mod, RsLexer *lex, int module,
                               unsigned vis, RsTok name,
                               const char *path_attr, size_t path_attr_len) {
    if (s_mg_rescan) {
        int existing = mg_find_child_module(module, name.text, name.text_len);
        if (existing >= 0) {
            if (mmatch(lex, RS_TOK_SEMI)) return;
            if (mcur(lex)->kind == RS_TOK_LBRACE) mskip_braces(lex);
            return;
        }
    }
    RsMgModule *parent = &s_mg.modules[module];
    char *child_dir = mg_path_join(&mod->arena, parent->dir, name.text,
                                   name.text_len);
    if (mmatch(lex, RS_TOK_SEMI)) {
        char *candidate_a = mg_path_join(&mod->arena, parent->dir,
                                         path_attr_len ? path_attr : name.text,
                                         path_attr_len ? path_attr_len
                                                       : name.text_len);
        size_t len = strlen(candidate_a);
        char *candidate = (char *)rs_alloc(&mod->arena, len + 4);
        memcpy(candidate, candidate_a, len);
        if (!path_attr_len) {
            memcpy(candidate + len, ".rs", 4);
            len += 3;
        }
        int ok = 0;
        char *source = mg_read_file(&mod->arena, candidate, name.span.line,
                                    name.span.col, "module file", &ok);
        if (!ok && path_attr_len) {
            /* #[path] is relative to the declaring file's directory. */
            char *pdir = mg_path_dirname(&mod->arena, parent->path);
            char *alt = mg_path_join(&mod->arena, pdir, path_attr,
                                     path_attr_len);
            source = mg_read_file(&mod->arena, alt, name.span.line,
                                  name.span.col, "module file", &ok);
            if (ok) candidate = alt;
        }
        if (!ok && path_attr_len)
            cf_micro_diag_error_at(name.span.line, name.span.col,
                                   "cannot open module file '%.*s'",
                                   (int)path_attr_len, path_attr);
        if (!ok && !path_attr_len) {
            /* Try <dir>/<name>/mod.rs */
            const char suffix[] = "/mod.rs";
            char *modrs = (char *)rs_alloc(&mod->arena, strlen(child_dir) +
                                                      strlen(suffix) + 1);
            strcpy(modrs, child_dir);
            strcat(modrs, suffix);
            source = mg_read_file(&mod->arena, modrs, name.span.line,
                                  name.span.col, "module file", &ok);
            if (!ok) {
                const char *pp = parent->path;
                const char *slash = pp ? strrchr(pp, '/') : NULL;
                const char *base = slash ? slash + 1 : pp;
                const char *dot = base ? strrchr(base, '.') : NULL;
                size_t stem_len = (base && dot && dot > base) ? (size_t)(dot - base) : 0;
                if (stem_len > 0) {
                    char *sib_dir = mg_path_join(&mod->arena, parent->dir,
                                                 base, stem_len);
                    char *sib_a = mg_path_join(&mod->arena, sib_dir,
                                               name.text, name.text_len);
                    size_t slen = strlen(sib_a);
                    char *sib = (char *)rs_alloc(&mod->arena, slen + 4);
                    memcpy(sib, sib_a, slen);
                    memcpy(sib + slen, ".rs", 4);
                    source = mg_read_file(&mod->arena, sib, name.span.line,
                                          name.span.col, "module file", &ok);
                    if (ok) modrs = sib;
                }
            }
            if (!ok)
                cf_micro_diag_error_at(name.span.line, name.span.col,
                                       "cannot open module file '%.*s.rs'",
                                       (int)name.text_len, name.text);
            candidate = modrs;
        }
        cf_micro_diag_set_source("rust", candidate, source);
        int saved_cfg_crate_m = s_cfg_active_crate;
        {
            int ci = mg_module_crate(module);
            if (ci >= 0 && ci < s_mg.crate_count) {
                s_mb_cur_crate = s_mg.crates[ci].name;
                s_mb_cur_crate_len = s_mg.crates[ci].name_len;
                rs_cfg_set_active_crate(ci);
            }
        }
        if (cf_safe_getenv("CF_RUST_TRACE")) {
            fprintf(stderr, "TRACE expand-module %s\n", candidate ? candidate : "(inline)");
            fflush(stderr);
        }
        const char *original_source_m = source;
        source = mg_expand_bitflags(&mod->arena, source);
        source = mg_expand_bitflags(&mod->arena, source);
        int saved_mb_expand_m = s_mb_expand_module;
        s_mb_expand_module = s_mg.module_count;
        const char *expanded = expand_macro_rules(source, &mod->arena);
        s_mb_expand_module = saved_mb_expand_m;
        if (cf_safe_getenv("CF_RUST_TRACE")) {
            fprintf(stderr, "TRACE expanded-module %s\n", candidate ? candidate : "(inline)");
            fflush(stderr);
        }
        s_mb_cur_crate = NULL;
        s_mb_cur_crate_len = 0;
        s_cfg_active_crate = saved_cfg_crate_m;
        /* Submodules of a #[path]-loaded file resolve relative to the
         * loaded file's directory (e.g. sys_fill_exact.rs finds
         * utils/get_errno.rs), not <parent-dir>/<mod-name>. */
        const char *new_child_dir = child_dir;
        if (path_attr_len && candidate)
            new_child_dir = mg_path_dirname(&mod->arena, candidate);
        int child = mg_new_module(mod, module, parent->crate, name.text,
                                  name.text_len, new_child_dir, candidate, expanded,
                                  original_source_m, name.span.line, name.span.col);
        mg_add_decl(mod, module, name.text, name.text_len, RS_MG_ITEM_MODULE,
                    vis, name.span.line, name.span.col, child);
        mg_scan_module(mod, child);
        return;
    }
    if (mcur(lex)->kind == RS_TOK_LBRACE) {
        RsTok open = *mcur(lex);
        madv(lex);
        int depth = 1;
        size_t close_pos = 0;
        while (depth > 0) {
            if (mcur(lex)->kind == RS_TOK_EOF)
                cf_micro_diag_error_at(open.span.line, open.span.col,
                                       "unterminated inline module");
            if (mcur(lex)->kind == RS_TOK_LBRACE) depth++;
            else if (mcur(lex)->kind == RS_TOK_RBRACE) {
                depth--;
                if (depth == 0) {
                    close_pos = mcur(lex)->span.pos;
                    madv(lex);
                    break;
                }
            }
            madv(lex);
        }
        size_t content_start = open.span.pos + open.span.len;
        if (close_pos < content_start) close_pos = content_start;
        size_t prefix_lines = open.span.line > 1 ? (size_t)(open.span.line - 1) : 0;
        size_t content_len = close_pos - content_start;
        char *inline_src = (char *)rs_alloc(&mod->arena,
                                             prefix_lines + content_len + 1);
        memset(inline_src, '\n', prefix_lines);
        memcpy(inline_src + prefix_lines, parent->source + content_start,
               content_len);
        inline_src[prefix_lines + content_len] = '\0';
        int child = mg_new_module(mod, module, parent->crate, name.text,
                                  name.text_len, child_dir, parent->path,
                                  inline_src, inline_src,
                                  name.span.line, name.span.col);
        mg_add_decl(mod, module, name.text, name.text_len, RS_MG_ITEM_MODULE,
                    vis, name.span.line, name.span.col, child);
        mg_scan_module(mod, child);
        return;
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "expected ';' or '{' after module name");
}

static int mg_find_child_module(int parent, const char *name, size_t len) {
    for (int i = 0; i < s_mg.module_count; i++) {
        RsMgModule *m = &s_mg.modules[i];
        if (m->parent == parent && rs_slice_eq(m->name, m->name_len, name, len))
            return i;
    }
    return -1;
}

static void mscan_generated_macros(RsModule *mod, RsLexer *lex,
                                   int module_id) {
    if (mcur(lex)->kind != RS_TOK_LBRACE &&
        mcur(lex)->kind != RS_TOK_LPAREN &&
        mcur(lex)->kind != RS_TOK_LBRACKET)
        return;
    RsTokKind open = mcur(lex)->kind;
    RsTokKind close = open == RS_TOK_LBRACE ? RS_TOK_RBRACE :
                      open == RS_TOK_LPAREN ? RS_TOK_RPAREN : RS_TOK_RBRACKET;
    int depth = 1;
    int saw_export = 0;
    madv(lex);
    while (mcur(lex)->kind != RS_TOK_EOF && depth > 0) {
        RsTok tok = *mcur(lex);
        if (tok.kind == open) {
            depth++;
            madv(lex);
            continue;
        }
        if (tok.kind == close) {
            depth--;
            madv(lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID &&
            mg_text_eq(tok.text, tok.text_len, "macro_export")) {
            saw_export = 1;
            madv(lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID &&
            mg_text_eq(tok.text, tok.text_len, "macro_rules")) {
            madv(lex);
            if (mmatch(lex, RS_TOK_BANG) && mcur(lex)->kind == RS_TOK_ID) {
                RsTok mname = *mcur(lex);
                madv(lex);
                int target = module_id;
                unsigned vis = RS_MG_VIS_PRIVATE;
                if (saw_export) {
                    int crate_idx = mg_module_crate(module_id);
                    int root = mg_crate_root_module(crate_idx);
                    if (root >= 0) target = root;
                    vis = RS_MG_VIS_PUB;
                }
                if (s_mg.item_count < RS_MG_MAX_ITEMS) {
                    int exists = 0;
                    for (int i = 0; i < s_mg.item_count; i++) {
                        RsMgItem *it = &s_mg.items[i];
                        if (it->home_module == target &&
                            it->kind == RS_MG_ITEM_MACRO &&
                            rs_slice_eq(it->name, it->len, mname.text, mname.text_len)) {
                            exists = 1;
                            break;
                        }
                    }
                    if (!exists)
                        mg_add_decl(mod, target, mname.text, mname.text_len,
                                    RS_MG_ITEM_MACRO, vis,
                                    mname.span.line, mname.span.col, -1);
                }
            }
            saw_export = 0;
            continue;
        }
        if (tok.kind == RS_TOK_HASH) {
            /* Keep saw_export pending across attributes; reset on other
             * attribute identifiers would be too strict for cfg attrs. */
            madv(lex);
            continue;
        }
        madv(lex);
    }
}

static const char *s_mg_diag_path = NULL;
static const char *s_mg_diag_source = NULL;

static void mscan_extern_block(RsModule *mod, RsLexer *lex, int module_id,
                               unsigned extern_vis) {
    if (mcur(lex)->kind != RS_TOK_LBRACE) return;
    madv(lex);
    while (mcur(lex)->kind != RS_TOK_RBRACE &&
           mcur(lex)->kind != RS_TOK_EOF) {
        const char *path_attr = NULL;
        size_t path_attr_len = 0;
        int macro_export = 0;
        int enabled = mskip_attributes(lex, &path_attr, &path_attr_len,
                                       &macro_export, NULL);
        (void)path_attr;
        (void)path_attr_len;
        (void)macro_export;
        if (mcur(lex)->kind == RS_TOK_RBRACE) break;
        unsigned vis = extern_vis;
        unsigned parsed_vis = mparse_visibility(lex);
        if (parsed_vis != RS_MG_VIS_PRIVATE) vis = parsed_vis;
        if (!enabled) {
            mskip_disabled_item(lex, mcur(lex)->kind);
            continue;
        }
        if (mcur(lex)->kind == RS_TOK_ID &&
            (mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "unsafe") ||
             mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "async") ||
             mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "safe"))) {
            madv(lex);
        }
        if (mcur(lex)->kind == RS_TOK_ID &&
            mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "unsafe"))
            madv(lex);
        if (mcur(lex)->kind == RS_TOK_FN) {
            madv(lex);
            RsTok name = mexpect_tok(lex, RS_TOK_ID, "function name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_FN, vis, name.span.line, name.span.col,
                        -1);
            mskip_to_semi(lex);
            continue;
        }
        if (mcur(lex)->kind == RS_TOK_ID &&
            mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "static")) {
            madv(lex);
            if (mcur(lex)->kind == RS_TOK_MUT)
                madv(lex);
            RsTok name = mexpect_tok(lex, RS_TOK_ID, "static name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_CONST, vis, name.span.line, name.span.col,
                        -1);
            mskip_to_semi(lex);
            continue;
        }
        if (mcur(lex)->kind == RS_TOK_RBRACE) break;
        if (mcur(lex)->kind == RS_TOK_LBRACE) mskip_braces(lex);
        else mskip_to_semi(lex);
    }
    if (mcur(lex)->kind == RS_TOK_RBRACE) madv(lex);
}

static int mg_macro_only_crate_name(const char *name, size_t len);
static void mg_scan_module(RsModule *mod, int module_id) {
    int saved_scan_module = s_mg_scan_current_module;
    s_mg_scan_current_module = module_id;
    int saved_cfg_crate = s_cfg_active_crate;
    s_cfg_active_crate = s_mg.modules[module_id].crate;
    RsMgModule *module = &s_mg.modules[module_id];
    if (module->path && module->source) {
        const char *ds9 = cf_safe_getenv("CF_DUMP_SUBSTR");
        if (ds9 && strstr(module->path, ds9)) {
            char dp9[256];
            snprintf(dp9, sizeof(dp9), "/tmp/opencode/mod_%d_dump.rs", module_id);
            FILE *df = fopen(dp9, "w");
            if (df) { fputs(module->source, df); fclose(df); }
            fprintf(stderr, "TRACE DUMPMOD %d %s len=%zu\n", module_id, module->path, strlen(module->source));
        }
    }
    if (cf_safe_getenv("CF_RUST_TRACE")) {
        fprintf(stderr, "TRACE scan-module %d %s%s len=%zu\n", module_id,
                module->path ? module->path : "(inline)",
                s_mg_rescan ? " [rescan]" : "",
                module->source ? strlen(module->source) : 0);
        fflush(stderr);
        if ((module_id == 2 || module_id == 50 || module_id == 45 ||
             module_id == 43 || module_id == 48 || module_id == 52 ||
             (module->path && strstr(module->path, "iocraft-0.9.7/src/event.rs"))) &&
            module->source) {
            char dp[64];
            snprintf(dp, sizeof(dp), "/tmp/opencode/mod%d.rs", module_id);
            FILE *df = fopen(dp, "w");
            if (df) { fputs(module->source, df); fclose(df); }
        }
    }
    const char *prev_path = s_mg_diag_path;
    const char *prev_source = s_mg_diag_source;
    if (module->path && module->source) {
        s_mg_diag_path = module->path;
        s_mg_diag_source = module->source;
        cf_micro_diag_set_source("rust", module->path, module->source);
    }
    RsLexer lex;
    rs_lex_init(&lex, module->source);
    {
        if (!mskip_inner_attributes(&lex)) {
            s_mg.modules[module_id].disabled = 1;
            s_mg_diag_path = prev_path;
            s_mg_diag_source = prev_source;
            if (prev_path && prev_source)
                cf_micro_diag_set_source("rust", prev_path, prev_source);
            s_cfg_active_crate = saved_cfg_crate;
            s_mg_scan_current_module = saved_scan_module;
            return;
        }
    }
    unsigned long trace_iter = 0;
    while (mcur(&lex)->kind != RS_TOK_EOF) {
        if (cf_safe_getenv("CF_RUST_TRACE") &&
            ((module_id == 50 || module_id == 1) ||
             (module_id == 45 && mcur(&lex)->span.line >= 3300))) {
            ++trace_iter;
            RsTok tt = *mcur(&lex);
            fprintf(stderr, "TRACE loop mod%d iter %lu line %d col %d kind %d '%.*s'\n",
                    module_id, trace_iter, tt.span.line, tt.span.col, (int)tt.kind,
                    (int)(tt.text_len > 20 ? 20 : tt.text_len),
                    tt.text ? tt.text : "");
            fflush(stderr);
        }
        const char *path_attr = NULL;
        size_t path_attr_len = 0;
        int macro_export = 0;
        int prelude_attr = 0;
        int attr_enabled = mskip_attributes(&lex, &path_attr, &path_attr_len,
                                            &macro_export, &prelude_attr);
        unsigned vis = mparse_visibility(&lex);
        RsTok tok = *mcur(&lex);
        if (tok.kind == RS_TOK_EOF) break;
        if (!attr_enabled) {
            mskip_disabled_item(&lex, tok.kind);
            continue;
        }
        if (tok.kind == RS_TOK_FN) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_FN, vis, name.span.line, name.span.col, -1);
            {
                /* Register item modules nested in the fn body (e.g.
                 * produced by macro expansion) so the parser can
                 * resolve them when it reaches them. */
                RsLexer blx = lex;
                int bdepth = 0;
                bool in_body = false;
                const char *pend_path = NULL;
                size_t pend_path_len = 0;
                while (mcur(&blx)->kind != RS_TOK_EOF) {
                    RsTokKind bk = mcur(&blx)->kind;
                    if (bk == RS_TOK_HASH) {
                        /* Capture a #[path = "..."] attribute preceding a
                         * fn-local mod (e.g. mod lazy in getrandom). */
                        RsLexer plx = blx;
                        madv(&plx);
                        if (mcur(&plx)->kind == RS_TOK_LBRACKET) {
                            madv(&plx);
                            if (mcur(&plx)->kind == RS_TOK_ID &&
                                mg_text_eq(mcur(&plx)->text, mcur(&plx)->text_len, "path")) {
                                madv(&plx);
                                if (mcur(&plx)->kind == RS_TOK_EQ) {
                                    madv(&plx);
                                    if (mcur(&plx)->kind == RS_TOK_STR) {
                                        pend_path = mcur(&plx)->text;
                                        pend_path_len = mcur(&plx)->text_len;
                                    }
                                }
                            }
                        }
                    }
                    if (bk == RS_TOK_MOD && in_body) {
                        madv(&blx);
                        RsTok mname = mexpect_tok(&blx, RS_TOK_ID, "module name");
                        mg_scan_handle_mod(mod, &blx, module_id,
                                           RS_MG_VIS_PRIVATE, mname,
                                           pend_path, pend_path_len);
                        pend_path = NULL;
                        pend_path_len = 0;
                        continue;
                    }
                    if (bk == RS_TOK_LBRACE) {
                        bdepth++;
                        in_body = true;
                        madv(&blx);
                        continue;
                    }
                    if (bk == RS_TOK_RBRACE) {
                        bdepth--;
                        madv(&blx);
                        if (in_body && bdepth <= 0) break;
                        continue;
                    }
                    if (bk == RS_TOK_SEMI && !in_body) break;
                    madv(&blx);
                }
            }
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_STRUCT) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "struct name");
            /* Unit and tuple structs introduce a value constructor:
             * mark with target_module -2 so a same-named fn/const is
             * a duplicate definition. */
            int struct_target = -1;
            if (mcur(&lex)->kind == RS_TOK_SEMI ||
                mcur(&lex)->kind == RS_TOK_LPAREN)
                struct_target = -2;
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_STRUCT, vis, name.span.line,
                        name.span.col, struct_target);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ENUM) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "enum name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_ENUM, vis, name.span.line, name.span.col, -1);
            /* Register variants as items (mangled = enum name) so
             * glob re-exports (`pub use Bar::*`) and imports of
             * individual variants resolve. Scan the body for
             * top-level variant identifiers. */
            {
                int bdepth = 0;
                bool in_body = false;
                while (mcur(&lex)->kind != RS_TOK_EOF) {
                    RsTok bk2 = *mcur(&lex);
                    if (!in_body) {
                        if (bk2.kind == RS_TOK_LBRACE) { in_body = true; bdepth = 1; }
                        else if (bk2.kind == RS_TOK_SEMI) break;
                        madv(&lex);
                        continue;
                    }
                    if (bk2.kind == RS_TOK_LBRACE) {
                        bdepth++;
                        madv(&lex);
                        continue;
                    }
                    if (bk2.kind == RS_TOK_RBRACE) {
                        bdepth--;
                        madv(&lex);
                        if (bdepth <= 0) break;
                        continue;
                    }
                    if (bdepth == 1 && bk2.kind == RS_TOK_ID) {
                        RsLexer save_lex = lex;
                        madv(&lex);
                        RsTok nx = *mcur(&lex);
                        if (nx.kind == RS_TOK_LPAREN ||
                            nx.kind == RS_TOK_LBRACE ||
                            nx.kind == RS_TOK_RBRACE ||
                            nx.kind == RS_TOK_COMMA ||
                            nx.kind == RS_TOK_EQ) {
                            if (s_mg_variant_count < 8192) {
                                RsMgVariant *vrec =
                                    &s_mg_variants[s_mg_variant_count++];
                                vrec->module = module_id;
                                vrec->vis = vis;
                                vrec->enum_name = mg_arena_copy(
                                    &mod->arena, name.text, name.text_len);
                                vrec->enum_len = name.text_len;
                                vrec->var_name = mg_arena_copy(
                                    &mod->arena, bk2.text, bk2.text_len);
                                vrec->var_len = bk2.text_len;
                            }
                        } else {
                            lex = save_lex;
                            madv(&lex);
                        }
                        continue;
                    }
                    madv(&lex);
                }
            }
            continue;
        }
        if (tok.kind == RS_TOK_ID && RS_STR_EQ(tok.text, tok.text_len, "union")) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "union name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_STRUCT, vis, name.span.line, name.span.col, -1);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID && RS_STR_EQ(tok.text, tok.text_len, "unsafe")) {
            madv(&lex);
            while (mcur(&lex)->kind == RS_TOK_ID &&
                   (mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "auto") ||
                    mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "async") ||
                    mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "unsafe")))
                madv(&lex);
            tok = *mcur(&lex);
            if (tok.kind == RS_TOK_FN) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_FN, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
                continue;
            }
        }
        if (tok.kind == RS_TOK_TRAIT) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "trait name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_TRAIT, vis, name.span.line, name.span.col, -1);
            if (mcur(&lex)->kind == RS_TOK_LT) {
                int adepth = 1;
                madv(&lex);
                while (adepth > 0 && mcur(&lex)->kind != RS_TOK_EOF) {
                    RsTokKind kk = mcur(&lex)->kind;
                    if (kk == RS_TOK_LT || kk == RS_TOK_LBRACE ||
                        kk == RS_TOK_LPAREN || kk == RS_TOK_LBRACKET) adepth++;
                    else if (kk == RS_TOK_GT) adepth--;
                    else if (kk == RS_TOK_SHR) adepth -= 2;
                    else if (kk == RS_TOK_RBRACE || kk == RS_TOK_RPAREN ||
                             kk == RS_TOK_RBRACKET) adepth--;
                    madv(&lex);
                }
            }
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_IMPL) {
            madv(&lex);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID && RS_STR_EQ(tok.text, tok.text_len, "unsafe")) {
            madv(&lex);
            tok = *mcur(&lex);
        }
        if (tok.kind == RS_TOK_ID && RS_STR_EQ(tok.text, tok.text_len, "async")) {
            madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_FN) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_FN, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
                continue;
            }
        }
        if (tok.kind == RS_TOK_CONST) {
            madv(&lex);
            while (mcur(&lex)->kind == RS_TOK_ID &&
                   ((mcur(&lex)->text_len == 6 &&
                     memcmp(mcur(&lex)->text, "unsafe", 6) == 0) ||
                    (mcur(&lex)->text_len == 5 &&
                     memcmp(mcur(&lex)->text, "async", 5) == 0) ||
                    (mcur(&lex)->text_len == 5 &&
                     memcmp(mcur(&lex)->text, "const", 5) == 0)))
                madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_ID &&
                mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "extern")) {
                madv(&lex);
                if (mcur(&lex)->kind == RS_TOK_STR) madv(&lex);
            }
            if (mcur(&lex)->kind == RS_TOK_TRAIT) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "trait name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_TRAIT, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
            } else if (mcur(&lex)->kind == RS_TOK_IMPL) {
                mskip_item(&lex);
            } else if (mcur(&lex)->kind == RS_TOK_FN) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_FN, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
            } else {
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "constant name");
                if (!(name.text_len == 1 && name.text[0] == '_'))
                    mg_add_decl(mod, module_id, name.text, name.text_len,
                                RS_MG_ITEM_CONST, vis, name.span.line,
                                name.span.col, -1);
                mskip_to_semi(&lex);
            }
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "static")) {
            madv(&lex);
            (void)mmatch(&lex, RS_TOK_MUT);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "static name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_CONST, vis, name.span.line, name.span.col, -1);
            mskip_to_semi(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "type")) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "type alias name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_ALIAS, vis, name.span.line, name.span.col, -1);
            mskip_to_semi(&lex);
            continue;
        }
        if (prelude_attr && tok.kind != RS_TOK_USE)
            cf_micro_diag_error_at(tok.span.line, tok.span.col, "prelude_import requires a use item");
        if (tok.kind == RS_TOK_USE) {
            madv(&lex);
            MgPath prefix;
            memset(&prefix, 0, sizeof(prefix));
            int use_first = s_mg.use_count;
            mg_parse_use_branch(mod, &lex, module_id, vis, &prefix,
                                tok.span.line, tok.span.col);
            mexpect_tok(&lex, RS_TOK_SEMI, "';' after use declaration");
            if (prelude_attr) {
                int pidx = -1;
                /* A rescan may revisit this use after mg_record_use
                 * deduplicated it, so locate the glob by position. */
                for (int ui = 0; ui < s_mg.use_count; ui++) {
                    RsMgUse *u = &s_mg.uses[ui];
                    if (u->module == module_id && u->is_glob &&
                        u->line == tok.span.line && u->col == tok.span.col)
                        pidx = ui;
                }
                if (pidx < 0 && s_mg.use_count == use_first + 1 &&
                    s_mg.uses[use_first].is_glob)
                    pidx = use_first;
                if (module->parent >= 0 || pidx < 0)
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "expected a crate prelude glob");
                s_mg.crates[module->crate].prelude_use = pidx + 1;
            }
            continue;
        }
        if (tok.kind == RS_TOK_MOD) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "module name");
            {
                bool saved_export_all = s_mb_export_all_current;
                if (macro_export) s_mb_export_all_current = true;
                mg_scan_handle_mod(mod, &lex, module_id, vis, name,
                                   path_attr, path_attr_len);
                s_mb_export_all_current = saved_export_all;
            }
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "extern")) {
            madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_STR) madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_LBRACE) {
                mscan_extern_block(mod, &lex, module_id, vis);
                continue;
            }
            if (mcur(&lex)->kind == RS_TOK_FN) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_FN, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
                continue;
            }
            if (mcur(&lex)->kind == RS_TOK_ID &&
                mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "crate")) {
                madv(&lex);
                RsTok cname = mexpect_tok(&lex, RS_TOK_ID, "crate name");
                int is_core = mg_text_eq(cname.text, cname.text_len, "core");
                int is_alloc = mg_text_eq(cname.text, cname.text_len, "alloc");
                int is_std = mg_text_eq(cname.text, cname.text_len, "std");
                int is_self = mg_text_eq(cname.text, cname.text_len, "self");
                if ((is_alloc || is_std) && (g_cf.cli_flags & CLI_VERILOG)) {
                    cf_micro_diag_error_at(
                        cname.span.line, cname.span.col,
                        "extern crate %.*s is not supported with --verilog",
                        (int)cname.text_len, cname.text);
                }
                bool is_macro_only =
                    mg_macro_only_crate_name(cname.text, cname.text_len);
                if (!is_core && !is_alloc && !is_std && !is_self &&
                    !is_macro_only &&
                    mg_find_import(mg_module_crate(module_id), cname.text, cname.text_len) < 0) {
                    cf_micro_diag_error_at(cname.span.line, cname.span.col,
                                           "unknown extern crate '%.*s'",
                                           (int)cname.text_len, cname.text);
                }
                const char *bind_name = cname.text;
                size_t bind_len = cname.text_len;
                if (mmatch(&lex, RS_TOK_AS)) {
                    RsTok alias = mexpect_tok(&lex, RS_TOK_ID, "crate alias");
                    bind_name = alias.text;
                    bind_len = alias.text_len;
                    if (is_self &&
                        s_mg_mod_alias_count <
                            (int)(sizeof(s_mg_mod_aliases) /
                                  sizeof(s_mg_mod_aliases[0])) &&
                        mg_find_mod_alias(alias.text, alias.text_len) < 0) {
                        RsMgModAlias *ma = &s_mg_mod_aliases[s_mg_mod_alias_count++];
                        ma->name = alias.text;
                        ma->len = alias.text_len;
                        ma->module = mg_crate_root_module(mg_module_crate(module_id));
                    }
                }
                if (is_self || is_core || is_alloc || is_std) {
                    if (is_self)
                        mg_add_decl(mod, module_id, bind_name, bind_len,
                                    RS_MG_ITEM_MODULE, vis, cname.span.line,
                                    cname.span.col,
                                    mg_crate_root_module(mg_module_crate(module_id)));
                    else
                        mg_add_decl(mod, module_id, bind_name, bind_len,
                                    RS_MG_ITEM_BUILTIN, vis, cname.span.line,
                                    cname.span.col, -1);
                } else {
                    int ci = mg_find_import(mg_module_crate(module_id), cname.text, cname.text_len);
                    if (ci >= 0) {
                        mg_add_decl(mod, module_id, bind_name, bind_len,
                                    RS_MG_ITEM_MODULE, vis, cname.span.line,
                                    cname.span.col,
                                    mg_crate_root_module(ci));
                        for (int ii = 0; ii < s_mg.item_count; ii++) {
                            RsMgItem *it = &s_mg.items[ii];
                            if (it->home_module == module_id && it->origin == 0 &&
                                it->kind == RS_MG_ITEM_MODULE &&
                                rs_slice_eq(it->name, it->len,
                                            bind_name, bind_len) &&
                                it->target_module == mg_crate_root_module(ci))
                                it->extern_crate_alias = 1;
                        }
                    }
                }
                mexpect_tok(&lex, RS_TOK_SEMI, "';' after extern crate");
                continue;
            }
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unexpected token %s at module scope",
                                   rs_tok_name(tok.kind));
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "macro_rules")) {
            madv(&lex);
            if (mmatch(&lex, RS_TOK_BANG)) {
                RsTok mname = mexpect_tok(&lex, RS_TOK_ID, "macro name");
                RsTokKind open = mcur(&lex)->kind;
                if (open == RS_TOK_LBRACE || open == RS_TOK_LPAREN ||
                    open == RS_TOK_LBRACKET) {
                    int export_root = -1;
                    if (macro_export) {
                        int crate_idx = mg_module_crate(module_id);
                        export_root = mg_crate_root_module(crate_idx);
                    }
                    unsigned decl_vis =
                        (macro_export && export_root == module_id)
                            ? RS_MG_VIS_PUB : vis;
                    mg_add_decl(mod, module_id, mname.text, mname.text_len,
                                RS_MG_ITEM_MACRO, decl_vis,
                                mname.span.line, mname.span.col, -1);
                    if (macro_export && export_root >= 0 &&
                        export_root != module_id)
                        mg_add_decl(mod, export_root, mname.text,
                                    mname.text_len, RS_MG_ITEM_MACRO,
                                    RS_MG_VIS_PUB, mname.span.line,
                                    mname.span.col, -1);
                    mskip_item(&lex);
                    continue;
                }
            }
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unsupported macro declaration at module scope");
        }
        if (tok.kind == RS_TOK_ID) {
            madv(&lex);
            while (mmatch(&lex, RS_TOK_COLONCOLON)) {
                if (mcur(&lex)->kind != RS_TOK_ID) break;
                madv(&lex);
            }
            if (mmatch(&lex, RS_TOK_BANG)) {
                if (mcur(&lex)->kind == RS_TOK_LBRACE ||
                    mcur(&lex)->kind == RS_TOK_LPAREN ||
                    mcur(&lex)->kind == RS_TOK_LBRACKET) {
                    mscan_generated_macros(mod, &lex, module_id);
                    (void)mmatch(&lex, RS_TOK_SEMI);
                } else {
                    mskip_item(&lex);
                }
                continue;
            }
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unexpected token identifier at module scope");
        }
        if (tok.kind == RS_TOK_SEMI) {
            madv(&lex);
            continue;
        }
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "unexpected token %s at module scope",
                               rs_tok_name(tok.kind));
    }
    if (cf_safe_getenv("CF_RUST_TRACE")) {
        fprintf(stderr, "TRACE scan-done %d\n", module_id);
        fflush(stderr);
    }
    s_mg_diag_path = prev_path;
    s_mg_diag_source = prev_source;
    if (prev_path && prev_source)
        cf_micro_diag_set_source("rust", prev_path, prev_source);
    s_cfg_active_crate = saved_cfg_crate;
    s_mg_scan_current_module = saved_scan_module;
}

/* ------------------------------------------------------------------ */
/* Name resolution                                                     */
/* ------------------------------------------------------------------ */

static int mg_item_visible(const RsMgItem *item, int from_module) {
    if (item->vis == RS_MG_VIS_RESTRICTED)
        return item->vis_target_module >= 0 &&
               mg_is_descendant(from_module, item->vis_target_module);
    if (item->vis == RS_MG_VIS_PUB) return 1;
    if (item->vis == RS_MG_VIS_CRATE)
        return mg_module_crate(item->home_module) == mg_module_crate(from_module);
    return mg_is_descendant(from_module, item->home_module);
}

static bool mg_item_matches_ns(const RsMgItem *item, int want) {
    if (want == 0) return true;
    if (item->kind == RS_MG_ITEM_MACRO) return true;
    if (want == 1)
        return item->kind == RS_MG_ITEM_FN || item->kind == RS_MG_ITEM_CONST;
    if (want == 2)
        return item->kind == RS_MG_ITEM_STRUCT ||
               item->kind == RS_MG_ITEM_ENUM ||
               item->kind == RS_MG_ITEM_TRAIT ||
               item->kind == RS_MG_ITEM_ALIAS ||
               item->kind == RS_MG_ITEM_MODULE ||
               item->kind == RS_MG_ITEM_BUILTIN;
    if (want == 4)

        return item->kind == RS_MG_ITEM_STRUCT ||

               item->kind == RS_MG_ITEM_ENUM ||

               item->kind == RS_MG_ITEM_TRAIT ||

               item->kind == RS_MG_ITEM_ALIAS ||

               item->kind == RS_MG_ITEM_BUILTIN;

    return true;
}

static RsModule *s_parse_current_mod;

static int s_mg_scope_path[32];
static int mg_lookup_scope_depth_ns(int from_module, int module, const char *name,
                                    size_t len, RsMgResolved *out, int depth,
                                    int want, char *err, size_t errsz,
                                    bool follow_parent) {
    if (depth > 16) return 0;
    /* Glob re-exports can form cycles and diamonds; do not revisit a
     * module already on the active lookup path. */
    for (int pd = 0; pd < depth && pd < 32; pd++)
        if (s_mg_scope_path[pd] == module) return 0;
    if (depth < 32) s_mg_scope_path[depth] = module;
    int saw_private = 0;
    RsMgItem *macro_item = NULL;
    mg_item_index_sync();
    unsigned look_b = mg_item_bucket(module, name, len);
    for (int i = s_mg_item_buckets[look_b]; i >= 0; i = s_mg_item_next[i]) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module != module) continue;
        if (!rs_slice_eq(item->name, item->len, name, len)) continue;
        if (!mg_item_visible(item, from_module)) {
            if (depth > 0 && item->origin == 1) continue;
            saw_private = 1;
            continue;
        }
        if (item->kind == RS_MG_ITEM_MACRO) {
            if (!macro_item) macro_item = item;
            continue;
        }
        if (!mg_item_matches_ns(item, want)) continue;
        if (out) {
            memset(out, 0, sizeof(*out));
            out->kind = item->kind;
            out->mangled = item->mangled;
            out->mlen = item->mlen;
            out->target_module = item->target_module;
            out->home_module = item->home_module;
        }
        return 1;
    }
    if (macro_item && (want == 0 || want == 3)) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->kind = macro_item->kind;
            out->mangled = macro_item->mangled;
            out->mlen = macro_item->mlen;
            out->target_module = macro_item->target_module;
            out->home_module = macro_item->home_module;
        }
        return 1;
    }
    int glob_private = 0;
    /* Glob imports: only visible inside the importing module tree unless the
     * use itself was public. */
    mg_use_index_sync();
    for (int i = (module >= 0 && module < RS_MG_MAX_MODULES) ? s_mg_mod_use_head[module] : -1;
         i >= 0; i = s_mg_use_next[i]) {
        RsMgUse *use = &s_mg.uses[i];
        if (!use->is_glob || !use->resolved || use->module != module) continue;
        if (use->pub_vis == RS_MG_VIS_PRIVATE &&
            !mg_is_descendant(from_module, module))
            continue;
        if (use->pub_vis == RS_MG_VIS_RESTRICTED &&
            (use->vis_target_module < 0 || !mg_is_descendant(from_module, use->vis_target_module)))
            continue;
        if (use->builtin_glob) {
            /* A builtin glob (`use core::arch::*`, `use std::*`) must not
             * mask a real imported item in the value namespace: value
             * lookups first ask for want=1 and then retry want=0, while
             * direct items (such as an imported tuple struct constructor)
             * only match the type namespace. */
            if (want == 1) continue;
            if (out) {
                memset(out, 0, sizeof(*out));
                out->kind = RS_MG_ITEM_BUILTIN;
                out->mangled = name;
                out->mlen = len;
                out->target_module = -1;
                out->home_module = module;
            }
            return 1;
        }
        if (use->target_module < 0) continue;
        /* An enum glob exposes only that enum's variants, never unrelated
         * items or variants of other enums in its containing module. */
        int found = use->enum_glob ? 0 :
            mg_lookup_scope_depth_ns(from_module, use->target_module, name,
                                             len, out, depth + 1, want, err, errsz,
                                             false);
        if (found > 0) return 1;
        if (found < 0) glob_private = 1;
        /* Glob re-exports of enum variants (`pub use Bar::*`). */
        if (use->enum_glob && want != 2 && want != 4) {
            for (size_t vi9 = 0; vi9 < s_mg_variant_count; vi9++) {
                const RsMgVariant *vr = &s_mg_variants[vi9];
                if (!rs_slice_eq(vr->var_name, vr->var_len, name, len))
                    continue;
                if (vr->module != use->target_module ||
                    !rs_slice_eq(vr->enum_name, vr->enum_len,
                                 use->enum_glob, use->enum_glob_len))
                    continue;
                if (vr->vis != RS_MG_VIS_PUB &&
                    vr->module != from_module &&
                    !mg_is_descendant(from_module, vr->module))
                    continue;
                if (out) {
                    memset(out, 0, sizeof(*out));
                    /* Value-namespace hit: patterns/values resolve
                     * the variant by name against the subject enum;
                     * posing as a type item breaks pattern parsing. */
                    out->kind = RS_MG_ITEM_CONST;
                    out->mangled = vr->var_name;
                    out->mlen = vr->var_len;
                    out->target_module = vr->module;
                    out->home_module = vr->module;
                }
                return 1;
            }
        }
    }
    /* Lexical scope chain: enclosing modules are in scope. */
    if (follow_parent) {
        int parent = s_mg.modules[module].parent;
        if (parent >= 0) {
            int found = mg_lookup_scope_depth_ns(from_module, parent, name,
                                                 len, out, depth + 1, want,
                                                 err, errsz, true);
            if (found > 0) return 1;
            if (found < 0) glob_private = 1;
        }
    }
    if (saw_private || glob_private) {
        if (out) memset(out, 0, sizeof(*out));
        if (err && errsz)
            snprintf(err, errsz, "item '%.*s' is private", (int)len, name);
        return -1;
    }
    if (out) memset(out, 0, sizeof(*out));
    return 0;
}

static int mg_lookup_scope_ns_ex(int from_module, int module, const char *name,
                                 size_t len, int want, RsMgResolved *out,
                                 char *err, size_t errsz, bool follow_parent) {
    return mg_lookup_scope_depth_ns(from_module, module, name, len, out, 0, want,
                                    err, errsz, follow_parent);
}
static int mg_lookup_scope_ns(int from_module, int module, const char *name,
                              size_t len, int want, RsMgResolved *out, char *err,
                              size_t errsz) {
    /* Rust module scopes are lexical per module: a child module does not
     * inherit its parent's unqualified item names without an explicit
     * `use super::*;` or similar import. */
    return mg_lookup_scope_depth_ns(from_module, module, name, len, out, 0, want,
                                    err, errsz, false);
}

__attribute__((unused))
static int mg_lookup_scope(int from_module, int module, const char *name,
                           size_t len, RsMgResolved *out, char *err,
                           size_t errsz) {
    return mg_lookup_scope_depth_ns(from_module, module, name, len, out, 0, 0,
                                    err, errsz, true);
}

/* Resolve a path from from_module. Returns 1 on success, 0 when the path is
 * not a module/item path (the caller may try an associated-type prefix), and
 * -1 on a hard error (privacy or forbidden dependency). */
static int mg_builtin_trait_name(const char *name, size_t len);

/* Reuse the prelude exported by the selected source library. A crate's
 * own explicit prelude takes precedence, including inside core and std. */
static int mg_prelude_use(int crate) {
    if (crate < 0 || crate >= s_mg.crate_count) return 0;
    const RsMgCrate *c = &s_mg.crates[crate];
    if (c->prelude_use) return c->prelude_use;
    if (c->no_core || c->no_implicit_prelude) return 0;
    int dep = c->no_std ? -1 : mg_find_crate("std", 3);
    if (dep < 0 || !(c->deps_mask & (1UL << dep))) dep = mg_find_crate("core", 4);
    if (dep < 0 || !(c->deps_mask & (1UL << dep))) return 0;
    return s_mg.crates[dep].prelude_use;
}

static int mg_lookup_path_ns(int from_module, const char *const *segs,
                             const size_t *lens, size_t count, int want,
                             RsMgResolved *out, char *err, size_t errsz) {
    if (out) memset(out, 0, sizeof(*out));
    if (!count) return 0;
    int module = -1;
    size_t idx = 0;
    int crate = mg_module_crate(from_module);
    int root_module = mg_crate_root_module(crate);

    int aliased = mg_find_mod_alias(segs[0], lens[0]);
    if (aliased >= 0) {
        module = aliased;
        idx = 1;
    } else if (mg_text_eq(segs[0], lens[0], "crate")) {
        module = root_module;
        idx = 1;
    } else if (mg_text_eq(segs[0], lens[0], "self")) {
        module = from_module;
        idx = 1;
    } else if (mg_text_eq(segs[0], lens[0], "super")) {
        module = from_module;
        while (idx < count && mg_text_eq(segs[idx], lens[idx], "super")) {
            int parent = s_mg.modules[module].parent;
            if (parent < 0) {
                snprintf(err, errsz, "'super' used at crate root");
                return -1;
            }
            module = parent;
            idx++;
        }
    } else {
        RsMgResolved first;
        int found = mg_lookup_scope_ns_ex(from_module, from_module, segs[0], lens[0],
                                       count == 1 ? (want == 2 ? 4 : want) : 2,
                                       &first, err, errsz, count > 1);
        /* A child module's parent-scope items are not unqualified in
         * Rust; if the only hit came from an ancestor module and the
         * name also refers to a dependency crate, resolve the crate. */
        if (found > 0 && count > 1 && first.kind == RS_MG_ITEM_MODULE &&
            first.home_module != from_module &&
            mg_is_descendant(from_module, first.home_module)) {
            int dep_ci = mg_find_import(crate, segs[0], lens[0]);
            if (dep_ci >= 0 && dep_ci != crate &&
                (s_mg.crates[crate].deps_mask & (1UL << dep_ci)))
                found = 0;
        }
        if (found == 0) {
            int prelude_index = mg_prelude_use(crate);
            if (prelude_index) {
                RsMgUse *prelude = &s_mg.uses[prelude_index - 1];
                if (prelude->resolved && prelude->target_module != from_module) {
                    int visible = mg_lookup_scope_ns(from_module, prelude->target_module,
                        segs[0], lens[0], count == 1 ? (want == 2 ? 4 : want) : 2,
                        &first, err, errsz);
                    if (visible > 0) found = visible;
                }
            }
        }
        if (found == 0) {
            for (int ii = 0; ii < s_mg.item_count && found == 0; ii++) {
                RsMgItem *it = &s_mg.items[ii];
                if (!it->extern_crate_alias ||
                    !rs_slice_eq(it->name, it->len, segs[0], lens[0]) ||
                    !mg_item_visible(it, from_module) ||
                    !mg_item_matches_ns(it, count == 1 ? (want == 2 ? 4 : want) : 2))
                    continue;
                if (out) {
                    memset(out, 0, sizeof(*out));
                    out->kind = it->kind;
                    out->mangled = it->mangled;
                    out->mlen = it->mlen;
                    out->target_module = it->target_module;
                    out->home_module = it->home_module;
                }
                first = *out;
                found = 1;
            }
        }

        if (found == 0 && count == 1 && want == 2) {

            RsMgResolved mres;

            if (mg_lookup_scope_ns(from_module, from_module, segs[0], lens[0],

                                 2, &mres, err, errsz) > 0 &&

                mres.kind == RS_MG_ITEM_MODULE) {

                first = mres;

                found = 1;

            }

        }

        if (found < 0) return -1;
        if (found == 0 && count == 1 &&
            (want == 0 || want == 2 || want == 3) &&
            mg_builtin_trait_name(segs[0], lens[0])) {
            if (out) {
                memset(out, 0, sizeof(*out));
                out->kind = RS_MG_ITEM_TRAIT;
                out->mangled = segs[0];
                out->mlen = lens[0];
                out->target_module = -1;
                out->home_module = from_module;
            }
            return 1;
        }
        if (found > 0) {
            if (count == 1 && first.kind == RS_MG_ITEM_MODULE) {

                RsMgResolved tres;

                if (mg_lookup_scope_ns(from_module, from_module, segs[0], lens[0],

                                     4, &tres, err, errsz) > 0)

                    first = tres;

            }

            if (count == 1) {
                if (out) *out = first;
                return 1;
            }
            if (first.kind == RS_MG_ITEM_BUILTIN) {
                if (out) {
                    memset(out, 0, sizeof(*out));
                    out->kind = RS_MG_ITEM_BUILTIN;
                    out->mangled = segs[count - 1];
                    out->mlen = lens[count - 1];
                    out->target_module = -1;
                    out->home_module = from_module;
                }
                return 1;
            }
            if (first.kind != RS_MG_ITEM_MODULE) return 0;
            module = first.target_module;
            idx = 1;
        } else {
            int ci = mg_find_import(crate, segs[0], lens[0]);
            if (ci < 0) {
                if (mg_text_eq(segs[0], lens[0], "core") ||
                    mg_text_eq(segs[0], lens[0], "std") ||
                    mg_text_eq(segs[0], lens[0], "alloc")) {
                    if (out) {
                        memset(out, 0, sizeof(*out));
                        out->kind = RS_MG_ITEM_BUILTIN;
                        out->mangled = segs[count - 1];
                        out->mlen = lens[count - 1];
                        out->target_module = -1;
                        out->home_module = from_module;
                    }
                    return 1;
                }
                return 0;
            }
            if (ci != crate && !(s_mg.crates[crate].deps_mask & (1UL << ci))) {
                if (err && errsz)
                    snprintf(err, errsz,
                             "crate '%.*s' is not a dependency of crate '%.*s'",
                             (int)lens[0], segs[0],
                             (int)s_mg.crates[crate].name_len,
                             s_mg.crates[crate].name);
                return -1;
            }
            module = s_mg.crates[ci].root_module;
            idx = 1;
        }
    }
    if (idx >= count) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->kind = RS_MG_ITEM_MODULE;
            out->target_module = module;
            out->home_module = module;
        }
        return 1;
    }
    for (; idx < count; idx++) {
        RsMgResolved item;
        int found = mg_lookup_scope_ns_ex(from_module, module, segs[idx], lens[idx],
                                          idx + 1 == count ? (want == 2 ? 4 : want) : 2,
                                          &item, err, errsz, false);
        if (found == 0 && idx + 1 == count && want == 2) {

            found = mg_lookup_scope_ns_ex(from_module, module, segs[idx],

                                          lens[idx], 2, &item, err, errsz, false);

        }

        if (found <= 0) {
            /* Same-named inline modules from distinct macro expansions
             * (signed_shrinker vs unsigned_shrinker): retry in sibling
             * modules (same parent, name or name$<n>). */
            if (found == 0 && idx > 0 && module >= 0 &&
                module < s_mg.module_count) {
                int par = s_mg.modules[module].parent;
                const char *mn = s_mg.modules[module].name;
                size_t ml = s_mg.modules[module].name_len;
                size_t base_len = ml;
                for (size_t z = 0; z < ml; z++)
                    if (mn && mn[z] == '$') { base_len = z; break; }
                for (int cand = 0; cand < s_mg.module_count && found <= 0; cand++) {
                    if (cand == module || s_mg.modules[cand].parent != par)
                        continue;
                    const char *cn = s_mg.modules[cand].name;
                    size_t cl = s_mg.modules[cand].name_len;
                    if (!cn || cl < base_len || memcmp(cn, mn, base_len) != 0)
                        continue;
                    if (cl != base_len && cn[base_len] != '$') continue;
                    RsMgResolved item2;
                    int f2 = mg_lookup_scope_ns_ex(from_module, cand, segs[idx],
                                                   lens[idx],
                                                   idx + 1 == count ? (want == 2 ? 4 : want) : 2,
                                                   &item2, err, errsz, false);
                    if (f2 > 0) {
                        item = item2;
                        module = cand;
                        found = f2;
                    }
                }
            }
            if (found <= 0) return found;
        }
        if (idx + 1 == count && item.kind == RS_MG_ITEM_MODULE) {

            RsMgResolved tres;

            if (mg_lookup_scope_ns_ex(from_module, module, segs[idx], lens[idx],

                                      4, &tres, err, errsz, false) > 0)

                item = tres;

        }

        if (idx + 1 == count) {
            if (out) *out = item;
            return 1;
        }
        if (item.kind == RS_MG_ITEM_BUILTIN) {
            if (out) {
                memset(out, 0, sizeof(*out));
                out->kind = RS_MG_ITEM_BUILTIN;
                out->mangled = segs[count - 1];
                out->mlen = lens[count - 1];
                out->target_module = -1;
                out->home_module = from_module;
            }
            return 1;
        }
        if (item.kind != RS_MG_ITEM_MODULE) return 0;
        module = item.target_module;
    }
    return 0;
}

static int mg_lookup_path(int from_module, const char *const *segs,
                          const size_t *lens, size_t count, RsMgResolved *out,
                          char *err, size_t errsz) {
    return mg_lookup_path_ns(from_module, segs, lens, count, 0, out, err, errsz);
}

static void mg_import_visibility(RsMgItem *item, const RsMgUse *use) {
    item->vis = use->pub_vis ? use->pub_vis : RS_MG_VIS_PRIVATE;
    item->vis_target_module = use->vis_target_module;
}

static void mg_add_import_alias(RsModule *mod, RsMgUse *use,
                                const RsMgResolved *target,
                                const char *alias, size_t alias_len) {
    if (alias_len == 1 && alias[0] == '_') return;
    int target_ns = target->kind == RS_MG_ITEM_MACRO ? 2 :
                    (target->kind == RS_MG_ITEM_FN ||
                     target->kind == RS_MG_ITEM_CONST) ? 1 : 0;
    mg_item_index_sync();
    unsigned imp_b = mg_item_bucket(use->module, alias, alias_len);
    for (int i = s_mg_item_buckets[imp_b]; i >= 0; i = s_mg_item_next[i]) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module == use->module && rs_slice_eq(item->name, item->len, alias, alias_len)) {
            int same_target =
                (item->mlen == target->mlen &&
                 item->mangled && target->mangled &&
                 memcmp(item->mangled, target->mangled, item->mlen) == 0) ||
                (item->kind == RS_MG_ITEM_MODULE &&
                 target->kind == RS_MG_ITEM_MODULE &&
                 item->target_module == target->target_module);
            if (same_target) {
                if (use->pub_vis && use->pub_vis != RS_MG_VIS_PRIVATE)
                    mg_import_visibility(item, use);
                return;
            }
            int item_ns = item->kind == RS_MG_ITEM_MACRO ? 2 :
                          (item->kind == RS_MG_ITEM_FN ||
                           item->kind == RS_MG_ITEM_CONST) ? 1 : 0;

            if ((target->kind == RS_MG_ITEM_MODULE ||

                 item->kind == RS_MG_ITEM_MODULE) &&

                target->kind != item->kind)

                continue;

            if (item_ns != target_ns)
                continue;
            cf_micro_diag_error_at(use->line, use->col,
                                   "the name '%.*s' is defined multiple times in this module",
                                   (int)alias_len, alias);
        }
    }
    if (s_mg.item_count >= RS_MG_MAX_ITEMS)
        cf_micro_diag_error_at(use->line, use->col,
                               "too many module items (max %d)", RS_MG_MAX_ITEMS);
    RsMgItem *item = &s_mg.items[s_mg.item_count++];
    memset(item, 0, sizeof(*item));
    item->name = mg_arena_copy(&mod->arena, alias, alias_len);
    item->len = alias_len;
    item->mangled = target->mangled;
    item->mlen = target->mlen;
    item->kind = target->kind;
    item->target_module = target->kind == RS_MG_ITEM_MODULE
                              ? target->target_module
                              : -1;
    item->home_module = use->module;
    item->origin = 1;
    mg_import_visibility(item, use);
    item->line = use->line;
    item->col = use->col;
    /* Variant imports resolved via the scan registry also need a
     * var alias so patterns/values parse as the enum variant. */
    if (target->kind == RS_MG_ITEM_CONST &&
        !mg_find_var_alias(use->module, alias, alias_len)) {
        for (size_t vi9 = 0; vi9 < s_mg_variant_count; vi9++) {
            const RsMgVariant *vr = &s_mg_variants[vi9];
            if (rs_slice_eq(vr->var_name, vr->var_len, target->mangled, target->mlen) &&
                vr->module == target->home_module &&
                s_mg_var_alias_count < 128) {
                s_mg_var_aliases[s_mg_var_alias_count++] = (RsMgVarAlias){
                    .module = use->module,
                    .alias = alias,
                    .alias_len = alias_len,
                    .enum_name = vr->enum_name,
                    .enum_len = vr->enum_len,
                    .var_name = vr->var_name,
                    .var_len = vr->var_len
                };
                break;
            }
        }
    }
}

static int mg_macro_only_crate_name(const char *name, size_t len) {
    for (int i = 0; i < s_mg.proc_macro_count; i++)
        if (rs_slice_eq(s_mg.proc_macro_names[i],
                        strlen(s_mg.proc_macro_names[i]), name, len))
            return 1;
    if (mg_text_eq(name, len, "iocraft_macros")) return 1;
    if (RS_STR_SUFFIX(name, len, "_macro")) return 1;
    if (RS_STR_SUFFIX(name, len, "_derive")) return 1;
    if (RS_STR_SUFFIX(name, len, "_attributes")) return 1;
    return 0;
}

static int mg_builtin_trait_name(const char *name, size_t len) {
    static const char *const names[] = {
        "Drop", "PinnedDrop", "Clone", "Copy", "Default", "PartialEq", "Eq", "PartialOrd",
        "Ord", "Hash", "Debug", "Display", "Deref", "DerefMut", "Index",
        "IndexMut", "AsRef", "AsMut", "Borrow", "BorrowMut", "From", "Into",
        "TryFrom", "TryInto", "Iterator", "IntoIterator", "FromIterator",
        "ExactSizeIterator", "DoubleEndedIterator", "FusedIterator", "Binary",
        "LowerHex", "UpperHex", "Octal", "LowerExp", "UpperExp", "Pointer",
        "Write", "Send", "Sync", "Extend", "FromStr", "ToString", "Future",
        "Stream", "Fn", "FnMut", "FnOnce", "Unpin", "Sized", "UnwindSafe", "RefUnwindSafe", "UnwindSafe", "RefUnwindSafe", "Any", "Error"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strlen(names[i]) == len && memcmp(names[i], name, len) == 0)
            return 1;
    return 0;
}

static void mg_add_builtin_alias(RsModule *mod, RsMgUse *use,
                                 bool macro_only) {

    if (use->seg_count == 0) return;
    if (use->is_glob) {
        if (use->seg_count >= 1 &&
            (mg_text_eq(use->segs[0], use->lens[0], "std") ||
             mg_text_eq(use->segs[0], use->lens[0], "core") ||
             mg_text_eq(use->segs[0], use->lens[0], "alloc")))
            use->builtin_glob = 1;
        /* `use std::env::*;` brings the env intrinsics into scope. */
        bool env_glob = (use->seg_count == 1 &&
                         mg_text_eq(use->segs[0], use->lens[0], "env")) ||
                        (use->seg_count == 2 &&
                         (mg_text_eq(use->segs[0], use->lens[0], "std") ||
                          mg_text_eq(use->segs[0], use->lens[0], "core")) &&
                         mg_text_eq(use->segs[1], use->lens[1], "env"));
        if (!env_glob) return;
        static const struct { const char *name; size_t len; const char *synth; size_t slen; } env_fns[] = {
            { "var", 3, "__cf_std_env_var", 16 },
            { "var_os", 6, "__cf_env_var_os", 15 },
            { "vars", 4, "__cf_env_vars", 13 },
            { "vars_os", 7, "__cf_env_vars_os", 16 },
            { "args", 4, "__cf_env_args", 13 },
            { "args_os", 7, "__cf_env_args_os", 16 },
        };
        for (size_t fi = 0; fi < sizeof(env_fns) / sizeof(env_fns[0]); fi++) {
            if (s_mg.item_count >= RS_MG_MAX_ITEMS) return;
            bool dup = false;
            for (int i = 0; i < s_mg.item_count; i++) {
                RsMgItem *it = &s_mg.items[i];
                if (it->home_module == use->module && rs_slice_eq(it->name, it->len, env_fns[fi].name, env_fns[fi].len))
                    dup = true;
            }
            if (dup) continue;
            RsMgItem *item = &s_mg.items[s_mg.item_count++];
            memset(item, 0, sizeof(*item));
            item->name = mg_arena_copy(&mod->arena, env_fns[fi].name, env_fns[fi].len);
            item->len = env_fns[fi].len;
            item->mangled = env_fns[fi].synth;
            item->mlen = env_fns[fi].slen;
            item->kind = RS_MG_ITEM_BUILTIN;
            mg_import_visibility(item, use);
            item->home_module = use->module;
            item->origin = 1;
            item->target_module = -1;
            item->line = use->line;
            item->col = use->col;
        }
        return;
    }
    const char *orig = use->segs[use->seg_count - 1];
    size_t orig_len = use->lens[use->seg_count - 1];
    const char *alias = use->alias_len ? use->alias : orig;
    size_t alias_len = use->alias_len ? use->alias_len : orig_len;
    int kind = RS_MG_ITEM_BUILTIN;
    const char *mangled = alias;
    size_t mlen = alias_len;
    if (macro_only) {
        /* Items imported from a proc-macro crate live in the macro
         * namespace; do not register them as traits/types, or names like
         * Deserialize collide with real trait re-exports. */
        kind = RS_MG_ITEM_MACRO;
    } else if (mg_builtin_trait_name(orig, orig_len)) {
        kind = RS_MG_ITEM_TRAIT;
        mangled = orig;
        mlen = orig_len;
    } else if (mg_text_eq(orig, orig_len, "Option") ||
               mg_text_eq(orig, orig_len, "Result")) {
        kind = RS_MG_ITEM_ENUM;
        mangled = orig;
        mlen = orig_len;
    } else {
        static const char *const prelude_structs[] = {
            "Box", "Vec", "String", "OsString", "OsStr", "Path", "PathBuf", "Utf8Error", "FromUtf8Error",
            "Arc", "Rc", "Mutex", "RefCell",
            "Command", "Output", "ExitStatus", "Args", "Stdout", "Stderr",
            "Child", "ChildStdin", "ChildStdout", "ChildStderr", "CpuidResult",
            "HashMap", "BTreeMap", "VecDeque"
        };
        for (size_t i = 0; i < sizeof(prelude_structs) / sizeof(prelude_structs[0]); i++) {
            if (mg_text_eq(orig, orig_len, prelude_structs[i])) {
                kind = RS_MG_ITEM_STRUCT;
                mangled = orig;
                mlen = orig_len;
                break;
            }
        }
        if (mg_text_eq(orig, orig_len, "is_separator")) {
            kind = RS_MG_ITEM_BUILTIN;
            mangled = "__cf_path_is_separator";
            mlen = 22;
        } else if (mg_text_eq(orig, orig_len, "min")) {
            kind = RS_MG_ITEM_BUILTIN;
            mangled = "__cf_cmp_min";
            mlen = 12;
        } else if (mg_text_eq(orig, orig_len, "max")) {
            kind = RS_MG_ITEM_BUILTIN;
            mangled = "__cf_cmp_max";
            mlen = 12;
        }
    }
    mg_item_index_sync();
    unsigned bi_b = mg_item_bucket(use->module, alias, alias_len);
    for (int i = s_mg_item_buckets[bi_b]; i >= 0; i = s_mg_item_next[i]) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module == use->module && rs_slice_eq(item->name, item->len, alias, alias_len) &&
            item->kind == kind && item->mlen == mlen &&
            item->mangled && memcmp(item->mangled, mangled, mlen) == 0) {
            if (use->pub_vis && use->pub_vis != RS_MG_VIS_PRIVATE)
                mg_import_visibility(item, use);
            return;
        }
    }
    if (s_mg.item_count >= RS_MG_MAX_ITEMS)
        cf_micro_diag_error_at(use->line, use->col,
                               "too many module items (max %d)", RS_MG_MAX_ITEMS);
    RsMgItem *item = &s_mg.items[s_mg.item_count++];
    memset(item, 0, sizeof(*item));
    item->name = mg_arena_copy(&mod->arena, alias, alias_len);
    item->len = alias_len;
    item->mangled = mangled;
    item->mlen = mlen;
    item->kind = kind;
    mg_import_visibility(item, use);
    item->home_module = use->module;
    item->origin = 1;
    item->target_module = -1;
    item->line = use->line;
    item->col = use->col;
}

static void mg_resolve_imports_pass(RsModule *mod, bool allow_unresolved) {
    int remaining = 0;
    for (int i = 0; i < s_mg.use_count; i++)
        if (!s_mg.uses[i].resolved) remaining++;
    while (remaining > 0) {
        int progress = 0;
        RsMgUse *pass_bad = NULL;
        char pass_bad_error[192];
        pass_bad_error[0] = '\0';
        for (int i = 0; i < s_mg.use_count; i++) {
            RsMgUse *use = &s_mg.uses[i];
            if (use->resolved) continue;
            if (cf_safe_getenv("CF_RUST_TRACE")) {
                fprintf(stderr, "TRACE resolve rem=%d i=%d mod=%d line=%d segs=%d first=%.*s last=%.*s\n",
                        remaining, i, use->module, use->line, (int)use->seg_count,
                        use->seg_count ? (int)use->lens[0] : 0,
                        use->seg_count ? use->segs[0] : "",
                        use->seg_count ? (int)use->lens[use->seg_count - 1] : 0,
                        use->seg_count ? use->segs[use->seg_count - 1] : "");
                fflush(stderr);
            }
            if (use->seg_count > 0 &&
                ((mg_text_eq(use->segs[0], use->lens[0], "core") &&
                  mg_find_crate("core", 4) < 0) ||
                 (mg_text_eq(use->segs[0], use->lens[0], "bitflags") &&
                  mg_find_crate("bitflags", 8) < 0) ||
                 mg_text_eq(use->segs[0], use->lens[0], "iocraft_macros") ||
                 (mg_text_eq(use->segs[0], use->lens[0], "alloc") &&
                  mg_find_crate("alloc", 5) < 0 &&
                  !(g_cf.cli_flags & CLI_VERILOG)) ||
                 (mg_text_eq(use->segs[0], use->lens[0], "std") &&
                  mg_find_crate("std", 3) < 0 &&
                  !(g_cf.cli_flags & CLI_VERILOG)))) {
                int is_builtin_crate =
                    mg_text_eq(use->segs[0], use->lens[0], "core") ||
                    mg_text_eq(use->segs[0], use->lens[0], "std") ||
                    mg_text_eq(use->segs[0], use->lens[0], "alloc");
                if (is_builtin_crate) mg_add_builtin_alias(mod, use, false);
                use->target_module = -1;
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            char error[192];
            error[0] = '\0';
            RsMgResolved target;
            int rc = mg_lookup_path(use->module, use->segs, use->lens,
                                    use->seg_count, &target, error,
                                    sizeof(error));
            if (rc == 0 && use->seg_count > 0) {
                /* 2015-style absolute use paths resolve from the
                 * crate root when not found in the current module. */
                int root_mod = mg_crate_root_module(
                    mg_module_crate(use->module));
                if (root_mod >= 0 && root_mod != use->module) {
                    char rerr[192];
                    rerr[0] = '\0';
                    int rc2 = mg_lookup_path(root_mod, use->segs, use->lens,
                                             use->seg_count, &target, rerr,
                                             sizeof(rerr));
                    if (rc2 > 0) rc = rc2;
                }
            }
            if (rc < 0) {
                if (!pass_bad) {
                    pass_bad = use;
                    snprintf(pass_bad_error, sizeof(pass_bad_error), "%s",
                             error[0] ? error : "invalid import");
                }
                continue;
            }
            if (rc == 0) {
                if (use->seg_count >= 2 && !use->is_glob) {
                    RsMgResolved parent;
                    char perr[192];
                    perr[0] = '\0';
                    if (mg_lookup_path(use->module, use->segs, use->lens,
                                       use->seg_count - 1, &parent, perr,
                                       sizeof(perr)) > 0 &&
                        parent.kind == RS_MG_ITEM_ENUM) {
                        if (s_mg_var_alias_count < 128) {
                            const char *al = use->alias_len ? use->alias : use->segs[use->seg_count - 1];
                            size_t alen = use->alias_len ? use->alias_len : use->lens[use->seg_count - 1];
                            s_mg_var_aliases[s_mg_var_alias_count++] = (RsMgVarAlias){
                                .module = use->module,
                                .alias = al,
                                .alias_len = alen,
                                .enum_name = parent.mangled,
                                .enum_len = parent.mlen,
                                .var_name = use->segs[use->seg_count - 1],
                                .var_len = use->lens[use->seg_count - 1]
                            };
                        }
                        use->resolved = 1;
                        progress++;
                        remaining--;
                        continue;
                    }
                }
                if (!use->is_glob && use->seg_count == 1 &&
                    rs_parse_type_name(use->segs[0], use->lens[0]) != RS_TY_INFER) {
                    /* Primitive re-export: `pub use i32;` */
                    const char *alias = use->alias_len ? use->alias : use->segs[0];
                    size_t alias_len = use->alias_len ? use->alias_len : use->lens[0];
                    bool dup = false;
                    for (int i = 0; i < s_mg.item_count; i++) {
                        RsMgItem *it = &s_mg.items[i];
                        if (it->home_module == use->module && it->kind == RS_MG_ITEM_PRIMITIVE &&
                            rs_slice_eq(it->name, it->len, alias, alias_len))
                            dup = true;
                    }
                    if (!dup && s_mg.item_count < RS_MG_MAX_ITEMS) {
                        RsMgItem *item = &s_mg.items[s_mg.item_count++];
                        memset(item, 0, sizeof(*item));
                        item->name = mg_arena_copy(&mod->arena, alias, alias_len);
                        item->len = alias_len;
                        item->mangled = use->segs[0];
                        item->mlen = use->lens[0];
                        item->kind = RS_MG_ITEM_PRIMITIVE;
                        mg_import_visibility(item, use);
                        item->home_module = use->module;
                        item->origin = 1;
                        item->target_module = -1;
                        item->line = use->line;
                        item->col = use->col;
                    }
                    use->resolved = 1;
                    progress++;
                    remaining--;
                }
                if (use->seg_count > 0 &&
                    mg_macro_only_crate_name(use->segs[0], use->lens[0])) {
                    if (!use->is_glob &&
                        !(use->alias_len == 0 && use->seg_count == 1))
                        mg_add_builtin_alias(mod, use, true);
                    /* Glob/name imports from proc-macro crates only bring
                     * macros into the macro namespace; mark them resolved
                     * without creating type items. */
                    use->resolved = 1;
                    progress++;
                    remaining--;
                }
                continue;
            }
            if (use->is_glob) {
                if (target.kind == RS_MG_ITEM_ENUM) {
                    use->target_module = target.home_module;
                    use->enum_glob = use->segs[use->seg_count - 1];
                    use->enum_glob_len = use->lens[use->seg_count - 1];
                    int geid = rs_find_enum(mod, target.mangled, target.mlen);
                    if (geid >= 0) {
                        const RsEnumDef *ged = &mod->enums[geid];
                        for (size_t vi = 0; vi < ged->variant_count; vi++) {
                            const RsEnumVariant *gv = &ged->variants[vi];
                            if (s_mg_var_alias_count >= 128) break;
                            if (mg_find_var_alias(use->module, gv->name, gv->name_len))
                                continue;
                            s_mg_var_aliases[s_mg_var_alias_count++] = (RsMgVarAlias){
                                .module = use->module,
                                .alias = gv->name,
                                .alias_len = gv->name_len,
                                .enum_name = target.mangled,
                                .enum_len = target.mlen,
                                .var_name = gv->name,
                                .var_len = gv->name_len
                            };
                        }
                    }
                    use->resolved = 1;
                    progress++;
                    remaining--;
                    continue;
                }
                if (target.kind != RS_MG_ITEM_MODULE) {
                    use->seg_count = 0; /* mark as hard error later */
                    snprintf(error, sizeof(error),
                             "cannot glob-import from a non-module item");
                    cf_micro_diag_error_at(use->line, use->col, "%s", error);
                }
                use->target_module = target.target_module;
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            mg_add_import_alias(mod, use, &target, use->alias, use->alias_len);
            if (!use->is_glob && use->seg_count >= 2) {
                /* A module may share its name with a value in the same
                 * parent (`use api::map` where api has fn map and
                 * mod map): register the module alias too so paths
                 * like `map::extra()` resolve in the module namespace. */
                RsMgResolved parent_res;
                char perr[192];
                perr[0] = '\0';
                if (mg_lookup_path(use->module, use->segs, use->lens,
                                   use->seg_count - 1, &parent_res, perr,
                                   sizeof(perr)) > 0 &&
                    parent_res.kind == RS_MG_ITEM_MODULE) {
                    int child = mg_find_child_module(
                        parent_res.target_module,
                        use->segs[use->seg_count - 1],
                        use->lens[use->seg_count - 1]);
                    if (child >= 0) {
                        RsMgResolved mres;
                        memset(&mres, 0, sizeof(mres));
                        mres.kind = RS_MG_ITEM_MODULE;
                        mres.mangled = s_mg.modules[child].name;
                        mres.mlen = s_mg.modules[child].name_len;
                        mres.target_module = child;
                        mres.home_module = parent_res.target_module;
                        mg_add_import_alias(mod, use, &mres, use->alias,
                                            use->alias_len);
                    }
                }
            }
            if (!use->is_glob) {
                RsMgResolved val_target;
                char verr[192];
                verr[0] = '\0';
                if (mg_lookup_path_ns(use->module, use->segs, use->lens,
                                      use->seg_count, 1, &val_target, verr,
                                      sizeof(verr)) > 0 &&
                    !(val_target.kind == target.kind &&
                      val_target.mlen == target.mlen &&
                      val_target.mangled && target.mangled &&
                      memcmp(val_target.mangled, target.mangled,
                             target.mlen) == 0))
                    mg_add_import_alias(mod, use, &val_target, use->alias,
                                        use->alias_len);
            }
            use->resolved = 1;
            progress++;
            remaining--;
        }
        if (remaining > 0 && progress == 0) {
            if (allow_unresolved) break;
            if (pass_bad) {
                char pb2[160];
                size_t used2 = 0;
                pb2[0] = '\0';
                for (size_t j = 0; j < pass_bad->seg_count &&
                     used2 + 4 < sizeof(pb2); j++) {
                    int n = snprintf(pb2 + used2, sizeof(pb2) - used2,
                                     "%s%.*s", j ? "::" : "",
                                     (int)pass_bad->lens[j],
                                     pass_bad->segs[j]);
                    if (n > 0) used2 += (size_t)n;
                    if (used2 >= sizeof(pb2)) used2 = sizeof(pb2) - 1;
                }
                cf_micro_diag_set_source(
                    "rust", s_mg.modules[pass_bad->module].path,
                    s_mg.modules[pass_bad->module].source);
                cf_micro_diag_error_at(pass_bad->line, pass_bad->col,
                                       "unresolved import '%s' (%s)",
                                       pb2, pass_bad_error);
            }
            RsMgUse *use = NULL;
            for (int i = 0; i < s_mg.use_count; i++) {
                if (!s_mg.uses[i].resolved) {
                    use = &s_mg.uses[i];
                    break;
                }
            }
            if (!use) break;
            char pathbuf[160];
            size_t used = 0;
            pathbuf[0] = '\0';
            for (size_t j = 0; j < use->seg_count && used + 4 < sizeof(pathbuf); j++) {
                int n = snprintf(pathbuf + used, sizeof(pathbuf) - used, "%s%.*s",
                                 j ? "::" : "", (int)use->lens[j], use->segs[j]);
                if (n > 0) used += (size_t)n;
                if (used >= sizeof(pathbuf)) used = sizeof(pathbuf) - 1;
            }
            cf_micro_diag_set_source(
                "rust", s_mg.modules[use->module].path,
                s_mg.modules[use->module].source);
            cf_micro_diag_error_at(use->line, use->col,
                                   "unresolved import '%s'", pathbuf);
        }
    }
    /* Re-run value-namespace alias creation now that re-exports may have
     * appeared after an early module-namespace match. */
    for (int i = 0; i < s_mg.use_count; i++) {
        RsMgUse *use = &s_mg.uses[i];
        if (!use->resolved || use->is_glob || use->seg_count == 0) continue;
        if (mg_text_eq(use->segs[0], use->lens[0], "core") ||
            mg_text_eq(use->segs[0], use->lens[0], "std") ||
            mg_text_eq(use->segs[0], use->lens[0], "alloc"))
            continue;
        RsMgResolved val_target;
        char verr[192];
        verr[0] = '\0';
        if (mg_lookup_path_ns(use->module, use->segs, use->lens,
                              use->seg_count, 1, &val_target, verr,
                              sizeof(verr)) > 0)
            mg_add_import_alias(mod, use, &val_target, use->alias, use->alias_len);
    }
}

static int mg_topo_crates(void) {
    int indegree[RS_MG_MAX_CRATES];
    int used[RS_MG_MAX_CRATES];
    memset(indegree, 0, sizeof(indegree));
    memset(used, 0, sizeof(used));
    /* Edge dep -> crate means dep must be parsed first. Compute in-degree of
     * each crate as its dependency count and emit crates with no pending deps. */
    for (int i = 0; i < s_mg.crate_count; i++) indegree[i] = 0;
    for (int i = 0; i < s_mg.crate_count; i++) {
        unsigned long mask = s_mg.crates[i].deps_mask;
        for (int j = 0; j < s_mg.crate_count; j++)
            if (mask & (1UL << j)) indegree[i]++;
    }
    int produced = 0;
    while (produced < s_mg.crate_count) {
        int pick = -1;
        for (int i = 0; i < s_mg.crate_count; i++) {
            if (!used[i] && indegree[i] == 0) {
                pick = i;
                break;
            }
        }
        if (pick < 0) return 0; /* cycle */
        used[pick] = 1;
        s_mg.order[produced++] = pick;
        for (int i = 0; i < s_mg.crate_count; i++) {
            if (!used[i] && (s_mg.crates[i].deps_mask & (1UL << pick)))
                indegree[i]--;
        }
    }
    return 1;
}

static void mg_resolve_imports(RsModule *mod) {
    mg_resolve_imports_pass(mod, false);
}

static void mg_finish_graph_scan(RsModule *mod) {
    if (cf_safe_getenv("CF_RUST_TRACE")) { fprintf(stderr, "TRACE finish-topo\n"); fflush(stderr); }
    int ok = mg_topo_crates();
    if (!ok)
        cf_micro_diag_error_at(1, 1, "dependency cycle between crates");
    /* Best-effort import resolution before macro expansion so imported
     * macro aliases (e.g. `use defs::value as get;`) expand in round 0,
     * while imports of macro-generated items wait for the final pass. */
    mg_resolve_imports_pass(mod, true);
    if (cf_safe_getenv("CF_RUST_TRACE")) { fprintf(stderr, "TRACE finish-rescan\n"); fflush(stderr); }
    /* Second expansion pass with the full exported-macro registry:
     * cross-module macro invocations whose definitions were loaded
     * after the invoking module expand now. */
    for (int round = 0; round < 2; round++) {
        if (cf_safe_getenv("CF_RUST_TRACE")) { fprintf(stderr, "TRACE finish-round %d\n", round); fflush(stderr); }
        unsigned char mod_changed[RS_MG_MAX_MODULES];
        memset(mod_changed, 0, (size_t)(s_mg.module_count > 0 ? s_mg.module_count : 1));
        bool any_changed = false;
        for (int i = 0; i < s_mg.module_count; i++) {
            RsMgModule *module = &s_mg.modules[i];
            if (!module->source || module->disabled) continue;
            const char *before = module->source;
            cf_micro_diag_set_source("rust", module->path, module->source);
            int saved_parse_mod = s_parse_module_id;
            int saved_cfg_crate9 = s_cfg_active_crate;
            s_parse_module_id = i;
            s_cfg_active_crate = module->crate;
            int saved_mb_expand9 = s_mb_expand_module;
            s_mb_expand_module = i;
            module->source = expand_macro_rules(module->source, &mod->arena);
            s_mb_expand_module = saved_mb_expand9;
            s_cfg_active_crate = saved_cfg_crate9;
            {
                const char *crate_name = NULL;
                if (module->crate >= 0 && module->crate < s_mg.crate_count)
                    crate_name = s_mg.crates[module->crate].name;
                if (module->path && module->path[0])
                    module->source = mg_expand_includes(
                        &mod->arena, module->source, module->path,
                        crate_name, 0);
            }
            s_parse_module_id = saved_parse_mod;
            if (module->source != before) {
                mod_changed[i] = 1;
                any_changed = true;
            }
        }
        if (any_changed) {
            s_mg_rescan = true;
            for (int i = 0; i < s_mg.module_count; i++) {
                if (!mod_changed[i]) continue;
                RsMgModule *module = &s_mg.modules[i];
                if (!module->source) continue;
                cf_micro_diag_set_source("rust", module->path, module->source);
                mg_scan_module(mod, i);
            }
            s_mg_rescan = false;
        }
        if (!any_changed)
            break;
    }
    if (cf_safe_getenv("CF_RUST_TRACE")) { fprintf(stderr, "TRACE finish-resolve1\n"); fflush(stderr); }
    mg_resolve_imports(mod);
    mg_register_source_maps(mod);
}

/* ------------------------------------------------------------------ */
/* Graph builders                                                      */
/* ------------------------------------------------------------------ */

static void mg_buf_append(char **buf, size_t *len, size_t *cap,
                          const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = (*cap ? *cap : 256) * 2;
        while (ncap < *len + n + 1) ncap *= 2;
        *buf = (char *)realloc(*buf, ncap);
        if (!*buf) cf_die(0, "out of memory");
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
}

static char *mg_expand_bitflags(RsArena *arena, const char *src) {
    if (!src || !strstr(src, "bitflags!")) return (char *)src;
    size_t cap = strlen(src) + 512, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) cf_die(0, "out of memory");
    const char *p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            const char *ls = p;
            while (*p && *p != '\n') p++;
            if (*p == '\n') p++;
            mg_buf_append(&out, &len, &cap, ls, (size_t)(p - ls));
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const char *ls = p;
            p += 2;
            int cd = 1;
            while (*p && cd > 0) {
                if (p[0] == '/' && p[1] == '*') { cd++; p += 2; }
                else if (p[0] == '*' && p[1] == '/') { cd--; p += 2; }
                else p++;
            }
            mg_buf_append(&out, &len, &cap, ls, (size_t)(p - ls));
            continue;
        }
        if (*p == '"' || (*p == 'b' && p[1] == '"')) {
            const char *ls = p;
            if (*p == 'b') p++;
            p++;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') { p++; break; }
                p++;
            }
            mg_buf_append(&out, &len, &cap, ls, (size_t)(p - ls));
            continue;
        }
        const char *q0 = p;
        while (*q0) {
            if (q0[0] == '/' && (q0[1] == '/' || q0[1] == '*')) break;
            if (q0[0] == '"' || (q0[0] == 'b' && q0[1] == '"')) break;
            if (strncmp(q0, "bitflags!", 9) == 0) break;
            q0++;
        }
        if (q0 > p) {
            mg_buf_append(&out, &len, &cap, p, (size_t)(q0 - p));
            p = q0;
            continue;
        }
        const char *hit = p;
        bool ok_start = (hit == src) || !(isalnum((unsigned char)hit[-1]) || hit[-1] == '_');
        if (ok_start && hit > src) {
            const char *pb = hit - 1;
            while (pb >= src && (*pb == ' ' || *pb == '\t' || *pb == '\n' || *pb == '\r')) pb--;
            if (pb >= src && (*pb == ':' || *pb == '$')) ok_start = false;
        }
        const char *q = hit + 9;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (!ok_start || *q != '{') {
            mg_buf_append(&out, &len, &cap, hit, 9);
            p = hit + 9;
            continue;
        }
        /* Find matching '}' for bitflags! { ... } */
        int depth = 1;
        const char *bstart = q + 1, *r = bstart;
        while (*r && depth > 0) {
            if (*r == '{') depth++;
            else if (*r == '}') depth--;
            r++;
        }
        if (depth != 0) {
            mg_buf_append(&out, &len, &cap, p, strlen(p));
            break;
        }
        const char *bend = r - 1;
        mg_buf_append(&out, &len, &cap, p, (size_t)(hit - p));
        /* Parse `struct Name: Repr { const F = V; ... }` inside [bstart, bend) */
        const char *s = strstr(bstart, "struct ");
        if (!s || s >= bend) {
            p = r;
            continue;
        }
        s += 7;
        while (s < bend && (*s == ' ' || *s == '\t')) s++;
        const char *nstart = s;
        while (s < bend && (isalnum((unsigned char)*s) || *s == '_')) s++;
        size_t nlen = (size_t)(s - nstart);
        while (s < bend && *s != ':') s++;
        if (s >= bend) { p = r; continue; }
        s++;
        while (s < bend && (*s == ' ' || *s == '\t')) s++;
        const char *tstart = s;
        while (s < bend && (isalnum((unsigned char)*s) || *s == '_')) s++;
        size_t tlen = (size_t)(s - tstart);
        while (s < bend && *s != '{') s++;
        if (s >= bend) { p = r; continue; }
        const char *fstart = s + 1, *fend = bend;
        while (fend > fstart && fend[-1] != '}') fend--;
        if (fend > fstart) fend--;
        char hdr[256];
        int hn = snprintf(hdr, sizeof(hdr),
                          "pub struct %.*s { pub bits: %.*s }\nimpl %.*s {\n",
                          (int)nlen, nstart, (int)tlen, tstart, (int)nlen, nstart);
        mg_buf_append(&out, &len, &cap, hdr, (size_t)hn);
        const char *c = fstart;
        while (c < fend) {
            const char *kw = strstr(c, "const ");
            if (!kw || kw >= fend) break;
            kw += 6;
            while (kw < fend && (*kw == ' ' || *kw == '\t')) kw++;
            const char *cn = kw;
            while (kw < fend && (isalnum((unsigned char)*kw) || *kw == '_')) kw++;
            size_t cnlen = (size_t)(kw - cn);
            while (kw < fend && *kw != '=') kw++;
            if (kw >= fend) break;
            kw++;
            while (kw < fend && (*kw == ' ' || *kw == '\t')) kw++;
            const char *ev = kw;
            while (kw < fend && *kw != ';') kw++;
            size_t evlen = (size_t)(kw - ev);
            char line[384];
            int ln = snprintf(line, sizeof(line),
                              "    pub const %.*s: %.*s = %.*s { bits: %.*s };\n",
                              (int)cnlen, cn, (int)nlen, nstart,
                              (int)nlen, nstart, (int)evlen, ev);
            if (ln > 0 && (size_t)ln < sizeof(line))
                mg_buf_append(&out, &len, &cap, line, (size_t)ln);
            c = kw < fend ? kw + 1 : fend;
        }
        char ftr[1400];
        int fn = snprintf(ftr, sizeof(ftr),
                          "    pub fn empty() -> Self { %.*s { bits: 0 } }\n"
                          "    pub fn bits(&self) -> %.*s { self.bits }\n"
                          "    pub fn contains(&self, other: Self) -> bool { (self.bits & other.bits) == other.bits }\n"
                          "    pub fn intersects(&self, other: Self) -> bool { (self.bits & other.bits) != 0 }\n"
                          "    pub fn is_empty(&self) -> bool { self.bits == 0 }\n"
                          "    pub fn from_bits_retain(bits: %.*s) -> Self { %.*s { bits: bits } }\n"
                          "    pub fn from_bits_truncate(bits: %.*s) -> Self { %.*s { bits: bits } }\n"
                          "    pub fn bitor(self, other: Self) -> Self { %.*s { bits: self.bits | other.bits } }\n"
                          "    pub fn bitand(self, other: Self) -> Self { %.*s { bits: self.bits & other.bits } }\n"
                          "    pub fn bitxor(self, other: Self) -> Self { %.*s { bits: self.bits ^ other.bits } }\n"
                          "    pub fn sub(self, other: Self) -> Self { %.*s { bits: self.bits & !other.bits } }\n"
                          "    pub fn not(self) -> Self { %.*s { bits: !self.bits } }\n"
                          "}\n",
                          (int)nlen, nstart,
                          (int)tlen, tstart,
                          (int)tlen, tstart, (int)nlen, nstart,
                          (int)tlen, tstart, (int)nlen, nstart,
                          (int)nlen, nstart, (int)nlen, nstart,
                          (int)nlen, nstart, (int)nlen, nstart,
                          (int)nlen, nstart);
        mg_buf_append(&out, &len, &cap, ftr, (size_t)fn);
        p = r;
    }
    out[len] = '\0';
    char *res = (char *)rs_alloc(arena, len + 1);
    memcpy(res, out, len + 1);
    free(out);
    return res;
}

static char *mg_inc_eval_path(const char **cpp, const char *end,
                              const char *crate_name, int *ok);

static char *mg_inc_read_string(const char **cpp, const char *end, int *ok) {
    const char *p = *cpp;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || *p != '"') { *ok = 0; return NULL; }
    p++;
    size_t cap = 64, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { *ok = 0; return NULL; }
    while (p < end && *p != '"') {
        char c = *p++;
        if (c == '\\' && p < end) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == '0') c = '\0';
            else if (e == 'x' && p + 1 < end) {
                int hi = mg_hex_nibble(p[0]), lo = mg_hex_nibble(p[1]);
                if (hi >= 0 && lo >= 0) { c = (char)((hi << 4) | lo); p += 2; }
                else c = 'x';
            } else c = e;
        }
        if (len + 2 > cap) {
            cap *= 2;
            char *grown = (char *)realloc(out, cap);
            if (!grown) { free(out); *ok = 0; return NULL; }
            out = grown;
        }
        out[len++] = c;
    }
    if (p >= end || *p != '"') { free(out); *ok = 0; return NULL; }
    p++;
    out[len] = '\0';
    *cpp = p;
    return out;
}

static char *mg_inc_eval_path(const char **cpp, const char *end,
                              const char *crate_name, int *ok) {
    const char *p = *cpp;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p < end && *p == '"') {
        *cpp = p;
        return mg_inc_read_string(cpp, end, ok);
    }
    const char *id = p;
    while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
    size_t idlen = (size_t)(p - id);
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || *p != '!') { *ok = 0; return NULL; }
    p++;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || *p != '(') { *ok = 0; return NULL; }
    p++;
    if (RS_STR_EQ(id, idlen, "env") || RS_STR_EQ(id, idlen, "option_env")) {
        char *name = mg_inc_read_string(&p, end, ok);
        if (!*ok || !name) { free(name); return NULL; }
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ',') p++;
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p >= end || *p != ')') { free(name); *ok = 0; return NULL; }
        p++;
        const char *val = NULL;
        if (!mg_env_lookup_crate(crate_name, name, strlen(name), &val))
            val = getenv(name);
        free(name);
        if (!val) {
            *ok = 0;
            return NULL;
        }
        char *copy = (char *)malloc(strlen(val) + 1);
        if (!copy) { *ok = 0; return NULL; }
        strcpy(copy, val);
        *cpp = p;
        return copy;
    }
    if (RS_STR_EQ(id, idlen, "concat")) {
        char *out = (char *)malloc(256);
        size_t len = 0, cap = 256;
        if (!out) { *ok = 0; return NULL; }
        out[0] = '\0';
        while (p < end) {
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
                               *p == '\r' || *p == ',')) p++;
            if (p < end && *p == ')') { p++; break; }
            char *part = mg_inc_eval_path(&p, end, crate_name, ok);
            if (!*ok || !part) { free(part); free(out); return NULL; }
            size_t plen = strlen(part);
            if (len + plen + 1 > cap) {
                while (len + plen + 1 > cap) cap *= 2;
                char *grown = (char *)realloc(out, cap);
                if (!grown) { free(part); free(out); *ok = 0; return NULL; }
                out = grown;
            }
            memcpy(out + len, part, plen);
            len += plen;
            out[len] = '\0';
            free(part);
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
                               *p == '\r')) p++;
            if (p < end && *p == ',') { p++; continue; }
            if (p < end && *p == ')') { p++; break; }
        }
        *cpp = p;
        return out;
    }
    *ok = 0;
    return NULL;
}

static int mb_preceding_cfg_enabled(const char *src, const char *before);

static char *mg_expand_includes(RsArena *arena, const char *src,
                                const char *path, const char *crate_name,
                                int depth) {
    if (!src || !path || !strstr(src, "include!")) return (char *)src;
    if (depth > 8) {
        cf_micro_diag_set_source("rust", path, src);
        cf_micro_diag_error_at(1, 1, "include! expansion limit exceeded");
    }
    const char *slash = strrchr(path, '/');
    size_t dir_len = slash ? (size_t)(slash - path + 1) : 0;
    size_t cap = strlen(src) + 256;
    size_t len = 0;
    char *out = (char *)malloc(cap);
    if (!out) cf_die(0, "out of memory");
    const char *p = src;
    while (*p) {
        const char *hit = strstr(p, "include!");
        if (!hit) {
            size_t tail = strlen(p);
            if (len + tail + 1 > cap) {
                cap = len + tail + 256;
                out = (char *)realloc(out, cap);
                if (!out) cf_die(0, "out of memory");
            }
            memcpy(out + len, p, tail);
            len += tail;
            break;
        }
        bool valid_start = (hit == src) ||
            !(isalnum((unsigned char)hit[-1]) || hit[-1] == '_');
        /* A disabled include must not read its file or splice unguarded
         * items after the first declaration. Leave it for cfg stripping. */
        if (valid_start) {
            int saved = s_cfg_active_crate;
            if (crate_name) s_cfg_active_crate = mg_find_crate(crate_name, strlen(crate_name));
            valid_start = mb_preceding_cfg_enabled(src, hit);
            s_cfg_active_crate = saved;
        }
        const char *q = hit + 8;
        while (*q == ' ' || *q == '\t') q++;
        if (valid_start && *q == '(') {
            q++;
            const char *expr_end = q;
            int pdepth = 1;
            while (*expr_end) {
                if (*expr_end == '"') {
                    expr_end++;
                    while (*expr_end && *expr_end != '"') {
                        if (*expr_end == '\\' && expr_end[1]) expr_end += 2;
                        else expr_end++;
                    }
                    if (*expr_end == '"') expr_end++;
                    continue;
                }
                if (*expr_end == '(') pdepth++;
                else if (*expr_end == ')') {
                    pdepth--;
                    if (pdepth == 0) break;
                }
                expr_end++;
            }
            int eval_ok = 1;
            const char *ep = q;
            char *rel = mg_inc_eval_path(&ep, expr_end, crate_name, &eval_ok);
            while (eval_ok && ep < expr_end &&
                   (*ep == ' ' || *ep == '\t' || *ep == '\n' || *ep == '\r' || *ep == ','))
                ep++;
            if (eval_ok && rel && ep == expr_end) {
                const char *after = expr_end;
                if (*after == ')') after++;
                while (*after == ' ' || *after == '\t') after++;
                if (*after == ';') after++;
                char ipath[2048];
                size_t rlen = strlen(rel);
                bool is_abs = rel[0] == '/';
                if ((is_abs ? rlen : dir_len + rlen) + 1 < sizeof(ipath)) {
                    if (is_abs) memcpy(ipath, rel, rlen + 1);
                    else {
                        if (dir_len) memcpy(ipath, path, dir_len);
                        memcpy(ipath + dir_len, rel, rlen + 1);
                        if (is_abs) { /* relative */ }
                    }
                    int ok = 0;
                    char *inc = mg_read_file(arena, ipath, 1, 1, "include!", &ok);
                    if (ok && inc) {
                        char *exp = mg_expand_includes(arena, inc, ipath,
                                                       crate_name, depth + 1);
                        size_t elen = strlen(exp);
                        size_t pre = (size_t)(hit - p);
                        if (len + pre + elen + 2 > cap) {
                            cap = len + pre + elen + 256;
                            out = (char *)realloc(out, cap);
                            if (!out) cf_die(0, "out of memory");
                        }
                        memcpy(out + len, p, pre);
                        len += pre;
                        memcpy(out + len, exp, elen);
                        len += elen;
                        out[len++] = '\n';
                        free(rel);
                        p = after;
                        continue;
                    }
                }
            }
            free(rel);
        }
        size_t chunk = (size_t)((hit + 8) - p);
        if (len + chunk + 1 > cap) {
            cap = len + chunk + 256;
            out = (char *)realloc(out, cap);
            if (!out) cf_die(0, "out of memory");
        }
        memcpy(out + len, p, chunk);
        len += chunk;
        p = hit + 8;
    }
    out[len] = '\0';
    char *res = (char *)rs_alloc(arena, len + 1);
    memcpy(res, out, len + 1);
    free(out);
    return res;
}
static void mg_build_single(RsModule *mod, const char *source,
                            const char *path) {
    mg_reset();
    s_mg.crate_count = 1;
    RsMgCrate *crate = &s_mg.crates[0];
    crate->name = mg_arena_copy(&mod->arena, "main", 4);
    crate->name_len = 4;
    crate->deps_mask = 0;
    const char *with_inc = mg_expand_includes(&mod->arena, source ? source : "", path,
                                              crate->name, 0);
    const char *bf_inc = mg_expand_bitflags(&mod->arena, with_inc);
    int saved_cfg_crate_s = s_cfg_active_crate;
    rs_cfg_set_active_crate(0);
    int saved_mb_expand_s = s_mb_expand_module;
    s_mb_expand_module = s_mg.module_count;
    const char *expanded = expand_macro_rules(bf_inc, &mod->arena);
    s_mb_expand_module = saved_mb_expand_s;
    s_cfg_active_crate = saved_cfg_crate_s;
    char *dir = mg_path_dirname(&mod->arena, path);
    int root = mg_new_module(mod, -1, 0, "main", 4, dir, path, expanded,
                             source, 1, 1);
    crate->root_module = root;
    s_mg.root_crate = 0;
    s_mg.root_module = root;
    s_mg.order[0] = 0;
    mg_scan_module(mod, root);
    mg_finish_graph_scan(mod);
}

static char *mg_trim_line(char *line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t'))
        line[--len] = '\0';
    return line;
}

static char *mg_next_word(char **cursor) {
    char *p = *cursor;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) {
        *cursor = p;
        return NULL;
    }
    char *start = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = '\0';
    *cursor = p;
    return start;
}

typedef struct {
    char from[64];
    char to[64];
    int line;
} MgDepLine;


/* ---- Virtual-check dependency pruning ---------------------------------- */
#include <dirent.h>
#include <sys/stat.h>

#define MG_PROBE_MAX_TYPEREFS 8
typedef struct {
    char type_name[128];
    char fn_name[128];
    int need_type;
    char qualifier[128];
    char type_refs[MG_PROBE_MAX_TYPEREFS][256];
    size_t type_ref_count;
} MgProbePattern;

static bool mg_is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static bool mg_text_has_decl(const char *text, const char *kw, const char *name) {
    if (!text || !kw || !name || !*name) return false;
    size_t kl = strlen(kw), nl = strlen(name);
    for (const char *p = text; (p = strstr(p, kw)) != NULL; p += kl) {
        if (p > text && (mg_is_ident_char(p[-1]) || p[-1] == '!')) continue;
        if (mg_is_ident_char(p[kl])) continue;
        const char *q = p + kl;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (strncmp(q, name, nl) != 0) continue;
        if (mg_is_ident_char(q[nl])) continue;
        return true;
    }
    return false;
}

static void mg_dir_scan_pattern(const char *dir, const MgProbePattern *pat,
                                bool *found_fn, bool *found_type) {
    if (*found_fn && (!pat->need_type || *found_type)) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (*found_fn && (!pat->need_type || *found_type)) break;
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        size_t dl = strlen(dir), nl = strlen(ent->d_name);
        char *path = (char *)malloc(dl + nl + 2);
        if (!path) break;
        snprintf(path, dl + nl + 2, "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            mg_dir_scan_pattern(path, pat, found_fn, found_type);
        } else if (nl > 3 && strcmp(ent->d_name + nl - 3, ".rs") == 0) {
            FILE *f = cf_safe_fopen(path);
            if (f) {
                if (fseek(f, 0, SEEK_END) == 0) {
                    long sz = ftell(f);
                    if (sz >= 0 && sz < 64 * 1024 * 1024 &&
                        fseek(f, 0, SEEK_SET) == 0) {
                        char *buf = (char *)malloc((size_t)sz + 1);
                        if (buf) {
                            size_t got = fread(buf, 1, (size_t)sz, f);
                            buf[got] = '\0';
                            if (got == (size_t)sz) {
                                if (!*found_fn &&
                                    mg_text_has_decl(buf, "fn", pat->fn_name))
                                    *found_fn = true;
                                if (pat->need_type && !*found_type) {
                                    static const char *const type_kws[] = {
                                        "struct", "enum", "union", "trait",
                                        "type"
                                    };
                                    for (size_t ki = 0;
                                         ki < sizeof(type_kws) / sizeof(type_kws[0]);
                                         ki++)
                                        if (mg_text_has_decl(buf, type_kws[ki],
                                                             pat->type_name)) {
                                            *found_type = true;
                                            break;
                                        }
                                }
                            }
                            free(buf);
                        }
                    }
                }
                fclose(f);
            }
        }
        free(path);
    }
    closedir(d);
}

static bool mg_crate_has_probe(const char *root_path,
                               const MgProbePattern *pat) {
    const char *slash = strrchr(root_path, '/');
    char dir[2048];
    if (slash) {
        size_t dl = (size_t)(slash - root_path);
        if (dl >= sizeof(dir)) return false;
        memcpy(dir, root_path, dl);
        dir[dl] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    bool found_fn = false, found_type = false;
    mg_dir_scan_pattern(dir, pat, &found_fn, &found_type);
    return found_fn && (!pat->need_type || found_type);
}

static bool mg_text_has_type_kw(const char *text, const char *name) {
    static const char *const kws[] = { "struct", "enum", "union", "trait", "type" };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++)
        if (mg_text_has_decl(text, kws[i], name)) return true;
    return false;
}
static bool mg_dir_has_type_decl(const char *dir, const char *name) {
    DIR *d = opendir(dir);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while (!found && (ent = readdir(d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        size_t dl = strlen(dir), nl = strlen(ent->d_name);
        char *path = (char *)malloc(dl + nl + 2);
        if (!path) break;
        snprintf(path, dl + nl + 2, "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (mg_dir_has_type_decl(path, name)) found = true;
        } else if (nl > 3 && strcmp(ent->d_name + nl - 3, ".rs") == 0) {
            FILE *f = cf_safe_fopen(path);
            if (f) {
                if (fseek(f, 0, SEEK_END) == 0) {
                    long sz = ftell(f);
                    if (sz >= 0 && sz < 64 * 1024 * 1024 &&
                        fseek(f, 0, SEEK_SET) == 0) {
                        char *buf = (char *)malloc((size_t)sz + 1);
                        if (buf) {
                            size_t got = fread(buf, 1, (size_t)sz, f);
                            buf[got] = '\0';
                            if (got == (size_t)sz &&
                                mg_text_has_type_kw(buf, name))
                                found = true;
                            free(buf);
                        }
                    }
                }
                fclose(f);
            }
        }
        free(path);
    }
    closedir(d);
    return found;
}
static bool mg_crate_has_type_decl(const char *root_path, const char *name) {
    const char *slash = strrchr(root_path, '/');
    char dir[2048];
    if (slash) {
        size_t dl = (size_t)(slash - root_path);
        if (dl >= sizeof(dir)) return false;
        memcpy(dir, root_path, dl);
        dir[dl] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    return mg_dir_has_type_decl(dir, name);
}
static bool mg_qual_matches_crate(const char *qual, const char *crate_name,
                                  const char *root_path) {
    if (!qual || !*qual) return true;
    const char *last = qual;
    const char *p = qual;
    while ((p = strstr(p, "::")) != NULL) { last = p + 2; p += 2; }
    size_t ll = strlen(last);
    if (!ll || strcmp(last, "crate") == 0 || strcmp(last, "self") == 0)
        return true;
    if (crate_name && strcmp(last, crate_name) == 0) return true;
    if (crate_name) {
        size_t cl = strlen(crate_name);
        if (cl > ll && crate_name[ll] == '_' && !strncmp(crate_name, last, ll))
            return true;
    }
    if (root_path) {
        size_t pl = strlen(root_path);
        for (size_t off = 0; off + ll <= pl; off++) {
            if (strncmp(root_path + off, last, ll) == 0) {
                bool bs = off == 0 || root_path[off - 1] == '/' ||
                          root_path[off - 1] == '-';
                bool be = off + ll == pl || root_path[off + ll] == '/' ||
                          root_path[off + ll] == '.' || root_path[off + ll] == '-';
                if (bs && be) return true;
            }
        }
    }
    return false;
}
static bool mg_probe_type_ref_is_prelude(const char *name) {
    static const char *const pre[] = {
        "String", "Vec", "Box", "Arc", "Rc", "Weak", "Option", "Result",
        "RefCell", "Cell", "Mutex", "RwLock", "OnceLock", "Lazy", "Path",
        "PathBuf", "OsStr", "OsString", "CString", "CStr", "Cow", "HashMap",
        "BTreeMap", "HashSet", "BTreeSet", "VecDeque", "MaybeUninit",
        "ManuallyDrop", "Pin", "NonNull", "Unique", "Ordering", "Duration",
        "Instant", "SystemTime", "Self", "Sized", "Copy", "Clone", "Send",
        "Sync", "Debug", "Display", "Default", "Iterator", "IntoIterator",
        "Fn", "FnMut", "FnOnce", "Write", "Read", "Error"
    };
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (!strcmp(name, pre[i])) return true;
    return false;
}
static void mg_probe_add_type_ref(MgProbePattern *out, const char *path,
                                  size_t plen) {
    while (plen > 0 && (path[0] == ':' || path[0] == '&' || path[0] == '*' ||
                        path[0] == ' ')) { path++; plen--; }
    if (!plen || plen >= 256) return;
    const char *last = path;
    for (size_t i = 0; i + 1 < plen; i++)
        if (path[i] == ':' && path[i + 1] == ':') { last = path + i + 2; i++; }
    size_t ll = (size_t)((path + plen) - last);
    if (!ll || !(last[0] >= 'A' && last[0] <= 'Z')) return;
    char name[128];
    size_t nl = ll < sizeof(name) - 1 ? ll : sizeof(name) - 1;
    memcpy(name, last, nl);
    name[nl] = '\0';
    if (mg_probe_type_ref_is_prelude(name)) return;
    char full[256];
    if (plen >= sizeof(full)) plen = sizeof(full) - 1;
    memcpy(full, path, plen);
    full[plen] = '\0';
    for (size_t i = 0; i < out->type_ref_count; i++)
        if (!strcmp(out->type_refs[i], full)) return;
    if (out->type_ref_count < MG_PROBE_MAX_TYPEREFS) {
        snprintf(out->type_refs[out->type_ref_count],
                 sizeof(out->type_refs[out->type_ref_count]), "%s", full);
        out->type_ref_count++;
    }
}
/* Collect concrete type identifiers mentioned anywhere in a probe spec
 * (generic args, receiver, nested generics), keeping crate/module paths so
 * --virtual-deps=auto can include crates that declare them. */
static void mg_probe_collect_type_refs(const char *spec, MgProbePattern *out) {
    const char *p = spec;
    if (!strncmp(p, "method:", 7)) p += 7;
    else if (!strncmp(p, "fn:", 3)) p += 3;
    else if (!strncmp(p, "type:", 5)) p += 5;
    char buf[512];
    size_t n = strlen(p);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, p, n);
    buf[n] = '\0';
    size_t i = 0;
    while (i < n) {
        char c = buf[i];
        if (c == '\'' || c == '"') {
            char q = c;
            i++;
            while (i < n && buf[i] != q) i++;
            if (i < n) i++;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            size_t start = i;
            while (i < n && (mg_is_ident_char(buf[i]) || buf[i] == ':')) i++;
            size_t len = i - start;
            /* Trim trailing :: if any. */
            while (len > 0 && buf[start + len - 1] == ':') len--;
            if (len > 0) {
                char tpath[256];
                size_t tl = len < sizeof(tpath) - 1 ? len : sizeof(tpath) - 1;
                memcpy(tpath, buf + start, tl);
                tpath[tl] = '\0';
                /* Skip lifetime-like tokens and the probe's target method/fn
                 * segment (last lowercase identifier). */
                if (strcmp(tpath, "mut") != 0 && strcmp(tpath, "const") != 0 &&
                    strcmp(tpath, "dyn") != 0 && strcmp(tpath, "impl") != 0)
                    mg_probe_add_type_ref(out, tpath, tl);
            }
            continue;
        }
        i++;
    }
}

static void mg_probe_extract_pattern(const char *spec, MgProbePattern *out) {
    memset(out, 0, sizeof(*out));
    const char *s = spec;
    if (!strncmp(s, "method:", 7)) { out->need_type = 1; s += 7; }
    else if (!strncmp(s, "fn:", 3)) s += 3;
    else if (!strncmp(s, "type:", 5)) { out->need_type = 1; s += 5; }
    char buf[512];
    size_t n = strlen(s);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, s, n);
    buf[n] = '\0';
    /* Strip final turbofish. */
    int depth = 0;
    size_t tf = (size_t)-1;
    for (size_t i = 0; i + 2 < n; i++) {
        if (buf[i] == '<') depth++;
        else if (buf[i] == '>') { if (depth > 0) depth--; }
        else if (depth == 0 && buf[i] == ':' && buf[i + 1] == ':' &&
                 buf[i + 2] == '<') { tf = i; break; }
    }
    size_t blen = n;
    if (tf != (size_t)-1) blen = tf;
    /* Split last top-level :: into lhs/rhs. */
    size_t sep = (size_t)-1;
    depth = 0;
    for (size_t i = 0; i < blen; i++) {
        if (buf[i] == '<') depth++;
        else if (buf[i] == '>') { if (depth > 0) depth--; }
        else if (depth == 0 && buf[i] == ':' && i + 1 < blen &&
                 buf[i + 1] == ':') { sep = i; i++; }
    }
    const char *fnp = buf;
    size_t fnl = blen;
    if (sep != (size_t)-1) {
        fnp = buf + sep + 2;
        fnl = blen - sep - 2;
        if (!out->need_type) {
            /* Module-qualified free fn, or Type::method.  Treat a capitalized
             * lhs as a receiver type and lowercase/path lhs as qualifier. */
            size_t lhs_len = sep;
            const char *lhs = buf;
            while (lhs_len > 0 && (*lhs == ' ' || *lhs == '\t')) { lhs++; lhs_len--; }
            const char *base = lhs;
            size_t bl = 0;
            while (bl < lhs_len && mg_is_ident_char(lhs[bl])) bl++;
            /* Skip leading &, *, mut, lifetime markers. */
            while (base < lhs + lhs_len && (*base == '&' || *base == '*' ||
                                             *base == ' ')) base++;
            if (base + 3 < lhs + lhs_len && !strncmp(base, "mut", 3) &&
                !mg_is_ident_char(base[3])) base += 3;
            bl = 0;
            while (bl < (size_t)(lhs + lhs_len - base) &&
                   mg_is_ident_char(base[bl])) bl++;
            if (bl > 0 && base[0] >= 'A' && base[0] <= 'Z') {
                out->need_type = 1;
                size_t tl = bl < sizeof(out->type_name) - 1 ? bl
                                                            : sizeof(out->type_name) - 1;
                memcpy(out->type_name, base, tl);
                out->type_name[tl] = '\0';
            } else if (bl > 0) {
                size_t ql = bl < sizeof(out->qualifier) - 1 ? bl
                                                           : sizeof(out->qualifier) - 1;
                memcpy(out->qualifier, base, ql);
                out->qualifier[ql] = '\0';
            }
        } else {
            const char *base = buf;
            size_t lhs_len = sep;
            while (lhs_len > 0 && (*base == '&' || *base == '*' || *base == ' ')) {
                base++;
                lhs_len--;
            }
            if (lhs_len > 3 && !strncmp(base, "mut", 3) &&
                !mg_is_ident_char(base[3])) { base += 3; lhs_len -= 3; }
            size_t bl = 0;
            while (bl < lhs_len && mg_is_ident_char(base[bl])) bl++;
            if (bl > 0) {
                size_t tl = bl < sizeof(out->type_name) - 1 ? bl
                                                            : sizeof(out->type_name) - 1;
                memcpy(out->type_name, base, tl);
                out->type_name[tl] = '\0';
            }
        }
    }
    size_t fl = fnl < sizeof(out->fn_name) - 1 ? fnl : sizeof(out->fn_name) - 1;
    memcpy(out->fn_name, fnp, fl);
    out->fn_name[fl] = '\0';
    mg_probe_collect_type_refs(spec, out);
}

static void mg_build_graph(RsModule *mod, const char *graph_path,
                           const char *path_hint) {
    mg_reset();
    rs_cfg_reset_crates();
    (void)path_hint;
    FILE *file = cf_safe_fopen(graph_path);
    if (!file)
        cf_micro_diag_error_at(1, 1, "cannot open crate graph '%s'", graph_path);
    char line[4096 + 128]; /* Full package path plus directive and crate name. */
    char root_name[64];
    root_name[0] = '\0';
    char lower_name[64];
    lower_name[0] = '\0';
    char trusted_names[RS_MG_MAX_CRATES][64];
    int trusted_count = 0;
    MgDepLine deps[128];
    int dep_count = 0;
    /* First pass: crate lines and dep lines are read in one go; crate lines
     * create root modules, then dep lines are resolved after all crates exist.
     * To keep it single-pass, store crate paths first. */
    typedef struct {
        char name[64];
        char *path;
        int root_module;
    } CrateLine;
    CrateLine crates[RS_MG_MAX_CRATES];
    int crate_lines = 0;
    while (fgets(line, sizeof(line), file)) {
        char *cursor = mg_trim_line(line);
        while (*cursor == ' ' || *cursor == '\t') cursor++;
        if (!*cursor || *cursor == '#') continue;
        char *keyword = mg_next_word(&cursor);
        if (!keyword) continue;
        if (!strcmp(keyword, "root")) {
            char *name = mg_next_word(&cursor);
            if (!name) continue;
            snprintf(root_name, sizeof(root_name), "%s", name);
            continue;
        }
        if (!strcmp(keyword, "lower")) {
            char *name = mg_next_word(&cursor);
            if (!name) continue;
            snprintf(lower_name, sizeof(lower_name), "%s", name);
            continue;
        }
        if (!strcmp(keyword, "trusted")) {
            char *name = mg_next_word(&cursor);
            if (!name || trusted_count >= RS_MG_MAX_CRATES) continue;
            snprintf(trusted_names[trusted_count],
                     sizeof(trusted_names[trusted_count]), "%s", name);
            trusted_count++;
            continue;
        }
        if (!strcmp(keyword, "status")) {
            while (*cursor == ' ' || *cursor == '\t') cursor++;
            if (*cursor)
                s_mg.status_path = mg_arena_copy(&mod->arena, cursor,
                                                 strlen(cursor));
            continue;
        }
        if (!strcmp(keyword, "proc-macro")) {
            char *name = mg_next_word(&cursor);
            if (!name || s_mg.proc_macro_count >= 128) continue;
            snprintf(s_mg.proc_macro_names[s_mg.proc_macro_count], 64, "%s",
                     name);
            s_mg.proc_macro_count++;
            continue;
        }
        if (!strcmp(keyword, "import-name")) {
            char *id = mg_next_word(&cursor);
            char *alias = mg_next_word(&cursor);
            int i = 0;
            while (id && i < crate_lines && strcmp(crates[i].name, id)) i++;
            if (!id || !alias || i == crate_lines || mg_next_word(&cursor)) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid import-name in crate graph");
            }
            s_mg.crates[i].import_name = mg_arena_copy(&mod->arena, alias, strlen(alias));
            continue;
        }
        if (!strcmp(keyword, "crate")) {
            char *name = mg_next_word(&cursor);
            while (*cursor == ' ' || *cursor == '\t') cursor++;
            if (!name || !*cursor) continue;
            if (crate_lines >= RS_MG_MAX_CRATES) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "too many crates (max %d)",
                                       RS_MG_MAX_CRATES);
            }
            snprintf(crates[crate_lines].name,
                     sizeof(crates[crate_lines].name), "%s", name);
            crates[crate_lines].path = mg_arena_copy(&mod->arena, cursor, strlen(cursor));
            crates[crate_lines].root_module = -1;
            crate_lines++;
            continue;
        }
        if (!strcmp(keyword, "env")) {
            char *crate_name = mg_next_word(&cursor);
            char *hname = mg_next_word(&cursor);
            char *hval = mg_next_word(&cursor);
            if (!crate_name || !hname || !hval || mg_next_word(&cursor) ||
                s_mg.env_count >= 512) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid env line in crate graph");
            }
            char name_buf[128];
            size_t hlen = strlen(hval);
            char *val_buf = (char *)malloc(hlen / 2 + 1);
            if (!val_buf || mg_hex_decode(hname, name_buf, sizeof(name_buf)) != 0 ||
                mg_hex_decode(hval, val_buf, hlen / 2 + 1) != 0) {
                free(val_buf);
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid env line encoding in crate graph");
            }
            int ei = s_mg.env_count++;
            snprintf(s_mg.envs[ei].crate_name, sizeof(s_mg.envs[ei].crate_name),
                     "%s", crate_name);
            snprintf(s_mg.envs[ei].name, sizeof(s_mg.envs[ei].name), "%s",
                     name_buf);
            s_mg.envs[ei].value = mg_arena_copy(&mod->arena, val_buf,
                                                strlen(val_buf));
            free(val_buf);
            continue;
        }
        if (!strcmp(keyword, "cfg")) {
            char *name = mg_next_word(&cursor);
            char *spec = mg_next_word(&cursor);
            int i = 0;
            while (name && i < crate_lines && strcmp(crates[i].name, name)) i++;
            if (!name || !spec || mg_next_word(&cursor) || i == crate_lines) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid cfg line in crate graph");
            }
            rs_cfg_add_crate_spec(i, spec);
            continue;
        }
        if (!strcmp(keyword, "dep")) {
            char *from = mg_next_word(&cursor);
            char *to = mg_next_word(&cursor);
            if (!from || !to || dep_count >= 128) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid dep line in crate graph");
            }
            memset(&deps[dep_count], 0, sizeof(deps[dep_count]));
            snprintf(deps[dep_count].from, sizeof(deps[dep_count].from), "%s", from);
            snprintf(deps[dep_count].to, sizeof(deps[dep_count].to), "%s", to);
            deps[dep_count].line = dep_count + 1;
            dep_count++;
            continue;
        }
        fclose(file);
        cf_micro_diag_error_at(1, 1, "unknown crate graph directive '%s'", keyword);
    }
    fclose(file);
    if (!crate_lines)
        cf_micro_diag_error_at(1, 1, "empty crate graph '%s'", graph_path);
    /* Validate crate names and create crate records + root modules. */
    s_mg.crate_count = crate_lines;
    for (int i = 0; i < crate_lines; i++) {
        const char *name = crates[i].name;
        if (!name[0] || !((name[0] >= 'a' && name[0] <= 'z') ||
                          (name[0] >= 'A' && name[0] <= 'Z') || name[0] == '_'))
            cf_micro_diag_error_at(1, 1, "invalid crate name '%s'", name);
        for (const char *p = name + 1; *p; p++) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '_'))
                cf_micro_diag_error_at(1, 1, "invalid crate name '%s'", name);
        }
        for (int j = 0; j < i; j++)
            if (!strcmp(crates[j].name, name))
                cf_micro_diag_error_at(1, 1, "duplicate crate '%s'", name);
        RsMgCrate *crate = &s_mg.crates[i];
        crate->name = mg_arena_copy(&mod->arena, name, strlen(name));
        crate->name_len = strlen(name);
        crate->deps_mask = 0;
        crate->root_module = -1;
        crate->trusted = 0;
    }
    for (int ti = 0; ti < trusted_count; ti++) {
        int ci = mg_find_crate(trusted_names[ti], strlen(trusted_names[ti]));
        if (ci >= 0) s_mg.crates[ci].trusted = 1;
    }
    if (lower_name[0]) {
        int lc = mg_find_crate(lower_name, strlen(lower_name));
        if (lc < 0)
            cf_micro_diag_error_at(1, 1,
                                   "lower crate '%s' is not in the crate graph",
                                   lower_name);
        s_mg.lower_crate = lc;
    }
    /* Expand dependency crates before their dependents so exported macro
     * definitions are available when a dependent crate uses them. */
    int expand_order[RS_MG_MAX_CRATES];
    int expand_done[RS_MG_MAX_CRATES];
    int expand_count = 0;
    memset(expand_done, 0, sizeof(expand_done));
    while (expand_count < crate_lines) {
        int progress = 0;
        for (int i = 0; i < crate_lines; i++) {
            if (expand_done[i]) continue;
            int ready = 1;
            for (int di = 0; di < dep_count && ready; di++) {
                if (strcmp(deps[di].from, crates[i].name) != 0) continue;
                for (int j = 0; j < crate_lines; j++) {
                    if (j == i || expand_done[j] ||
                        strcmp(crates[j].name, deps[di].to) != 0)
                        continue;
                    ready = 0;
                    break;
                }
            }
            if (!ready) continue;
            expand_done[i] = 1;
            expand_order[expand_count++] = i;
            progress = 1;
        }
        if (!progress) {
            for (int i = 0; i < crate_lines; i++) {
                if (!expand_done[i]) {
                    expand_done[i] = 1;
                    expand_order[expand_count++] = i;
                }
            }
        }
    }
    int crate_keep[RS_MG_MAX_CRATES];
    memset(crate_keep, 0, sizeof(crate_keep));
    if (s_mg.lower_crate >= 0 && s_mg.lower_crate < crate_lines) {
        crate_keep[s_mg.lower_crate] = 1;
        for (int changed = 1; changed;) {
            changed = 0;
            for (int di = 0; di < dep_count; di++) {
                int from = -1, to = -1;
                for (int c = 0; c < crate_lines; c++) {
                    if (!strcmp(crates[c].name, deps[di].from)) from = c;
                    if (!strcmp(crates[c].name, deps[di].to)) to = c;
                }
                if (from >= 0 && to >= 0 && crate_keep[from] && !crate_keep[to]) {
                    crate_keep[to] = 1;
                    changed = 1;
                }
            }
        }
    } else {
        for (int i = 0; i < crate_lines; i++) crate_keep[i] = 1;
    }
    if (cf_driver_virtual_check() && !cf_driver_virtual_deps_full()) {
        MgProbePattern pats[64];
        size_t pat_count = 0;
        size_t probe_n = cf_driver_probe_count();
        if (probe_n > 64) probe_n = 64;
        for (size_t pi = 0; pi < probe_n; pi++) {
            const char *spec = cf_driver_probe_at(pi);
            if (!spec) continue;
            mg_probe_extract_pattern(spec, &pats[pat_count]);
            if (pats[pat_count].fn_name[0]) pat_count++;
        }
        if (pat_count > 0) {
            int selected[RS_MG_MAX_CRATES];
            bool matched_pat[64];
            bool matched_ty[64][MG_PROBE_MAX_TYPEREFS];
            memset(selected, 0, sizeof(selected));
            memset(matched_pat, 0, sizeof(matched_pat));
            memset(matched_ty, 0, sizeof(matched_ty));
            int selected_count = 0;
            for (int ci = 0; ci < crate_lines; ci++) {
                bool ok = false;
                for (size_t pi = 0; pi < pat_count; pi++) {
                    if (pats[pi].qualifier[0] &&
                        strcmp(pats[pi].qualifier, crates[ci].name) != 0)
                        continue;
                    if (mg_crate_has_probe(crates[ci].path, &pats[pi])) {
                        matched_pat[pi] = true;
                        ok = true;
                    }
                }
                for (size_t pi = 0; pi < pat_count; pi++) {
                    for (size_t ti = 0; ti < pats[pi].type_ref_count; ti++) {
                        const char *tp = pats[pi].type_refs[ti];
                        const char *last = tp;
                        const char *qq = tp;
                        while ((qq = strstr(qq, "::")) != NULL) {
                            last = qq + 2;
                            qq += 2;
                        }
                        char qual[160];
                        size_t ql = (size_t)(last - tp);
                        while (ql > 0 && tp[ql - 1] == ':') ql--;
                        if (ql >= sizeof(qual)) ql = sizeof(qual) - 1;
                        memcpy(qual, tp, ql);
                        qual[ql] = '\0';
                        if (!mg_qual_matches_crate(qual, crates[ci].name,
                                                   crates[ci].path))
                            continue;
                        if (mg_crate_has_type_decl(crates[ci].path, last)) {
                            matched_ty[pi][ti] = true;
                            ok = true;
                        }
                    }
                }
                if (ok) { selected[ci] = 1; selected_count++; }
            }
            /* Only prune when every probe and referenced type matched; an
             * unmatched probe/type falls back to the complete graph so it
             * cannot be silently pruned away. */
            bool all_probes_matched = selected_count > 0;
            for (size_t pi = 0; pi < pat_count; pi++) {
                if (!matched_pat[pi]) all_probes_matched = false;
                for (size_t ti = 0; ti < pats[pi].type_ref_count; ti++)
                    if (!matched_ty[pi][ti]) all_probes_matched = false;
            }
            if (!all_probes_matched) selected_count = 0;
            if (selected_count > 0) {
                memset(crate_keep, 0, sizeof(int) * (size_t)crate_lines);
                for (int ci = 0; ci < crate_lines; ci++)
                    if (selected[ci]) crate_keep[ci] = 1;
                /* Keep transitive dependencies of selected crates. */
                for (int changed = 1; changed;) {
                    changed = 0;
                    for (int di = 0; di < dep_count; di++) {
                        int from = -1, to = -1;
                        for (int c = 0; c < crate_lines; c++) {
                            if (!strcmp(crates[c].name, deps[di].from)) from = c;
                            if (!strcmp(crates[c].name, deps[di].to)) to = c;
                        }
                        if (from >= 0 && to >= 0 && crate_keep[from] &&
                            !crate_keep[to]) {
                            crate_keep[to] = 1;
                            changed = 1;
                        }
                    }
                }
                int kept_count = 0;
                for (int ci = 0; ci < crate_lines; ci++)
                    if (crate_keep[ci]) kept_count++;
                if (cf_driver_timing())
                    fprintf(stderr,
                            "cfabric: virtual-deps crates=%d/%d probes=%zu\n",
                            kept_count, crate_lines, pat_count);
            }
        }
    }
    for (int oi = 0; oi < crate_lines; oi++) {
        int i = expand_order[oi];
        if (!crate_keep[i]) continue;
        char *source = NULL;
        int ok = 0;
        if (cf_safe_getenv("CF_RUST_TRACE"))
            fprintf(stderr, "TRACE crate %s\n", crates[i].name);
        source = mg_read_file(&mod->arena, crates[i].path, 1, 1, "crate source", &ok);
        if (!ok)
            cf_micro_diag_error_at(1, 1, "cannot open crate source '%s'",
                                   crates[i].path);
        s_mb_cur_crate = crates[i].name;
        s_mb_cur_crate_len = strlen(crates[i].name);
        int saved_cfg_crate_c = s_cfg_active_crate;
        rs_cfg_set_active_crate(i);
        int saved_mb_expand_c = s_mb_expand_module;
        s_mb_expand_module = s_mg.module_count;
        const char *expanded = expand_macro_rules(source, &mod->arena);
        s_mb_expand_module = saved_mb_expand_c;
        s_cfg_active_crate = saved_cfg_crate_c;
        if (cf_safe_getenv("CF_RUST_TRACE")) {
            fprintf(stderr, "TRACE crate-expanded %s\n", crates[i].name);
            fflush(stderr);
        }
        s_mb_cur_crate = NULL;
        s_mb_cur_crate_len = 0;
        char *dir = mg_path_dirname(&mod->arena, crates[i].path);
        int root = mg_new_module(mod, -1, i, crates[i].name,
                                 strlen(crates[i].name), dir, crates[i].path,
                                 expanded, source, 1, 1);
        s_mg.crates[i].root_module = root;
    }
    if (root_name[0]) {
        int rc = mg_find_crate(root_name, strlen(root_name));
        if (rc < 0)
            cf_micro_diag_error_at(1, 1, "root crate '%s' is not in the crate graph",
                                   root_name);
        s_mg.root_crate = rc;
    } else {
        /* Default to the last listed crate. */
        s_mg.root_crate = crate_lines - 1;
    }
    s_mg.root_module = s_mg.crates[s_mg.root_crate].root_module;
    /* Only a virtual probe can replace a pruned root. Dependency objects
     * need their module prefix to match references from the root crate. */
    if (rs_virtual_active() && s_mg.root_module < 0) {
        for (int ci = 0; ci < crate_lines; ci++) {
            if (s_mg.crates[ci].root_module >= 0) {
                s_mg.root_crate = ci;
                s_mg.root_module = s_mg.crates[ci].root_module;
                break;
            }
        }
    }
    rs_cfg_set_root_crate(s_mg.root_crate);
    for (int i = 0; i < dep_count; i++) {
        int from = -1, to = -1;
        for (int c = 0; c < crate_lines; c++) {
            if (!strcmp(crates[c].name, deps[i].from)) from = c;
            if (!strcmp(crates[c].name, deps[i].to)) to = c;
        }
        if (from < 0 || to < 0)
            cf_micro_diag_error_at(1, 1, "dep '%s %s' names an unknown crate",
                                   deps[i].from, deps[i].to);
        if (from == to)
            cf_micro_diag_error_at(1, 1, "crate '%s' cannot depend on itself",
                                   deps[i].from);
        s_mg.crates[from].deps_mask |= 1UL << to;
    }
    for (int i = 0; i < crate_lines; i++)
        if (s_mg.crates[i].root_module >= 0)
            mg_scan_module(mod, s_mg.crates[i].root_module);
    mg_finish_graph_scan(mod);
}
