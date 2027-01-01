/* C++ parser: token stream (with rewindable lookahead) -> AST (CppTU). */
#include "cpp.h"
#include "cf_str.h"

/* ---- arena ---- */
typedef struct CppBlock {
    struct CppBlock *next;
    size_t used, cap;
} CppBlock;
static CppBlock *arena_head;

void *cpp_alloc(size_t size) {
    size = (size + 15u) & ~(size_t)15u;
    if (!arena_head || arena_head->used + size > arena_head->cap) {
        size_t cap = size > (1u << 20) ? size : (1u << 20);
        CppBlock *b = malloc(sizeof(*b) + cap);
        if (!b) cpp_die(0, "out of memory");
        b->next = arena_head;
        b->used = 0;
        b->cap = cap;
        arena_head = b;
    }
    void *p = (char *)(arena_head + 1) + arena_head->used;
    arena_head->used += size;
    memset(p, 0, size);
    return p;
}

void cpp_arena_reset(void) {
    while (arena_head) {
        CppBlock *next = arena_head->next;
        free(arena_head);
        arena_head = next;
    }
}

char *cpp_strdup_range(const char *start, size_t len) {
    char *s = cpp_alloc(len + 1);
    memcpy(s, start, len);
    s[len] = '\0';
    return s;
}

/* ---- token stream with rewindable lookahead ----
 * Chunked storage: blocks never move, so CppTok pointers handed out
 * by tok_at() stay valid for the whole parse (callers hold `w` across
 * nested token pulls; a realloc'ing flat array dangled). */
#define TOK_BLOCK_SHIFT 12
#define TOK_BLOCK_SIZE (1u << TOK_BLOCK_SHIFT)
#define TOK_BLOCK_MASK (TOK_BLOCK_SIZE - 1u)
static CppTok **tok_blocks;
static int tok_blocks_cap;
static int tok_count, tok_pos;
static int pending_gt;
static bool fold_stop_dotstar; /* inside fold segments: .* / ->* is the fold op */
static int pending_gt_pos; /* token index of the '>>' that supplied the
                            * oldest unconsumed pending '>' */

static const CppTok *tok_at(int offset) {
    int idx = tok_pos + offset;
    while (tok_count <= idx) {
        int blk = tok_count >> TOK_BLOCK_SHIFT;
        if (blk >= tok_blocks_cap) {
            int new_cap = tok_blocks_cap ? tok_blocks_cap * 2 : 16;
            tok_blocks = realloc(tok_blocks, (size_t)new_cap * sizeof(CppTok *));
            if (!tok_blocks) cpp_die(0, "out of memory");
            for (int i = tok_blocks_cap; i < new_cap; i++) tok_blocks[i] = NULL;
            tok_blocks_cap = new_cap;
        }
        if (!tok_blocks[blk]) {
            tok_blocks[blk] = calloc(TOK_BLOCK_SIZE, sizeof(CppTok));
            if (!tok_blocks[blk]) cpp_die(0, "out of memory");
        }
        CppTok t = cpp_next_token();
        tok_blocks[blk][tok_count & TOK_BLOCK_MASK] = t;
        tok_count++;
        if (t.kind == TOP_EOF) break;
    }
    int use = idx < tok_count ? idx : tok_count - 1;
    return &tok_blocks[use >> TOK_BLOCK_SHIFT][use & TOK_BLOCK_MASK];
}

static const CppTok *cur(void) { return tok_at(0); }
static void advance(void) { if (cur()->kind != TOP_EOF) tok_pos++; }
/* Rewind the token stream (speculative parse rollback). A partially
 * consumed '>>' (pending_gt) becomes whole again only when rewound
 * to at or before the split token; rewinds that stay past it (e.g. a
 * speculative probe after the split) must keep the pending '>'. */
static void tok_seek(int pos) {
    if (pos < tok_pos && pending_gt > 0 && pos <= pending_gt_pos) pending_gt = 0;
    tok_pos = pos;
}
static bool accept_gt(void);

static bool parse_tpl_arg_list(CppType *targs, int64_t *tvals, uint8_t *isval,
                               CppExpr **texprs, int *ntpl_out);
static int tpl_active_count;
static char tpl_active_names[16][128];
static bool tpl_active_is_value[16];
static int make_complex_struct(CppType elem);
int cpp_make_regex_struct_for(void);
int cpp_make_match_results_for(CppType iter);
static int make_placeholder_struct(CppType arg);
static int make_named_type_struct(const char *name, const char *tdname, CppType td);
static CppType parse_tpl_component_type(int line);
static void apply_abstract_suffixes(CppType *tp);
static bool tok_can_start_param(const CppTok *t);
static bool try_parse_member_ptr_class(int *sid_out);
static bool parse_params(CppParam *params, int *nparams, bool *variadic);
static int register_fn_sig(CppParam *params, int nparams, bool variadic);
static bool fn_ptr_type_for_name(const char *qname, CppType *out);
static bool fn_ptr_type_for_expr(CppExpr *e, CppType *out);
/* deduction guides: Class(params) -> RetType; */
typedef struct {
    int ctidx;
    CppType ret;
    int nparams;
} CppDedGuide;
static CppDedGuide ded_guides[64];
static int n_ded_guides;
static bool ctad_global_decay_type(CppExpr *e, CppType *out);
static void append_operator_name(char *buf, size_t cap);
static const char *op_token_text(int kind);
static void apply_fn_sig_ret(int fn_sig_id, CppType base, int ret_ptr, int ret_ref);
static bool trait_name_is_builtin(const char *n);
static bool is_stl_name(const char *w);
/* true when the (last segment of) name is an active value template
 * parameter: `value<...>` then reads as a comparison, not a template-id */
static bool tpl_name_is_value_param(const char *name) {
    const char *last = name;
    for (const char *q = name; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    for (int pi = 0; pi < tpl_active_count; pi++)
        if (tpl_active_is_value[pi] && !strcmp(last, tpl_active_names[pi]))
            return true;
    return false;
}
static bool accept(int kind) {
    if (cur()->kind == kind) { advance(); return true; }
    return false;
}
static bool is_ident(const char *s) {
    return cur()->kind == TOP_IDENT && !strcmp(cur()->text, s);
}
static void copy_ident(char *dst, size_t cap, const CppTok *tok) {
    if (tok->slen >= cap) cpp_die(tok->line, "identifier too long");
    memcpy(dst, tok->text, tok->slen + 1);
}
static bool accept_ident(const char *s) {
    if (is_ident(s)) { advance(); return true; }
    return false;
}
static bool peek_is_namespace(void) {
    const CppTok *t = tok_at(1);
    return t->kind == TOP_IDENT && !strcmp(t->text, "namespace");
}
static void expect(int kind, const char *what) {
    if (!accept(kind)) cpp_die(cur()->line, "expected %s", what);
}

static CppTU *P;
static int tpl_arg_depth;    /* inside <...> template arguments */
static int tpl_arg_paren_floor; /* expr_paren_depth when the innermost
                                   template argument list was entered */
static int expr_paren_depth; /* inside () grouping/call arguments */
static int tpl_defining_proto = -1; /* proto struct of enclosing class template */
static int parsing_struct_id = -1; /* struct whose members are being parsed */
static void parse_template_template_head(int line);

CppType cpp_type_scalar(uint16_t base) {
    CppType t;
    memset(&t, 0, sizeof(t));
    t.base = base;
    t.struct_id = -1;
    t.member_class = -1;
    t.template_param = -1;
    return t;
}

static uint32_t base_size(uint16_t base) {
    switch (base) {
    case TY_BOOL: case TY_I8: case TY_U8: return 1;
    case TY_I16: case TY_U16: return 2;
    case TY_F32: return 4;
    case TY_VOID: return 0;
    default: return 8;
    }
}

uint32_t cpp_type_size(const CppType *t) {
    if (t->ptr_to_array && t->ptr > 0) return 8;
    if (t->is_member_ptr) {
        if (t->ndims > 0) {
            uint64_t n = 8;
            for (int i = 0; i < t->ndims; i++) n *= t->dims[i] > 0 ? (uint32_t)t->dims[i] : 1;
            return (uint32_t)n;
        }
        return 8;
    }
    if (t->is_decayed) return 8;
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && P && t->struct_id < P->nstruct)
        return P->structs[t->struct_id].size;
    if (t->ndims > 0) {
        uint64_t n = 1;
        for (int i = 0; i < t->ndims; i++) n *= t->dims[i] >= 0 ? (uint32_t)t->dims[i] : 1;
        uint32_t esz;
        if (t->struct_id >= 0 && t->ptr == 0 && P && t->struct_id < P->nstruct)
            esz = P->structs[t->struct_id].size;
        else
            esz = t->ptr ? 8 : base_size(t->base);
        return (uint32_t)(n * esz);
    }
    if (t->ptr || t->is_ref) return 8;
    return base_size(t->base);
}

uint32_t cpp_type_align(const CppType *t) {
    uint32_t s = cpp_type_size(t);
    if (t->struct_id >= 0 && t->ptr == 0 && t->ndims == 0 && P && t->struct_id < P->nstruct)
        return P->structs[t->struct_id].align;
    if (s == 0) return 1;
    return s > 8 ? 8 : (s & (s - 1)) ? 8 : s;
}

int cpp_struct_find(CppTU *tu, const char *name) {
    for (int i = 0; i < tu->nstruct; i++)
        if (!strcmp(tu->structs[i].name, name)) return i;
    return -1;
}

int64_t cpp_const_lookup(CppTU *tu, const char *name, bool *found) {
    for (int i = 0; i < tu->nconst; i++)
        if (!strcmp(tu->consts[i].name, name)) {
            *found = true;
            return tu->consts[i].value;
        }
    /* scoped: same plain name declared in an enclosing namespace */
    if (!strstr(name, "::")) {
        for (int ns = tu->parse_cur_ns; ns > 0; ns = tu->namespaces[ns].parent) {
            for (int i = 0; i < tu->nconst; i++)
                if (tu->consts[i].ns_id == ns && !strcmp(tu->consts[i].name, name)) {
                    *found = true;
                    return tu->consts[i].value;
                }
        }
    }
    *found = false;
    return 0;
}

static void const_add(CppTU *tu, const char *name, int64_t value) {
    bool found;
    cpp_const_lookup(tu, name, &found);
    if (found) return;
    if (tu->nconst == tu->const_cap) {
        tu->const_cap = tu->const_cap ? tu->const_cap * 2 : 64;
        tu->consts = realloc(tu->consts, (size_t)tu->const_cap * sizeof(CppConst));
    }
    CppConst *c = &tu->consts[tu->nconst++];
    snprintf(c->name, sizeof(c->name), "%s", name);
    c->value = value;
    c->ns_id = tu->parse_cur_ns;
}

static CppTypedef *typedef_find(const char *name) {
    for (int i = P->ntypedef - 1; i >= 0; i--)
        if (!strcmp(P->typedefs[i].name, name)) return &P->typedefs[i];
    return NULL;
}

static void typedef_add(const char *name, CppType type) {
    if (P->ntypedef == P->typedef_cap) {
        P->typedef_cap = P->typedef_cap ? P->typedef_cap * 2 : 64;
        P->typedefs = realloc(P->typedefs, (size_t)P->typedef_cap * sizeof(CppTypedef));
    }
    CppTypedef *td = &P->typedefs[P->ntypedef++];
    snprintf(td->name, sizeof(td->name), "%s", name);
    td->type = type;
    td->ns_id = P->parse_cur_ns;
}

/* ---- namespace tree ---- */
int cpp_ns_create(CppTU *tu, int parent, const char *name, bool is_inline, bool is_anonymous) {
    if (tu->nnamespace == tu->namespace_cap) {
        tu->namespace_cap = tu->namespace_cap ? tu->namespace_cap * 2 : 16;
        tu->namespaces = realloc(tu->namespaces, (size_t)tu->namespace_cap * sizeof(CppNamespace));
    }
    int id = tu->nnamespace++;
    CppNamespace *ns = &tu->namespaces[id];
    memset(ns, 0, sizeof(*ns));
    snprintf(ns->name, sizeof(ns->name), "%s", name);
    ns->parent = parent;
    ns->alias_target = -1;
    ns->is_inline = is_inline;
    ns->is_anonymous = is_anonymous;
    return id;
}

int cpp_ns_parent(CppTU *tu, int ns_id) {
    if (ns_id <= 0 || ns_id >= tu->nnamespace) return -1;
    return tu->namespaces[ns_id].parent;
}

static void append_name(char *out, size_t cap, const char *name) {
    size_t n = strlen(out);
    if (n >= cap) return;
    bool separator = n && out[n - 1] != ':' && out[n - 1] != ',';
    cf_str_concat(out + n, cap - n, separator ? "::" : "", name);
}

void cpp_qualify(char *out, size_t cap, const char *scope, const char *name) {
    size_t n = cf_str_copy(out, cap, scope);
    cf_str_concat(out + n, cap - n, n ? "::" : "", name);
}

bool cpp_name_matches(const char *full, const char *scope, const char *name) {
    if (!*scope) return !strcmp(full, name);
    size_t n = strlen(scope);
    return !strncmp(full, scope, n) && full[n] == ':' && full[n + 1] == ':' &&
           !strcmp(full + n + 2, name);
}

void cpp_ns_path(CppTU *tu, int ns_id, char *out, size_t cap, bool for_mangle) {
    out[0] = '\0';
    if (ns_id <= 0) return;
    /* collect segments leaf-to-root (bounded) */
    int chain[64];
    int n = 0;
    for (int id = ns_id; id > 0 && n < 64; id = tu->namespaces[id].parent)
        chain[n++] = id;
    for (int i = n - 1; i >= 0; i--) {
        CppNamespace *ns = &tu->namespaces[chain[i]];
        if (ns->is_anonymous && !for_mangle) continue;
        append_name(out, cap, ns->name);
    }
}

void cpp_ns_name(CppTU *tu, int ns_id, const char *name, char *out, size_t cap) {
    cpp_ns_path(tu, ns_id, out, cap, false);
    append_name(out, cap, name);
}

/* direct child lookup following inline namespaces transitively */
static int ns_lookup_child(CppTU *tu, int parent, const char *name, int depth) {
    if (depth > 8 || parent < 0) return -1;
    for (int i = 0; i < tu->nnamespace; i++) {
        if (tu->namespaces[i].parent == parent && !strcmp(tu->namespaces[i].name, name))
            return i;
    }
    for (int i = 0; i < tu->nnamespace; i++) {
        if (tu->namespaces[i].parent == parent && tu->namespaces[i].is_inline) {
            int r = ns_lookup_child(tu, i, name, depth + 1);
            if (r >= 0) return r;
        }
    }
    return -1;
}

static int ns_find_or_create(CppTU *tu, int parent, const char *name) {
    /* direct children only (no inline search) for declaration purposes */
    for (int i = 0; i < tu->nnamespace; i++) {
        if (tu->namespaces[i].parent == parent && !strcmp(tu->namespaces[i].name, name) &&
            tu->namespaces[i].alias_target < 0)
            return i;
    }
    return cpp_ns_create(tu, parent, name, false, false);
}

/* resolve a qualified namespace path to a node id; segments split on "::".
 * A leading "::" starts at global. The first segment is searched from
 * from_ns outward through enclosing namespaces. Returns -1 if any segment
 * is missing. Alias nodes jump to their target. */
static int ns_resolve_inner(CppTU *tu, const char *qname, int from_ns, int depth) {
    if (depth > 6) return -1;
    if (!qname || !qname[0]) return from_ns;
    bool absolute = qname[0] == ':' && qname[1] == ':';
    /* copy segments */
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", qname);
    char *segs[32];
    int nseg = 0;
    char *p = buf;
    if (absolute) p += 2;
    while (p && nseg < 32) {
        char *sep = strstr(p, "::");
        if (sep) *sep = '\0';
        if (p[0]) segs[nseg++] = p;
        p = sep ? sep + 2 : NULL;
    }
    if (nseg == 0) return 0;
    int cur = -1;
    if (absolute) {
        cur = ns_lookup_child(tu, 0, segs[0], 0);
    } else {
        for (int scope = from_ns; scope >= 0 && cur < 0; scope = scope > 0 ? tu->namespaces[scope].parent : -1)
            cur = ns_lookup_child(tu, scope, segs[0], 0);
        if (cur < 0) {
            /* TU using-directives naming this namespace's first segment */
            for (int u = 0; u < tu->nusing && cur < 0; u++) {
                if (!tu->usings[u].is_namespace) continue;
                int tns = ns_resolve_inner(tu, tu->usings[u].qname, tu->usings[u].in_ns, depth + 1);
                if (tns >= 0) cur = ns_lookup_child(tu, tns, segs[0], 0);
            }
        }
    }
    if (cur < 0) return -1;
    if (tu->namespaces[cur].alias_target >= 0) cur = tu->namespaces[cur].alias_target;
    for (int i = 1; i < nseg; i++) {
        int next = ns_lookup_child(tu, cur, segs[i], 0);
        if (next < 0) return -1;
        cur = next;
        if (tu->namespaces[cur].alias_target >= 0) cur = tu->namespaces[cur].alias_target;
    }
    return cur;
}

int cpp_ns_resolve(CppTU *tu, const char *qname, int from_ns) {
    return ns_resolve_inner(tu, qname, from_ns, 0);
}

/* ensure a namespace path exists (creating nodes), relative to from_ns or
 * global when absolute/empty. Returns the deepest node. */
static int ns_ensure_path(CppTU *tu, const char *qname, int from_ns) {
    if (!qname || !qname[0]) return from_ns;
    bool absolute = qname[0] == ':' && qname[1] == ':';
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", qname);
    char *segs[32];
    int nseg = 0;
    char *p = buf;
    if (absolute) p += 2;
    while (p && nseg < 32) {
        char *sep = strstr(p, "::");
        if (sep) *sep = '\0';
        if (p[0]) segs[nseg++] = p;
        p = sep ? sep + 2 : NULL;
    }
    int cur = absolute ? 0 : from_ns;
    for (int i = 0; i < nseg; i++) {
        cur = ns_find_or_create(tu, cur, segs[i]);
        if (tu->namespaces[cur].alias_target >= 0) cur = tu->namespaces[cur].alias_target;
    }
    return cur;
}

static void using_record(int in_ns, const char *qname, bool is_namespace) {
    if (P->nusing == P->using_cap) {
        P->using_cap = P->using_cap ? P->using_cap * 2 : 16;
        P->usings = realloc(P->usings, (size_t)P->using_cap * sizeof(CppUsing));
    }
    CppUsing *u = &P->usings[P->nusing++];
    u->in_ns = in_ns;
    u->is_namespace = is_namespace;
    snprintf(u->qname, sizeof(u->qname), "%s", qname);
}

/* scoped finders: search from P->parse_cur_ns outward, then TU usings,
 * then legacy any-namespace fallback. */
static CppTypedef *typedef_find_in_ns(int ns, const char *name, int depth) {
    if (depth > 8 || ns < 0) return NULL;
    for (int i = P->ntypedef - 1; i >= 0; i--)
        if (P->typedefs[i].ns_id == ns && !strcmp(P->typedefs[i].name, name))
            return &P->typedefs[i];
    /* inline children */
    for (int i = 0; i < P->nnamespace; i++) {
        if (P->namespaces[i].parent == ns && P->namespaces[i].is_inline) {
            CppTypedef *r = typedef_find_in_ns(i, name, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static CppTypedef *typedef_find_scoped(const char *name) {
    for (int ns = P->parse_cur_ns; ns >= 0; ns = ns > 0 ? P->namespaces[ns].parent : -1) {
        CppTypedef *r = typedef_find_in_ns(ns, name, 0);
        if (r) return r;
    }
    for (int u = 0; u < P->nusing; u++) {
        if (!P->usings[u].is_namespace) continue;
        int tns = cpp_ns_resolve(P, P->usings[u].qname, P->usings[u].in_ns);
        if (tns >= 0) {
            CppTypedef *r = typedef_find_in_ns(tns, name, 0);
            if (r) return r;
        }
    }
    return typedef_find(name);
}

static int struct_find_in_ns(int ns, const char *name, int depth) {
    if (depth > 8 || ns < 0) return -1;
    for (int i = 0; i < P->nstruct; i++)
        if (!P->structs[i].is_tpl_prototype && P->structs[i].ns_id == ns && !strcmp(P->structs[i].name, name)) return i;
    for (int i = 0; i < P->nnamespace; i++) {
        if (P->namespaces[i].parent == ns && P->namespaces[i].is_inline) {
            int r = struct_find_in_ns(i, name, depth + 1);
            if (r >= 0) return r;
        }
    }
    return -1;
}

static int struct_find_scoped(const char *name) {
    for (int ns = P->parse_cur_ns; ns >= 0; ns = ns > 0 ? P->namespaces[ns].parent : -1) {
        int r = struct_find_in_ns(ns, name, 0);
        if (r >= 0) return r;
    }
    for (int u = 0; u < P->nusing; u++) {
        if (!P->usings[u].is_namespace) continue;
        int tns = cpp_ns_resolve(P, P->usings[u].qname, P->usings[u].in_ns);
        if (tns >= 0) {
            int r = struct_find_in_ns(tns, name, 0);
            if (r >= 0) return r;
        }
    }
    return cpp_struct_find(P, name);
}

/* find a struct by canonical qualified path ("a::b::S" or "S") */
static CppTypedef *typedef_find_qname(const char *qname) {
    const char *last = qname;
    for (const char *p = qname; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p + 2;
    if (last == qname) return typedef_find_scoped(qname);
    char prefix[192];
    size_t plen = (size_t)(last - qname) - 2;
    if (plen >= sizeof(prefix)) plen = sizeof(prefix) - 1;
    memcpy(prefix, qname, plen);
    prefix[plen] = '\0';
    int ns = cpp_ns_resolve(P, prefix, P->parse_cur_ns);
    if (ns < 0) return NULL;
    return typedef_find_in_ns(ns, last, 0);
}

static int struct_find_qname(const char *qname) {
    const char *last = qname;
    for (const char *p = qname; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p + 2;
    if (last == qname) return struct_find_scoped(qname);
    char prefix[192];
    size_t plen = (size_t)(last - qname) - 2;
    if (plen >= sizeof(prefix)) plen = sizeof(prefix) - 1;
    memcpy(prefix, qname, plen);
    prefix[plen] = '\0';
    int ns = cpp_ns_resolve(P, prefix, P->parse_cur_ns);
    if (ns < 0) return -1;
    return struct_find_in_ns(ns, last, 0);
}

static int find_child_struct(int parent, const char *name) {
    char base[192];
    snprintf(base, sizeof(base), "%s", name);
    char *lt = strchr(base, '<');
    if (lt) *lt = '\0';
    for (int i = 0; i < P->nstruct; i++)
        if (P->structs[i].parent_struct == parent && !strcmp(P->structs[i].name, base))
            return i;
    return -1;
}

/* Resolve [ns::]Outer::Inner to a struct index by walking
 * namespace then enclosing-struct segments. Template prototypes
 * are valid owners here (unlike struct_find_in_ns consumers). */
static int resolve_nested_struct(const char *qname) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", qname);
    char *segs[8];
    int nseg = 0;
    char *p9 = buf;
    while (nseg < 8) {
        segs[nseg++] = p9;
        char *cc = strstr(p9, "::");
        if (!cc) break;
        *cc = '\0';
        p9 = cc + 2;
    }
    if (nseg == 0) return -1;
    int i9 = 0;
    int nsnode = P->parse_cur_ns;
    while (i9 + 1 < nseg) {
        int nn9 = cpp_ns_resolve(P, segs[i9], nsnode);
        if (nn9 < 0) break;
        nsnode = nn9;
        i9++;
    }
    int cur9 = -1;
    if (i9 == 0) {
        for (int ns2 = nsnode; ns2 >= 0 && cur9 < 0;
             ns2 = ns2 > 0 ? P->namespaces[ns2].parent : -1)
            for (int si = 0; si < P->nstruct; si++)
                if (P->structs[si].ns_id == ns2 && !strcmp(P->structs[si].name, segs[0])) { cur9 = si; break; }
        if (cur9 < 0) cur9 = struct_find_scoped(segs[0]);
    } else {
        for (int si = 0; si < P->nstruct; si++)
            if (P->structs[si].ns_id == nsnode && !strcmp(P->structs[si].name, segs[i9])) { cur9 = si; break; }
    }
    if (cur9 < 0) return -1;
    for (i9++; i9 < nseg; i9++) {
        int nxt9 = find_child_struct(cur9, segs[i9]);
        if (nxt9 < 0) return -1;
        cur9 = nxt9;
    }
    return cur9;
}

/* Include enclosing classes even when the namespace is implicit. */
void cpp_member_name(CppTU *tu, int sid, const char *member, char *out, size_t cap, bool with_ns) {
    int chain[16], n = 0;
    for (int s = sid; s >= 0 && n < 16; s = tu->structs[s].parent_struct) chain[n++] = s;
    int ns = with_ns && n ? tu->structs[chain[n - 1]].ns_id : 0;
    cpp_ns_path(tu, ns, out, cap, false);
    while (n) append_name(out, cap, tu->structs[chain[--n]].name);
    append_name(out, cap, member);
}

/* ---- const evaluation for Case labels / enum / array sizes ---- */
static bool eval_const(CppExpr *e, int64_t *out);

static bool eval_const(CppExpr *e, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
    case CE_INT: case CE_CHAR:
        *out = e->ival;
        return true;
    case CE_IDENT: {
        bool found;
        *out = cpp_const_lookup(P, e->name, &found);
        return found;
    }
    case CE_CAST:
        return eval_const(e->a, out);
    case CE_UN: {
        int64_t v;
        if (!eval_const(e->a, &v)) return false;
        switch (e->op) {
        case TOP_MINUS: *out = -v; return true;
        case TOP_PLUS: *out = v; return true;
        case TOP_BANG: *out = !v; return true;
        case TOP_TILDE: *out = ~v; return true;
        default: return false;
        }
    }
    case CE_BIN: {
        int64_t a, b;
        if (!eval_const(e->a, &a) || !eval_const(e->b, &b)) return false;
        switch (e->op) {
        case TOP_PLUS: *out = a + b; break;
        case TOP_MINUS: *out = a - b; break;
        case TOP_STAR: *out = a * b; break;
        case TOP_SLASH: *out = b ? a / b : 0; break;
        case TOP_PERCENT: *out = b ? a % b : 0; break;
        case TOP_LSHIFT: *out = a << b; break;
        case TOP_RSHIFT: *out = a >> b; break;
        case TOP_AMP: *out = a & b; break;
        case TOP_PIPE: *out = a | b; break;
        case TOP_CARET: *out = a ^ b; break;
        case TOP_EQ: *out = a == b; break;
        case TOP_NE: *out = a != b; break;
        case TOP_LT: *out = a < b; break;
        case TOP_GT: *out = a > b; break;
        case TOP_LE: *out = a <= b; break;
        case TOP_GE: *out = a >= b; break;
        case TOP_LAND: *out = a && b; break;
        case TOP_LOR: *out = a || b; break;
        default: return false;
        }
        return true;
    }
    case CE_TERN: {
        int64_t c;
        if (!eval_const(e->a, &c)) return false;
        return eval_const(c ? e->b : e->c, out);
    }
    default:
        return false;
    }
}

/* ---- expression parser ---- */
static CppExpr *parse_expr(bool allow_comma);
static CppExpr *parse_assign_expr(void);
static CppStmt *parse_stmt(void);
static void parse_ctor_init_list(CppCtorInit *inits, int *ninits);
static CppExpr *parse_static_assert_tail(int line, char *msg, size_t msgcap);
static bool try_parse_conversion_type(CppType *out);
static void check_static_assert_now(CppExpr *cond, const char *msg, int line);
static CppStmt *new_stmt(int kind, int line);
static void stmt_push(CppStmt *parent, CppStmt *child);
static CppType parse_type_name(bool *ok);
static CppExpr *parse_unary_expr(void);

static CppExpr *new_expr(int kind, int line) {
    CppExpr *e = cpp_alloc(sizeof(*e));
    e->kind = kind;
    e->line = line;
    e->type = cpp_type_scalar(TY_I64);
    return e;
}

/* Is `qname` a declared variable template (namespace or member form)? */
static bool find_variable_template(const char *qname) {
    const char *last = qname;
    for (const char *p = qname; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p + 2;
    for (int i = 0; i < P->ntemplate; i++) {
        CppTemplate *t = &P->templates[i];
        if (!t->is_variable || strcmp(t->name, last)) continue;
        if (last == qname) return true;
        char full[768];
        cpp_ns_name(P, t->ns_id, t->name, full, sizeof(full));
        if (!strcmp(full, qname)) return true;
        if (t->var_owner >= 0) {
            cpp_member_name(P, t->var_owner, t->name, full, sizeof(full), true);
            if (!strcmp(full, qname)) return true;
            cpp_member_name(P, t->var_owner, t->name, full, sizeof(full), false);
            if (!strcmp(full, qname)) return true;
        }
    }
    return false;
}

/* Trailing member-template arguments after a qualified variable
 * template name (Class<...>::member_var<...>): append them after
 * the class arguments already stored on the expression. */
static void append_member_tpl_args(CppExpr *te, int line) {
    (void)line;
    {
        /* also consume <...> for member function templates used as
         * designators (B<int>::fun<int> = &B<int>::fun<int>) */
        const char *lseg9 = te->name;
        for (const char *q9 = te->name; *q9; q9++)
            if (q9[0] == ':' && q9[1] == ':') lseg9 = q9 + 2;
        if (lseg9 != te->name) {
            char pfx9[256];
            size_t pl9 = (size_t)(lseg9 - te->name) - 2;
            if (pl9 < sizeof(pfx9)) {
                memcpy(pfx9, te->name, pl9);
                pfx9[pl9] = '\0';
                const char *pp9 = pfx9[0] == ':' ? pfx9 + 2 : pfx9;
                int psid9 = struct_find_qname(pp9);
                if (psid9 >= 0) {
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++) {
                        CppTemplate *mt9 = &P->templates[ti9];
                        if (mt9->member_of == psid9 && !mt9->is_class &&
                            !mt9->is_variable && !strcmp(mt9->name, lseg9)) {
                            /* member function template: fall through to
                             * the shared consumption below */
                            goto have_member_tpl9;
                        }
                    }
                }
            }
        }
        if (cur()->kind != TOP_LT || !find_variable_template(te->name)) return;
    have_member_tpl9:
        ;
    }
    if (cur()->kind != TOP_LT) return;
    CppType targs4[16];
    int64_t tvals4[16] = {0};
    uint8_t isval4[16];
    CppExpr *texprs4[16];
    int nt4 = 0;
    if (!parse_tpl_arg_list(targs4, tvals4, isval4, texprs4, &nt4)) return;
    int oldn = te->ntpl;
    int newn = oldn + nt4;
    CppType *na = cpp_alloc(sizeof(CppType) * (size_t)(newn > 0 ? newn : 1));
    int64_t *nv = cpp_alloc(sizeof(int64_t) * (size_t)(newn > 0 ? newn : 1));
    uint8_t *ni = cpp_alloc(sizeof(uint8_t) * (size_t)(newn > 0 ? newn : 1));
    CppExpr **ne = cpp_alloc(sizeof(CppExpr *) * (size_t)(newn > 0 ? newn : 1));
    for (int ai = 0; ai < oldn; ai++) {
        na[ai] = te->tpl_args ? te->tpl_args[ai] : cpp_type_scalar(TY_VOID);
        nv[ai] = te->tpl_vals ? te->tpl_vals[ai] : 0;
        ni[ai] = te->tpl_is_value ? te->tpl_is_value[ai] : 0;
        ne[ai] = te->tpl_exprs ? te->tpl_exprs[ai] : NULL;
    }
    for (int ai = 0; ai < nt4; ai++) {
        na[oldn + ai] = targs4[ai];
        nv[oldn + ai] = tvals4[ai];
        ni[oldn + ai] = isval4[ai];
        ne[oldn + ai] = texprs4[ai];
    }
    te->tpl_args = na;
    te->tpl_vals = nv;
    te->tpl_is_value = ni;
    te->tpl_exprs = ne;
    te->ntpl = newn;
}

static CppExpr *parse_lambda(void);

/* skip a [[...]] attribute specifier (cursor at first '[') */
static void skip_attribute_spec(void) {
    advance();
    advance();
    int depth = 1;
    while (cur()->kind != TOP_EOF && depth > 0) {
        if (cur()->kind == TOP_LBRACK) depth++;
        else if (cur()->kind == TOP_RBRACK && tok_at(1)->kind == TOP_RBRACK) {
            advance();
            advance();
            depth--;
            continue;
        }
        advance();
    }
}

static CppExpr *parse_primary(void) {
    const CppTok *t = cur();
    int line = t->line;
    if (t->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK) {
        skip_attribute_spec();
        return parse_primary();
    }
    if (t->kind == TOP_LBRACK) {
        /* lambda: [captures] (params) [specs] { body } */
        return parse_lambda();
    }
    if (t->kind == TOP_INT || t->kind == TOP_FLOAT) {
        CppExpr *e = new_expr(t->kind == TOP_INT ? CE_INT : CE_FLOAT, line);
        if (t->kind == TOP_INT) {
            e->ival = t->ival;
            e->type = cpp_type_scalar(t->unsigned_lit ? TY_U64 : TY_I64);
        } else {
            e->fval = t->fval;
            e->is_float = true;
            e->type = cpp_type_scalar(TY_F64);
        }
        advance();
        if (t->kind == TOP_FLOAT && t->imag_lit) {
            /* GNU imaginary constant: complex value with zero real part */
            CppExpr *ce = new_expr(CE_CAST, line);
            ce->extra = 2; /* imaginary-literal marker */
            ce->a = e;
            CppType ct = cpp_type_scalar(TY_VOID);
            ct.struct_id = make_complex_struct(cpp_type_scalar(TY_F64));
            ct.template_param = -1;
            ce->type = ct;
            return ce;
        }
        if (cur()->kind == TOP_IDENT && cur()->text[0] == '_' && cur()->text[1]) {
            CppExpr *ce = new_expr(CE_CALL, line);
            ce->a = new_expr(CE_IDENT, line);
            cf_str_concat(ce->a->name, sizeof(ce->a->name), "operator\"\"", cur()->text);
            ce->args = cpp_alloc(sizeof(CppExpr *));
            ce->args[0] = e;
            ce->nargs = 1;
            advance();
            return ce;
        }
        return e;
    }
    if (t->kind == TOP_CHAR) {
        CppExpr *e = new_expr(CE_CHAR, line);
        e->ival = t->ival;
        e->type = cpp_type_scalar(TY_I8);
        advance();
        /* multi-char constants: fold following chars (implementation value) */
        return e;
    }
    if (t->kind == TOP_STR) {
        CppExpr *e = new_expr(CE_STR, line);
        size_t len = 0;
        while (cur()->kind == TOP_STR) {
            size_t add = cur()->slen;
            /* AUDIT[BLACK] CPP-01 (verified): string literals >= 192B silently vanish to "" */
            if (len + add < sizeof(e->name)) {
                memcpy(e->name + len, cur()->text, add);
                len += add;
            }
            advance();
        }
        e->name[len] = '\0';
        e->slen = len;
        e->type = cpp_type_scalar(TY_I8);
        e->type.ptr = 1;
        return e;
    }
    if (t->kind == TOP_LPAREN) {
        /* fold expressions: (... op pat), (pat op ...), (a op ... op b) */
        {
            bool is_fold_op = false;
            int fk5 = tok_at(2)->kind;
            is_fold_op = fk5 == TOP_PLUS || fk5 == TOP_MINUS || fk5 == TOP_STAR ||
                         fk5 == TOP_SLASH || fk5 == TOP_PERCENT || fk5 == TOP_CARET ||
                         fk5 == TOP_AMP || fk5 == TOP_PIPE || fk5 == TOP_LAND ||
                         fk5 == TOP_LOR || fk5 == TOP_LSHIFT || fk5 == TOP_RSHIFT ||
                         fk5 == TOP_EQ || fk5 == TOP_NE || fk5 == TOP_LT ||
                         fk5 == TOP_GT || fk5 == TOP_LE || fk5 == TOP_GE ||
                         fk5 == TOP_COMMA || fk5 == TOP_PLUSEQ || fk5 == TOP_MINUSEQ ||
                         fk5 == TOP_STAREQ || fk5 == TOP_SLASHEQ ||
                         fk5 == TOP_PERCENTEQ || fk5 == TOP_AMPEQ ||
                         fk5 == TOP_PIPEEQ || fk5 == TOP_CARETEQ ||
                         fk5 == TOP_LSHIFTEQ || fk5 == TOP_RSHIFTEQ;
            if (tok_at(1)->kind == TOP_ELLIPSIS && is_fold_op) {
                advance();
                advance();
                int fop = cur()->kind;
                advance();
                CppExpr *fe = new_expr(CE_FOLD, line);
                fe->op = fop;
                fe->extra = 0;
                fe->a = parse_unary_expr();
                expect(TOP_RPAREN, "')' after fold expression");
                return fe;
            }
            /* scan for a depth-1 ellipsis */
            int eoff = -1;
            if (tok_at(1)->kind != TOP_ELLIPSIS) {
                int pd = 1, bd = 0, brd = 0;
                for (int i5 = 1; i5 < 400; i5++) {
                    int k5 = tok_at(i5)->kind;
                    if (k5 == TOP_EOF) break;
                    if (k5 == TOP_LPAREN) pd++;
                    else if (k5 == TOP_RPAREN) { if (--pd <= 0) break; }
                    else if (k5 == TOP_LBRACK) bd++;
                    else if (k5 == TOP_RBRACK) bd--;
                    else if (k5 == TOP_LBRACE) brd++;
                    else if (k5 == TOP_RBRACE) brd--;
                    else if (k5 == TOP_ELLIPSIS && pd == 1 && bd == 0 && brd == 0) { eoff = i5; break; }
                }
            }
            if (eoff > 2 && tok_at(eoff - 1)->kind == TOP_STAR &&
                (tok_at(eoff - 2)->kind == TOP_DOT || tok_at(eoff - 2)->kind == TOP_ARROW) &&
                (tok_at(eoff + 1)->kind == TOP_DOT || tok_at(eoff + 1)->kind == TOP_ARROW) &&
                tok_at(eoff + 2)->kind == TOP_STAR) {
                /* pointer-to-member fold: (first .* ... .* second) */
                int fop = tok_at(eoff - 2)->kind;
                advance();
                fold_stop_dotstar = true;
                CppExpr *first5 = parse_unary_expr();
                fold_stop_dotstar = false;
                advance();
                advance();
                expect(TOP_ELLIPSIS, "'...' in fold expression");
                advance();
                advance();
                fold_stop_dotstar = true;
                CppExpr *second5 = parse_unary_expr();
                fold_stop_dotstar = false;
                expect(TOP_RPAREN, "')' after fold expression");
                CppExpr *fe = new_expr(CE_FOLD, line);
                fe->op = fop;
                fe->extra = 2;
                fe->a = first5;
                fe->b = second5;
                return fe;
            }
            if (eoff > 1) {
                int prevk = tok_at(eoff - 1)->kind;
                bool prev_op = prevk == TOP_PLUS || prevk == TOP_MINUS ||
                               prevk == TOP_STAR || prevk == TOP_SLASH ||
                               prevk == TOP_PERCENT || prevk == TOP_CARET ||
                               prevk == TOP_AMP || prevk == TOP_PIPE ||
                               prevk == TOP_LAND || prevk == TOP_LOR ||
                               prevk == TOP_LSHIFT || prevk == TOP_RSHIFT ||
                               prevk == TOP_EQ || prevk == TOP_NE ||
                               prevk == TOP_LT || prevk == TOP_GT ||
                               prevk == TOP_LE || prevk == TOP_GE ||
                               prevk == TOP_COMMA || prevk == TOP_PLUSEQ ||
                               prevk == TOP_MINUSEQ || prevk == TOP_STAREQ ||
                               prevk == TOP_SLASHEQ || prevk == TOP_PERCENTEQ ||
                               prevk == TOP_AMPEQ || prevk == TOP_PIPEEQ ||
                               prevk == TOP_CARETEQ || prevk == TOP_LSHIFTEQ ||
                               prevk == TOP_RSHIFTEQ || prevk == TOP_ASSIGN;
                int nextk = tok_at(eoff + 1)->kind;
                bool next_op = nextk == TOP_PLUS || nextk == TOP_MINUS ||
                               nextk == TOP_STAR || nextk == TOP_SLASH ||
                               nextk == TOP_PERCENT || nextk == TOP_CARET ||
                               nextk == TOP_AMP || nextk == TOP_PIPE ||
                               nextk == TOP_LAND || nextk == TOP_LOR ||
                               nextk == TOP_LSHIFT || nextk == TOP_RSHIFT ||
                               nextk == TOP_EQ || nextk == TOP_NE ||
                               nextk == TOP_LT || nextk == TOP_GT ||
                               nextk == TOP_LE || nextk == TOP_GE ||
                               nextk == TOP_COMMA || nextk == TOP_PLUSEQ ||
                               nextk == TOP_MINUSEQ || nextk == TOP_STAREQ ||
                               nextk == TOP_SLASHEQ || nextk == TOP_PERCENTEQ ||
                               nextk == TOP_AMPEQ || nextk == TOP_PIPEEQ ||
                               nextk == TOP_CARETEQ || nextk == TOP_LSHIFTEQ ||
                               nextk == TOP_RSHIFTEQ || nextk == TOP_ASSIGN;
                if (prev_op && nextk == TOP_RPAREN) {
                    /* unary left fold: (pattern op ...) */
                    advance();
                    CppExpr *pat = parse_unary_expr();
                    int fop = cur()->kind;
                    advance();
                    expect(TOP_ELLIPSIS, "'...' in fold expression");
                    expect(TOP_RPAREN, "')' after fold expression");
                    CppExpr *fe = new_expr(CE_FOLD, line);
                    fe->op = fop;
                    fe->extra = 1;
                    fe->a = pat;
                    return fe;
                }
                if (prev_op && next_op) {
                    /* binary fold: (first op ... op second) */
                    advance();
                    CppExpr *first5 = parse_unary_expr();
                    int fop = cur()->kind;
                    advance();
                    expect(TOP_ELLIPSIS, "'...' in fold expression");
                    advance(); /* second op */
                    CppExpr *second5 = parse_unary_expr();
                    expect(TOP_RPAREN, "')' after fold expression");
                    CppExpr *fe = new_expr(CE_FOLD, line);
                    fe->op = fop;
                    fe->extra = 2;
                    fe->a = first5;
                    fe->b = second5;
                    return fe;
                }
            }
        }
        if (tok_at(1)->kind == TOP_LBRACE) {
            /* GNU statement expression ({ stmts; expr; }) */
            advance();
            advance();
            CppExpr *e = new_expr(CE_STMTEXPR, line);
            CppStmt *blk = new_stmt(CS_BLOCK, line);
            while (cur()->kind != TOP_RBRACE && cur()->kind != TOP_EOF)
                stmt_push(blk, parse_stmt());
            expect(TOP_RBRACE, "'}' in statement expression");
            expect(TOP_RPAREN, "')' after statement expression");
            if (blk->nbody > 0 && blk->body[blk->nbody - 1]->kind == CS_EXPR) {
                e->a = blk->body[blk->nbody - 1]->expr;
                blk->nbody--;
            }
            e->stmt = blk;
            return e;
        }
        advance();
        expr_paren_depth++;
        bool saved_fsd = fold_stop_dotstar;
        fold_stop_dotstar = false;
        CppExpr *inner = parse_expr(true);
        fold_stop_dotstar = saved_fsd;
        expr_paren_depth--;
        expect(TOP_RPAREN, "')' in expression");
        if (inner) inner->parenthesized = true;
        return inner;
    }
    if (t->kind == TOP_LBRACE) {
        /* brace-init as a primary appears in functional casts; handle here */
        advance();
        CppExpr *e = new_expr(CE_INITLIST, line);
        e->args = cpp_alloc(sizeof(CppExpr *) * 64);
        while (cur()->kind != TOP_RBRACE && cur()->kind != TOP_EOF) {
            if (e->nargs >= 64) cpp_die(line, "initializer list too large");
            e->args[e->nargs++] = parse_assign_expr();
            if (!accept(TOP_COMMA)) break;
        }
        expect(TOP_RBRACE, "'}' in initializer list");
        return e;
    }
    if (t->kind == TOP_COLONCOLON) {
        advance();
        if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
        CppExpr *e = new_expr(CE_SCOPE_IDENT, line);
        cf_str_concat(e->name, sizeof(e->name), "::", cur()->text);
        {
            bool seg_op9 = !strcmp(cur()->text, "operator");
            advance();
            if (seg_op9) append_operator_name(e->name, sizeof(e->name));
        }
        while (cur()->kind == TOP_COLONCOLON) {
            advance();
            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
            append_name(e->name, sizeof(e->name), cur()->text);
            {
                bool seg_op9 = !strcmp(cur()->text, "operator");
                advance();
                if (seg_op9) append_operator_name(e->name, sizeof(e->name));
            }
        }
        if (cur()->kind == TOP_LT) {
            CppType targs[16];
            int64_t tvals[16] = {0};
            uint8_t isval[16];
            CppExpr *texprs[16];
            int ntargs = 0;
            int save_lt = tok_pos;
            if (parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs)) {
                e->ntpl = ntargs;
                if (!e->extra) e->extra = 3; /* explicit <> present (even when empty) */
                if (ntargs > 0) {
                    e->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)ntargs);
                    e->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)ntargs);
                    e->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)ntargs);
                    e->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)ntargs);
                    for (int ai = 0; ai < ntargs; ai++) {
                        e->tpl_args[ai] = targs[ai];
                        e->tpl_vals[ai] = tvals[ai];
                        e->tpl_is_value[ai] = isval[ai];
                        e->tpl_exprs[ai] = texprs[ai];
                    }
                }
            } else {
                tok_seek(save_lt);
            }
        }
        return e;
    }
    if (t->kind == TOP_IDENT) {
        char name[256];
        snprintf(name, sizeof(name), "%s", t->text);
        if (!strcmp(name, "true") || !strcmp(name, "false")) {
            CppExpr *e = new_expr(CE_INT, line);
            e->ival = !strcmp(name, "true");
            e->type = cpp_type_scalar(TY_BOOL);
            advance();
            return e;
        }
        if (!strcmp(name, "nullptr")) {
            CppExpr *e = new_expr(CE_INT, line);
            e->ival = 0;
            e->type = cpp_type_scalar(TY_VOID);
            e->type.ptr = 1;
            e->type.is_nullptr_t = true;
            advance();
            return e;
        }
        if (!strcmp(name, "this")) {
            CppExpr *e = new_expr(CE_THIS, line);
            advance();
            return e;
        }
        if (!strcmp(name, "typeid")) {
            int save = tok_pos;
            advance();
            if (accept(TOP_LPAREN)) {
                int save2 = tok_pos;
                bool ok = false;
                CppType target = parse_type_name(&ok);
                if (ok && accept(TOP_RPAREN)) {
                    CppExpr *e = new_expr(CE_TYPEID, line);
                    e->type = target;
                    return e;
                }
                tok_seek(save2);
                CppExpr *e = new_expr(CE_TYPEID, line);
                e->a = parse_expr(true);
                expect(TOP_RPAREN, "')' after typeid");
                (void)save;
                return e;
            }
            tok_seek(save);
        }
        if (!strcmp(name, "static_cast") || !strcmp(name, "const_cast") ||
            !strcmp(name, "dynamic_cast") || !strcmp(name, "reinterpret_cast")) {
            int save = tok_pos;
            advance();
            if (accept(TOP_LT)) {
                bool ok = false;
                CppType target = parse_type_name(&ok);
                if (ok && accept_gt()) {
                    CppExpr *e = new_expr(CE_CAST, line);
                    e->extra = !strcmp(name, "dynamic_cast") ? 1 : 0;
                    e->type = target;
                    if (accept(TOP_LPAREN)) {
                        e->a = parse_expr(true);
                        expect(TOP_RPAREN, "')' after cast");
                    } else if (cur()->kind == TOP_LBRACE) {
                        e->a = parse_primary();
                    } else {
                        e->a = parse_unary_expr();
                    }
                    return e;
                }
            }
            tok_seek(save);
        }
        /* functional cast: TypeName(args) / TypeName{args} */
        {
            int save = tok_pos;
            bool ok = false;
            CppType target = parse_type_name(&ok);
            if (ok && (cur()->kind == TOP_LPAREN || cur()->kind == TOP_LBRACE)) {
                bool brace = cur()->kind == TOP_LBRACE;
                advance();
                CppExpr *e = new_expr(CE_CAST, line);
                e->type = target;
                if (brace) {
                    /* rewind one token and parse as initlist primary */
                    tok_pos--;
                    e->a = parse_primary();
                } else {
                    if (cur()->kind != TOP_RPAREN) e->a = parse_expr(true);
                    expect(TOP_RPAREN, "')' after functional cast");
                }
                return e;
            }
            tok_seek(save);
        }
        /* template-id: Root<args>::member (member pointer) or Root<args>(...) call */
        if (tok_at(1)->kind == TOP_LT) {
            int save_t = tok_pos;
            advance();
            CppType targs[16];
            int64_t tvals[16];
            uint8_t isval[16];
            CppExpr *texprs[16];
            int ntargs = 0;
            if (parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs)) {
                bool can_scope = cpp_find_class_template(name) >= 0 ||
                    trait_name_is_builtin(name) || is_stl_name(name) ||
                    struct_find_scoped(name) >= 0 ||
                    (tpl_defining_proto >= 0 &&
                     struct_find_scoped(name) == tpl_defining_proto) ||
                    tpl_arg_depth == 0 ||
                    CF_CSTR_PREFIX(name, "is_") || CF_CSTR_PREFIX(name, "has_");
                if (tpl_name_is_value_param(name) &&
                    cpp_find_class_template(name) < 0 &&
                    !trait_name_is_builtin(name) &&
                    strncmp(name, "is_", 3) && strncmp(name, "has_", 4)) can_scope = false;
                if (can_scope && cur()->kind == TOP_COLONCOLON) {
                    advance();
                    if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
                    CppExpr *te = new_expr(CE_SCOPE_IDENT, line);
                    cpp_qualify(te->name, sizeof(te->name), name, cur()->text);
                    if (ntargs > 0 && !isval[0]) te->type = targs[0];
                    te->extra = 1;
                    te->ntpl = ntargs;
                    if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                    if (ntargs > 0) {
                        te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)ntargs);
                        te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)ntargs);
                        te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)ntargs);
                        te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)ntargs);
                        for (int ai = 0; ai < ntargs; ai++) {
                            te->tpl_args[ai] = targs[ai];
                            te->tpl_vals[ai] = tvals[ai];
                            te->tpl_is_value[ai] = isval[ai];
                            te->tpl_exprs[ai] = texprs[ai];
                        }
                    }
                    advance();
                    while (cur()->kind == TOP_COLONCOLON) {
                        advance();
                        if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
                        append_name(te->name, sizeof(te->name), cur()->text);
                        advance();
                    }
                    append_member_tpl_args(te, line);
                    return te;
                }
                /* Root<args>(...) is a template-id call only for a
                 * plausible template root; otherwise this is a
                 * comparison chain (a < b || a > (cast)...) whose '<'
                 * speculation consumed the comparison '>' */
                bool tpl_call9 = cpp_find_function_template(name) >= 0 ||
                    cpp_find_class_template(name) >= 0 ||
                    trait_name_is_builtin(name) || is_stl_name(name) ||
                    struct_find_scoped(name) >= 0 ||
                    (tpl_defining_proto >= 0 &&
                     struct_find_scoped(name) == tpl_defining_proto);
                if (!tpl_call9) {
                    for (int pi9 = 0; pi9 < tpl_active_count; pi9++)
                        if (!tpl_active_is_value[pi9] &&
                            !strcmp(tpl_active_names[pi9], name)) tpl_call9 = true;
                }
                if (cur()->kind == TOP_LPAREN && tpl_call9) {
                    CppExpr *te = new_expr(CE_IDENT, line);
                    cf_str_copy(te->name, sizeof(te->name), name);
                    te->ntpl = ntargs;
                    if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                    if (ntargs > 0) {
                        te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)ntargs);
                        te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)ntargs);
                        te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)ntargs);
                        te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)ntargs);
                        for (int ai = 0; ai < ntargs; ai++) {
                            te->tpl_args[ai] = targs[ai];
                            te->tpl_vals[ai] = tvals[ai];
                            te->tpl_is_value[ai] = isval[ai];
                            te->tpl_exprs[ai] = texprs[ai];
                        }
                    }
                    return te;
                }
                if (find_variable_template(name)) {
                    /* variable template use: vt<args> as a value */
                    CppExpr *te = new_expr(CE_IDENT, line);
                    cf_str_copy(te->name, sizeof(te->name), name);
                    te->ntpl = ntargs;
                    if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                    if (ntargs > 0) {
                        te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)ntargs);
                        te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)ntargs);
                        te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)ntargs);
                        te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)ntargs);
                        for (int ai = 0; ai < ntargs; ai++) {
                            te->tpl_args[ai] = targs[ai];
                            te->tpl_vals[ai] = tvals[ai];
                            te->tpl_is_value[ai] = isval[ai];
                            te->tpl_exprs[ai] = texprs[ai];
                        }
                    }
                    return te;
                }
            }
            tok_seek(save_t);
        }
        /* qualified / plain identifier */
        advance();
        char full[768];
        snprintf(full, sizeof(full), "%s", name);
        if (!strcmp(name, "operator"))
            append_operator_name(full, sizeof(full));
        bool qualified = false;
        bool has_templ_elem = false;
        CppType templ_elem = cpp_type_scalar(TY_VOID);
        while (cur()->kind == TOP_COLONCOLON) {
            advance();
            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
            strncat(full, "::", sizeof(full) - strlen(full) - 1);
            strncat(full, cur()->text, sizeof(full) - strlen(full) - 1);
            qualified = true;
            advance();
            if (strstr(full, "::operator") &&
                !strcmp(full + strlen(full) - 10, "::operator"))
                append_operator_name(full, sizeof(full));
            if (cur()->kind == TOP_LT) {
                /* qualified template-id: ns::Template<args>::member */
                {
                    int save_t3 = tok_pos;
                    CppType targs3[16];
                    int64_t tvals3[16];
                    uint8_t isval3[16];
                    CppExpr *texprs3[16];
                    int nt3 = 0;
                    bool have_targs3 = parse_tpl_arg_list(targs3, tvals3, isval3, texprs3, &nt3);
                    if (have_targs3 && cur()->kind == TOP_LPAREN) {
                        /* qualified template-id call: ns::func<args>(...) */
                        CppExpr *te = new_expr(CE_SCOPE_IDENT, line);
                        snprintf(te->name, sizeof(te->name), "%s", full);
                        te->ntpl = nt3;
                        if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                        if (nt3 > 0) {
                            te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)nt3);
                            te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)nt3);
                            te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)nt3);
                            te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)nt3);
                            for (int ai = 0; ai < nt3; ai++) {
                                te->tpl_args[ai] = targs3[ai];
                                te->tpl_vals[ai] = tvals3[ai];
                                te->tpl_is_value[ai] = isval3[ai];
                                te->tpl_exprs[ai] = texprs3[ai];
                            }
                        }
                        return te;
                    }
                    if (have_targs3 && find_variable_template(full)) {
                        /* qualified variable template use */
                        CppExpr *te = new_expr(CE_SCOPE_IDENT, line);
                        snprintf(te->name, sizeof(te->name), "%s", full);
                        te->ntpl = nt3;
                        if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                        if (nt3 > 0) {
                            te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)nt3);
                            te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)nt3);
                            te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)nt3);
                            te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)nt3);
                            for (int ai = 0; ai < nt3; ai++) {
                                te->tpl_args[ai] = targs3[ai];
                                te->tpl_vals[ai] = tvals3[ai];
                                te->tpl_is_value[ai] = isval3[ai];
                                te->tpl_exprs[ai] = texprs3[ai];
                            }
                        }
                        return te;
                    }
                    if (have_targs3 && cur()->kind != TOP_COLONCOLON &&
                        cur()->kind != TOP_LPAREN) {
                        const char *lseg = full;
                        for (const char *q3 = full; *q3; q3++)
                            if (q3[0] == ':' && q3[1] == ':') lseg = q3 + 2;
                        if (cpp_find_function_template(lseg) >= 0) {
                            CppExpr *te = new_expr(CE_SCOPE_IDENT, line);
                            snprintf(te->name, sizeof(te->name), "%s", full);
                            te->ntpl = nt3;
                            if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                            if (nt3 > 0) {
                                te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)nt3);
                                te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)nt3);
                                te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)nt3);
                                te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)nt3);
                                for (int ai = 0; ai < nt3; ai++) {
                                    te->tpl_args[ai] = targs3[ai];
                                    te->tpl_vals[ai] = tvals3[ai];
                                    te->tpl_is_value[ai] = isval3[ai];
                                    te->tpl_exprs[ai] = texprs3[ai];
                                }
                            }
                            return te;
                        }
                    }
                    bool can_scope3 = cpp_find_class_template(full) >= 0;
                    {
                        const char *lseg3 = full;
                        for (const char *q4 = full; *q4; q4++)
                            if (q4[0] == ':' && q4[1] == ':') lseg3 = q4 + 2;
                        if (!can_scope3 && trait_name_is_builtin(lseg3)) can_scope3 = true;
                        if (!can_scope3 && is_stl_name(lseg3)) can_scope3 = true;
                        if (!can_scope3 && struct_find_qname(full) >= 0) can_scope3 = true;
                        if (!can_scope3 && tpl_defining_proto >= 0 &&
                            struct_find_scoped(lseg3) == tpl_defining_proto) can_scope3 = true;
                        if (!can_scope3 && tpl_arg_depth == 0) can_scope3 = true;
                        if (!can_scope3 && (CF_CSTR_PREFIX(lseg3, "is_") || CF_CSTR_PREFIX(lseg3, "has_"))) can_scope3 = true;
                        if (tpl_name_is_value_param(full) &&
                            cpp_find_class_template(full) < 0 &&
                            !trait_name_is_builtin(lseg3) &&
                            strncmp(lseg3, "is_", 3) && strncmp(lseg3, "has_", 4)) can_scope3 = false;
                    }
                    if (can_scope3 && have_targs3 &&
                        cur()->kind == TOP_COLONCOLON &&
                        tok_at(1)->kind == TOP_IDENT) {
                        advance();
                        CppExpr *te = new_expr(CE_SCOPE_IDENT, line);
                        cpp_qualify(te->name, sizeof(te->name), full, cur()->text);
                        te->extra = 1;
                        te->ntpl = nt3;
                        if (!te->extra) te->extra = 3; /* explicit <> present (even when empty) */
                        if (nt3 > 0 && !isval3[0]) te->type = targs3[0];
                        if (nt3 > 0) {
                            te->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)nt3);
                            te->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)nt3);
                            te->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)nt3);
                            te->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)nt3);
                            for (int ai = 0; ai < nt3; ai++) {
                                te->tpl_args[ai] = targs3[ai];
                                te->tpl_vals[ai] = tvals3[ai];
                                te->tpl_is_value[ai] = isval3[ai];
                                te->tpl_exprs[ai] = texprs3[ai];
                            }
                        }
                        advance();
                        while (cur()->kind == TOP_COLONCOLON) {
                            advance();
                            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected name after '::'");
                            append_name(te->name, sizeof(te->name), cur()->text);
                            advance();
                        }
                        append_member_tpl_args(te, line);
                        return te;
                    }
                    tok_seek(save_t3);
                }
                int save_t2 = tok_pos;
                advance();
                bool ok_t2 = false;
                CppType elem_t2 = parse_type_name(&ok_t2);
                if (ok_t2 && accept_gt()) {
                    if (!has_templ_elem) {
                        templ_elem = elem_t2;
                        has_templ_elem = true;
                    }
                } else {
                    tok_seek(save_t2);
                }
            }
        }
        {
            static const struct { const char *name; int64_t v; } regex_flags[] = {
                {"ECMAScript", 16}, {"basic", 32}, {"extended", 64}, {"awk", 128},
                {"grep", 256}, {"egrep", 512}, {"optimize", 4}, {"collate", 8},
                {"nosubs", 2}, {"icase", 1}, {NULL, 0}
            };
            const char *fq = full[0] == ':' ? full + 2 : full;
            const char *lseg = fq;
            const char *pseg = NULL;
            for (const char *q2 = fq; *q2; q2++)
                if (q2[0] == ':' && q2[1] == ':') { pseg = fq; lseg = q2 + 2; }
            if (pseg) {
                char pfx[256];
                size_t pfl = (size_t)(lseg - fq) - 2;
                if (pfl < sizeof(pfx)) {
                    memcpy(pfx, fq, pfl);
                    pfx[pfl] = '\0';
                    if (!strcmp(pfx, "std::regex") || !strcmp(pfx, "std::regex_constants") ||
                        !strcmp(pfx, "regex") || !strcmp(pfx, "regex_constants")) {
                        for (int fi = 0; regex_flags[fi].name; fi++) {
                            if (!strcmp(lseg, regex_flags[fi].name)) {
                                CppExpr *e = new_expr(CE_INT, line);
                                e->ival = regex_flags[fi].v;
                                e->type = cpp_type_scalar(TY_I32);
                                return e;
                            }
                        }
                    }
                }
            }
        }
        CppExpr *e = new_expr(qualified ? CE_SCOPE_IDENT : CE_IDENT, line);
        cf_str_copy(e->name, sizeof(e->name), full);
        if (has_templ_elem) {
            e->type = templ_elem;
            e->extra = 1;
        }
        return e;
    }
    cpp_die(line, "expected expression");
    return NULL;
}

static CppExpr *parse_postfix(void) {
    CppExpr *e = parse_primary();
    for (;;) {
        int line = cur()->line;
        if (cur()->kind == TOP_LPAREN) {
            advance();
            expr_paren_depth++;
            CppExpr *call = new_expr(CE_CALL, line);
            call->a = e;
            call->args = cpp_alloc(sizeof(CppExpr *) * 128);
            if (cur()->kind != TOP_RPAREN) {
                for (;;) {
                    if (call->nargs >= 127) cpp_die(line, "too many call arguments");
                    /* va_arg(ap, T): second argument is a type name */
                    bool is_va_arg = false;
                    if (call->nargs == 1 &&
                        (e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT)) {
                        const char *last = e->name;
                        for (const char *q = e->name; *q; q++)
                            if (q[0] == ':' && q[1] == ':') last = q + 2;
                        if (!strcmp(last, "va_arg")) is_va_arg = true;
                    }
                    if (is_va_arg) {
                        bool ok = false;
                        CppType tt = parse_type_name(&ok);
                        CppExpr *te = new_expr(CE_CAST, line);
                        te->type = tt;
                        call->args[call->nargs++] = te;
                    } else {
                        CppExpr *ae9 = parse_assign_expr();
                        if (cur()->kind == TOP_ELLIPSIS) {
                            advance();
                            ae9->pack_expansion = true;
                        }
                        call->args[call->nargs++] = ae9;
                    }
                    if (!accept(TOP_COMMA)) break;
                }
            }
            expr_paren_depth--;
            expect(TOP_RPAREN, "')' in call");
            e = call;
        } else if (cur()->kind == TOP_LBRACK) {
            advance();
            CppExpr *idx = new_expr(CE_INDEX, line);
            idx->a = e;
            idx->b = parse_expr(true);
            expect(TOP_RBRACK, "']' in subscript");
            e = idx;
        } else if (!fold_stop_dotstar &&
                   (cur()->kind == TOP_DOT || cur()->kind == TOP_ARROW) &&
                   tok_at(1)->kind == TOP_STAR) {
            bool arrow = cur()->kind == TOP_ARROW;
            advance();
            advance(); /* '*' */
            CppExpr *mp = new_expr(CE_MEMBERPTR, line);
            mp->a = e;
            snprintf(mp->name, sizeof(mp->name), "%s", arrow ? "->*" : ".*");
            mp->b = parse_unary_expr();
            e = mp;
        } else if (fold_stop_dotstar &&
                   (cur()->kind == TOP_DOT || cur()->kind == TOP_ARROW) &&
                   tok_at(1)->kind == TOP_STAR) {
            break; /* fold operator: segment ends here */
        } else if (cur()->kind == TOP_DOT || cur()->kind == TOP_ARROW) {
            bool arrow = cur()->kind == TOP_ARROW;
            advance();
            if (cur()->kind == TOP_INT) { /* tuple-ish: unsupported */
                cpp_die(line, "structured bindings are not supported");
            }
            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected member name");
            /* template keyword after . / -> */
            accept_ident("template");
            CppExpr *m = new_expr(CE_MEMBER, line);
            m->a = e;
            if (is_ident("operator") && op_token_text(tok_at(1)->kind)) {
                char opbuf9[128];
                snprintf(opbuf9, sizeof(opbuf9), "%s", "operator");
                advance();
                append_operator_name(opbuf9, sizeof(opbuf9));
                cf_str_concat(m->name, sizeof(m->name), arrow ? "->" : ".", opbuf9);
            } else {
                cf_str_concat(m->name, sizeof(m->name), arrow ? "->" : ".", cur()->text);
                advance();
            }
            if (cur()->kind == TOP_LT) {
                int save_t = tok_pos;
                CppType targs[16];
                int64_t tvals[16];
                uint8_t isval[16];
                CppExpr *texprs[16];
                int ntargs = 0;
                if (parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs) &&
                    cur()->kind == TOP_LPAREN) {
                    m->ntpl = ntargs;
                    if (!m->extra) m->extra = 3; /* explicit <> present (even when empty) */
                    if (ntargs > 0) {
                        m->tpl_args = cpp_alloc(sizeof(CppType) * (size_t)ntargs);
                        m->tpl_vals = cpp_alloc(sizeof(int64_t) * (size_t)ntargs);
                        m->tpl_is_value = cpp_alloc(sizeof(uint8_t) * (size_t)ntargs);
                        m->tpl_exprs = cpp_alloc(sizeof(CppExpr *) * (size_t)ntargs);
                        for (int ai = 0; ai < ntargs; ai++) {
                            m->tpl_args[ai] = targs[ai];
                            m->tpl_vals[ai] = tvals[ai];
                            m->tpl_is_value[ai] = isval[ai];
                            m->tpl_exprs[ai] = texprs[ai];
                        }
                    }
                } else {
                    tok_seek(save_t);
                }
            }
            e = m;
        } else if (cur()->kind == TOP_INC || cur()->kind == TOP_DEC) {
            CppExpr *p = new_expr(CE_POST, line);
            p->op = cur()->kind;
            p->a = e;
            advance();
            e = p;
        } else break;
    }
    return e;
}

static bool fold_op_token(int kind) {
    return kind == TOP_PLUS || kind == TOP_MINUS || kind == TOP_STAR ||
           kind == TOP_SLASH || kind == TOP_PERCENT || kind == TOP_CARET ||
           kind == TOP_AMP || kind == TOP_PIPE || kind == TOP_LAND ||
           kind == TOP_LOR || kind == TOP_LSHIFT || kind == TOP_RSHIFT ||
           kind == TOP_EQ || kind == TOP_NE || kind == TOP_LT ||
           kind == TOP_GT || kind == TOP_LE || kind == TOP_GE ||
           kind == TOP_COMMA || kind == TOP_PLUSEQ || kind == TOP_MINUSEQ ||
           kind == TOP_STAREQ || kind == TOP_SLASHEQ || kind == TOP_PERCENTEQ ||
           kind == TOP_AMPEQ || kind == TOP_PIPEEQ || kind == TOP_CARETEQ ||
           kind == TOP_LSHIFTEQ || kind == TOP_RSHIFTEQ || kind == TOP_ASSIGN;
}

/* cursor at '(': does this parenthesised expression look like a fold? */
static bool lparen_looks_like_fold(void) {
    if (tok_at(1)->kind == TOP_ELLIPSIS)
        return fold_op_token(tok_at(2)->kind);
    int pd = 1, bd = 0, brd = 0;
    for (int i = 1; i < 400; i++) {
        int k = tok_at(i)->kind;
        if (k == TOP_EOF) return false;
        if (k == TOP_LPAREN) pd++;
        else if (k == TOP_RPAREN) { if (--pd <= 0) return false; }
        else if (k == TOP_LBRACK) bd++;
        else if (k == TOP_RBRACK) bd--;
        else if (k == TOP_LBRACE) brd++;
        else if (k == TOP_RBRACE) brd--;
        else if (k == TOP_ELLIPSIS && pd == 1 && bd == 0 && brd == 0) {
            if (i >= 2 && tok_at(i - 1)->kind == TOP_STAR &&
                (tok_at(i - 2)->kind == TOP_DOT || tok_at(i - 2)->kind == TOP_ARROW) &&
                (tok_at(i + 1)->kind == TOP_DOT || tok_at(i + 1)->kind == TOP_ARROW) &&
                tok_at(i + 2)->kind == TOP_STAR)
                return true;
            return fold_op_token(tok_at(i - 1)->kind) &&
                   (tok_at(i + 1)->kind == TOP_RPAREN ||
                    fold_op_token(tok_at(i + 1)->kind));
        }
    }
    return false;
}

static CppExpr *parse_unary_expr(void) {
    const CppTok *t = cur();
    int line = t->line;
    if (t->kind == TOP_INC || t->kind == TOP_DEC || t->kind == TOP_PLUS ||
        t->kind == TOP_MINUS || t->kind == TOP_BANG || t->kind == TOP_TILDE ||
        t->kind == TOP_STAR || t->kind == TOP_AMP) {
        CppExpr *e = new_expr(CE_UN, line);
        e->op = t->kind;
        advance();
        e->a = parse_unary_expr();
        return e;
    }
    if (is_ident("throw")) {
        CppExpr *e = new_expr(CE_THROW, line);
        advance();
        int nk = cur()->kind;
        if (nk != TOP_SEMI && nk != TOP_RPAREN && nk != TOP_COMMA && nk != TOP_COLON)
            e->a = parse_assign_expr();
        return e;
    }
    if (is_ident("noexcept")) {
        advance();
        expect(TOP_LPAREN, "'(' after noexcept");
        CppExpr *e = new_expr(CE_NOEXCEPT, line);
        e->a = parse_expr(true);
        expect(TOP_RPAREN, "')' after noexcept operand");
        e->type = cpp_type_scalar(TY_BOOL);
        return e;
    }
    if (is_ident("alignof") || is_ident("__alignof__") || is_ident("__alignof")) {
        advance();
        CppExpr *e = new_expr(CE_ALIGNOF, line);
        if (accept(TOP_LPAREN)) {
            int save = tok_pos;
            bool ok = false;
            CppType target = parse_type_name(&ok);
            if (ok && accept(TOP_RPAREN)) {
                e->type = target;
                e->a = NULL;
                return e;
            }
            tok_seek(save);
            e->a = parse_expr(true);
            expect(TOP_RPAREN, "')' after alignof expression");
            return e;
        }
        e->a = parse_unary_expr();
        return e;
    }
    if (is_ident("sizeof")) {
        advance();
        CppExpr *e = new_expr(CE_SIZEOF, line);
        if (accept(TOP_LPAREN)) {
            int save = tok_pos;
            bool ok = false;
            CppType target = parse_type_name(&ok);
            if (ok && accept(TOP_RPAREN)) {
                e->type = target;
                e->a = NULL;
                return e;
            }
            tok_seek(save);
            e->a = parse_expr(true);
            expect(TOP_RPAREN, "')' after sizeof expression");
            return e;
        }
        e->a = parse_unary_expr();
        return e;
    }
    if (is_ident("__real__") || is_ident("__imag__")) {
        CppExpr *e = new_expr(!strcmp(t->text, "__real__") ? CE_REALPART : CE_IMAGPART, line);
        advance();
        e->a = parse_unary_expr();
        return e;
    }
    if (is_ident("new")) {
        advance();
        CppExpr *e = new_expr(CE_NEW, line);
        /* placement new: new (args) Type — unsupported when args precede a type */
        if (cur()->kind == TOP_LPAREN) {
            int save = tok_pos;
            advance();
            bool ok = false;
            /* placement args then a type follows; detect by trying type parse
             * after balanced parens — simpler: if the parenthesised content
             * parses as a type-name, it is a parenthesised new-type-id. */
            CppType target = parse_type_name(&ok);
            if (ok && accept(TOP_RPAREN)) {
                e->type = target;
                if (cur()->kind == TOP_LPAREN) {
                    advance();
                    if (cur()->kind != TOP_RPAREN) e->a = parse_expr(true);
                    expect(TOP_RPAREN, "')' in new initializer");
                } else if (cur()->kind == TOP_LBRACE) {
                    e->a = parse_primary();
                }
                return e;
            }
            tok_seek(save);
            advance(); /* '(' again */
            e->c = parse_expr(true);
            expect(TOP_RPAREN, "')' after placement arguments");
            /* fall through to the type-id parse below */
        }
        bool ok = false;
        e->type = parse_type_name(&ok);
        if (!ok) cpp_die(line, "expected type after 'new'");
        /* abstract array declarator: new int[expr][expr]... */
        while (accept(TOP_STAR)) e->type.ptr++;
        if (e->type.ndims > 0 && !e->b) {
            /* dimensions were consumed by the type parse: recover count */
            if (e->type.size_expr) {
                e->b = e->type.size_expr;
            } else {
                int64_t prod9 = 1;
                for (int di9 = 0; di9 < e->type.ndims; di9++)
                    prod9 *= e->type.dims[di9] > 0 ? e->type.dims[di9] : 1;
                CppExpr *ce9 = new_expr(CE_INT, line);
                ce9->ival = prod9;
                ce9->type = cpp_type_scalar(TY_I64);
                e->b = ce9;
            }
        }
        if (cur()->kind == TOP_LBRACK) {
            CppExpr *prod = NULL;
            bool first_dim = true;
            while (accept(TOP_LBRACK)) {
                CppExpr *dim = parse_expr(true);
                expect(TOP_RBRACK, "']' in new[]");
                if (first_dim) {
                    prod = dim;
                    first_dim = false;
                } else {
                    CppExpr *mul = new_expr(CE_BIN, line);
                    mul->op = TOP_STAR;
                    mul->a = prod;
                    mul->b = dim;
                    prod = mul;
                    if (e->type.ndims < CPP_MAX_DIMS) {
                        int64_t dv = -1;
                        if (eval_const(dim, &dv)) {
                            e->type.dims[e->type.ndims++] = (int32_t)dv;
                        } else {
                            e->type.dims[e->type.ndims] = -1;
                            if (!e->type.size_expr) e->type.size_expr = dim;
                            e->type.ndims++;
                        }
                    }
                }
            }
            e->b = prod;
        }
        if (cur()->kind == TOP_LPAREN) {
            advance();
            e->args = cpp_alloc(sizeof(CppExpr *) * 64);
            if (cur()->kind != TOP_RPAREN) {
                for (;;) {
                    if (e->nargs >= 64) cpp_die(line, "too many new arguments");
                    e->args[e->nargs++] = parse_assign_expr();
                    if (cur()->kind == TOP_ELLIPSIS) {
                        advance();
                        e->args[e->nargs - 1]->pack_expansion = true;
                    }
                    if (!accept(TOP_COMMA)) break;
                }
            }
            expect(TOP_RPAREN, "')' in new initializer");
            if (e->nargs > 0) e->a = e->args[0];
        } else if (cur()->kind == TOP_LBRACE) {
            e->a = parse_primary();
        }
        return e;
    }
    if (is_ident("delete")) {
        advance();
        CppExpr *e = new_expr(CE_DELETE, line);
        if (accept(TOP_LBRACK)) { expect(TOP_RBRACK, "']' in delete[]"); e->extra = 1; }
        e->a = parse_unary_expr();
        return e;
    }
    if (t->kind == TOP_LPAREN && !lparen_looks_like_fold()) {
        /* C-style cast (Type)unary, only if a type parses and ')' follows */
        int save = tok_pos;
        advance();
        bool ok = false;
        CppType target = parse_type_name(&ok);
        if (ok && accept(TOP_RPAREN)) {
            CppExpr *e = new_expr(CE_CAST, line);
            e->type = target;
            e->a = parse_unary_expr();
            return e;
        }
        tok_seek(save);
    }
    return parse_postfix();
}

static int bin_prec(int op) {
    switch (op) {
    case TOP_LOR: return 1;
    case TOP_LAND: return 2;
    case TOP_PIPE: return 3;
    case TOP_CARET: return 4;
    case TOP_AMP: return 5;
    case TOP_EQ: case TOP_NE: return 6;
    case TOP_LSHIFT: case TOP_RSHIFT: return 7;
    case TOP_LT: case TOP_GT: case TOP_LE: case TOP_GE: return 8;
    case TOP_PLUS: case TOP_MINUS: return 9;
    case TOP_STAR: case TOP_SLASH: case TOP_PERCENT: return 10;
    default: return 0;
    }
}

static bool is_bin_op(int kind) {
    return bin_prec(kind) > 0;
}

static CppExpr *parse_binary(int min_prec) {
    CppExpr *lhs = parse_unary_expr();
    for (;;) {
        int op = cur()->kind;
        if (!is_bin_op(op)) break;
        if (tpl_arg_depth > 0 && expr_paren_depth <= tpl_arg_paren_floor &&
            (op == TOP_GT || op == TOP_RSHIFT)) break;
        int prec = bin_prec(op);
        if (prec < min_prec) break;
        int line = cur()->line;
        advance();
        CppExpr *e = new_expr(CE_BIN, line);
        e->op = op;
        e->a = lhs;
        e->b = parse_binary(prec + 1);
        lhs = e;
    }
    return lhs;
}

static CppExpr *parse_assign_expr(void) {
    CppExpr *lhs = parse_binary(1);
    int k = cur()->kind;
    if (k == TOP_ASSIGN || k == TOP_PLUSEQ || k == TOP_MINUSEQ || k == TOP_STAREQ ||
        k == TOP_SLASHEQ || k == TOP_PERCENTEQ || k == TOP_AMPEQ || k == TOP_PIPEEQ ||
        k == TOP_CARETEQ || k == TOP_LSHIFTEQ || k == TOP_RSHIFTEQ) {
        CppExpr *e = new_expr(CE_ASSIGN, cur()->line);
        e->op = k;
        e->a = lhs;
        advance();
        e->b = parse_assign_expr();
        return e;
    }
    if (cur()->kind == TOP_QUEST) {
        CppExpr *e = new_expr(CE_TERN, cur()->line);
        e->a = lhs;
        advance();
        e->b = parse_expr(true);
        expect(TOP_COLON, "':' in conditional expression");
        e->c = parse_assign_expr();
        return e;
    }
    return lhs;
}

static CppExpr *parse_expr(bool allow_comma) {
    CppExpr *e = parse_assign_expr();
    if (allow_comma) {
        while (cur()->kind == TOP_COMMA) {
            CppExpr *seq = new_expr(CE_BIN, cur()->line);
            seq->op = TOP_COMMA;
            seq->a = e;
            advance();
            seq->b = parse_assign_expr();
            e = seq;
        }
    }
    return e;
}

/* ---- types ---- */
typedef struct {
    bool is_static;
    bool is_thread_local;
    bool is_typedef;
    bool is_const;
    bool is_auto;
    bool is_virtual;
} SpecFlags;

/* At '<': does the matching '>' get followed by '::' (owner segment
 * of a qualified name) rather than ending the name? */
static bool tpl_args_followed_by_scope(void) {
    int off = 0;
    int depth = 0;
    while (tok_at(off)->kind != TOP_EOF) {
        int tk = tok_at(off)->kind;
        off++;
        if (tk == TOP_LT) depth++;
        else if (tk == TOP_GT) { if (--depth <= 0) break; }
        else if (tk == TOP_RSHIFT) { depth -= 2; if (depth <= 0) break; }
    }
    return tok_at(off)->kind == TOP_COLONCOLON;
}

static void skip_template_args(void) {
    /* cursor at '<' */
    int depth = 0;
    while (cur()->kind != TOP_EOF) {
        if (cur()->kind == TOP_LT) { depth++; advance(); }
        else if (accept_gt()) { if (--depth <= 0) return; }
        else advance();
    }
    cpp_die(cur()->line, "unterminated template argument list");
}

static void skip_balanced(int open_kind, int close_kind) {
    int depth = 0;
    while (cur()->kind != TOP_EOF) {
        if (cur()->kind == open_kind) depth++;
        else if (cur()->kind == close_kind) {
            depth--;
            advance();
            if (depth == 0) return;
            continue;
        }
        advance();
    }
}

static void skip_throw_spec(void) {
    if (is_ident("throw") && tok_at(1)->kind == TOP_LPAREN) {
        advance();
        skip_balanced(TOP_LPAREN, TOP_RPAREN);
    }
}

static bool is_type_start_word(const char *s) {
    static const char *words[] = {
        "void", "bool", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "wchar_t", "char8_t", "char16_t", "char32_t",
        "const", "constexpr", "static", "typedef", "extern", "inline",
        "virtual", "friend", "mutable", "volatile", "register", "auto", "explicit",
        "struct", "union", "enum", "class", "typename", "thread_local",
        "_Complex", "__complex__",
        "_Thread_local", "__thread", NULL
    };
    for (int i = 0; words[i]; i++)
        if (!strcmp(s, words[i])) return true;
    return false;
}

static CppType parse_decl_type(SpecFlags *flags, bool *defined_something);

/* enum name -> declared underlying type (for std::underlying_type) */
static char enum_under_names[256][384];
static CppType enum_under_types[256];
static int n_enum_under;

static void enum_under_add(const char *key, CppType t) {
    if (!key[0]) return;
    for (int i = 0; i < n_enum_under; i++)
        if (!strcmp(enum_under_names[i], key)) return;
    if (n_enum_under >= 256) return;
    snprintf(enum_under_names[n_enum_under], sizeof(enum_under_names[n_enum_under]), "%s", key);
    enum_under_types[n_enum_under] = t;
    n_enum_under++;
}

static bool enum_under_find(const char *key, CppType *out) {
    for (int i = 0; i < n_enum_under; i++)
        if (!strcmp(enum_under_names[i], key)) { *out = enum_under_types[i]; return true; }
    const char *last = key;
    for (const char *q = key; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    if (last != key) return enum_under_find(last, out) ? true : false;
    return false;
}

static int parse_enum_body(const char *tag, bool scoped_enum) {
    /* cursor after '{' */
    int64_t next = 0;
    while (cur()->kind != TOP_RBRACE && cur()->kind != TOP_EOF) {
        if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected enumerator name");
        char name[256];
        snprintf(name, sizeof(name), "%s", cur()->text);
        int line = cur()->line;
        (void)line;
        advance();
        while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
            skip_attribute_spec();
        CppExpr *pending_e = NULL;
        if (accept(TOP_ASSIGN)) {
            CppExpr *e = parse_assign_expr();
            int64_t v;
            if (eval_const(e, &v)) {
                next = v;
            } else {
                /* defer: may reference local consts; evaluated at lowering */
                pending_e = e;
            }
        }
        while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
            skip_attribute_spec();
        if (tag && tag[0]) {
            char full[768];
            snprintf(full, sizeof(full), "%s::%s", tag, name);
            const_add(P, full, next);
            if (pending_e) {
                if (P->npending_const == P->pending_const_cap) {
                    P->pending_const_cap = P->pending_const_cap ? P->pending_const_cap * 2 : 16;
                    P->pending_consts = realloc(P->pending_consts,
                        (size_t)P->pending_const_cap * sizeof(CppPendingConst));
                }
                CppPendingConst *pc = &P->pending_consts[P->npending_const++];
                cf_str_copy(pc->name, sizeof(pc->name), full);
                pc->expr = pending_e;
            }
        }
        if (parsing_struct_id >= 0) {
            /* enumerators of an enum nested in a struct are also
             * named Struct::enumerator */
            char qfull[768];
            snprintf(qfull, sizeof(qfull), "%s::%s",
                     P->structs[parsing_struct_id].name, name);
            const_add(P, qfull, next);
            if (pending_e) {
                if (P->npending_const == P->pending_const_cap) {
                    P->pending_const_cap = P->pending_const_cap ? P->pending_const_cap * 2 : 16;
                    P->pending_consts = realloc(P->pending_consts,
                        (size_t)P->pending_const_cap * sizeof(CppPendingConst));
                }
                CppPendingConst *pc = &P->pending_consts[P->npending_const++];
                cf_str_copy(pc->name, sizeof(pc->name), qfull);
                pc->expr = pending_e;
            }
        }
        if (!scoped_enum) {
            const_add(P, name, next);
            if (pending_e) {
                if (P->npending_const == P->pending_const_cap) {
                    P->pending_const_cap = P->pending_const_cap ? P->pending_const_cap * 2 : 16;
                    P->pending_consts = realloc(P->pending_consts,
                        (size_t)P->pending_const_cap * sizeof(CppPendingConst));
                }
                CppPendingConst *pc = &P->pending_consts[P->npending_const++];
                snprintf(pc->name, sizeof(pc->name), "%s", name);
                pc->expr = pending_e;
            }
        }
        if (P->parse_cur_ns > 0) {
            /* namespace-qualified enumerator names (std::memory_order_seq_cst,
             * std::errc::permission_denied, std::cv_status::timeout) */
            char nspath[256];
            cpp_ns_path(P, P->parse_cur_ns, nspath, sizeof(nspath), false);
            if (nspath[0]) {
                char nq[768];
                snprintf(nq, sizeof(nq), "%s::%s", nspath, name);
                const_add(P, nq, next);
                if (pending_e) {
                    if (P->npending_const == P->pending_const_cap) {
                        P->pending_const_cap = P->pending_const_cap ? P->pending_const_cap * 2 : 16;
                        P->pending_consts = realloc(P->pending_consts,
                            (size_t)P->pending_const_cap * sizeof(CppPendingConst));
                    }
                    CppPendingConst *pc = &P->pending_consts[P->npending_const++];
                    cf_str_copy(pc->name, sizeof(pc->name), nq);
                    pc->expr = pending_e;
                }
                if (tag && tag[0]) {
                    snprintf(nq, sizeof(nq), "%s::%s::%s", nspath, tag, name);
                    const_add(P, nq, next);
                }
            }
        }
        next++;
        if (!accept(TOP_COMMA)) break;
    }
    expect(TOP_RBRACE, "'}' after enumerators");
    return 0;
}

static CppStruct *struct_new(const char *name, bool is_union) {
    if (P->nstruct == P->struct_cap) {
        P->struct_cap = P->struct_cap ? P->struct_cap * 2 : 32;
        P->structs = realloc(P->structs, (size_t)P->struct_cap * sizeof(CppStruct));
    }
    CppStruct *s = &P->structs[P->nstruct++];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->is_union = is_union;
    s->ns_id = P->parse_cur_ns;
    s->dtor_fn = -1;
    s->dep_proto = -1;
    s->dep_tmpl_param = -1;

    s->parent_struct = -1;
    s->vtable_off = -1;
    s->vtable_gv = -1;
    s->tpl_template = -1;
    s->align = 1;
    s->ir_id = (int)g_cf.struct_count++;
    if (s->ir_id >= MAX_STRUCTS) cpp_die(0, "too many structs");
    StructDef *def = &g_cf.structs[s->ir_id];
    memset(def, 0, sizeof(*def));
    snprintf(def->name, sizeof(def->name), "%s", name);
    def->is_union = is_union;
    return s;
}

static uint32_t align_up(uint32_t v, uint32_t a) {
    return a <= 1 ? v : (v + a - 1) & ~(a - 1);
}

static void register_struct_ir(CppStruct *s) {
    s->size = align_up(s->size, s->align);
    StructDef *def = &g_cf.structs[s->ir_id];
    def->size = s->size;
    def->align = s->align;
    def->num_fields = (uint16_t)s->nfields;
    def->defined = 1;
    def->fields = calloc(s->nfields ? (size_t)s->nfields : 1, sizeof(StructField));
    for (int i = 0; i < s->nfields; i++) {
        StructField *f = &def->fields[i];
        CppField *cf = &s->fields[i];
        f->name = (CfStr){cpp_strdup_range(cf->name, strlen(cf->name)),
                          strlen(cf->name)};
        f->offset = cf->offset;
        f->alignment = cpp_type_align(&cf->type);
        f->type.base = cf->type.struct_id >= 0 && cf->type.ptr == 0 && cf->type.ndims == 0
                           ? (uint16_t)(TY_STRUCT_BASE + P->structs[cf->type.struct_id].ir_id)
                           : cf->type.base;
        f->type.ptr_depth = (uint16_t)(cf->type.ptr + (cf->type.ndims > 0 ? 1 : 0));
        f->type.is_array = cf->type.ndims > 0;
        f->type.array_len = cf->type.ndims > 0 ? (uint32_t)cf->type.dims[0] : 0;
    }
}

static void elem_key(const CppType *t, char *out, size_t cap) {
    out[0] = '\0';
    if (t->is_nullptr_t) { strncat(out, "Dn", cap - 1); return; }
    if (t->ptr > 0) {
        CppType inner = *t;
        inner.ptr--;
        char buf[200];
        elem_key(&inner, buf, sizeof(buf));
        snprintf(out, cap, "P%s", buf);
        return;
    }
    if (t->is_ref) strncat(out, "R", cap - 1);
    if (t->struct_id >= 0 && t->struct_id < P->nstruct) {
        snprintf(out + strlen(out), cap - strlen(out), "%s", P->structs[t->struct_id].name);
        return;
    }
    char code = '?';
    switch (t->base) {
    case TY_VOID: code = 'v'; break;
    case TY_BOOL: code = 'b'; break;
    case TY_I8: code = 'c'; break;
    case TY_U8: code = 'h'; break;
    case TY_I16: code = 's'; break;
    case TY_U16: code = 't'; break;
    case TY_I32: code = 'i'; break;
    case TY_U32: code = 'j'; break;
    case TY_I64: code = 'l'; break;
    case TY_U64: code = 'm'; break;
    case TY_F32: code = 'f'; break;
    case TY_F64: code = 'd'; break;
    default: break;
    }
    char tmp[2] = {code, '\0'};
    strncat(out, tmp, cap - strlen(out) - 1);
}

static int make_reviter_struct(CppType elem);
static int make_vector_struct(CppType elem);
static CppGlobal *global_register(void);
static int make_bitset_struct(CppType words_field_type, int64_t n, CppExpr *size_expr);
static bool apply_seq_suffix(CppType base, const char *suffix, CppType *out);

int cpp_make_vector_struct_for(CppType elem) { return make_vector_struct(elem); }
int cpp_make_reviter_struct_for(CppType elem) { return make_reviter_struct(elem); }


int cpp_find_class_template(const char *qname) {
    const char *last = qname;
    for (const char *q = qname; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    int want_ns = -2;
    if (last != qname) {
        char prefix[192];
        size_t plen = (size_t)(last - qname) - 2;
        if (plen >= sizeof(prefix)) plen = sizeof(prefix) - 1;
        memcpy(prefix, qname, plen);
        prefix[plen] = '\0';
        want_ns = cpp_ns_resolve(P, prefix, P->parse_cur_ns);
    }
    CfStr plain = cf_str(last, strcspn(last, "<"));
    /* unqualified lookup prefers the current namespace over templates
     * with the same name declared in other namespaces */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < P->ntemplate; i++) {
            CppTemplate *t = &P->templates[i];
            if (!t->is_class || !cf_str_eq(cf_str_cstr(t->name), plain)) continue;
            if (want_ns >= 0) {
                if (t->ns_id == want_ns) return i;
                continue;
            }
            if (pass == 0 && t->ns_id != P->parse_cur_ns) continue;
            return i;
        }
    }
    return -1;
}

int cpp_find_function_template(const char *plain_name) {
    for (int i = 0; i < P->ntemplate; i++) {
        CppTemplate *t = &P->templates[i];
        if (!t->is_class && !strcmp(t->name, plain_name)) return i;
    }
    return -1;
}

/* builtin std::valarray<T>: same storage layout as vector */
static int make_valarray_struct(CppType elem) {
    char key[256];
    elem_key(&elem, key, sizeof(key));
    char name[320];
    snprintf(name, sizeof(name), "__cf_valarray_%s", key);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_vector = true;
    s->is_valarray = true;
    s->vec_elem = elem;
    struct { const char *n; CppType t; } fields[3];
    CppType data_t = elem;
    data_t.is_ref = 0;
    data_t.ptr++;
    data_t.ndims = 0;
    fields[0].n = "data"; fields[0].t = data_t;
    fields[1].n = "size"; fields[1].t = cpp_type_scalar(TY_U64);
    fields[2].n = "capacity"; fields[2].t = cpp_type_scalar(TY_U64);
    s->nfields = 3;
    s->align = 8;
    for (int i = 0; i < 3; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 24;
    register_struct_ir(s);
    (void)make_reviter_struct(elem);
    return id;
}

static CppType parse_valarray_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'valarray'");
    CppType elem = parse_tpl_component_type(line);
    if (elem.base == 0xFFFE)
        cpp_die(line, "valarray of this element type is not supported yet");
    if (!accept_gt()) cpp_die(line, "expected '>' after valarray element type");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_valarray_struct(elem);
    t.template_param = -1;
    return t;
}

static int make_vector_struct(CppType elem) {
    char key[256];
    elem_key(&elem, key, sizeof(key));
    char name[320];
    snprintf(name, sizeof(name), "__cf_vector_%s", key);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_vector = true;
    s->vec_elem = elem;
    /* fields: data (T*), size, capacity -- 8-byte slots */
    struct { const char *n; CppType t; } fields[3];
    CppType data_t = elem;
    data_t.is_ref = 0;
    data_t.ptr++;
    data_t.ndims = 0;
    fields[0].n = "data"; fields[0].t = data_t;
    fields[1].n = "size"; fields[1].t = cpp_type_scalar(TY_U64);
    fields[2].n = "capacity"; fields[2].t = cpp_type_scalar(TY_U64);
    s->nfields = 3;
    s->align = 8;
    for (int i = 0; i < 3; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 24;
    register_struct_ir(s);
    (void)make_reviter_struct(elem);
    return id;
}

static bool accept_gt(void) {
    if (pending_gt > 0) {
        pending_gt--;
        return true;
    }
    if (cur()->kind == TOP_GT) { advance(); return true; }
    if (cur()->kind == TOP_RSHIFT) {
        if (pending_gt == 0) pending_gt_pos = tok_pos;
        pending_gt++;
        advance();
        return true;
    }
    return false;
}

/* Parse `<Elem>` after a consumed `vector` name, plus an optional
 * `::iterator`/`::size_type`/... suffix. Returns the resulting type. */
static int make_reviter_struct(CppType elem);

static CppType parse_reviter_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after reverse_iterator");
    CppType elem = parse_tpl_component_type(line);
    if (elem.ptr > 0) elem.ptr--;
    if (!accept_gt()) cpp_die(line, "expected '>' after reverse_iterator element type");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_reviter_struct(elem);
    t.template_param = -1;
    return t;
}

static CppType parse_vector_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'vector'");
    CppType elem = parse_tpl_component_type(line);
    if (accept(TOP_LAND)) { elem.is_ref = 1; elem.ref_kind = 2; } else if (accept(TOP_AMP)) { elem.is_ref = 1; elem.ref_kind = 1; }
    if (elem.base == 0xFFFE)
        cpp_die(line, "vector of this element type is not supported yet");
    if (cur()->kind == TOP_COMMA)
        cpp_die(line, "vector allocator arguments are not supported yet");
    if (!accept_gt()) cpp_die(line, "expected '>' after vector element type");
    /* nested-type suffixes */
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        char suffix[128];
        cf_str_copy(suffix, sizeof(suffix), tok_at(1)->text);
        if (!strcmp(suffix, "iterator") || !strcmp(suffix, "const_iterator")) {
            advance();
            advance();
            CppType it = elem;
            it.is_ref = 0;
            it.ptr++;
            it.ndims = 0;
            return it;
        }
        if (!strcmp(suffix, "reverse_iterator") || !strcmp(suffix, "const_reverse_iterator")) {
            advance();
            advance();
            CppType it = cpp_type_scalar(TY_VOID);
            it.struct_id = make_reviter_struct(elem);
            return it;
        }
        if (!strcmp(suffix, "size_type") || !strcmp(suffix, "difference_type")) {
            advance();
            advance();
            return cpp_type_scalar(TY_U64);
        }
        if (!strcmp(suffix, "value_type")) {
            advance();
            advance();
            return elem;
        }
        if (!strcmp(suffix, "reference")) {
            advance();
            advance();
            CppType r = elem;
            r.is_ref = 1; r.ref_kind = 1;
            return r;
        }
        if (!strcmp(suffix, "pointer")) {
            advance();
            advance();
            CppType p = elem;
            p.ptr++;
            return p;
        }
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_vector_struct(elem);
    return t;
}


/* ---- builtin std::list/set/map/pair synthetic types ---- */
static int make_seq_struct(CppType elem, const char *prefix, int kind) {
    /* kind: 0 list, 1 set, 2 map */
    char key[256];
    elem_key(&elem, key, sizeof(key));
    char name[320];
    snprintf(name, sizeof(name), "__cf_%s_%s", prefix, key);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    if (kind == 0) s->is_list = true;
    else if (kind == 1 || kind == 9 || kind == 11 || kind == 14) s->is_set = true;
    else if (kind == 3) s->is_forward_list = true;
    else if (kind == 4) s->is_initializer_list = true;
    else if (kind == 5) s->is_deque = true;
    else if (kind == 6) s->is_queue = true;
    else if (kind == 7) s->is_stack = true;
    else if (kind == 8) s->is_priority_queue = true;
    else s->is_map = true;
    if (kind == 9 || kind == 10 || kind == 13 || kind == 14) s->is_unordered = true;
    if (kind == 11 || kind == 12 || kind == 13 || kind == 14) s->is_multi = true;
    s->vec_elem = elem;
    /* same storage layout as vector: data/size/capacity slots */
    struct { const char *n; CppType t; } fields[3];
    CppType data_t = elem;
    data_t.is_ref = 0;
    data_t.ptr++;
    data_t.ndims = 0;
    fields[0].n = "data"; fields[0].t = data_t;
    fields[1].n = "size"; fields[1].t = cpp_type_scalar(TY_U64);
    fields[2].n = "capacity"; fields[2].t = cpp_type_scalar(TY_U64);
    s->nfields = 3;
    s->align = 8;
    for (int i = 0; i < 3; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 24;
    register_struct_ir(s);
    return id;
}

/* builtin codecvt / wstring_convert identity makers */
static int make_codecvt_struct(const char *dname, CppType elem) {
    char k1[128], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_%s_%s", dname, k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->nfields = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}

static int make_wconv_struct(const char *dname, CppType cvt) {
    char k1[128], name[320];
    elem_key(&cvt, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_%s_%s", dname, k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_wconv = true;
    s->vec_elem = cvt;
    s->nfields = 2;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "_M_count");
    f0->type = cpp_type_scalar(TY_U64);
    f0->size = 8;
    f0->offset = 0;
    CppField *f1 = &s->fields[1];
    memset(f1, 0, sizeof(*f1));
    snprintf(f1->name, sizeof(f1->name), "%s", "_M_cv");
    f1->type = cpp_type_scalar(TY_VOID);
    f1->type.ptr = 1;
    f1->size = 8;
    f1->offset = 8;
    s->align = 8;
    s->size = 16;
    char qn[384];
    snprintf(qn, sizeof(qn), "%s::byte_string", name);
    typedef_add(qn, cpp_type_scalar(TY_VOID));
    {
        CppType st2 = cpp_type_scalar(TY_VOID);
        st2.struct_id = cpp_make_string_struct_for();
        st2.template_param = -1;
        typedef_add(qn, st2);
        char qw[384];
        snprintf(qw, sizeof(qw), "%s::wide_string", name);
        typedef_add(qw, st2);
    }
    register_struct_ir(s);
    return id;
}

/* builtin std::shared_ptr/unique_ptr/weak_ptr: {T* ptr; ctrl/count} */
static int make_smart_ptr_struct_dl(const char *kind, CppType elem, const CppType *deleter);
static int make_smart_ptr_struct(const char *kind, CppType elem) {
    return make_smart_ptr_struct_dl(kind, elem, NULL);
}
static int make_smart_ptr_struct_dl(const char *kind, CppType elem, const CppType *deleter) {
    bool has_dl = deleter && deleter->struct_id >= 0;
    char k1[256], name[sizeof(P->structs[0].name)];
    int len;
    elem_key(&elem, k1, sizeof(k1));
    if (has_dl) {
        char k2[256];
        elem_key(deleter, k2, sizeof(k2));
        len = snprintf(name, sizeof(name), "__cf_%s_%s_d%s", kind, k1, k2);
    } else {
        len = snprintf(name, sizeof(name), "__cf_%s_%s", kind, k1);
    }
    if (len < 0 || (size_t)len >= sizeof(name)) cpp_die(0, "smart pointer type name too long");
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    if (!strcmp(kind, "shared_ptr")) s->is_shared_ptr = true;
    else if (!strcmp(kind, "unique_ptr")) s->is_unique_ptr = true;
    else s->is_weak_ptr = true;
    s->vec_elem = elem;
    CppType ptr_t = elem;
    ptr_t.is_ref = 0;
    ptr_t.ref_kind = 0;
    ptr_t.ndims = 0;
    ptr_t.ptr = 1;
    s->nfields = 2;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "_M_ptr");
    f0->type = ptr_t;
    f0->size = 8;
    f0->offset = 0;
    CppField *f1 = &s->fields[1];
    memset(f1, 0, sizeof(*f1));
    snprintf(f1->name, sizeof(f1->name), "%s", s->is_unique_ptr ? "_M_count" : "_M_ctrl");
    f1->type = s->is_unique_ptr ? cpp_type_scalar(TY_U64) : ptr_t;
    f1->size = 8;
    f1->offset = 8;
    s->align = 8;
    s->size = 16;
    if (has_dl) {
        s->sp_has_deleter = true;
        s->sp_deleter = *deleter;
        s->nfields = 3;
        CppField *f2 = &s->fields[2];
        memset(f2, 0, sizeof(*f2));
        snprintf(f2->name, sizeof(f2->name), "%s", "_M_deleter");
        f2->type = *deleter;
        f2->size = cpp_type_size(deleter);
        f2->offset = 16;
        s->size = 16 + (f2->size ? f2->size : 8);
        s->size = (s->size + 7) & ~7u;
    }
    register_struct_ir(s);
    return id;
}

int cpp_make_smart_ptr_for(const char *kind, CppType elem) {
    return make_smart_ptr_struct(kind, elem);
}

/* extended elem key handling template params and fn-sig types */
static void sig_elem_key(const CppType *t, char *out, size_t cap) {
    out[0] = '\0';
    if (t->template_param >= 0) {
        snprintf(out, cap, "T%d", (int)t->template_param);
        return;
    }
    if (t->fn_sig > 0 && t->fn_sig <= P->nfn_sig) {
        CppFnSig *sg = &P->fn_sigs[t->fn_sig - 1];
        strncat(out, "F", cap - strlen(out) - 1);
        char b1[200];
        sig_elem_key(&sg->ret, b1, sizeof(b1));
        strncat(out, b1, cap - strlen(out) - 1);
        for (int i = 0; i < sg->nparams; i++) {
            sig_elem_key(&sg->params[i], b1, sizeof(b1));
            strncat(out, b1, cap - strlen(out) - 1);
        }
        if (sg->variadic) strncat(out, "z", cap - strlen(out) - 1);
        strncat(out, "E", cap - strlen(out) - 1);
        return;
    }
    if (t->ptr > 0) {
        CppType inner = *t;
        inner.ptr--;
        char b1[200];
        sig_elem_key(&inner, b1, sizeof(b1));
        snprintf(out, cap, "P%s", b1);
        return;
    }
    if (t->is_ref) strncat(out, "R", cap - 1);
    if (t->is_const) strncat(out, "K", cap - 1);
    if (t->struct_id >= 0 && t->struct_id < P->nstruct) {
        /* instantiation names carry their arguments, keeping same-named
         * nested types of different enclosures distinct enough here */
        snprintf(out + strlen(out), cap - strlen(out), "%s", P->structs[t->struct_id].name);
        return;
    }
    if (t->dt_expr) { strncat(out, "D", cap - 1); return; }
    char code = '?';
    switch (t->base) {
    case TY_VOID: code = 'v'; break;
    case TY_BOOL: code = 'b'; break;
    case TY_I8: code = 'c'; break;
    case TY_U8: code = 'h'; break;
    case TY_I16: code = 's'; break;
    case TY_U16: code = 't'; break;
    case TY_I32: code = 'i'; break;
    case TY_U32: code = 'j'; break;
    case TY_I64: code = 'l'; break;
    case TY_U64: code = 'm'; break;
    case TY_F32: code = 'f'; break;
    case TY_F64: code = 'd'; break;
    default: break;
    }
    char tmp[2] = {code, '\0'};
    strncat(out, tmp, cap - strlen(out) - 1);
}

static bool fn_sigs_equal_parse(int a, int b) {
    if (a == b) return true;
    if (a <= 0 || b <= 0 || a > P->nfn_sig || b > P->nfn_sig) return false;
    CppFnSig *sa = &P->fn_sigs[a - 1], *sb = &P->fn_sigs[b - 1];
    if (sa->nparams != sb->nparams || sa->variadic != sb->variadic ||
        sa->is_noexcept != sb->is_noexcept) return false;
    char ka[512], kb[512];
    sig_elem_key(&sa->ret, ka, sizeof(ka));
    sig_elem_key(&sb->ret, kb, sizeof(kb));
    if (strcmp(ka, kb)) return false;
    for (int i = 0; i < sa->nparams; i++) {
        sig_elem_key(&sa->params[i], ka, sizeof(ka));
        sig_elem_key(&sb->params[i], kb, sizeof(kb));
        if (strcmp(ka, kb)) return false;
    }
    return true;
}

static int make_function_struct_for(int fn_sig_id, bool packaged) {
    for (int i = 0; i < P->nstruct; i++) {
        CppStruct *e = &P->structs[i];
        if (packaged ? !e->is_packaged_task : !e->is_function_builtin) continue;
        if (fn_sigs_equal_parse(e->builtin_fn_sig, fn_sig_id)) return i;
    }
    /* packaged_task embeds the matching std::function maker */
    int fn_sid = packaged ? make_function_struct_for(fn_sig_id, false) : -1;
    char name[256];
    snprintf(name, sizeof(name), packaged ? "__cf_packaged_task_%d" : "__cf_function_%d", fn_sig_id);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    if (packaged) s->is_packaged_task = true;
    else s->is_function_builtin = true;
    s->builtin_fn_sig = fn_sig_id;
    CppType vp = cpp_type_scalar(TY_VOID);
    vp.ptr = 1;
    vp.template_param = -1;
    CppType i64t = cpp_type_scalar(TY_I64);
    i64t.template_param = -1;
    if (!packaged) {
        static const char *fnames[6] = {"_M_data", "_M_invoker", "_M_kind",
                                        "_M_size", "_M_target", "_M_tag"};
        s->nfields = 6;
        for (int i = 0; i < 6; i++) {
            CppField *f = &s->fields[i];
            memset(f, 0, sizeof(*f));
            snprintf(f->name, sizeof(f->name), "%s", fnames[i]);
            f->type = (i == 2 || i == 3 || i == 5) ? i64t : vp;
            f->size = 8;
            f->offset = (uint32_t)i * 8;
        }
        s->align = 8;
        s->size = 48;
    } else {
        CppFnSig *sg = &P->fn_sigs[fn_sig_id - 1];
        CppType fnt = cpp_type_scalar(TY_VOID);
        fnt.struct_id = fn_sid;
        fnt.template_param = -1;
        CppField *f0 = &s->fields[0];
        memset(f0, 0, sizeof(*f0));
        snprintf(f0->name, sizeof(f0->name), "%s", "_M_fn");
        f0->type = fnt;
        f0->size = 48;
        f0->offset = 0;
        CppType prt = vp;
        int ptmpl = cpp_find_class_template("std::promise");
        if (ptmpl >= 0) {
            CppType pa[1] = {sg->ret};
            int64_t pv0 = 0;
            int psid = cpp_instantiate_class_template(ptmpl, pa, &pv0, 1);
            if (psid >= 0) {
                prt = cpp_type_scalar(TY_VOID);
                prt.struct_id = psid;
                prt.template_param = -1;
            }
        }
        CppField *f1 = &s->fields[1];
        memset(f1, 0, sizeof(*f1));
        snprintf(f1->name, sizeof(f1->name), "%s", "_M_promise");
        f1->type = prt;
        f1->size = cpp_type_size(&prt);
        f1->offset = 48;
        s->nfields = 2;
        s->align = 8;
        s->size = 48 + f1->size;
    }
    register_struct_ir(s);
    return id;
}

int cpp_make_function_struct_for(int fn_sig_id, bool packaged) {
    return make_function_struct_for(fn_sig_id, packaged);
}

static int make_refwrap_struct(CppType elem) {
    char k1[256], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_refwrap_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_refwrap = true;
    s->vec_elem = elem;
    CppType pt = elem;
    pt.is_ref = 0;
    pt.ref_kind = 0;
    pt.ndims = 0;
    pt.ptr = elem.fn_sig > 0 ? 1 : pt.ptr + 1;
    if (elem.fn_sig > 0) pt.ptr = 1;
    s->nfields = 1;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "_M_ptr");
    f0->type = pt;
    f0->size = 8;
    f0->offset = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}

int cpp_make_refwrap_struct_for(CppType elem) {
    return make_refwrap_struct(elem);
}

/* insert-iterator adaptors: kind 1 back, 2 front, 3 insert (container +
 * iterator), 4 istream, 5 ostream. vec_elem: container type (1-3) or
 * element type (4-5). */
static int make_insert_iter_struct(int kind, CppType main_type, CppType iter_type) {
    char k1[200], k2[200], name[512];
    elem_key(&main_type, k1, sizeof(k1));
    elem_key(&iter_type, k2, sizeof(k2));
    snprintf(name, sizeof(name), "__cf_insertiter_%d_%s_%s", kind, k1, k2);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_insert_iter = true;
    s->aux_int = kind;
    s->vec_elem = main_type;
    CppType vp = cpp_type_scalar(TY_VOID);
    vp.ptr = 1;
    vp.template_param = -1;
    s->align = 8;
    s->size = 0;
    s->nfields = 0;
    {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_cont");
        f->type = vp;
        f->size = 8;
        f->offset = 0;
        s->size = 8;
    }
    if (kind == 3) {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "position");
        f->type = iter_type;
        f->size = cpp_type_size(&iter_type);
        if (f->size == 0) f->size = 8;
        uint32_t al = cpp_type_align(&iter_type);
        if (al == 0) al = 1;
        s->size = (s->size + al - 1) & ~(al - 1);
        f->offset = s->size;
        s->size += f->size;
        if (al > s->align) s->align = al;
    } else if (kind == 4) {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_value");
        CppType vt = main_type;
        vt.is_ref = 0;
        vt.ref_kind = 0;
        f->type = vt;
        f->size = cpp_type_size(&vt);
        if (f->size == 0) f->size = 8;
        uint32_t al = cpp_type_align(&vt);
        if (al == 0) al = 1;
        s->size = (s->size + al - 1) & ~(al - 1);
        f->offset = s->size;
        s->size += f->size;
        if (al > s->align) s->align = al;
        CppField *f2 = &s->fields[s->nfields++];
        memset(f2, 0, sizeof(*f2));
        snprintf(f2->name, sizeof(f2->name), "%s", "_M_eof");
        f2->type = cpp_type_scalar(TY_I64);
        f2->size = 8;
        s->size = (s->size + 7) & ~7u;
        f2->offset = s->size;
        s->size += 8;
    } else if (kind == 5) {
        CppField *f = &s->fields[s->nfields++];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_delim");
        f->type = vp;
        f->size = 8;
        s->size = (s->size + 7) & ~7u;
        f->offset = s->size;
        s->size += 8;
    }
    s->size = (s->size + s->align - 1) & ~(s->align - 1);
    register_struct_ir(s);
    return id;
}

int cpp_make_insert_iter_struct_for(int kind, CppType main_type, CppType iter_type) {
    return make_insert_iter_struct(kind, main_type, iter_type);
}

static int insert_iter_kind_of(const char *w) {
    if (!strcmp(w, "back_insert_iterator")) return 1;
    if (!strcmp(w, "front_insert_iterator")) return 2;
    if (!strcmp(w, "insert_iterator")) return 3;
    if (!strcmp(w, "istream_iterator")) return 4;
    if (!strcmp(w, "ostream_iterator")) return 5;
    return 0;
}

static CppType parse_insert_iter_type(const char *w) {
    int kind = insert_iter_kind_of(w);
    int ln = cur()->line;
    expect(TOP_LT, "'<' after iterator adaptor name");
    CppType main_t = parse_tpl_component_type(ln);
    CppType iter_t = cpp_type_scalar(TY_VOID);
    iter_t.template_param = -1;
    if (kind == 3) {
        if (!accept(TOP_COMMA)) cpp_die(ln, "insert_iterator requires container and iterator types");
        iter_t = parse_tpl_component_type(ln);
    }
    while (accept(TOP_COMMA)) (void)parse_tpl_component_type(ln);
    if (!accept_gt()) cpp_die(ln, "expected '>' after iterator adaptor arguments");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_insert_iter_struct(kind, main_t, iter_t);
    t.template_param = -1;
    return t;
}

static CppType parse_refwrap_type(void) {
    int ln = cur()->line;
    expect(TOP_LT, "'<' after reference_wrapper");
    CppType elem = parse_tpl_component_type(ln);
    if (cur()->kind == TOP_LPAREN && tok_at(1)->kind == TOP_STAR) {
        advance();
        advance();
        if (cur()->kind == TOP_IDENT) advance();
        expect(TOP_RPAREN, "')' in reference_wrapper function pointer type");
        if (cur()->kind == TOP_LPAREN) {
            CppParam ps9[CPP_MAX_PARAMS];
            int np9 = 0;
            bool var9 = false;
            parse_params(ps9, &np9, &var9);
            int fs9 = register_fn_sig(ps9, np9, var9);
            apply_fn_sig_ret(fs9, elem, 0, 0);
            elem.fn_sig = fs9;
            elem.ptr = 1;
            elem.base = TY_VOID;
            elem.struct_id = -1;
        }
    } else if (cur()->kind == TOP_LPAREN) {
        CppParam ps9[CPP_MAX_PARAMS];
        int np9 = 0;
        bool var9 = false;
        parse_params(ps9, &np9, &var9);
        int fs9 = register_fn_sig(ps9, np9, var9);
        apply_fn_sig_ret(fs9, elem, 0, 0);
        elem.fn_sig = fs9;
        elem.base = TY_VOID;
        elem.struct_id = -1;
    }
    if (!accept_gt()) cpp_die(ln, "expected '>' after reference_wrapper argument");
    elem.is_ref = 0;
    elem.ref_kind = 0;
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_refwrap_struct(elem);
    t.template_param = -1;
    return t;
}



static CppType parse_smart_ptr_type(const char *kind) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after smart pointer name");
    tpl_arg_depth++;
    CppType elem = parse_tpl_component_type(line);
    while (cur()->kind == TOP_LBRACK) {
        advance();
        CppExpr *se = NULL;
        int64_t dv = -1;
        if (cur()->kind != TOP_RBRACK) se = parse_assign_expr();
        if (se && eval_const(se, &dv)) { /* sized array elem */ }
        expect(TOP_RBRACK, "']' in smart pointer element type");
        if (elem.ndims < CPP_MAX_DIMS) elem.dims[elem.ndims++] = (int32_t)dv;
    }
    CppType deleter9;
    memset(&deleter9, 0, sizeof(deleter9));
    deleter9 = cpp_type_scalar(TY_VOID);
    bool have_dl9 = false;
    if (cur()->kind == TOP_COMMA) {
        advance();
        deleter9 = parse_tpl_component_type(line);
        have_dl9 = true;
    }
    while (accept(TOP_COMMA)) (void)parse_tpl_component_type(line);
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after smart pointer element type");
    CppType t = cpp_type_scalar(TY_VOID);
    if (!strcmp(kind, "unique_ptr") && have_dl9 && deleter9.struct_id >= 0 &&
        !(deleter9.struct_id >= 0 && P->structs[deleter9.struct_id].is_tpl_prototype)) {
        /* a concrete deleter type (not default_delete<Elem> spelled out by
         * the user but still stored: keep it only when it is not the
         * library default_delete template instantiation) */
        const char *dln9 = P->structs[deleter9.struct_id].name;
        if (strncmp(dln9, "default_delete", 14)) have_dl9 = true;
        else have_dl9 = false;
    } else if (!strcmp(kind, "unique_ptr") && have_dl9 &&
               deleter9.struct_id >= 0 &&
               P->structs[deleter9.struct_id].is_tpl_prototype) {
        /* default_delete<Elem> instantiation: treat as no deleter */
        have_dl9 = false;
    } else {
        have_dl9 = false;
    }
    t.struct_id = make_smart_ptr_struct_dl(kind, elem, have_dl9 ? &deleter9 : NULL);
    t.template_param = -1;
    return t;
}


/* builtin std::regex / match_results / regex_constants */
static int make_regex_struct(void) {
    int existing = cpp_struct_find(P, "__cf_regex");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_regex", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_regex = true;
    s->nfields = 4;
    struct { const char *n; CppType t; uint32_t off; } fields[4];
    CppType str_t = cpp_type_scalar(TY_VOID);
    str_t.struct_id = cpp_make_string_struct_for();
    str_t.template_param = -1;
    fields[0].n = "_M_pat"; fields[0].t = str_t; fields[0].off = 0;
    fields[1].n = "_M_flags"; fields[1].t = cpp_type_scalar(TY_I64); fields[1].off = 24;
    fields[2].n = "_M_marks"; fields[2].t = cpp_type_scalar(TY_I64); fields[2].off = 32;
    fields[3].n = "_M_buf"; fields[3].t = cpp_type_scalar(TY_VOID); fields[3].off = 40;
    fields[3].t.ptr = 1;
    for (int i = 0; i < 4; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        if (i == 0) f->size = 24;
        f->offset = fields[i].off;
    }
    s->align = 8;
    s->size = 48;
    register_struct_ir(s);
    /* nested types */
    typedef_add("__cf_regex::flag_type", cpp_type_scalar(TY_U64));
    typedef_add("__cf_regex::value_type", cpp_type_scalar(TY_I8));
    typedef_add("__cf_regex::difference_type", cpp_type_scalar(TY_I64));
    typedef_add("__cf_regex::size_type", cpp_type_scalar(TY_U64));
    /* nested flag enumerators as typedefs to int via consts are handled
     * in the expression parser (std::regex::ECMAScript etc.) */
    return id;
}

/* match_results index iterator: {match_results *base; size_t idx} */
static int make_match_iter_struct(CppType iter) {
    char k1[128], name[320];
    elem_key(&iter, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_match_iter_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_match_iter = true;
    s->vec_elem = iter;
    s->nfields = 2;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "_M_base");
    f0->type = cpp_type_scalar(TY_VOID);
    f0->type.ptr = 1;
    f0->size = 8;
    f0->offset = 0;
    CppField *f1 = &s->fields[1];
    memset(f1, 0, sizeof(*f1));
    snprintf(f1->name, sizeof(f1->name), "%s", "_M_idx");
    f1->type = cpp_type_scalar(TY_U64);
    f1->size = 8;
    f1->offset = 8;
    s->align = 8;
    s->size = 16;
    register_struct_ir(s);
    return id;
}

int cpp_make_match_iter_for(CppType iter) { return make_match_iter_struct(iter); }

static int make_match_results_struct(CppType iter) {
    char k1[128], name[320];
    elem_key(&iter, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_match_results_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_match_results = true;
    s->vec_elem = iter;
    s->nfields = 4;
    CppType str_t = cpp_type_scalar(TY_VOID);
    str_t.struct_id = cpp_make_string_struct_for();
    str_t.template_param = -1;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "_M_str");
    f0->type = str_t;
    f0->size = 24;
    f0->offset = 0;
    CppField *f1 = &s->fields[1];
    memset(f1, 0, sizeof(*f1));
    snprintf(f1->name, sizeof(f1->name), "%s", "_M_count");
    f1->type = cpp_type_scalar(TY_U64);
    f1->size = 8;
    f1->offset = 24;
    for (int k = 0; k < 2; k++) {
        CppField *f = &s->fields[2 + k];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", k ? "_M_eo" : "_M_so");
        CppType at = cpp_type_scalar(TY_I64);
        at.ndims = 1;
        at.dims[0] = 16;
        f->type = at;
        f->size = 128;
        f->offset = 32 + (uint32_t)k * 128;
    }
    s->align = 8;
    s->size = 288;
    register_struct_ir(s);
    /* nested typedefs */
    {
        CppType val = iter;
        val.ptr = 0;
        val.is_ref = 0;
        val.ref_kind = 0;
        val.ndims = 0;
        CppType val_nc = val;
        val_nc.is_const = 0;
        char qn[384], qn2[384];
        snprintf(qn, sizeof(qn), "%s::value_type", name);
        typedef_add(qn, val_nc);
        CppType ref_t = iter;
        ref_t.ptr = 0;
        ref_t.is_ref = 1;
        ref_t.ref_kind = 1;
        ref_t.ndims = 0;
        snprintf(qn2, sizeof(qn2), "%s::reference", name);
        typedef_add(qn2, ref_t);
        CppType cref_t = ref_t;
        cref_t.is_const = iter.is_const;
        snprintf(qn2, sizeof(qn2), "%s::const_reference", name);
        typedef_add(qn2, cref_t);
        typedef_add(qn, val_nc);
        {
            CppType mit = cpp_type_scalar(TY_VOID);
            mit.struct_id = make_match_iter_struct(iter);
            mit.template_param = -1;
            char qn3[384];
            snprintf(qn3, sizeof(qn3), "%s::iterator", name);
            typedef_add(qn3, mit);
            snprintf(qn3, sizeof(qn3), "%s::const_iterator", name);
            typedef_add(qn3, mit);
        }
    }
    return id;
}

static int make_syntax_option_struct(void) {
    int existing = cpp_struct_find(P, "__cf_syntax_option_type");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_syntax_option_type", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_enum_type = true;
    s->nfields = 0;
    s->align = 4;
    s->size = 4;
    register_struct_ir(s);
    return id;
}

static CppType parse_tuple_element(bool alias_t) {
    int line = cur()->line;
    /* cursor at '<' */
    expect(TOP_LT, "'<' after tuple_element");
    tpl_arg_depth++;
    CppExpr *ne = parse_assign_expr();
    int64_t nv = 0;
    bool dep = false;
    if (!eval_const(ne, &nv)) dep = true;
    (void)ne;
    expect(TOP_COMMA, "',' in tuple_element");
    CppType targ = parse_tpl_component_type(line);
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after tuple_element arguments");
    CppType field_t = cpp_type_scalar(TY_VOID);
    bool have_field = false;
    if (targ.struct_id >= 0 && nv >= 0 && nv < 16) {
        CppStruct *ts3 = &P->structs[targ.struct_id];
        int64_t cnt = ts3->is_pair ? 2 : ts3->is_tuple ? ts3->nfields : -1;
        if (cnt > nv) { field_t = ts3->fields[nv].type; have_field = true; }
        if (targ.ndims > 0 && nv == 0) {
            field_t = targ;
            field_t.ndims--;
            for (int di = 0; di < field_t.ndims; di++) field_t.dims[di] = targ.dims[di + 1];
            have_field = true;
        }
    }
    if (alias_t) {
        if (!have_field && !dep) cpp_die(line, "tuple_element index out of range");
        return field_t;
    }
    char k1[128], name[512];
    elem_key(&targ, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_tuple_element_%lld_%s", (long long)nv, k1);
    int sid = make_named_type_struct(name, "type", field_t);
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
        !strcmp(tok_at(1)->text, "type")) {
        advance();
        advance();
        return field_t;
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = sid;
    t.template_param = -1;
    return t;
}

/* builtin std::tuple_size<T> and std::chrono durations */
static int make_chrono_struct(const char *dname) {
    char name[320];
    snprintf(name, sizeof(name), "__cf_chrono_%s", dname);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->nfields = 1;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "rep");
    f->type = cpp_type_scalar(TY_I64);
    f->size = 8;
    f->offset = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}

int cpp_make_regex_struct_for(void) { return make_regex_struct(); }
int cpp_make_match_results_for(CppType iter) { return make_match_results_struct(iter); }

/* std::sub_match<Iter>: {first, second, matched, position} */
static int make_sub_match_struct(CppType iter) {
    char k1[128], name[320];
    elem_key(&iter, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_sub_match_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_sub_match = true;
    CppType vt = iter;
    vt.is_ref = 0;
    vt.ref_kind = 0;
    if (vt.ptr > 0) vt.ptr = 0;
    else if (vt.ndims > 0) { vt.ndims = 0; vt.dims[0] = 0; }
    else if (vt.struct_id >= 0 && P->structs[vt.struct_id].is_reviter)
        vt = P->structs[vt.struct_id].vec_elem;
    vt.is_const = 0;
    s->vec_elem = vt;
    s->nfields = 4;
    struct { const char *n; CppType t; uint32_t off; uint32_t sz; } fields[4];
    fields[0].n = "first"; fields[0].t = iter; fields[0].off = 0; fields[0].sz = 8;
    fields[1].n = "second"; fields[1].t = iter; fields[1].off = 8; fields[1].sz = 8;
    fields[2].n = "matched"; fields[2].t = cpp_type_scalar(TY_BOOL); fields[2].off = 16; fields[2].sz = 8;
    fields[3].n = "position"; fields[3].t = cpp_type_scalar(TY_U64); fields[3].off = 24; fields[3].sz = 8;
    for (int i = 0; i < 4; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = fields[i].sz;
        f->offset = fields[i].off;
    }
    s->align = 8;
    s->size = 32;
    register_struct_ir(s);
    {
        char qn[384], qn2[384];
        snprintf(qn, sizeof(qn), "%s::iterator", name);
        typedef_add(qn, iter);
        snprintf(qn2, sizeof(qn2), "%s::value_type", name);
        typedef_add(qn2, vt);
        CppType st9 = cpp_type_scalar(TY_VOID);
        st9.struct_id = cpp_make_string_struct_for();
        st9.template_param = -1;
        snprintf(qn2, sizeof(qn2), "%s::string_type", name);
        typedef_add(qn2, st9);
        snprintf(qn2, sizeof(qn2), "%s::difference_type", name);
        typedef_add(qn2, cpp_type_scalar(TY_I64));
    }
    return id;
}

int cpp_make_sub_match_for(CppType iter) { return make_sub_match_struct(iter); }

/* ---- conditional/common type and integer_sequence makers ---- */
static CppType decay_type_simple(CppType t) {
    t.is_ref = 0;
    t.ref_kind = 0;
    if (t.ndims > 0) { t.ndims = 0; t.ptr++; }
    if (t.fn_sig) t.ptr = 1;
    return t;
}

static int arith_rank(const CppType *t) {
    switch (t->base) {
    case TY_BOOL: return 0;
    case TY_I8: case TY_U8: return 1;
    case TY_I16: case TY_U16: return 2;
    case TY_I32: case TY_U32: return 3;
    case TY_I64: case TY_U64: return 4;
    default: return -1;
    }
}

static bool is_unsigned_t(const CppType *t) {
    return t->base == TY_U8 || t->base == TY_U16 || t->base == TY_U32 || t->base == TY_U64;
}

static CppType conditional_type(CppType a, CppType b) {
    a = decay_type_simple(a);
    b = decay_type_simple(b);
    bool af = a.base == TY_F32 || a.base == TY_F64;
    bool bf = b.base == TY_F32 || b.base == TY_F64;
    if (af || bf) {
        CppType r = cpp_type_scalar((a.base == TY_F64 || b.base == TY_F64) ? TY_F64 : TY_F32);
        r.template_param = -1;
        return r;
    }
    int ra = arith_rank(&a), rb = arith_rank(&b);
    if (ra < 0 || rb < 0) return a;
    if (ra < rb) { CppType tmp = a; a = b; b = tmp; int tr = ra; ra = rb; rb = tr; }
    /* a has the higher (or equal) rank */
    bool au = is_unsigned_t(&a), bu = is_unsigned_t(&b);
    if (au == bu) {
        a.template_param = -1;
        return a;
    }
    if (au) { /* unsigned a: wins when its rank >= signed b's rank */
        a.template_param = -1;
        return a;
    }
    /* a signed (higher rank), b unsigned */
    if (ra > rb) {
        a.template_param = -1;
        return a;
    }
    /* same rank, mixed sign -> unsigned version of a */
    {
        CppType r = a;
        switch (a.base) {
        case TY_I8: r.base = TY_U8; break;
        case TY_I16: r.base = TY_U16; break;
        case TY_I32: r.base = TY_U32; break;
        default: r.base = TY_U64; break;
        }
        r.template_param = -1;
        return r;
    }
}

static int make_named_type_struct(const char *name, const char *tdname, CppType td) {
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->nfields = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    if (tdname) {
        char qn[384];
        snprintf(qn, sizeof(qn), "%s::%s", name, tdname);
        typedef_add(qn, td);
    }
    return id;
}

static CppType parse_common_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after common_type");
    CppType args[8];
    int na = 0;
    for (;;) {
        if (na >= 8) cpp_die(line, "too many common_type arguments");
        args[na++] = parse_tpl_component_type(line);
        if (!accept(TOP_COMMA)) break;
    }
    if (!accept_gt()) cpp_die(line, "expected '>' after common_type arguments");
    CppType ct = args[0];
    for (int i = 1; i < na; i++) ct = conditional_type(ct, args[i]);
    ct = decay_type_simple(ct);
    char name[512];
    snprintf(name, sizeof(name), "%s", "__cf_common_type");
    for (int i = 0; i < na; i++) {
        char k[128];
        elem_key(&args[i], k, sizeof(k));
        strncat(name, "_", sizeof(name) - strlen(name) - 1);
        strncat(name, k, sizeof(name) - strlen(name) - 1);
    }
    int sid = make_named_type_struct(name, "type", ct);
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
        !strcmp(tok_at(1)->text, "type")) {
        advance();
        advance();
        return ct;
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = sid;
    t.template_param = -1;
    return t;
}

static CppType parse_integer_sequence(bool make_seq) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after integer_sequence");
    CppType elem = parse_tpl_component_type(line);
    int64_t vals[64];
    int nv = 0;
    bool dep = false;
    tpl_arg_depth++;
    if (accept(TOP_COMMA)) {
    if (make_seq) {
        CppExpr *ne = parse_assign_expr();
        int64_t n = 0;
        if (!eval_const(ne, &n) || n < 0 || n > 64) dep = true;
        else { nv = (int)n; for (int i = 0; i < nv; i++) vals[i] = i; }
        (void)ne;
    } else {
        while (cur()->kind != TOP_GT && cur()->kind != TOP_RSHIFT &&
               cur()->kind != TOP_EOF && nv < 64) {
            CppExpr *ve = parse_assign_expr();
            int64_t v = 0;
            if (!eval_const(ve, &v)) dep = true;
            vals[nv++] = v;
            if (!accept(TOP_COMMA)) break;
        }
    }
    }
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after integer_sequence arguments");
    char k[128], name[512];
    elem_key(&elem, k, sizeof(k));
    snprintf(name, sizeof(name), "__cf_intseq_%s", k);
    if (dep) {
        char suf[48];
        snprintf(suf, sizeof(suf), "_dep%d", nv);
        strncat(name, suf, sizeof(name) - strlen(name) - 1);
    } else {
        for (int i = 0; i < nv; i++) {
            char suf[32];
            snprintf(suf, sizeof(suf), "_%lld", (long long)vals[i]);
            strncat(name, suf, sizeof(name) - strlen(name) - 1);
        }
    }
    int sid = make_named_type_struct(name, "value_type", elem);
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
        !strcmp(tok_at(1)->text, "value_type")) {
        advance();
        advance();
        return elem;
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = sid;
    t.template_param = -1;
    t.size_expr = NULL;
    /* remember the count for ::size() via a synth field type is overkill;
     * identity is what is_same checks need */
    (void)line;
    return t;
}

/* builtin std::complex<T> / _Complex T: { T re; T im; } */
static int make_complex_struct(CppType elem) {
    char k1[128], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_complex_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_complex = true;
    s->vec_elem = elem;
    const char *fnames[2] = {"re", "im"};
    uint32_t off = 0, maxal = 1;
    s->nfields = 2;
    for (int i = 0; i < 2; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fnames[i]);
        f->type = elem;
        f->size = cpp_type_size(&elem);
        uint32_t al = cpp_type_align(&elem);
        if (al > maxal) maxal = al;
        off = align_up(off, al);
        f->offset = off;
        off += f->size;
    }
    s->align = maxal;
    s->size = align_up(off, maxal);
    register_struct_ir(s);
    return id;
}

int cpp_make_complex_struct_for(CppType elem) { return make_complex_struct(elem); }

static CppType parse_complex_type(void) {
    int line = cur()->line;
    /* cursor at '<' (name already consumed), consumed by caller convention */
    expect(TOP_LT, "'<' after complex name");
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType elem = parse_decl_type(&flags, &defined);
    while (accept(TOP_STAR)) elem.ptr++;
    if (elem.base == 0xFFFE)
        cpp_die(line, "complex of this element type is not supported yet");
    if (!accept_gt()) cpp_die(line, "expected '>' after complex element type");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_complex_struct(elem);
    t.template_param = -1;
    return t;
}

static int make_pair_struct(CppType first, CppType second) {
    char k1[128], k2[128], name[320];
    elem_key(&first, k1, sizeof(k1));
    elem_key(&second, k2, sizeof(k2));
    snprintf(name, sizeof(name), "__cf_pair_%s_%s", k1, k2);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_pair = true;
    s->vec_elem = first;
    s->vec_elem2 = second;
    CppType comps[2] = {first, second};
    const char *fnames[2] = {"first", "second"};
    uint32_t off = 0, maxal = 1;
    s->nfields = 2;
    for (int i = 0; i < 2; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fnames[i]);
        f->type = comps[i];
        f->size = cpp_type_size(&comps[i]);
        uint32_t al = cpp_type_align(&comps[i]);
        if (al > maxal) maxal = al;
        off = align_up(off, al);
        f->offset = off;
        off += f->size;
    }
    s->align = maxal;
    s->size = align_up(off, maxal);
    register_struct_ir(s);
    return id;
}

static int make_tuple_struct(CppType *elems, int n) {
    char name[512];
    snprintf(name, sizeof(name), "%s", "__cf_tuple");
    for (int i = 0; i < n; i++) {
        char k[128];
        elem_key(&elems[i], k, sizeof(k));
        strncat(name, "_", sizeof(name) - strlen(name) - 1);
        strncat(name, k, sizeof(name) - strlen(name) - 1);
    }
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_tuple = true;
    uint32_t off = 0, maxal = 1;
    s->nfields = n;
    for (int i = 0; i < n; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "_%d", i);
        f->type = elems[i];
        f->size = cpp_type_size(&elems[i]);
        uint32_t al = cpp_type_align(&elems[i]);
        if (al > maxal) maxal = al;
        off = align_up(off, al);
        f->offset = off;
        off += f->size;
    }
    s->align = maxal;
    s->size = align_up(off, maxal);
    register_struct_ir(s);
    return id;
}

int cpp_make_tuple_struct_for(CppType *elems, int n) { return make_tuple_struct(elems, n); }

static CppType parse_tpl_component_type(int line);

static CppType parse_tuple_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'tuple'");
    CppType elems[16];
    int n = 0;
    if (!accept_gt()) {
        for (;;) {
            if (n >= 16) cpp_die(line, "tuple with too many elements");
            elems[n++] = parse_tpl_component_type(line);
            if (accept(TOP_COMMA)) continue;
            if (!accept_gt()) cpp_die(line, "expected '>' after tuple types");
            break;
        }
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_tuple_struct(elems, n);
    return t;
}

static CppType parse_tpl_component_type(int line) {
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType t = parse_decl_type(&flags, &defined);
    while (accept(TOP_STAR)) {
        t.ptr++;
        for (;;) {
            if (accept_ident("const")) { t.is_const = 1; continue; }
            if (accept_ident("volatile")) { t.is_volatile = 1; continue; }
            break;
        }
    }
    if (accept(TOP_LAND)) { t.is_ref = 1; t.ref_kind = 2; }
    else if (accept(TOP_AMP)) { t.is_ref = 1; t.ref_kind = 1; }
    for (;;) {
        if (accept_ident("const")) { t.is_const = 1; continue; }
        if (accept_ident("volatile")) { t.is_volatile = 1; continue; }
        break;
    }
    apply_abstract_suffixes(&t);
    if (!t.fn_sig && cur()->kind == TOP_LPAREN && tok_can_start_param(tok_at(1))) {
        /* plain function type R(Args) in a template argument */
        CppParam ps9[CPP_MAX_PARAMS];
        int np9 = 0;
        bool var9 = false;
        parse_params(ps9, &np9, &var9);
        int fs9 = register_fn_sig(ps9, np9, var9);
        apply_fn_sig_ret(fs9, t, 0, 0);
        CppType nt9 = cpp_type_scalar(TY_VOID);
        nt9.fn_sig = fs9;
        nt9.template_param = -1;
        nt9.ptr = t.ptr;
        nt9.is_ref = t.is_ref;
        nt9.ref_kind = t.ref_kind;
        nt9.is_const = t.is_const;
        nt9.is_volatile = t.is_volatile;
        t = nt9;
    }
    if (t.base == 0xFFFE)
        cpp_die(line, "unsupported template component type");
    return t;
}

/* Parse `<Elem>` (or `<K, V>` for kind=2) after a consumed container
 * name, plus optional ::nested suffixes. kind: 0 list, 1 set, 2 map. */
static int make_node_type_struct(CppType elem);
static int make_insert_return_struct(CppType elem);

static CppType parse_seq_type(int kind) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after container name");
    CppType elem = parse_tpl_component_type(line);
    CppType kt = elem, vt;
    memset(&vt, 0, sizeof(vt));
    if (kind == 2 || kind == 10 || kind == 12 || kind == 13) {
        expect(TOP_COMMA, "',' between map key and value types");
        vt = parse_tpl_component_type(line);
        kt = elem;
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.struct_id = make_pair_struct(elem, vt);
        elem = pt;
    }
    if (kind >= 6) {
        /* adaptors: skip container/comparator template arguments */
        while (accept(TOP_COMMA)) (void)parse_tpl_component_type(line);
    }
    if (!accept_gt()) cpp_die(line, "expected '>' after container element type");
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        char suffix[128];
        cf_str_copy(suffix, sizeof(suffix), tok_at(1)->text);
        if (!strcmp(suffix, "iterator") || !strcmp(suffix, "const_iterator")) {
            advance(); advance();
            CppType it = elem;
            it.is_ref = 0; it.ptr++; it.ndims = 0;
            return it;
        }
        if (!strcmp(suffix, "value_type")) {
            advance(); advance();
            return elem;
        }
        if (!strcmp(suffix, "key_type")) {
            advance(); advance();
            return kt;
        }
        if (!strcmp(suffix, "mapped_type") &&
            (kind == 2 || kind == 10 || kind == 12 || kind == 13)) {
            advance(); advance();
            return vt;
        }
        if (!strcmp(suffix, "size_type") || !strcmp(suffix, "difference_type")) {
            advance(); advance();
            return cpp_type_scalar(TY_U64);
        }
        if (!strcmp(suffix, "reference")) {
            advance(); advance();
            CppType r = elem;
            r.is_ref = 1; r.ref_kind = 1;
            return r;
        }
        if (!strcmp(suffix, "pointer")) {
            advance(); advance();
            CppType p = elem;
            p.ptr++;
            return p;
        }
        if (!strcmp(suffix, "node_type")) {
            advance(); advance();
            if (tok_at(0)->kind == TOP_COLONCOLON &&
                (!strcmp(tok_at(1)->text, "key_type") ||
                 !strcmp(tok_at(1)->text, "mapped_type") ||
                 !strcmp(tok_at(1)->text, "value_type"))) {
                bool ismap9 = (kind == 2 || kind == 10 || kind == 12 || kind == 13);
                bool ismapped9 = !strcmp(tok_at(1)->text, "mapped_type");
                bool iskey9 = !strcmp(tok_at(1)->text, "key_type");
                advance(); advance();
                if (ismapped9 && ismap9) return vt;
                if (iskey9 && ismap9) return kt;
                return elem;
            }
            CppType nt = cpp_type_scalar(TY_VOID);
            nt.struct_id = make_node_type_struct(elem);
            nt.template_param = -1;
            return nt;
        }
        if (!strcmp(suffix, "insert_return_type")) {
            advance(); advance();
            CppType nt = cpp_type_scalar(TY_VOID);
            nt.struct_id = make_insert_return_struct(elem);
            nt.template_param = -1;
            return nt;
        }
        cpp_die(line, "unsupported nested type '%s' of container", suffix);
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_seq_struct(elem, kind == 0 ? "list" : kind == 1 ? "set" : kind == 3 ? "forward_list" : kind == 4 ? "initializer_list" : kind == 5 ? "deque" : kind == 6 ? "queue" : kind == 7 ? "stack" : kind == 8 ? "priority_queue" : kind == 9 ? "unordered_set" : kind == 10 ? "unordered_map" : kind == 11 ? "multiset" : kind == 12 ? "multimap" : kind == 13 ? "unordered_multimap" : kind == 14 ? "unordered_multiset" : "map", kind);
    return t;
}

/* builtin computed type traits: is_integral<T> etc. as synthetic
 * structs with a static const bool value computed at parse time */
static bool trait_is_integral_t(const CppType *t) {
    if (t->is_ref || t->ptr > 0 || t->ndims > 0 || t->is_member_ptr) return false;
    switch (t->base) {
    case TY_BOOL: case TY_I8: case TY_U8: case TY_I16: case TY_U16:
    case TY_I32: case TY_U32: case TY_I64: case TY_U64:
        return true;
    default: return false;
    }
}
static bool trait_is_floating_t(const CppType *t) {
    return !t->is_ref && t->ptr == 0 && t->ndims == 0 && (t->base == TY_F32 || t->base == TY_F64);
}
static bool trait_is_signed_t(const CppType *t) {
    if (trait_is_floating_t(t)) return true;
    switch (t->base) {
    case TY_I8: case TY_I16: case TY_I32: case TY_I64: return t->ptr == 0;
    default: return false;
    }
}
static bool trait_is_unsigned_t(const CppType *t) {
    switch (t->base) {
    case TY_U8: case TY_U16: case TY_U32: case TY_U64: return t->ptr == 0;
    default: return false;
    }
}

static int make_trait_struct(const char *tname, CppType arg, bool val) {
    char key[128];
    elem_key(&arg, key, sizeof(key));
    if (arg.dt_expr || arg.is_decltype_auto) {
        char suffix[64];
        snprintf(suffix, sizeof(suffix), "_dt%p", (void *)arg.dt_expr);
        strncat(key, suffix, sizeof(key) - strlen(key) - 1);
    }
    char name[320];
    snprintf(name, sizeof(name), "__cf_%s_%s", tname, key);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->nfields = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    /* static const bool value */
    {
        CppGlobal *g = global_register();
        cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));
        snprintf(g->name, sizeof(g->name), "%s", "value");
        g->type = cpp_type_scalar(TY_BOOL);
        CppExpr *ie = cpp_alloc(sizeof(CppExpr));
        memset(ie, 0, sizeof(*ie));
        if (arg.dt_expr || arg.is_decltype_auto) {
            /* deferred: evaluated at lowering when the value is read */
            ie->kind = CE_TRAITVAL;
            snprintf(ie->name, sizeof(ie->name), "%s", tname);
            ie->type = arg;
        } else {
            ie->kind = CE_INT;
            ie->ival = val ? 1 : 0;
            ie->type = cpp_type_scalar(TY_BOOL);
        }
        g->init = ie;
        g->struct_id = id;
        g->ns_id = s->ns_id;
        g->nctor_args = -1;
        g->is_static = true;
    }
    return id;
}

static bool trait_name_is_builtin(const char *n) {
    static const char *names[] = {
        "is_integral", "is_signed", "is_unsigned", "is_floating_point",
        "is_class", "is_union", "is_scalar", "is_object", "is_fundamental",
        "is_enum", "is_trivial", "is_standard_layout",
        "is_void", "is_array",
        "is_null_pointer", "is_member_pointer", "is_abstract",
        "is_polymorphic", "is_same", "is_reference", "is_lvalue_reference",
        "is_rvalue_reference", "is_const", "is_volatile", "is_base_of",
        "is_placeholder", "is_nothrow_default_constructible", "is_final",
        "is_assignable", "is_constructible", "is_copy_assignable",
        "is_move_assignable", "is_copy_constructible", "is_move_constructible",
        "is_default_constructible", "is_bind_expression", "is_callable",
        "is_error_code_enum", "underlying_type", "make_unsigned", "make_signed",
        "add_const", "add_volatile", "add_cv", "remove_const", "remove_volatile",
        "remove_cv", "add_lvalue_reference", "add_rvalue_reference", "remove_reference",
        "is_trivially_copyable", "is_pod", "is_literal_type", "is_empty",
        "is_destructible", "is_trivially_default_constructible",
        "is_trivially_copy_constructible", "is_trivially_move_constructible",
        "is_trivially_destructible", "is_trivially_assignable",
        "is_trivially_copy_assignable", "is_trivially_move_assignable",
        "is_trivially_constructible", "is_nothrow_constructible",
        "is_nothrow_copy_constructible", "is_nothrow_move_constructible",
        "is_nothrow_destructible", "is_nothrow_assignable",
        "is_nothrow_copy_assignable", "is_nothrow_move_assignable",
        "has_virtual_destructor", NULL
    };
    for (int i = 0; names[i]; i++)
        if (!strcmp(n, names[i])) return true;
    return false;
}

static bool trait_is_void_t(const CppType *a) {
    return a->base == TY_VOID && a->struct_id < 0 && !a->ptr && !a->is_nullptr_t;
}

static bool trait_user_dtor(int sid) {
    CppStruct *s = &P->structs[sid];
    return s->dtor_fn >= 0 && P->fns[s->dtor_fn].defined &&
           !P->fns[s->dtor_fn].defaulted;
}

/* which: 0 any user ctor, 1 copy-like, 2 default (callable with 0 args) */
static bool trait_has_user_ctor_kind(int sid, int which) {
    CppStruct *s = &P->structs[sid];
    for (int i = 0; i < s->nmethods; i++) {
        CppFunction *mf = &P->fns[s->method_ids[i]];
        if (!mf->is_ctor || !mf->defined || mf->defaulted) continue;
        int off = mf->is_method ? 1 : 0;
        int expl = mf->nparams - off;
        if (which == 0) return true;
        if (which == 2) {
            int req = expl;
            while (req > 0 && mf->params[req - 1 + off].deflt) req--;
            if (req == 0) return true;
        }
        if (which == 1 && expl == 1 &&
            mf->params[off].type.struct_id == sid && mf->params[off].type.ptr == 0)
            return true;
    }
    return false;
}

static bool trait_has_user_copy_assign(int sid) {
    CppStruct *s = &P->structs[sid];
    for (int i = 0; i < s->nmethods; i++) {
        CppFunction *mf = &P->fns[s->method_ids[i]];
        if (!mf->defined || mf->defaulted) continue;
        if (strcmp(mf->name, "operator=")) continue;
        int off = mf->is_method ? 1 : 0;
        if (mf->nparams - off == 1 && mf->params[off].type.struct_id == sid)
            return true;
    }
    return false;
}

static CppType trait_elem_type(const CppType *t) {
    CppType e = *t;
    if (e.ndims > 0) {
        e.ndims--;
        for (int i = 0; i < e.ndims; i++) e.dims[i] = t->dims[i + 1];
        if (e.ndims == 0) e.dims[0] = 0;
    }
    return e;
}

static bool trait_trivially_copyable_t(const CppType *a, int depth) {
    if (depth > 8) return true;
    if (trait_is_void_t(a)) return false;
    if (a->ptr > 0) return true;
    if (a->ndims > 0) {
        CppType e = trait_elem_type(a);
        return trait_trivially_copyable_t(&e, depth + 1);
    }
    if (a->struct_id < 0) return !a->is_ref;
    CppStruct *s = &P->structs[a->struct_id];
    if (trait_user_dtor(a->struct_id)) return false;
    if (trait_has_user_ctor_kind(a->struct_id, 1)) return false;
    if (trait_has_user_copy_assign(a->struct_id)) return false;
    for (int i = 0; i < s->nfields; i++)
        if (!trait_trivially_copyable_t(&s->fields[i].type, depth + 1)) return false;
    return true;
}

static bool trait_trivially_constructible_t(const CppType *a, int which, int depth) {
    /* which: 0 default, 1 copy, 2 move */
    if (depth > 8) return true;
    if (trait_is_void_t(a)) return false;
    if (a->ndims > 0) return false;
    if (a->ptr > 0) return true;
    if (a->struct_id < 0) return !a->is_ref;
    CppStruct *s = &P->structs[a->struct_id];
    if (which == 0 && trait_has_user_ctor_kind(a->struct_id, 2)) return false;
    if (which >= 1 && trait_has_user_ctor_kind(a->struct_id, 1)) return false;
    for (int i = 0; i < s->nfields; i++)
        if (!trait_trivially_constructible_t(&s->fields[i].type, which, depth + 1))
            return false;
    return true;
}

static bool trait_trivially_assignable_t(const CppType *a, int depth) {
    if (depth > 8) return true;
    if (trait_is_void_t(a) || a->is_const || a->is_ref || a->ndims > 0) return false;
    if (a->ptr > 0) return true;
    if (a->struct_id < 0) return true;
    CppStruct *s = &P->structs[a->struct_id];
    if (trait_has_user_copy_assign(a->struct_id)) return false;
    for (int i = 0; i < s->nfields; i++)
        if (!trait_trivially_assignable_t(&s->fields[i].type, depth + 1)) return false;
    return true;
}

static bool trait_nothrow_copyable_t(const CppType *a, int depth) {
    if (depth > 8) return true;
    if (trait_is_void_t(a)) return false;
    if (a->ptr > 0) return true;
    if (a->ndims > 0) {
        CppType e = trait_elem_type(a);
        return trait_nothrow_copyable_t(&e, depth + 1);
    }
    if (a->struct_id < 0) return true;
    CppStruct *s = &P->structs[a->struct_id];
    if (s->is_string || s->is_vector || s->is_list || s->is_set || s->is_map ||
        s->is_deque || s->is_stringstream || s->is_regex || s->is_function_builtin ||
        s->is_packaged_task || s->is_forward_list) return false;
    return trait_trivially_copyable_t(a, depth);
}

static bool trait_compute(const char *n, const CppType *a) {
    if (!strcmp(n, "is_integral")) return trait_is_integral_t(a);
    if (!strcmp(n, "is_floating_point")) return trait_is_floating_t(a);
    if (!strcmp(n, "is_signed")) return trait_is_signed_t(a);
    if (!strcmp(n, "is_unsigned")) return trait_is_unsigned_t(a);
    if (!strcmp(n, "is_class"))
        return a->struct_id >= 0 && a->ptr == 0 && a->ndims == 0 && !a->is_member_ptr;
    if (!strcmp(n, "is_union"))
        return a->struct_id >= 0 && a->ptr == 0 && P->structs[a->struct_id].is_union;
    if (!strcmp(n, "is_scalar"))
        return trait_is_integral_t(a) || trait_is_floating_t(a) ||
               a->ptr > 0 || a->is_member_ptr;
    if (!strcmp(n, "is_object")) {
        if (a->is_ref) return false;
        if (a->fn_sig > 0 && a->ptr == 0 && a->struct_id < 0) return false;
        return a->base != TY_VOID || a->struct_id >= 0 || a->ptr > 0 || a->ndims > 0;
    }
    if (!strcmp(n, "is_fundamental"))
        return !a->is_ref && (trait_is_integral_t(a) || trait_is_floating_t(a) ||
               a->base == TY_VOID || a->is_nullptr_t);
    if (!strcmp(n, "is_enum"))
        return a->struct_id >= 0 && !a->ptr && !a->ndims && P->structs[a->struct_id].is_enum_type;
    if (!strcmp(n, "is_trivial") || !strcmp(n, "is_standard_layout")) {
        if (a->struct_id < 0) return trait_is_integral_t(a) || trait_is_floating_t(a) || a->ptr > 0;
        return P->structs[a->struct_id].dtor_fn < 0;
    }
    if (!strcmp(n, "is_void"))
        return a->base == TY_VOID && a->ptr == 0 && !a->is_ref && a->struct_id < 0;
    if (!strcmp(n, "is_pointer"))
        return a->ptr > 0 && !a->is_member_ptr && !a->is_nullptr_t;
    if (!strcmp(n, "is_array"))
        return a->ndims > 0 || (a->struct_id >= 0 && P->structs[a->struct_id].is_array);
    if (!strcmp(n, "is_lvalue_reference"))
        return a->is_ref && a->ref_kind == 1;
    if (!strcmp(n, "is_rvalue_reference"))
        return a->is_ref && a->ref_kind == 2;
    if (!strcmp(n, "is_reference"))
        return a->is_ref != 0;
    if (!strcmp(n, "is_const")) return a->is_const != 0;
    if (!strcmp(n, "is_volatile")) return a->is_volatile != 0;
    if (!strcmp(n, "is_null_pointer"))
        return a->is_nullptr_t;
    if (!strcmp(n, "is_final"))
        return a->struct_id >= 0 && !a->ptr && !a->ndims && P->structs[a->struct_id].is_final_spec;
    if (!strcmp(n, "is_nothrow_default_constructible")) {
        if (a->ptr || a->ndims || a->is_ref) return false;
        if (a->struct_id < 0) return trait_is_integral_t(a) || trait_is_floating_t(a);
        {
            CppStruct *s = &P->structs[a->struct_id];
            /* a throwing destructor or a required-args-only ctor defeats it */
            if (s->dtor_fn >= 0 && !P->fns[s->dtor_fn].is_noexcept &&
                P->fns[s->dtor_fn].defined)
                return false;
            bool any_ctor = false, any_default = false;
            for (int i = 0; i < s->nmethods; i++) {
                CppFunction *mf = &P->fns[s->method_ids[i]];
                if (!mf->is_ctor) continue;
                any_ctor = true;
                int req = mf->nparams - (mf->is_method ? 1 : 0);
                while (req > 0 && mf->params[req - 1 + (mf->is_method ? 1 : 0)].deflt) req--;
                if (req == 0) any_default = true;
            }
            return any_default || !any_ctor;
        }
    }
    if (!strcmp(n, "is_member_pointer"))
        return a->is_member_ptr != 0;
    if (!strcmp(n, "is_default_constructible")) {
        if (a->is_ref || a->ndims > 0) return false;
        if (a->struct_id < 0)
            return trait_is_integral_t(a) || trait_is_floating_t(a) || a->ptr > 0;
        {
            CppStruct *s = &P->structs[a->struct_id];
            bool any_ctor = false, any_default = false;
            for (int i = 0; i < s->nmethods; i++) {
                CppFunction *mf = &P->fns[s->method_ids[i]];
                if (!mf->is_ctor) continue;
                any_ctor = true;
                int req = mf->nparams - (mf->is_method ? 1 : 0);
                while (req > 0 && mf->params[req - 1 + (mf->is_method ? 1 : 0)].deflt) req--;
                if (req == 0) any_default = true;
            }
            return any_default || !any_ctor;
        }
    }
    if (!strcmp(n, "is_copy_constructible") || !strcmp(n, "is_move_constructible")) {
        if (a->ndims > 0) return false;
        if (a->base == TY_VOID && a->struct_id < 0) return false;
        return true;
    }
    if (!strcmp(n, "is_copy_assignable") || !strcmp(n, "is_move_assignable")) {
        if (a->is_const || a->is_ref || a->ndims > 0) return false;
        if (a->base == TY_VOID && a->struct_id < 0) return false;
        return true;
    }
    if (!strcmp(n, "is_trivially_copyable"))
        return trait_trivially_copyable_t(a, 0);
    if (!strcmp(n, "is_pod")) {
        if (trait_is_void_t(a)) return false;
        if (a->ptr > 0) return true;
        if (a->struct_id < 0) return trait_is_integral_t(a) || trait_is_floating_t(a);
        return P->structs[a->struct_id].dtor_fn < 0 &&
               !P->structs[a->struct_id].has_virtual;
    }
    if (!strcmp(n, "is_literal_type")) {
        if (trait_is_void_t(a)) return false;
        if (a->ptr > 0 || a->struct_id < 0) return true;
        if (trait_user_dtor(a->struct_id)) return false;
        {
            CppStruct *s = &P->structs[a->struct_id];
            for (int i = 0; i < s->nfields; i++)
                if (!trait_compute(n, &s->fields[i].type)) return false;
        }
        return true;
    }
    if (!strcmp(n, "is_empty")) {
        if (a->struct_id < 0 || a->ptr || a->ndims) return false;
        CppStruct *s = &P->structs[a->struct_id];
        for (int i = 0; i < s->nfields; i++)
            if (strcmp(s->fields[i].name, "__vptr")) return false;
        return true;
    }
    if (!strcmp(n, "is_destructible")) {
        if (trait_is_void_t(a)) return false;
        if (a->ndims > 0) {
            CppType e = trait_elem_type(a);
            return trait_compute(n, &e);
        }
        if (a->struct_id >= 0) {
            CppStruct *s = &P->structs[a->struct_id];
            if (s->dtor_fn >= 0 && P->fns[s->dtor_fn].is_deleted) return false;
        }
        return true;
    }
    if (!strcmp(n, "is_trivially_destructible")) {
        if (trait_is_void_t(a)) return false;
        if (a->ptr > 0) return true;
        if (a->ndims > 0) {
            CppType e = trait_elem_type(a);
            return trait_compute(n, &e);
        }
        if (a->struct_id < 0) return true;
        if (trait_user_dtor(a->struct_id)) return false;
        {
            CppStruct *s = &P->structs[a->struct_id];
            for (int i = 0; i < s->nfields; i++)
                if (!trait_compute(n, &s->fields[i].type)) return false;
        }
        return true;
    }
    if (!strcmp(n, "is_trivially_default_constructible"))
        return trait_trivially_constructible_t(a, 0, 0);
    if (!strcmp(n, "is_trivially_copy_constructible"))
        return trait_trivially_constructible_t(a, 1, 0);
    if (!strcmp(n, "is_trivially_move_constructible"))
        return trait_trivially_constructible_t(a, 2, 0);
    if (!strcmp(n, "is_trivially_copy_assignable") ||
        !strcmp(n, "is_trivially_move_assignable"))
        return trait_trivially_assignable_t(a, 0);
    if (!strcmp(n, "is_nothrow_copy_constructible") ||
        !strcmp(n, "is_nothrow_move_constructible") ||
        !strcmp(n, "is_nothrow_copy_assignable") ||
        !strcmp(n, "is_nothrow_move_assignable"))
        return trait_nothrow_copyable_t(a, 0);
    if (!strcmp(n, "is_nothrow_destructible")) {
        if (trait_is_void_t(a)) return false;
        if (a->ndims > 0) {
            CppType e = trait_elem_type(a);
            return trait_compute(n, &e);
        }
        if (a->struct_id >= 0 && trait_user_dtor(a->struct_id))
            return P->fns[P->structs[a->struct_id].dtor_fn].is_noexcept != 0;
        return true;
    }
    if (!strcmp(n, "has_virtual_destructor")) {
        if (a->struct_id < 0) return false;
        CppStruct *s = &P->structs[a->struct_id];
        return s->dtor_fn >= 0 && P->fns[s->dtor_fn].is_virtual;
    }
    if (!strcmp(n, "is_polymorphic"))
        return a->struct_id >= 0 && P->structs[a->struct_id].has_virtual;
    if (!strcmp(n, "is_abstract")) {
        if (a->struct_id < 0 || !P->structs[a->struct_id].has_virtual) return false;
        CppStruct *s = &P->structs[a->struct_id];
        for (int i = 0; i < s->nmethods; i++) {
            CppFunction *mf = &P->fns[s->method_ids[i]];
            if (mf->is_virtual && !mf->defined && !mf->defaulted) return true;
        }
        return false;
    }
    return false;
}

int cpp_trait_compute(const char *n, const CppType *a) {
    return trait_compute(n, a) ? 1 : 0;
}

/* multi-argument trait approximations (is_assignable / is_constructible):
 * arity and category checks only, no overload-resolution fidelity */
static bool trait_compute_multi(const char *n, const CppType *a,
                                const CppType *b, int nargs) {
    (void)b;
    {
        bool triv9 = strstr(n, "trivially") != NULL;
        bool nothrow9 = strstr(n, "nothrow") != NULL;
        if (strstr(n, "assignable")) {
            if (a->is_const || a->is_ref || a->ndims > 0) return false;
            if (a->base == TY_VOID && a->struct_id < 0) return false;
            if (triv9) return trait_trivially_assignable_t(a, 0);
            if (nothrow9) return trait_nothrow_copyable_t(a, 0);
            return true;
        }
        if (!triv9 && !nothrow9) {
            /* fall through to the is_constructible logic below */
        } else {
            if (a->ndims > 0 || (a->base == TY_VOID && a->struct_id < 0)) return false;
            if (nargs <= 1)
                return triv9 ? trait_trivially_constructible_t(a, 0, 0)
                             : trait_compute("is_nothrow_default_constructible", a);
            return triv9 ? trait_trivially_copyable_t(a, 0)
                         : trait_nothrow_copyable_t(a, 0);
        }
    }
    /* is_constructible<T, Args...> */
    if (a->is_ref) return true;
    if (a->ndims > 0) return false;
    if (a->base == TY_VOID && a->struct_id < 0) return false;
    if (a->struct_id < 0) return true;
    {
        CppStruct *s = &P->structs[a->struct_id];
        bool any_ctor = false;
        int want = nargs - 1;
        for (int i = 0; i < s->nmethods; i++) {
            CppFunction *mf = &P->fns[s->method_ids[i]];
            if (!mf->is_ctor) continue;
            any_ctor = true;
            int expl = mf->nparams - (mf->is_method ? 1 : 0);
            int req = expl;
            while (req > 0 && mf->params[req - 1 + (mf->is_method ? 1 : 0)].deflt) req--;
            if (want >= req && want <= expl) return true;
        }
        if (!any_ctor) return want == 0;
        return false;
    }
}

int cpp_make_trait_struct_same_for(CppType a1, CppType a2);

int cpp_make_trait_struct_multi_for(const char *tname, CppType a, CppType b, int nargs) {
    return make_trait_struct(tname, a, trait_compute_multi(tname, &a, &b, nargs));
}

int cpp_make_trait_struct_for(const char *tname, CppType arg) {
    /* recompute the same struct parse_trait_type would create */
    if (!strcmp(tname, "is_placeholder"))
        return make_placeholder_struct(arg);
    return make_trait_struct(tname, arg, trait_compute(tname, &arg));
}

static bool type_is_at_least_base(CppType base, CppType derived);

static int64_t placeholder_value(CppType a) {
    if (a.struct_id < 0 || a.ptr || a.ndims) return 0;
    CppStruct *s = &P->structs[a.struct_id];
    if (!strstr(s->name, "integral_constant")) return 0;
    if (s->ntpl_args < 2) return 0;
    /* integral_constant<int, K> instantiation */
    if (s->tpl_args[0].base != TY_I32 && s->tpl_args[0].base != TY_I64) return 0;
    int64_t k = s->tpl_vals[1];
    return (k >= 1 && k <= 10) ? k : 0;
}

static int make_placeholder_struct(CppType arg) {
    char k1[128], name[512];
    elem_key(&arg, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_is_placeholder_%s", k1);
    if (arg.dt_expr || arg.is_decltype_auto) {
        char suffix[64];
        snprintf(suffix, sizeof(suffix), "_dt%p", (void *)arg.dt_expr);
        strncat(name, suffix, sizeof(name) - strlen(name) - 1);
    }
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    int64_t val = placeholder_value(arg);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    {
        CppGlobal *g = global_register();
        cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));
        snprintf(g->name, sizeof(g->name), "%s", "value");
        g->type = cpp_type_scalar(TY_I32);
        CppExpr *ie = cpp_alloc(sizeof(CppExpr));
        memset(ie, 0, sizeof(*ie));
        if (arg.dt_expr || arg.is_decltype_auto) {
            ie->kind = CE_TRAITVAL;
            snprintf(ie->name, sizeof(ie->name), "%s", "is_placeholder");
            ie->type = arg;
        } else {
            ie->kind = CE_INT;
            ie->ival = val;
            ie->type = cpp_type_scalar(TY_I32);
        }
        g->init = ie;
        g->struct_id = id;
        g->ns_id = s->ns_id;
        g->nctor_args = -1;
        g->is_static = true;
    }
    return id;
}

int cpp_make_placeholder_for(CppType arg) { return make_placeholder_struct(arg); }

static int make_is_base_of_struct(CppType base, CppType derived) {
    char k1[128], k2[128], name[512];
    elem_key(&base, k1, sizeof(k1));
    elem_key(&derived, k2, sizeof(k2));
    snprintf(name, sizeof(name), "__cf_is_base_of_%s_%s", k1, k2);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    bool val = type_is_at_least_base(base, derived);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    {
        CppGlobal *g = global_register();
        cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));
        snprintf(g->name, sizeof(g->name), "%s", "value");
        g->type = cpp_type_scalar(TY_BOOL);
        CppExpr *ie = cpp_alloc(sizeof(CppExpr));
        memset(ie, 0, sizeof(*ie));
        if (base.dt_expr || derived.dt_expr || base.is_decltype_auto || derived.is_decltype_auto) {
            ie->kind = CE_TRAITVAL;
            snprintf(ie->name, sizeof(ie->name), "%s", "is_base_of");
            ie->type = base;
            CppExpr *ch = cpp_alloc(sizeof(CppExpr));
            memset(ch, 0, sizeof(*ch));
            ch->kind = CE_TYPEID;
            ch->type = derived;
            ie->a = ch;
        } else {
            ie->kind = CE_INT;
            ie->ival = val ? 1 : 0;
            ie->type = cpp_type_scalar(TY_BOOL);
        }
        g->init = ie;
        g->struct_id = id;
        g->ns_id = s->ns_id;
        g->nctor_args = -1;
        g->is_static = true;
    }
    return id;
}

static bool type_is_at_least_base(CppType base, CppType derived) {
    if (base.struct_id < 0 || derived.struct_id < 0) return false;
    if (base.ptr || derived.ptr || base.ndims || derived.ndims) return false;
    if (base.struct_id == derived.struct_id) return true;
    /* tuple_size<T> derives from integral_constant<size_t, N> */
    {
        CppStruct *ds = &P->structs[derived.struct_id];
        CppStruct *bs = &P->structs[base.struct_id];
        if (ds->aux_n >= 0 && strstr(ds->name, "__cf_tuple_size_") &&
            strstr(bs->name, "integral_constant") && bs->ntpl_args >= 2 &&
            bs->tpl_vals[1] == ds->aux_n)
            return true;
    }
    /* walk derived bases */
    int seen[64];
    int stack[64];
    int nseen = 0, nstack = 0;
    stack[nstack++] = derived.struct_id;
    while (nstack > 0) {
        int sid = stack[--nstack];
        bool dup = false;
        for (int i = 0; i < nseen; i++) if (seen[i] == sid) dup = true;
        if (dup) continue;
        if (nseen < 64) seen[nseen++] = sid;
        CppStruct *s = &P->structs[sid];
        for (int i = 0; i < s->nbases; i++) {
            int b = s->bases[i].struct_id;
            if (b == base.struct_id) return true;
            if (nstack < 64) stack[nstack++] = b;
        }
    }
    return false;
}

int cpp_make_is_base_of_for(CppType base, CppType derived) {
    return make_is_base_of_struct(base, derived);
}

static int make_tuple_size_struct(CppType arg) {
    char k1[128], name[512];
    elem_key(&arg, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_tuple_size_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    int64_t n = 0;
    if (arg.struct_id >= 0) {
        CppStruct *s = &P->structs[arg.struct_id];
        if (s->is_pair) n = 2;
        else if (s->is_tuple) n = s->nfields;
        else if (s->is_array) n = s->fields[0].type.dims[0];
        else if (s->is_vector || s->is_list || s->is_set || s->is_map ||
                 s->is_forward_list || s->is_string) n = -1;
        if (arg.ndims > 0) n = arg.dims[0];
    }
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->aux_n = (int64_t)n;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    {
        CppGlobal *g = global_register();
        cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));
        snprintf(g->name, sizeof(g->name), "%s", "value");
        g->type = cpp_type_scalar(TY_U64);
        CppExpr *ie = cpp_alloc(sizeof(CppExpr));
        memset(ie, 0, sizeof(*ie));
        ie->kind = CE_INT;
        ie->ival = n;
        ie->type = cpp_type_scalar(TY_U64);
        g->init = ie;
        g->struct_id = id;
        g->ns_id = s->ns_id;
        g->nctor_args = -1;
        g->is_static = true;
    }
    /* nested typedef value_type = size_t */
    typedef_add(name, cpp_type_scalar(TY_VOID));
    {
        char qn[600];
        snprintf(qn, sizeof(qn), "%s::value_type", name);
        typedef_add(qn, cpp_type_scalar(TY_U64));
    }
    return id;
}

static int make_trait_struct_same(CppType a1, CppType a2) {
    char k1[128], k2[128], name[512];
    elem_key(&a1, k1, sizeof(k1));
    elem_key(&a2, k2, sizeof(k2));
    snprintf(name, sizeof(name), "__cf_is_same_%s_%s", k1, k2);
    if (a1.dt_expr || a1.is_decltype_auto || a2.dt_expr || a2.is_decltype_auto) {
        char suffix[80];
        snprintf(suffix, sizeof(suffix), "_dt%p_%p", (void *)a1.dt_expr, (void *)a2.dt_expr);
        strncat(name, suffix, sizeof(name) - strlen(name) - 1);
    }
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    {
        CppGlobal *g = global_register();
        cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));

        snprintf(g->name, sizeof(g->name), "%s", "value");
        g->type = cpp_type_scalar(TY_BOOL);
        CppExpr *ie = cpp_alloc(sizeof(CppExpr));
        memset(ie, 0, sizeof(*ie));
        if (a1.dt_expr || a1.is_decltype_auto || a2.dt_expr || a2.is_decltype_auto) {
            ie->kind = CE_TRAITVAL;
            snprintf(ie->name, sizeof(ie->name), "%s", "is_same");
            ie->type = a1;
            CppExpr *ch = cpp_alloc(sizeof(CppExpr));
            memset(ch, 0, sizeof(*ch));
            ch->kind = CE_TYPEID;
            ch->type = a2;
            ie->a = ch;
        } else {
            ie->kind = CE_INT;
            ie->ival = !strcmp(k1, k2) ? 1 : 0;
            ie->type = cpp_type_scalar(TY_BOOL);
        }
        g->init = ie;
        g->struct_id = id;
        g->ns_id = s->ns_id;
        g->nctor_args = -1;
        g->is_static = true;
    }
    return id;
}

int cpp_make_trait_struct_same_for(CppType a1, CppType a2) {
    return make_trait_struct_same(a1, a2);
}

static CppType parse_trait_type(const char *tname) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after trait name");
    if (!strcmp(tname, "add_const") || !strcmp(tname, "add_volatile") ||
        !strcmp(tname, "add_cv") || !strcmp(tname, "remove_const") ||
        !strcmp(tname, "remove_volatile") || !strcmp(tname, "remove_cv") ||
        !strcmp(tname, "add_lvalue_reference") || !strcmp(tname, "add_rvalue_reference") ||
        !strcmp(tname, "remove_reference")) {
        tpl_arg_depth++;
        CppType arg9 = parse_tpl_component_type(line);
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
            !strcmp(tok_at(1)->text, "type")) {
            advance();
            advance();
        }
        CppType r9 = arg9;
        if (!strcmp(tname, "add_const")) { if (!r9.is_ref) r9.is_const = 1; }
        else if (!strcmp(tname, "add_volatile")) { if (!r9.is_ref) r9.is_volatile = 1; }
        else if (!strcmp(tname, "add_cv")) { if (!r9.is_ref) { r9.is_const = 1; r9.is_volatile = 1; } }
        else if (!strcmp(tname, "remove_const")) r9.is_const = 0;
        else if (!strcmp(tname, "remove_volatile")) r9.is_volatile = 0;
        else if (!strcmp(tname, "remove_cv")) { r9.is_const = 0; r9.is_volatile = 0; }
        else if (!strcmp(tname, "add_lvalue_reference")) {
            if (!r9.is_ref) { r9.is_ref = 1; r9.ref_kind = 1; }
            else r9.ref_kind = 1;
        } else if (!strcmp(tname, "add_rvalue_reference")) {
            if (!r9.is_ref) { r9.is_ref = 1; r9.ref_kind = 2; }
        } else if (!strcmp(tname, "remove_reference")) {
            r9.is_ref = 0;
            r9.ref_kind = 0;
        }
        return r9;
    }
    if (!strcmp(tname, "make_unsigned") || !strcmp(tname, "make_signed")) {
        bool want_unsigned = !strcmp(tname, "make_unsigned");
        tpl_arg_depth++;
        CppType arg9 = parse_tpl_component_type(line);
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
            !strcmp(tok_at(1)->text, "type")) {
            advance();
            advance();
        }
        CppType r9 = arg9;
        if (r9.struct_id < 0 && r9.ptr == 0 && r9.ndims == 0 && !r9.is_ref) {
            if (want_unsigned) {
                switch (r9.base) {
                case TY_I8: r9.base = TY_U8; break;
                case TY_I16: r9.base = TY_U16; break;
                case TY_I32: r9.base = TY_U32; break;
                case TY_I64: r9.base = TY_U64; break;
                case TY_BOOL: r9.base = TY_U8; break;
                default: break;
                }
            } else {
                switch (r9.base) {
                case TY_U8: r9.base = TY_I8; break;
                case TY_U16: r9.base = TY_I16; break;
                case TY_U32: r9.base = TY_I32; break;
                case TY_U64: r9.base = TY_I64; break;
                default: break;
                }
            }
        }
        return r9;
    }
    if (!strcmp(tname, "underlying_type")) {
        /* capture the argument's source name; enum types collapse to
         * int in the type system, so resolve via the registry */
        char src9[512] = "";
        {
            int off9 = 0;
            while (tok_at(off9)->kind == TOP_IDENT) {
                if (src9[0]) strncat(src9, "::", sizeof(src9) - strlen(src9) - 1);
                strncat(src9, tok_at(off9)->text, sizeof(src9) - strlen(src9) - 1);
                off9++;
                if (tok_at(off9)->kind == TOP_COLONCOLON) off9++;
                else break;
            }
        }
        tpl_arg_depth++;
        CppType arg9 = parse_tpl_component_type(line);
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        (void)arg9;
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT &&
            !strcmp(tok_at(1)->text, "type")) {
            advance();
            advance();
        }
        CppType ut9;
        if (enum_under_find(src9, &ut9)) return ut9;
        return cpp_type_scalar(TY_I32);
    }
    if (!strcmp(tname, "is_error_code_enum")) {
        /* the argument is an enum type name (errc/io_errc/future_errc);
         * types collapse to int, so decide from the source name */
        char lastseg[128] = "";
        int off9 = 0;
        while (tok_at(off9)->kind == TOP_IDENT) {
            cf_str_copy(lastseg, sizeof(lastseg), tok_at(off9)->text);
            off9++;
            if (tok_at(off9)->kind == TOP_COLONCOLON) off9++;
            else break;
        }
        CppType arg9 = parse_tpl_component_type(line);
        tpl_arg_depth++;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        tpl_arg_depth--;
        bool val9 = !strcmp(lastseg, "errc") || !strcmp(lastseg, "io_errc") ||
                    !strcmp(lastseg, "future_errc");
        CppType t = cpp_type_scalar(TY_VOID);
        t.struct_id = make_trait_struct(tname, arg9, val9);
        t.template_param = -1;
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            CppType out9;
            if (apply_seq_suffix(t, tok_at(1)->text, &out9)) {
                advance();
                advance();
                return out9;
            }
        }
        return t;
    }
    tpl_arg_depth++;
    CppType arg = parse_tpl_component_type(line);
    while (cur()->kind == TOP_LBRACK) {
        advance();
        int64_t dimv = 0;
        if (cur()->kind != TOP_RBRACK) {
            CppExpr *se = parse_assign_expr();
            if (!eval_const(se, &dimv)) dimv = 0;
        }
        expect(TOP_RBRACK, "']' in trait array argument");
        if (arg.ndims < CPP_MAX_DIMS) arg.dims[arg.ndims++] = (int32_t)dimv;
    }
    if (!strcmp(tname, "is_placeholder")) {
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        CppType t = cpp_type_scalar(TY_VOID);
        t.struct_id = make_placeholder_struct(arg);
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            CppType out;
            if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
                advance();
                advance();
                return out;
            }
            if (!strcmp(tok_at(1)->text, "value")) {
                /* ::value in a type context is not a type; leave for caller */
            }
        }
        return t;
    }
    if (!strcmp(tname, "is_base_of") && accept(TOP_COMMA)) {
        CppType arg2 = parse_tpl_component_type(line);
        while (cur()->kind == TOP_LBRACK) {
            advance();
            int64_t dimv = 0;
            if (cur()->kind != TOP_RBRACK) {
                CppExpr *se = parse_assign_expr();
                if (!eval_const(se, &dimv)) dimv = 0;
            }
            expect(TOP_RBRACK, "']' in trait array argument");
            if (arg2.ndims < CPP_MAX_DIMS) arg2.dims[arg2.ndims++] = (int32_t)dimv;
        }
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        CppType t = cpp_type_scalar(TY_VOID);
        t.struct_id = make_is_base_of_struct(arg, arg2);
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            CppType out;
            if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
                advance();
                advance();
                return out;
            }
        }
        return t;
    }
    if (!strcmp(tname, "is_same") && accept(TOP_COMMA)) {
        CppType arg2 = parse_tpl_component_type(line);
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        CppType t = cpp_type_scalar(TY_VOID);
        t.struct_id = make_trait_struct_same(arg, arg2);
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            CppType out;
            if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
                advance();
                advance();
                return out;
            }
        }
        return t;
    }
    if ((!strcmp(tname, "is_assignable") || !strcmp(tname, "is_constructible") ||
         !strcmp(tname, "is_trivially_assignable") ||
         !strcmp(tname, "is_trivially_constructible") ||
         !strcmp(tname, "is_nothrow_assignable") ||
         !strcmp(tname, "is_nothrow_constructible")) &&
        accept(TOP_COMMA)) {
        CppType arg2 = parse_tpl_component_type(line);
        while (cur()->kind == TOP_LBRACK) {
            advance();
            int64_t dimv = 0;
            if (cur()->kind != TOP_RBRACK) {
                CppExpr *se = parse_assign_expr();
                if (!eval_const(se, &dimv)) dimv = 0;
            }
            expect(TOP_RBRACK, "']' in trait array argument");
            if (arg2.ndims < CPP_MAX_DIMS) arg2.dims[arg2.ndims++] = (int32_t)dimv;
        }
        int nargs2 = 2;
        if (!strcmp(tname, "is_constructible") ||
            !strcmp(tname, "is_trivially_constructible") ||
            !strcmp(tname, "is_nothrow_constructible")) {
            while (accept(TOP_COMMA)) {
                (void)parse_tpl_component_type(line);
                while (cur()->kind == TOP_LBRACK) {
                    advance();
                    if (cur()->kind != TOP_RBRACK) (void)parse_assign_expr();
                    expect(TOP_RBRACK, "']' in trait array argument");
                }
                nargs2++;
            }
        }
        tpl_arg_depth--;
        if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
        CppType t = cpp_type_scalar(TY_VOID);
        t.struct_id = make_trait_struct(tname, arg,
                                        trait_compute_multi(tname, &arg, &arg2, nargs2));
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            CppType out;
            if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
                advance();
                advance();
                return out;
            }
        }
        return t;
    }
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after trait argument");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_trait_struct(tname, arg, trait_compute(tname, &arg));
    /* nested suffixes (::value_type etc.) via seq-suffix machinery */
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        CppType out;
        if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
            advance();
            advance();
            return out;
        }
    }
    return t;
}

static CppType parse_bitset_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'bitset'");
    tpl_arg_depth++;
    CppExpr *sz = parse_assign_expr();
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after bitset size");
    int64_t n = -1;
    bool have_n = sz && eval_const(sz, &n);
    if (!have_n) n = -1;
    CppType t = cpp_type_scalar(TY_VOID);
    if (have_n) {
        t.struct_id = cpp_make_bitset_struct_for(n);
    } else {
        /* dependent size (inside a template): keep the expression */
        CppType wt = cpp_type_scalar(TY_U64);
        wt.ndims = 1;
        wt.dims[0] = -1;
        wt.size_expr = sz;
        t.struct_id = make_bitset_struct(wt, -1, sz);
    }
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        CppType out;
        if (apply_seq_suffix(t, tok_at(1)->text, &out)) {
            advance();
            advance();
            return out;
        }
    }
    return t;
}

static CppType parse_pair_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'pair'");
    CppType first = parse_tpl_component_type(line);
    expect(TOP_COMMA, "',' between pair types");
    CppType second = parse_tpl_component_type(line);
    if (!accept_gt()) cpp_die(line, "expected '>' after pair types");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_pair_struct(first, second);
    return t;
}


static int make_reviter_struct(CppType elem) {
    char key[256];
    elem_key(&elem, key, sizeof(key));
    char name[320];
    snprintf(name, sizeof(name), "__cf_reviter_%s", key);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_reviter = true;
    s->vec_elem = elem;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "ptr");
    f->type = elem;
    f->type.is_ref = 0;
    f->type.ref_kind = 0;
    f->type.ndims = 0;
    f->type.ptr++;
    f->size = 8;
    f->offset = 0;
    s->nfields = 1;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}


static int make_string_struct(void) {
    int existing = cpp_struct_find(P, "__cf_string");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_string", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_string = true;
    s->vec_elem = cpp_type_scalar(TY_I8);
    CppType data_t = cpp_type_scalar(TY_I8);
    data_t.ptr = 1;
    struct { const char *n; CppType t; } fields[3];
    fields[0].n = "data"; fields[0].t = data_t;
    fields[1].n = "size"; fields[1].t = cpp_type_scalar(TY_U64);
    fields[2].n = "capacity"; fields[2].t = cpp_type_scalar(TY_U64);
    s->nfields = 3;
    s->align = 8;
    for (int i = 0; i < 3; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 24;
    register_struct_ir(s);
    return id;
}

int cpp_make_string_struct_for(void) { return make_string_struct(); }

/* std::regex_traits<CharT>: nested char_type/string_type/locale_type */
static int make_regex_traits_struct(CppType elem) {
    char ek[128];
    elem_key(&elem, ek, sizeof(ek));
    char name[256];
    snprintf(name, sizeof(name), "__cf_regex_traits_%s", ek);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->size = 8;
    s->align = 8;
    s->is_regex_traits = true;
    register_struct_ir(s);
    typedef_add(name, elem);
    {
        char qn[640];
        snprintf(qn, sizeof(qn), "%s::char_type", name);
        typedef_add(qn, elem);
        CppType st9 = cpp_type_scalar(TY_VOID);
        st9.struct_id = make_string_struct();
        st9.template_param = -1;
        snprintf(qn, sizeof(qn), "%s::string_type", name);
        typedef_add(qn, st9);
        int loc9 = struct_find_qname("std::locale");
        CppType lt9 = cpp_type_scalar(TY_VOID);
        if (loc9 >= 0) {
            lt9.struct_id = loc9;
        } else {
            lt9.struct_id = struct_new("__cf_locale", false) - P->structs;
            P->structs[lt9.struct_id].size = 8;
            P->structs[lt9.struct_id].align = 8;
            register_struct_ir(&P->structs[lt9.struct_id]);
        }
        lt9.template_param = -1;
        snprintf(qn, sizeof(qn), "%s::locale_type", name);
        typedef_add(qn, lt9);
    }
    return id;
}

/* std::stringstream: string buffer (field 0, string layout) + get-pos */
static int make_stringstream_struct(void) {
    int existing = cpp_struct_find(P, "__cf_stringstream");
    if (existing >= 0) return existing;
    int str_id = make_string_struct();
    CppStruct *s = struct_new("__cf_stringstream", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_stringstream = true;
    CppType buft = cpp_type_scalar(TY_VOID);
    buft.struct_id = str_id;
    s->nfields = 3;
    s->align = 8;
    {
        CppField *f = &s->fields[0];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__buf");
        f->type = buft;
        f->size = 24;
        f->offset = 0;
    }
    {
        CppField *f = &s->fields[1];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__pos");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 24;
    }
    {
        CppField *f = &s->fields[2];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__state");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 32;
    }
    {
        CppField *f = &s->fields[3];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_rdbuf");
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        f->type = vp;
        f->size = 8;
        f->offset = 40;
    }
    {
        CppField *f = &s->fields[4];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__putpos");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 48;
    }
    s->nfields = 5;
    s->size = 56;
    register_struct_ir(s);
    return id;
}

int cpp_make_stringstream_struct_for(void) { return make_stringstream_struct(); }

/* std::ios / ios_base: stringstream layout + rdbuf slot at offset 40 */
static int make_ios_struct(void) {
    int existing = cpp_struct_find(P, "__cf_ios");
    if (existing >= 0) return existing;
    int str_id = make_string_struct();
    CppStruct *s = struct_new("__cf_ios", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_stringstream = true;
    s->is_ios = true;
    CppType buft = cpp_type_scalar(TY_VOID);
    buft.struct_id = str_id;
    buft.template_param = -1;
    s->nfields = 5;
    s->align = 8;
    {
        CppField *f = &s->fields[0];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__buf");
        f->type = buft;
        f->size = 24;
        f->offset = 0;
    }
    {
        CppField *f = &s->fields[1];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__pos");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 24;
    }
    {
        CppField *f = &s->fields[2];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__state");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 32;
    }
    {
        CppField *f = &s->fields[3];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_rdbuf");
        CppType vp = cpp_type_scalar(TY_VOID);
        vp.ptr = 1;
        vp.template_param = -1;
        f->type = vp;
        f->size = 8;
        f->offset = 40;
    }
    {
        CppField *f = &s->fields[4];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "__putpos");
        f->type = cpp_type_scalar(TY_U64);
        f->size = 8;
        f->offset = 48;
    }
    s->size = 56;
    register_struct_ir(s);
    return id;
}

int cpp_make_ios_struct_for(void) { return make_ios_struct(); }

/* std::basic_streambuf<CharT> / std::streambuf: opaque buffer holder */
static int make_streambuf_struct(CppType elem) {
    char k1[200], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_streambuf_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_streambuf = true;
    s->vec_elem = elem;
    s->nfields = 1;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "_M_buf");
    CppType vp = cpp_type_scalar(TY_VOID);
    vp.ptr = 1;
    vp.template_param = -1;
    f->type = vp;
    f->size = 8;
    f->offset = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}

int cpp_make_streambuf_struct_for(CppType elem) {
    return make_streambuf_struct(elem);
}

static int make_sentry_struct(void) {
    int existing = cpp_struct_find(P, "__cf_sentry");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_sentry", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_sentry = true;
    s->nfields = 1;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "_M_ok");
    f->type = cpp_type_scalar(TY_I64);
    f->size = 8;
    f->offset = 0;
    s->align = 8;
    s->size = 8;
    register_struct_ir(s);
    return id;
}

int cpp_make_sentry_struct_for(void) { return make_sentry_struct(); }

/* std::fstream family: stringstream layout + FILE* at offset 56 */
static int make_fstream_struct(void) {
    int existing = cpp_struct_find(P, "__cf_fstream");
    if (existing >= 0) return existing;
    int base = make_stringstream_struct();
    /* clone the stringstream layout under the fstream flag */
    CppStruct *s = struct_new("__cf_fstream", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    *s = P->structs[base];
    s->is_fstream = true;
    snprintf(s->name, sizeof(s->name), "%s", "__cf_fstream");
    s->nfields = 6;
    CppField *f = &s->fields[5];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "_M_file");
    CppType vp = cpp_type_scalar(TY_VOID);
    vp.ptr = 1;
    vp.template_param = -1;
    f->type = vp;
    f->size = 8;
    f->offset = 56;
    s->size = 64;
    s->ir_id = (int)g_cf.struct_count++;
    register_struct_ir(s);
    return id;
}

/* std::quoted proxy: target address, delimiter, escape, target kind */
static int make_quoted_struct(void) {
    int existing = cpp_struct_find(P, "__cf_quoted");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_quoted", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_quoted = true;
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.ptr = 1;
    s->nfields = 4;
    s->align = 8;
    for (int i = 0; i < 4; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", i == 0 ? "__target" : i == 1 ? "__delim" : i == 2 ? "__escape" : "__kind");
        f->type = i == 0 ? pt : cpp_type_scalar(TY_I64);
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 32;
    register_struct_ir(s);
    return id;
}

int cpp_make_quoted_struct_for(void) { return make_quoted_struct(); }

/* std::string type with optional ::size_type/::iterator/etc suffix */
static CppType parse_string_type(void) {
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        char suffix[128];
        cf_str_copy(suffix, sizeof(suffix), tok_at(1)->text);
        if (!strcmp(suffix, "size_type") || !strcmp(suffix, "difference_type")) {
            advance();
            advance();
            return cpp_type_scalar(TY_U64);
        }
        if (!strcmp(suffix, "iterator") || !strcmp(suffix, "const_iterator") ||
            !strcmp(suffix, "reverse_iterator") || !strcmp(suffix, "const_reverse_iterator")) {
            advance();
            advance();
            if (strstr(suffix, "reverse")) {
                CppType it = cpp_type_scalar(TY_VOID);
                it.struct_id = make_reviter_struct(cpp_type_scalar(TY_I8));
                return it;
            }
            CppType it = cpp_type_scalar(TY_I8);
            it.ptr = 1;
            return it;
        }
        if (!strcmp(suffix, "value_type")) {
            advance();
            advance();
            return cpp_type_scalar(TY_I8);
        }
        if (!strcmp(suffix, "reference")) {
            advance();
            advance();
            CppType r = cpp_type_scalar(TY_I8);
            r.is_ref = 1;
            r.ref_kind = 1;
            return r;
        }
        if (!strcmp(suffix, "pointer")) {
            advance();
            advance();
            CppType p = cpp_type_scalar(TY_I8);
            p.ptr = 1;
            return p;
        }
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_string_struct();
    return t;
}

static int make_array_struct(CppType elem, CppExpr *size_expr, int64_t const_n) {
    char key[256];
    elem_key(&elem, key, sizeof(key));
    char name[320];
    if (const_n >= 0)
        snprintf(name, sizeof(name), "__cf_array_%s_%lld", key, (long long)const_n);
    else
        snprintf(name, sizeof(name), "__cf_array_%s_x%d", key, P->nstruct);
    int existing = const_n >= 0 ? cpp_struct_find(P, name) : -1;
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_array = true;
    s->vec_elem = elem;
    /* single array field */
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "elems");
    f->type = elem;
    f->type.ndims = 1;
    f->type.dims[0] = const_n >= 0 ? (int32_t)const_n : -1;
    f->type.size_expr = size_expr;
    f->type.ptr = elem.ptr;
    uint32_t esz = cpp_type_size(&elem);
    uint32_t al = cpp_type_align(&elem);
    uint32_t n = const_n >= 0 ? (uint32_t)const_n : 0;
    f->size = esz * n;
    f->offset = 0;
    s->nfields = 1;
    s->align = al ? al : 1;
    s->size = f->size;
    register_struct_ir(s);
    (void)make_reviter_struct(elem);
    return id;
}

int cpp_make_array_struct_for(CppType elem, int64_t n) {
    return make_array_struct(elem, NULL, n);
}
int cpp_make_pair_struct_for(CppType first, CppType second) { return make_pair_struct(first, second); }
int cpp_make_seq_struct_for(CppType elem, int kind) { return make_seq_struct(elem, kind == 0 ? "list" : kind == 1 ? "set" : kind == 3 ? "forward_list" : kind == 4 ? "initializer_list" : kind == 5 ? "deque" : kind == 6 ? "queue" : kind == 7 ? "stack" : kind == 8 ? "priority_queue" : kind == 9 ? "unordered_set" : kind == 10 ? "unordered_map" : kind == 11 ? "multiset" : kind == 12 ? "multimap" : kind == 13 ? "unordered_multimap" : kind == 14 ? "unordered_multiset" : "map", kind); }

/* container node_type: { pair-or-value _M_pair; bool _M_empty; } */
static int make_node_type_struct(CppType elem) {
    char k1[200], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_node_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_node_handle = true;
    s->vec_elem = elem;
    s->nfields = 2;
    s->align = 8;
    {
        CppField *f = &s->fields[0];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_pair");
        f->type = elem;
        f->size = cpp_type_size(&elem);
        f->offset = 0;
    }
    {
        CppField *f = &s->fields[1];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "_M_empty");
        CppType bt = cpp_type_scalar(TY_I64);
        bt.template_param = -1;
        f->type = bt;
        f->size = 8;
        uint32_t esz = cpp_type_size(&elem);
        s->size = (esz + 7) & ~7u;
        f->offset = s->size;
        s->size += 8;
    }
    register_struct_ir(s);
    return id;
}

int cpp_make_node_type_struct_for(CppType elem) {
    return make_node_type_struct(elem);
}

/* insert_return_type: { iterator _M_it; bool _M_inserted; node_type _M_node; } */
static int make_insert_return_struct(CppType elem) {
    char k1[200], name[320];
    elem_key(&elem, k1, sizeof(k1));
    snprintf(name, sizeof(name), "__cf_insret_%s", k1);
    int existing = cpp_struct_find(P, name);
    if (existing >= 0) return existing;
    int node_sid = make_node_type_struct(elem);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->vec_elem = elem;
    s->nfields = 3;
    s->align = 8;
    {
        CppField *f = &s->fields[0];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "position");
        CppType it = elem;
        it.is_ref = 0;
        it.ref_kind = 0;
        it.ptr = 1;
        it.ndims = 0;
        it.dims[0] = 0;
        f->type = it;
        f->size = 8;
        f->offset = 0;
    }
    {
        CppField *f = &s->fields[1];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "inserted");
        f->type = cpp_type_scalar(TY_I64);
        f->size = 8;
        f->offset = 8;
    }
    {
        CppField *f = &s->fields[2];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", "node");
        CppType nt = cpp_type_scalar(TY_VOID);
        nt.struct_id = node_sid;
        nt.template_param = -1;
        f->type = nt;
        f->size = cpp_type_size(&nt);
        f->offset = 16;
    }
    s->size = 16 + cpp_type_size(&s->fields[2].type);
    s->size = (s->size + 7) & ~7u;
    register_struct_ir(s);
    return id;
}

int cpp_make_insert_return_struct_for(CppType elem) {
    return make_insert_return_struct(elem);
}

static int make_bitset_struct(CppType words_field_type, int64_t n, CppExpr *size_expr) {
    (void)size_expr; /* carried in words_field_type.size_expr */
    char name[320];
    if (n >= 0) snprintf(name, sizeof(name), "__cf_bitset_%lld", (long long)n);
    else snprintf(name, sizeof(name), "__cf_bitset_dep_%d", P->nstruct);
    int existing = n >= 0 ? cpp_struct_find(P, name) : -1;
    if (existing >= 0) return existing;
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_bitset = true;
    s->aux_n = n;
    CppField *f = &s->fields[0];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", "words");
    f->type = words_field_type;
    f->size = cpp_type_size(&words_field_type);
    f->offset = 0;
    s->nfields = 1;
    s->align = 8;
    s->size = f->size ? f->size : 8;
    register_struct_ir(s);
    return id;
}

int cpp_make_bitset_struct_for(int64_t n) {
    int64_t nw = (n + 63) / 64;
    if (nw < 1) nw = 1;
    CppType wt = cpp_type_scalar(TY_U64);
    wt.ndims = 1;
    wt.dims[0] = (int32_t)nw;
    return make_bitset_struct(wt, n, NULL);
}

static int bitref_struct_id_cached = -1;
int cpp_make_typeinfo_struct_for(void) {
    int existing = cpp_struct_find(P, "__cf_typeinfo");
    if (existing >= 0) return existing;
    CppStruct *s = struct_new("__cf_typeinfo", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_typeinfo = true;
    CppType np = cpp_type_scalar(TY_I8);
    np.ptr = 1;
    CppField *f0 = &s->fields[0];
    memset(f0, 0, sizeof(*f0));
    snprintf(f0->name, sizeof(f0->name), "%s", "name");
    f0->type = np;
    f0->size = 8;
    f0->offset = 0;
    CppField *f1 = &s->fields[1];
    memset(f1, 0, sizeof(*f1));
    snprintf(f1->name, sizeof(f1->name), "%s", "tag");
    f1->type = cpp_type_scalar(TY_I64);
    f1->size = 8;
    f1->offset = 8;
    s->nfields = 2;
    s->align = 8;
    s->size = 16;
    register_struct_ir(s);
    return id;
}

int cpp_bitref_struct_id(void) {
    if (bitref_struct_id_cached >= 0) return bitref_struct_id_cached;
    CppStruct *s = struct_new("__cf_bitref", false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->is_bitref = true;
    CppType wp = cpp_type_scalar(TY_VOID);
    wp.ptr = 1;
    struct { const char *n; CppType t; } fields[2];
    fields[0].n = "word";
    fields[0].t = wp;
    fields[1].n = "mask";
    fields[1].t = cpp_type_scalar(TY_U64);
    s->nfields = 2;
    s->align = 8;
    for (int i = 0; i < 2; i++) {
        CppField *f = &s->fields[i];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", fields[i].n);
        f->type = fields[i].t;
        f->size = 8;
        f->offset = (uint32_t)i * 8;
    }
    s->size = 16;
    register_struct_ir(s);
    bitref_struct_id_cached = id;
    return id;
}


/* Parse `<Elem, N>` after a consumed `array` name, plus optional
 * `::value_type`/`::size_type`/`::iterator` suffix. */
static CppType parse_array_type(void) {
    int line = cur()->line;
    expect(TOP_LT, "'<' after 'array'");
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType elem = parse_decl_type(&flags, &defined);
    while (accept(TOP_STAR)) elem.ptr++;
    if (accept(TOP_LAND)) { elem.is_ref = 1; elem.ref_kind = 2; } else if (accept(TOP_AMP)) { elem.is_ref = 1; elem.ref_kind = 1; }
    if (elem.base == 0xFFFE)
        cpp_die(line, "array of this element type is not supported yet");
    if (!accept(TOP_COMMA))
        cpp_die(line, "std::array requires <T, N>");
    tpl_arg_depth++;
    CppExpr *size_expr = parse_assign_expr();
    tpl_arg_depth--;
    if (!accept_gt()) cpp_die(line, "expected '>' after array arguments");
    int64_t const_n = -1;
    int64_t v;
    if (eval_const(size_expr, &v)) const_n = v;
    if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
        char suffix[128];
        cf_str_copy(suffix, sizeof(suffix), tok_at(1)->text);
        if (!strcmp(suffix, "size_type") || !strcmp(suffix, "difference_type")) {
            advance();
            advance();
            return cpp_type_scalar(TY_U64);
        }
        if (!strcmp(suffix, "iterator") || !strcmp(suffix, "const_iterator")) {
            advance();
            advance();
            CppType it = elem;
            it.is_ref = 0;
            it.ref_kind = 0;
            it.ptr++;
            it.ndims = 0;
            return it;
        }
        if (!strcmp(suffix, "reverse_iterator") || !strcmp(suffix, "const_reverse_iterator")) {
            advance();
            advance();
            CppType it = cpp_type_scalar(TY_VOID);
            it.struct_id = make_reviter_struct(elem);
            return it;
        }
        if (!strcmp(suffix, "value_type")) {
            advance();
            advance();
            return elem;
        }
        if (!strcmp(suffix, "reference")) {
            advance();
            advance();
            CppType r = elem;
            r.is_ref = 1;
            r.ref_kind = 1;
            return r;
        }
        if (!strcmp(suffix, "pointer")) {
            advance();
            advance();
            CppType p = elem;
            p.ptr++;
            return p;
        }
    }
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_array_struct(elem, const_n >= 0 ? NULL : size_expr, const_n);
    return t;
}

static bool is_stl_name(const char *w) {
    static const char *stl_names[] = {
        "vector", "string", "wstring", "basic_string", "map", "set", "unordered_map",
        "unordered_set", "unordered_map", "unordered_multiset", "unordered_multimap",
        "multiset", "multimap",
        "list", "forward_list", "initializer_list", "bitset", "deque", "queue", "stack", "priority_queue", "pair", "complex", "valarray", "type_index",
        "common_type", "integer_sequence", "make_integer_sequence",
        "integral_constant", "tuple_size", "reverse_iterator", "const_reverse_iterator",
        "codecvt_utf8", "codecvt_utf16", "codecvt_utf32", "codecvt_utf8_utf16",
        "codecvt", "wstring_convert", "wbuffer_convert",
        "shared_ptr", "unique_ptr", "weak_ptr",
        "regex", "match_results", "cmatch", "regex_constants",
        "is_integral", "is_signed", "is_unsigned", "is_floating_point",
        "is_class", "is_union", "is_scalar", "is_object", "is_fundamental",
        "is_enum", "is_trivial", "is_standard_layout",
        "tuple", "array", "shared_ptr", "unique_ptr", "weak_ptr",
        "ostream", "istream", "iostream", "stringstream", "wstringstream", "fstream",
        "istringstream", "ostringstream", "basic_istringstream", "basic_ostringstream", "basic_stringstream",
        "ifstream", "ofstream", "function", "packaged_task", "reference_wrapper",
        "back_insert_iterator", "front_insert_iterator", "insert_iterator",
        "istream_iterator", "ostream_iterator", "wostringstream", "wistringstream",
        "wistream", "wostream", "wiostream",
        "ios", "ios_base", "streambuf", "basic_streambuf", "fstream", "wifstream",
        "wofstream", "wfstream", "optional", "variant",
        "condition_variable", "condition_variable_any", "mutex", "timed_mutex",
        "recursive_mutex", "recursive_timed_mutex", "locale", "pointer_safety",
        "default_delete", "regex_traits", "basic_regex", "move_iterator",
        "messages_base", "mbstate_t", "cv_status", "get_pointer_safety",
        NULL
    };
    for (int i = 0; stl_names[i]; i++)
        if (!strcmp(w, stl_names[i])) return true;
    return false;
}

static const char *op_token_text(int kind) {
    switch (kind) {
    case TOP_PLUS: return "+";
    case TOP_MINUS: return "-";
    case TOP_STAR: return "*";
    case TOP_SLASH: return "/";
    case TOP_PERCENT: return "%";
    case TOP_EQ: return "==";
    case TOP_NE: return "!=";
    case TOP_LT: return "<";
    case TOP_GT: return ">";
    case TOP_LE: return "<=";
    case TOP_GE: return ">=";
    case TOP_LSHIFT: return "<<";
    case TOP_RSHIFT: return ">>";
    case TOP_LAND: return "&&";
    case TOP_LOR: return "||";
    case TOP_AMP: return "&";
    case TOP_PIPE: return "|";
    case TOP_CARET: return "^";
    case TOP_BANG: return "!";
    case TOP_TILDE: return "~";
    case TOP_INC: return "++";
    case TOP_DEC: return "--";
    case TOP_ASSIGN: return "=";
    case TOP_ARROW: return "->";
    case TOP_PLUSEQ: return "+=";
    case TOP_MINUSEQ: return "-=";
    case TOP_STAREQ: return "*=";
    case TOP_SLASHEQ: return "/=";
    case TOP_PERCENTEQ: return "%=";
    case TOP_AMPEQ: return "&=";
    case TOP_PIPEEQ: return "|=";
    case TOP_CARETEQ: return "^=";
    case TOP_LSHIFTEQ: return "<<=";
    case TOP_RSHIFTEQ: return ">>=";
    default: return NULL;
    }
}

/* Cursor is at the token after `operator`; appends the operator symbol
 * to buf (which currently holds "operator"). */
static void append_operator_name(char *buf, size_t cap) {
    if (cur()->kind == TOP_LBRACK) {
        advance();
        expect(TOP_RBRACK, "']' in operator[]");
        strncat(buf, "[]", cap - strlen(buf) - 1);
        return;
    }
    if (cur()->kind == TOP_LPAREN) {
        advance();
        expect(TOP_RPAREN, "')' in operator()");
        strncat(buf, "()", cap - strlen(buf) - 1);
        return;
    }
    if (cur()->kind == TOP_IDENT && (!strcmp(cur()->text, "new") || !strcmp(cur()->text, "delete"))) {
        strncat(buf, " ", cap - strlen(buf) - 1);
        strncat(buf, cur()->text, cap - strlen(buf) - 1);
        advance();
        if (accept(TOP_LBRACK)) {
            expect(TOP_RBRACK, "']' in operator new[]");
            strncat(buf, "[]", cap - strlen(buf) - 1);
        }
        return;
    }
    if (cur()->kind == TOP_STR) {
        /* user-defined literal operator: operator""_suffix (the
         * suffix is a separate identifier token after the string) */
        strncat(buf, "\"\"", cap - strlen(buf) - 1);
        advance();
        if (cur()->kind == TOP_IDENT) {
            strncat(buf, cur()->text, cap - strlen(buf) - 1);
            advance();
        }
        return;
    }
    const char *txt = op_token_text(cur()->kind);
    if (!txt) cpp_die(cur()->line, "conversion operators are not supported yet");
    strncat(buf, txt, cap - strlen(buf) - 1);
    advance();
}

/* Register a member function (or ctor) parsed inside an aggregate body.
 * ptype is the (already parsed) return/base type, d the declarator pieces
 * collected by the caller. The implicit `this` parameter is prepended. */
static CppFunction *fn_register(void);
static CppGlobal *global_register(void);
static bool parse_params(CppParam *params, int *nparams, bool *variadic);

static CppFunction *register_member_function(CppStruct *self, CppType ret_type,
                                             const char *name, bool is_ctor,
                                             CppParam *params, int nparams,
                                             bool variadic, CppStmt *body,
                                             bool defined, bool defaulted,
                                             CppCtorInit *inits, int ninits,
                                             uint8_t access, bool is_virtual,
                                             bool is_static_member, int line) {
    if (self->nmethods >= 64)
        cpp_die(line, "too many member functions in '%s'", self->name);
    CppFunction *fn = fn_register();
    snprintf(fn->name, sizeof(fn->name), "%s", name);
    snprintf(fn->ns, sizeof(fn->ns), "%s", self->name);
    fn->is_method = true;
    fn->is_ctor = is_ctor;
    fn->access = access;
    fn->is_virtual = is_virtual;
    fn->is_static_member = is_static_member;
    fn->linkage = is_static_member ? 1 : 0;
    if (is_virtual) self->has_virtual = true;
    fn->ns_id = self->ns_id;
    fn->this_struct = (int)(self - P->structs);
    fn->ret = ret_type;
    if (is_ctor) fn->ret = cpp_type_scalar(TY_VOID);
    if (is_static_member) {
        fn->nparams = nparams;
        for (int i = 0; i < nparams; i++) fn->params[i] = params[i];
    } else {
        /* prepend `this` */
        fn->params[0].type = cpp_type_scalar(TY_VOID);
        fn->params[0].type.struct_id = fn->this_struct;
        fn->params[0].type.ptr = 1;
        snprintf(fn->name, sizeof(fn->name), "%s", name);
        snprintf(fn->params[0].name, sizeof(fn->params[0].name), "this");
        fn->nparams = nparams + 1;
        for (int i = 0; i < nparams; i++) fn->params[i + 1] = params[i];
    }
    fn->variadic = variadic;
    fn->body = body;
    fn->defined = defined;
    fn->defaulted = defaulted;
    for (int i = 0; i < ninits && i < 32; i++) fn->ctor_inits[i] = inits[i];
    fn->nctor_inits = ninits < 32 ? ninits : 32;
    cpp_mangle_function(fn, fn->mangled, sizeof(fn->mangled));
    self->method_ids[self->nmethods++] = (int)(fn - P->fns);
    if (name[0] == '~') self->dtor_fn = (int)(fn - P->fns);
    return fn;
}

/* Parse members of an aggregate body (cursor after '{'). Data members are
 * laid out; member functions/ctors are registered on the struct. */
static int register_fn_sig(CppParam *params, int nparams, bool variadic) {
    if (P->nfn_sig == P->fn_sig_cap) {
        P->fn_sig_cap = P->fn_sig_cap ? P->fn_sig_cap * 2 : 16;
        P->fn_sigs = realloc(P->fn_sigs, (size_t)P->fn_sig_cap * sizeof(CppFnSig));
    }
    int id = P->nfn_sig++;
    CppFnSig *s = &P->fn_sigs[id];
    memset(s, 0, sizeof(*s));
    s->ret = cpp_type_scalar(TY_VOID);
    s->nparams = nparams;
    s->variadic = variadic;
    for (int i = 0; i < nparams; i++) s->params[i] = params[i].type;
    return id + 1;
}

static void apply_fn_sig_ret(int fn_sig_id, CppType base, int ret_ptr, int ret_ref) {
    if (fn_sig_id <= 0) return;
    CppFnSig *sig = &P->fn_sigs[fn_sig_id - 1];
    sig->ret = base;
    sig->ret.ptr += ret_ptr;
    sig->ret.fn_sig = 0;
    if (ret_ref) { sig->ret.is_ref = 1; sig->ret.ref_kind = ret_ref; }
}

static CppType parse_function_sig_type(bool packaged) {
    int ln = cur()->line;
    expect(TOP_LT, packaged ? "'<' after packaged_task" : "'<' after function");
    CppType sigt = parse_tpl_component_type(ln);
    if (cur()->kind == TOP_LPAREN) {
        /* function type R(Args...): register the signature */
        CppParam ps[CPP_MAX_PARAMS];
        int np = 0;
        bool var = false;
        parse_params(ps, &np, &var);
        int fs = register_fn_sig(ps, np, var);
        apply_fn_sig_ret(fs, sigt, 0, 0);
        sigt = cpp_type_scalar(TY_VOID);
        sigt.fn_sig = fs;
        sigt.template_param = -1;
    }
    if (!accept_gt())
        cpp_die(ln, "expected '>' after function signature");
    if (!sigt.fn_sig)
        cpp_die(ln, packaged ? "packaged_task requires a function type"
                             : "function requires a function type");
    CppType t = cpp_type_scalar(TY_VOID);
    t.struct_id = make_function_struct_for(sigt.fn_sig, packaged);
    t.template_param = -1;
    return t;
}

/* Does this expression mention an active value template parameter?
 * (dependent array sizes in class templates defer via size_expr) */
static bool expr_uses_tpl_value_param(CppExpr *e) {
    if (!e) return false;
    if ((e->kind == CE_IDENT || e->kind == CE_SCOPE_IDENT)) {
        for (int pi = 0; pi < tpl_active_count; pi++)
            if (tpl_active_is_value[pi] && !strcmp(e->name, tpl_active_names[pi]))
                return true;
        return false;
    }
    if (expr_uses_tpl_value_param(e->a)) return true;
    if (expr_uses_tpl_value_param(e->b)) return true;
    if (expr_uses_tpl_value_param(e->c)) return true;
    for (int i = 0; i < e->nargs && i < 8; i++)
        if (expr_uses_tpl_value_param(e->args[i])) return true;
    return false;
}

typedef struct {
    char name[256];
    CppType type;
    bool is_function;
    CppParam params[CPP_MAX_PARAMS];
    int nparams;
    bool variadic;
    CppExpr *size_exprs[CPP_MAX_DIMS];
    int nsize;
    int fn_sig;        /* function-pointer signature id + 1, 0 = none */
    CppType trail_ret;
    bool has_trail_ret;
    int fn_ret_ptr;    /* stars before the parenthesised declarator (return ptrs) */
    int fn_ret_ref;    /* ref kind before the parens, for the return type */
    bool is_conv;
    bool is_noexcept;
    bool is_const_method;
    CppType conv_type;
    /* template-id arguments captured on the final declarator segment
     * (variable-template partial specializations: vt<T, T>) */
    CppType tpl_pat_args[8];
    int64_t tpl_pat_vals[8];
    uint8_t tpl_pat_isval[8];
    CppExpr *tpl_pat_exprs[8];
    int tpl_pat_n;
    /* arguments of the first owner segment (Class<...>::member) */
    CppType own_args[8];
    int64_t own_vals[8];
    uint8_t own_isval[8];
    CppExpr *own_exprs[8];
    int own_n;
} Declarator;

static void parse_declarator(Declarator *d, bool allow_function);

static void inherit_ctor(CppFunction *fn, int sid, const char *base, const char *derived) {
    fn->this_struct = sid;
    fn->is_inherited_ctor = true;
    cf_str_copy(fn->name, sizeof(fn->name), derived);
    if (fn->nparams) fn->params[0].type.struct_id = sid;
    char *last = strrchr(fn->ns, ':');
    last = last ? last + 1 : fn->ns;
    if (!strcmp(last, base))
        cf_str_copy(last, sizeof(fn->ns) - (size_t)(last - fn->ns), derived);
}

static void parse_aggregate_members(int sidx) {
    int saved_parsing_struct = parsing_struct_id;
    parsing_struct_id = sidx;
    CppStruct *s = &P->structs[sidx];
    uint8_t cur_access = s->is_class ? CPP_ACC_PRIVATE : CPP_ACC_PUBLIC;
    while (cur()->kind != TOP_RBRACE && cur()->kind != TOP_EOF) {
        s = &P->structs[sidx]; /* member parses may realloc P->structs */
        /* access labels */
        if ((is_ident("public") || is_ident("private") || is_ident("protected")) &&
            tok_at(1)->kind == TOP_COLON) {
            cur_access = is_ident("public") ? CPP_ACC_PUBLIC
                         : is_ident("private") ? CPP_ACC_PRIVATE : CPP_ACC_PROTECTED;
            advance();
            advance();
            continue;
        }
        if (accept(TOP_SEMI)) continue;
        if (is_ident("static_assert") || is_ident("_Static_assert")) {
            advance();
            char smsg[128];
            CppExpr *scond = parse_static_assert_tail(cur()->line, smsg, sizeof(smsg));
            check_static_assert_now(scond, smsg, cur()->line);
            continue;
        }
        if (is_ident("friend")) {
            advance();
            if (is_ident("template"))
                cpp_die(cur()->line, "friend templates are not supported yet");
            if (accept_ident("class") || accept_ident("struct")) {
                if (cur()->kind == TOP_IDENT && s->nfriends < 16)
                    cf_str_copy(s->friends[s->nfriends++], sizeof(s->friends[0]), cur()->text);
                while (cur()->kind == TOP_IDENT) advance();
                expect(TOP_SEMI, "';' after friend class declaration");
                continue;
            }
            /* friend function: declared in the enclosing namespace, no this */
            {
                SpecFlags ff;
                memset(&ff, 0, sizeof(ff));
                bool fdef = false;
                CppType fret = parse_decl_type(&ff, &fdef);
                CppType ftype = fret;
                while (accept(TOP_STAR)) ftype.ptr++;
                if (accept(TOP_LAND)) { ftype.is_ref = 1; ftype.ref_kind = 2; }
                else if (accept(TOP_LAND)) { ftype.is_ref = 1; ftype.ref_kind = 2; } else if (accept(TOP_AMP)) { ftype.is_ref = 1; ftype.ref_kind = 1; }
                if (cur()->kind != TOP_IDENT)
                    cpp_die(cur()->line, "expected friend function name");
                char fname[256];
                snprintf(fname, sizeof(fname), "%s", cur()->text);
                advance();
                if (!strcmp(fname, "operator")) append_operator_name(fname, sizeof(fname));
                CppParam fparams[CPP_MAX_PARAMS];
                int fnp = 0;
                bool fvar = false;
                parse_params(fparams, &fnp, &fvar);
                accept_ident("const");
                bool fnoex = accept_ident("noexcept");
                if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
                skip_throw_spec();
                CppStmt *fbody = NULL;
                bool fdefined = false;
                if (accept(TOP_ASSIGN)) { advance(); expect(TOP_SEMI, "';' after friend declaration"); }
                else if (cur()->kind == TOP_SEMI) advance();
                else if (cur()->kind == TOP_LBRACE) { fbody = parse_stmt(); fdefined = true; }
                else cpp_die(cur()->line, "expected friend function body or ';'");
                CppFunction *fn = fn_register();
                fn->is_noexcept = fnoex;
                cf_str_copy(fn->name, sizeof(fn->name), fname);
                cpp_ns_path(P, P->parse_cur_ns, fn->ns, sizeof(fn->ns), false);
                fn->ns_id = P->parse_cur_ns;
                fn->ret = ftype;
                fn->nparams = fnp;
                for (int i = 0; i < fnp; i++) fn->params[i] = fparams[i];
                fn->variadic = fvar;
                fn->body = fbody;
                fn->defined = fdefined;
                cpp_mangle_function(fn, fn->mangled, sizeof(fn->mangled));
                if (s->nfriends < 16)
                    cf_str_copy(s->friends[s->nfriends++], sizeof(s->friends[0]), fname);
                continue;
            }
        }
        if (is_ident("template")) {
            /* member template: function/ctor template inside a class */
            int mline = cur()->line;
            advance();
            expect(TOP_LT, "'<' after 'template'");
            int saved_mcnt = tpl_active_count;
            char saved_mnames[16][128];
            bool saved_mval[16];
            memcpy(saved_mnames, tpl_active_names, sizeof(saved_mnames));
            memcpy(saved_mval, tpl_active_is_value, sizeof(saved_mval));
            CppTemplate mt;
            memset(&mt, 0, sizeof(mt));
            mt.proto_struct = -1;
            mt.member_of = (int)(s - P->structs);
            mt.member_param_base = tpl_active_count;
            if (!accept_gt()) {
                for (;;) {
                    if (mt.nparams >= CPP_MAX_TPL_PARAMS)
                        cpp_die(mline, "too many member template parameters");
                    int pi = mt.nparams;
                    memset(&mt.param_defaults[pi], 0, sizeof(CppType));
                    if (accept_ident("typename") || accept_ident("class")) {
                        mt.param_is_value[pi] = 0;
                    } else if (is_ident("template")) {
                        parse_template_template_head(mline);
                        mt.param_is_value[pi] = 0;
                        mt.param_is_tpl[pi] = 1;
                    } else {
                        SpecFlags pfl;
                        memset(&pfl, 0, sizeof(pfl));
                        bool pdef = false;
                        mt.param_defaults[pi] = parse_decl_type(&pfl, &pdef);
                        mt.param_is_value[pi] = 1;
                    }
                    if (cur()->kind == TOP_ELLIPSIS) {
                        advance();
                        mt.param_is_pack[pi] = 1;
                    }
                    if (cur()->kind == TOP_IDENT && !is_type_start_word(cur()->text)) {
                        cf_str_copy(mt.param_names[pi], sizeof(mt.param_names[0]), cur()->text);
                        advance();
                    }
                    if (tpl_active_count < 16) {
                        snprintf(tpl_active_names[tpl_active_count],
                                 sizeof(tpl_active_names[0]), "%s", mt.param_names[pi]);
                        tpl_active_is_value[tpl_active_count] = mt.param_is_value[pi] != 0;
                        tpl_active_count++;
                    }
                    mt.nparams++;
                    if (accept(TOP_ASSIGN)) {
                        if (mt.param_is_value[pi]) {
                            int saved_floor2 = tpl_arg_paren_floor;
                            tpl_arg_paren_floor = expr_paren_depth;
                            tpl_arg_depth++;
                            mt.param_value_exprs[pi] = parse_assign_expr();
                            tpl_arg_depth--;
                            tpl_arg_paren_floor = saved_floor2;
                        } else {
                            bool okd = false;
                            mt.param_defaults[pi] = parse_type_name(&okd);
                            if (!okd) cpp_die(mline, "expected default template argument type");
                            while (accept(TOP_STAR)) mt.param_defaults[pi].ptr++;
                        }
                        mt.has_param_default[pi] = true;
                    }
                    if (accept(TOP_COMMA)) continue;
                    if (accept_gt()) break;
                    cpp_die(mline, "expected ',' or '>' in member template parameter list");
                }
            }
            {
                /* nested class template: template <...> struct Inner { ... }; */
                bool nested_class9 = false;
                if (is_ident("struct") || is_ident("class") || is_ident("union")) {
                    int off9 = 1;
                    if (tok_at(off9)->kind == TOP_IDENT) off9++;
                    if (tok_at(off9)->kind == TOP_LT) {
                        int depth9 = 0;
                        while (tok_at(off9)->kind != TOP_EOF) {
                            int tk9 = tok_at(off9)->kind;
                            off9++;
                            if (tk9 == TOP_LT) depth9++;
                            else if (tk9 == TOP_GT) { if (--depth9 <= 0) break; }
                            else if (tk9 == TOP_RSHIFT) { depth9 -= 2; if (depth9 <= 0) break; }
                        }
                    }
                    int tk9 = tok_at(off9)->kind;
                    if (tk9 == TOP_LBRACE || tk9 == TOP_COLON || tk9 == TOP_SEMI)
                        nested_class9 = true;
                }
                if (nested_class9) {
                    SpecFlags nfl9;
                    memset(&nfl9, 0, sizeof(nfl9));
                    bool ndef9 = false;
                    CppType nct9 = parse_decl_type(&nfl9, &ndef9);
                    expect(TOP_SEMI, "';' after nested class template");
                    if (nct9.struct_id >= 0) {
                        P->structs[nct9.struct_id].is_tpl_prototype = true;
                        if (P->ntemplate == P->template_cap) {
                            P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                            P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                        }
                        int nti9 = P->ntemplate++;
                        CppTemplate *nt9 = &P->templates[nti9];
                        memset(nt9, 0, sizeof(*nt9));
                        nt9->is_class = true;
                        nt9->member_of = mt.member_of;
                        nt9->member_param_base = mt.member_param_base;
                        nt9->nparams = mt.nparams;
                        for (int pi9 = 0; pi9 < mt.nparams && pi9 < CPP_MAX_TPL_PARAMS; pi9++) {
                            nt9->param_is_value[pi9] = mt.param_is_value[pi9];
                            nt9->param_is_tpl[pi9] = mt.param_is_tpl[pi9];
                            nt9->param_defaults[pi9] = mt.param_defaults[pi9];
                            nt9->has_param_default[pi9] = mt.has_param_default[pi9];
                            nt9->param_value_exprs[pi9] = mt.param_value_exprs[pi9];
                            snprintf(nt9->param_names[pi9], sizeof(nt9->param_names[0]), "%s", mt.param_names[pi9]);
                        }
                        nt9->proto_struct = nct9.struct_id;
                        cf_str_copy(nt9->name, sizeof(nt9->name), P->structs[nct9.struct_id].name);
                        nt9->ns_id = P->structs[nct9.struct_id].ns_id;
                        P->structs[nct9.struct_id].tpl_template = nti9;
                    }
                    tpl_active_count = saved_mcnt;
                    memcpy(tpl_active_names, saved_mnames, sizeof(saved_mnames));
                    memcpy(tpl_active_is_value, saved_mval, sizeof(saved_mval));
                    continue;
                }
            }
            /* declarator: [ret] name(params) or ctor */
            SpecFlags mfl;
            memset(&mfl, 0, sizeof(mfl));
            bool mdef = false;
            CppType mbase = parse_decl_type(&mfl, &mdef);
            CppType mret = mbase;
            bool m_is_ctor = false;
            char mname[256] = "";
            if (mbase.struct_id == (int)(s - P->structs) && cur()->kind == TOP_LPAREN) {
                m_is_ctor = true;
                snprintf(mname, sizeof(mname), "%s", s->name);
                mret = cpp_type_scalar(TY_VOID);
            } else {
                while (accept(TOP_STAR)) { mret.ptr++; accept_ident("const"); }
                if (accept(TOP_LAND)) { mret.is_ref = 1; mret.ref_kind = 2; }
                else if (accept(TOP_AMP)) { mret.is_ref = 1; mret.ref_kind = 1; }
                if (cur()->kind != TOP_IDENT)
                    cpp_die(cur()->line, "expected member template name");
                snprintf(mname, sizeof(mname), "%s", cur()->text);
                advance();
                if (!strcmp(mname, "operator")) {
                    CppType ct;
                    if (try_parse_conversion_type(&ct)) {
                        char key[128];
                        elem_key(&ct, key, sizeof(key));
                        snprintf(mname, sizeof(mname), "operator#%s", key);
                        mret = ct;
                    } else {
                        append_operator_name(mname, sizeof(mname));
                    }
                }
                if (!strcmp(mname, s->name)) m_is_ctor = true;
            }
            if (cur()->kind != TOP_LPAREN && !m_is_ctor) {
                /* member variable template: static T data (= init)?; */
                CppExpr *vinit2 = NULL;
                if (accept(TOP_ASSIGN)) vinit2 = parse_assign_expr();
                else if (cur()->kind == TOP_LBRACE) vinit2 = parse_primary();
                expect(TOP_SEMI, "';' after member variable template");
                CppGlobal *g = global_register();
                int gi = (int)(g - P->globals);
                snprintf(g->name, sizeof(g->name), "%s", mname);
                g->ns_id = s->ns_id;
                cpp_ns_path(P, s->ns_id, g->ns, sizeof(g->ns), false);
                g->type = mret;
                g->init = vinit2;
                g->is_static = true;
                g->struct_id = (int)(s - P->structs);
                g->var_tmpl = P->ntemplate;
                g->var_owner = (int)(s - P->structs);
                g->var_nargs = -1;
                mt.is_variable = true;
                mt.is_class = false;
                mt.proto_global = gi;
                mt.var_owner = (int)(s - P->structs);
                mt.member_of = (int)(s - P->structs);
                snprintf(mt.name, sizeof(mt.name), "%s", mname);
                if (P->ntemplate == P->template_cap) {
                    P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                    P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                }
                P->templates[P->ntemplate++] = mt;
                tpl_active_count = saved_mcnt;
                memcpy(tpl_active_names, saved_mnames, sizeof(saved_mnames));
                memcpy(tpl_active_is_value, saved_mval, sizeof(saved_mval));
                continue;
            }
            CppParam mparams[CPP_MAX_PARAMS];
            int mnp = 0;
            bool mvar = false;
            parse_params(mparams, &mnp, &mvar);
            accept_ident("const");
            accept_ident("volatile");
            accept_ident("noexcept");
            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
            skip_throw_spec();
            accept_ident("override");
            accept_ident("final");
            CppCtorInit minits[32];
            int mninits = 0;
            memset(minits, 0, sizeof(minits));
            if (m_is_ctor)
                parse_ctor_init_list(minits, &mninits);
            CppStmt *mbody = NULL;
            bool mdefined = false, mdefaulted = false, mdeleted = false;
            if (accept(TOP_ASSIGN)) {
                mdefaulted = is_ident("default");
                mdeleted = is_ident("delete");
                advance();
                expect(TOP_SEMI, "';' after member template");
                mdefined = mdefaulted;
            } else if (cur()->kind == TOP_SEMI) {
                advance();
            } else if (cur()->kind == TOP_LBRACE) {
                mbody = parse_stmt();
                mdefined = true;
            } else cpp_die(cur()->line, "expected member template body or ';'");
            {
                CppFunction *pf = &mt.proto_fn;
                memset(pf, 0, sizeof(*pf));
                pf->core = -1;
                pf->extern_id = -1;
                pf->is_tpl_prototype = true;
                pf->is_ctor = m_is_ctor;
                snprintf(pf->name, sizeof(pf->name), "%s", mname);
                pf->ret = mret;
                if (m_is_ctor) pf->ret = cpp_type_scalar(TY_VOID);
                pf->ns_id = s->ns_id;
                pf->this_struct = (int)(s - P->structs);
                pf->access = cur_access;
                pf->is_virtual = mfl.is_virtual;
                pf->is_static_member = mfl.is_static;
                pf->variadic = mvar;
                pf->body = mbody;
                pf->defined = mdefined;
                pf->defaulted = mdefaulted;
                pf->is_deleted = mdeleted;
                int off = 1;
                pf->params[0].type = cpp_type_scalar(TY_VOID);
                pf->params[0].type.struct_id = (int)(s - P->structs);
                pf->params[0].type.ptr = 1;
                snprintf(pf->params[0].name, sizeof(pf->params[0].name), "%s", "this");
                if (mfl.is_static) off = 0;
                pf->nparams = mnp + off;
                for (int i = 0; i < mnp; i++) pf->params[i + off] = mparams[i];
                if (m_is_ctor) {
                    for (int i = 0; i < mninits && i < 32; i++) pf->ctor_inits[i] = minits[i];
                    pf->nctor_inits = mninits;
                }
                snprintf(mt.name, sizeof(mt.name), "%s", mname);
                mt.is_class = false;
                if (P->ntemplate == P->template_cap) {
                    P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                    P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                }
                P->templates[P->ntemplate++] = mt;
            }
            tpl_active_count = saved_mcnt;
            memcpy(tpl_active_names, saved_mnames, sizeof(saved_mnames));
            memcpy(tpl_active_is_value, saved_mval, sizeof(saved_mval));
            continue;
        }
        if (is_ident("using") && tok_at(1)->kind == TOP_IDENT &&
            tok_at(2)->kind == TOP_ASSIGN) {
            advance(); /* using */
            char aname[128];
            cf_str_copy(aname, sizeof(aname), cur()->text);
            advance();
            advance(); /* = */
            SpecFlags afl9;
            memset(&afl9, 0, sizeof(afl9));
            bool adef9 = false;
            CppType at9 = parse_decl_type(&afl9, &adef9);
            while (accept(TOP_STAR)) { at9.ptr++; accept_ident("const"); }
            if (accept(TOP_LAND)) { at9.is_ref = 1; at9.ref_kind = 2; }
            else if (accept(TOP_AMP)) { at9.is_ref = 1; at9.ref_kind = 1; }
            expect(TOP_SEMI, "';' after member alias");
            typedef_add(aname, at9);
            if (parsing_struct_id >= 0) {
                char qtd9[384];
                cpp_qualify(qtd9, sizeof(qtd9), P->structs[parsing_struct_id].name, aname);
                typedef_add(qtd9, at9);
            }
            continue;
        }
        if (is_ident("using")) {
            advance(); /* using */
            for (;;) {
                char qname[256] = "";
                if (accept(TOP_COLONCOLON)) strncat(qname, "::", sizeof(qname) - strlen(qname) - 1);
                while (cur()->kind == TOP_IDENT) {
                    append_name(qname, sizeof(qname), cur()->text);
                    advance();
                    if (!accept(TOP_COLONCOLON)) break;
                }
                using_record(P->parse_cur_ns, qname, false);
                /* type alias if the target names a type */
                const char *last = qname;
                for (const char *q = qname; *q; q++)
                    if (q[0] == ':' && q[1] == ':') last = q + 2;
                char prefix[192];
                size_t plen2 = last == qname ? 0 : (size_t)(last - qname) - 2;
                if (plen2 >= sizeof(prefix)) plen2 = sizeof(prefix) - 1;
                memcpy(prefix, qname, plen2);
                prefix[plen2] = '\0';
                int tns = (qname[0] == ':' && qname[1] == ':') ? 0
                          : plen2 ? cpp_ns_resolve(P, prefix, P->parse_cur_ns) : P->parse_cur_ns;
                if (tns >= 0) {
                    CppTypedef *td2 = typedef_find_in_ns(tns, last, 0);
                    if (td2) {
                        CppType tt = td2->type;
                        typedef_add(last, tt);
                    } else {
                        int sid2 = struct_find_in_ns(tns, last, 0);
                        if (sid2 >= 0) {
                            CppType tt = cpp_type_scalar(TY_VOID);
                            tt.struct_id = sid2;
                            typedef_add(last, tt);
                        }
                    }
                }
                /* inheriting constructors: using Base::Base; synthesizes
                 * forwarding ctors in this class for each base ctor */
                if (plen2 > 0) {
                    const char *pfx9 = (prefix[0] == ':' && prefix[1] == ':') ? prefix + 2 : prefix;
                    int didx9 = (int)(s - P->structs);
                    /* resolve the base through the base list so same-named
                     * structs in other namespaces are not picked */
                    int bsid9 = -1;
                    {
                        int cand9[3];
                        int nc9 = 0;
                        int tns9 = cpp_ns_resolve(P, prefix, P->parse_cur_ns);
                        if (tns9 >= 0) cand9[nc9++] = struct_find_in_ns(tns9, last, 0);
                        cand9[nc9++] = struct_find_in_ns(P->parse_cur_ns, last, 0);
                        cand9[nc9++] = struct_find_qname(pfx9);
                        for (int ci9 = 0; ci9 < nc9 && bsid9 < 0; ci9++) {
                            int cs9 = cand9[ci9];
                            if (cs9 < 0 || strcmp(last, P->structs[cs9].name)) continue;
                            for (int bi9 = 0; bi9 < s->nbases; bi9++)
                                if (s->bases[bi9].struct_id == cs9) { bsid9 = cs9; break; }
                        }
                    }
                    if (bsid9 >= 0 && !strcmp(last, P->structs[bsid9].name)) {
                        char bname9[256], dname9[256];
                        snprintf(bname9, sizeof(bname9), "%s", P->structs[bsid9].name);
                        snprintf(dname9, sizeof(dname9), "%s", s->name);
                        int n0 = P->nfn;
                        for (int fi9 = 0; fi9 < n0; fi9++) {
                            CppFunction tmpf = P->fns[fi9];
                            if (!tmpf.is_ctor || tmpf.this_struct != bsid9 ||
                                tmpf.is_tpl_prototype || tmpf.tpl_template >= 0 ||
                                tmpf.is_static_member || tmpf.is_deleted)
                                continue;
                            if (tmpf.nparams == 2 &&
                                tmpf.params[1].type.struct_id == bsid9 &&
                                tmpf.params[1].type.ptr == 0 &&
                                tmpf.params[1].type.ndims == 0)
                                continue; /* copy/move ctor: not inherited */
                            if (s->nmethods >= 64) continue;
                            int nidx9 = P->nfn;
                            CppFunction *nf9 = fn_register();
                            *nf9 = tmpf;
                            nf9->core = -1;
                            nf9->extern_id = -1;
                            nf9->defined = true;
                            nf9->defaulted = false;
                            nf9->body = NULL;
                            inherit_ctor(nf9, didx9, bname9, dname9);
                            nf9->nctor_inits = 1;
                            memset(&nf9->ctor_inits[0], 0, sizeof(CppCtorInit));
                            cf_str_copy(nf9->ctor_inits[0].field, sizeof(nf9->ctor_inits[0].field), bname9);
                            nf9->ctor_inits[0].nargs =
                                tmpf.nparams > 0 ? tmpf.nparams - 1 : 0;
                            if (nf9->ctor_inits[0].nargs > 0) {
                                nf9->ctor_inits[0].args =
                                    cpp_alloc(sizeof(CppExpr *) *
                                              (size_t)nf9->ctor_inits[0].nargs);
                                for (int ai9 = 0; ai9 < nf9->ctor_inits[0].nargs; ai9++) {
                                    char pn9[160];
                                    snprintf(pn9, sizeof(pn9), "__inh%d", ai9);
                                    cf_str_copy(nf9->params[ai9 + 1].name, sizeof(nf9->params[ai9 + 1].name), pn9);
                                    CppExpr *ae9 = new_expr(CE_IDENT, cur()->line);
                                    snprintf(ae9->name, sizeof(ae9->name), "%s", pn9);
                                    nf9->ctor_inits[0].args[ai9] = ae9;
                                }
                            }
                            cpp_mangle_function(nf9, nf9->mangled, sizeof(nf9->mangled));
                            s->method_ids[s->nmethods++] = nidx9;
                        }
                        /* base member-template ctors: clone the
                         * template registration into this class (the
                         * proto body runs on the derived subobject) */
                        {
                            int nt0 = P->ntemplate;
                            for (int ti9 = 0; ti9 < nt0; ti9++) {
                                CppTemplate tmp9 = P->templates[ti9];
                                if (tmp9.member_of != bsid9 || tmp9.is_class ||
                                    !tmp9.proto_fn.is_ctor || tmp9.proto_fn.is_deleted)
                                    continue;
                                if (tmp9.proto_fn.nparams == 2 &&
                                    tmp9.proto_fn.params[1].type.struct_id == bsid9 &&
                                    tmp9.proto_fn.params[1].type.ptr == 0)
                                    continue; /* copy/move: not inherited */
                                if (P->ntemplate == P->template_cap) {
                                    P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                                    P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                                }
                                int nidx9 = P->ntemplate;
                                P->templates[P->ntemplate++] = tmp9;
                                CppTemplate *nt9 = &P->templates[nidx9];
                                nt9->member_of = didx9;
                                cf_str_copy(nt9->name, sizeof(nt9->name), dname9);
                                inherit_ctor(&nt9->proto_fn, didx9, bname9, dname9);
                            }
                        }
                    }
                }
                if (!accept(TOP_COMMA)) break;
            }
            expect(TOP_SEMI, "';' after using declaration");
            continue;
        }
        SpecFlags flags;
        memset(&flags, 0, sizeof(flags));
        bool defined = false;
        CppType base = parse_decl_type(&flags, &defined);
        if (cur()->kind == TOP_SEMI) { advance(); continue; }
        if (base.base == 0xFFFE)
            cpp_die(cur()->line, "member of unsupported std type is not supported yet");

        /* constructor/destructor with no declarator name: the specifier
         * parse consumed the struct name itself, '(' follows */
        bool ctor_no_type = false;
        if ((base.struct_id == (int)(s - P->structs) ||
             (base.struct_id >= 0 &&
              !strcmp(P->structs[base.struct_id].name, s->name))) &&
            cur()->kind == TOP_LPAREN)
            ctor_no_type = true;
        /* destructor: '~' Name '(' -- specifier parse would have consumed
         * the struct name as a type only with elaborated syntax; plain
         * `~S()` reaches us with no type consumed. Handle both shapes
         * by peeking at the raw tokens. */
        if (cur()->kind == TOP_TILDE) {
            /* '~' already next: parse dtor declarator, register & ignore */
            advance();
            if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected destructor name");
            char dname[256];
            cf_str_concat(dname, sizeof(dname), "~", cur()->text);
            advance();
            CppParam params[CPP_MAX_PARAMS];
            int np = 0;
            bool var = false;
            parse_params(params, &np, &var);
            bool dnoex = accept_ident("noexcept");
            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
            skip_throw_spec();
            CppStmt *body = NULL;
            bool is_defined = false;
            if (accept(TOP_ASSIGN)) { advance(); expect(TOP_SEMI, "';' after destructor"); }
            else if (cur()->kind == TOP_SEMI) advance();
            else if (cur()->kind == TOP_LBRACE) { body = parse_stmt(); is_defined = true; }
            else cpp_die(cur()->line, "expected destructor body or ';'");
            {
                s = &P->structs[sidx];
                CppFunction *dfn = register_member_function(s, cpp_type_scalar(TY_VOID), dname, false,
                                     params, np, var, body, is_defined, false, NULL, 0,
                                     cur_access, flags.is_virtual, false, cur()->line);
                dfn->is_noexcept = dnoex;
            }
            continue;
        }

        /* declarator list (data members) or a single member function */
        CppType type = base;
        while (accept(TOP_STAR)) { type.ptr++; accept_ident("const"); }
        if (accept(TOP_LAND)) { type.is_ref = 1; type.ref_kind = 2; } else if (accept(TOP_AMP)) { type.is_ref = 1; type.ref_kind = 1; }
        else if (cur()->kind == TOP_AMP) { advance(); type.is_ref = 1; type.ref_kind = 1; }

        if (ctor_no_type) {
            CppParam params[CPP_MAX_PARAMS];
            int np = 0;
            bool var = false;
            parse_params(params, &np, &var);
            accept_ident("noexcept");
            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
            skip_throw_spec();
            CppCtorInit inits[32];
            int ninits;
            parse_ctor_init_list(inits, &ninits);
            CppStmt *body = NULL;
            bool is_defined = false, defaulted = false, deleted9 = false;
            if (accept(TOP_ASSIGN)) {
                const char *w = cur()->text;
                defaulted = is_ident("default");
                deleted9 = is_ident("delete");
                (void)w;
                advance();
                expect(TOP_SEMI, "';' after constructor");
                is_defined = defaulted;
            } else if (cur()->kind == TOP_SEMI) advance();
            else if (cur()->kind == TOP_LBRACE) { body = parse_stmt(); is_defined = true; }
            else cpp_die(cur()->line, "expected constructor body or ';'");
            s = &P->structs[sidx]; /* may have realloc'd */
            {
                CppFunction *cfn9 = register_member_function(s, cpp_type_scalar(TY_VOID), s->name, true,
                                     params, np, var, body, is_defined, defaulted,
                                     inits, ninits, cur_access, false, false, cur()->line);
                if (deleted9) cfn9->is_deleted = true;
            }
            continue;
        }

        if (cur()->kind == TOP_COLON) {
            /* unnamed bitfield: `int : 0;` alignment or padding */
            advance();
            CppExpr *wexp = parse_assign_expr();
            int64_t wd = 0;
            eval_const(wexp, &wd);
            expect(TOP_SEMI, "';' after unnamed bitfield");
            s = &P->structs[sidx];
            if (wd == 0) {
                if (!s->is_union) s->size = align_up(s->size, cpp_type_align(&type));
            } else if (s->nfields < CPP_MAX_FIELDS) {
                CppField *pf = &s->fields[s->nfields++];
                memset(pf, 0, sizeof(*pf));
                pf->type = type;
                pf->access = cur_access;
                pf->size = cpp_type_size(&type);
                uint32_t al = cpp_type_align(&type);
                if (!s->is_union) {
                    s->size = align_up(s->size, al);
                    pf->offset = s->size;
                    s->size += pf->size;
                }
                if (al > s->align) s->align = al;
            }
            continue;
        }
        char mname[256] = "";
        if (cur()->kind != TOP_IDENT) {
            if (cur()->kind == TOP_LPAREN &&
                (tok_at(1)->kind == TOP_STAR || tok_at(1)->kind == TOP_AMP ||
                 tok_at(1)->kind == TOP_LAND)) {
                /* parenthesized declarator: function-pointer data
                 * member or typedef (void (*p)() noexcept{};) */
                Declarator md9;
                memset(&md9, 0, sizeof(md9));
                parse_declarator(&md9, false);
                snprintf(mname, sizeof(mname), "%s", md9.name);
                CppType type2 = md9.type;
                type2.base = type.base;
                type2.struct_id = type.struct_id;
                type2.template_param = type.template_param;
                if (!md9.fn_sig) type2.ptr += type.ptr;
                if (!md9.fn_sig && type.fn_sig) type2.fn_sig = type.fn_sig;
                apply_fn_sig_ret(md9.fn_sig, type, md9.fn_ret_ptr, md9.fn_ret_ref);
                type = type2;
                if (flags.is_typedef) {
                    typedef_add(mname, type);
                    char qtd9[384];
                    snprintf(qtd9, sizeof(qtd9), "%s::%s", s->name, mname);
                    typedef_add(qtd9, type);
                    expect(TOP_SEMI, "';' after member typedef");
                    continue;
                }
                goto data_member9;
            }
            if (cur()->kind == TOP_LPAREN)
                cpp_die(cur()->line, "member function declarators are not supported yet");
            cpp_die(cur()->line, "expected member name");
        }
        snprintf(mname, sizeof(mname), "%s", cur()->text);
        advance();
        bool is_conv_member = false;
        if (!strcmp(mname, "operator")) {
            CppType ct;
            if (try_parse_conversion_type(&ct)) {
                char key[128];
                elem_key(&ct, key, sizeof(key));
                snprintf(mname, sizeof(mname), "operator#%s", key);
                type = ct;
                is_conv_member = true;
            } else {
                append_operator_name(mname, sizeof(mname));
            }
        }
        if (flags.is_typedef) {
            if (cur()->kind == TOP_LPAREN) {
                /* function-type typedef member: Ret Name(Params); */
                CppParam fp2[CPP_MAX_PARAMS];
                int fnp2 = 0;
                bool fvar2 = false;
                parse_params(fp2, &fnp2, &fvar2);
                int fsig2 = register_fn_sig(fp2, fnp2, fvar2);
                apply_fn_sig_ret(fsig2, type, 0, 0);
                CppType ftype2 = cpp_type_scalar(TY_VOID);
                ftype2.fn_sig = fsig2;
                ftype2.template_param = -1;
                char qtd2[300];
                typedef_add(mname, ftype2);
                cpp_qualify(qtd2, sizeof(qtd2), s->name, mname);
                typedef_add(qtd2, ftype2);
                expect(TOP_SEMI, "';' after member typedef");
                continue;
            }
            {
                char qtd[300];
                typedef_add(mname, type);
                cpp_qualify(qtd, sizeof(qtd), s->name, mname);
                typedef_add(qtd, type);
            }
            while (accept(TOP_COMMA)) {
                CppType t2 = type;
                while (accept(TOP_STAR)) { t2.ptr++; accept_ident("const"); }
                if (accept(TOP_LAND)) { t2.is_ref = 1; t2.ref_kind = 2; }
                else if (accept(TOP_AMP)) { t2.is_ref = 1; t2.ref_kind = 1; }
                if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected typedef name");
                snprintf(mname, sizeof(mname), "%s", cur()->text);
                advance();
                typedef_add(mname, t2);
            }
            expect(TOP_SEMI, "';' after member typedef");
            continue;
        }
        if (cur()->kind == TOP_LPAREN) {
            /* member function definition/declaration */
            CppParam params[CPP_MAX_PARAMS];
            int np = 0;
            bool var = false;
            parse_params(params, &np, &var);
            /* trailing qualifiers */
            bool mconst9 = accept_ident("const");
            accept_ident("volatile");
            bool mnoex = accept_ident("noexcept");
            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
            skip_throw_spec();
            accept_ident("override");
            accept_ident("final");
            if (cur()->kind == TOP_ARROW) {
                advance();
                SpecFlags tfl2;
                memset(&tfl2, 0, sizeof(tfl2));
                bool tdef2 = false;
                type = parse_decl_type(&tfl2, &tdef2);
                while (accept(TOP_STAR)) { type.ptr++; accept_ident("const"); }
                if (accept(TOP_LAND)) { type.is_ref = 1; type.ref_kind = 2; }
                else if (accept(TOP_AMP)) { type.is_ref = 1; type.ref_kind = 1; }
            }
            if (accept(TOP_ASSIGN)) {
                advance(); /* 0 / default / delete */
                expect(TOP_SEMI, "';' after member function declaration");
                {
                    s = &P->structs[sidx];
                    CppFunction *rfn = register_member_function(s, type, mname, false, params, np, var,
                                         NULL, false, false, NULL, 0,
                                         cur_access, flags.is_virtual, flags.is_static, cur()->line);
                    if (is_conv_member) rfn->is_conversion = true;
                    rfn->is_noexcept = mnoex;
                    rfn->is_const_method = mconst9;
                    cpp_mangle_function(rfn, rfn->mangled, sizeof(rfn->mangled));
                }
                continue;
            }
            if (cur()->kind == TOP_SEMI) {
                advance();
                {
                    s = &P->structs[sidx];
                    CppFunction *rfn = register_member_function(s, type, mname, false, params, np, var,
                                         NULL, false, false, NULL, 0,
                                         cur_access, flags.is_virtual, flags.is_static, cur()->line);
                    if (is_conv_member) rfn->is_conversion = true;
                    rfn->is_noexcept = mnoex;
                    rfn->is_const_method = mconst9;
                    cpp_mangle_function(rfn, rfn->mangled, sizeof(rfn->mangled));
                }
                continue;
            }
            if (cur()->kind == TOP_LBRACE) {
                CppStmt *body = parse_stmt();
                {
                    s = &P->structs[sidx];
                    CppFunction *rfn = register_member_function(s, type, mname, false, params, np, var,
                                         body, true, false, NULL, 0,
                                         cur_access, flags.is_virtual, flags.is_static, cur()->line);
                    if (is_conv_member) rfn->is_conversion = true;
                    rfn->is_noexcept = mnoex;
                    rfn->is_const_method = mconst9;
                    cpp_mangle_function(rfn, rfn->mangled, sizeof(rfn->mangled));
                }
                continue;
            }
            cpp_die(cur()->line, "expected member function body or ';'");
        }
data_member9:
        /* data member */
        /* bit-field width */
        if (accept(TOP_COLON)) (void)parse_assign_expr();
        /* reference data members are stored as pointer slots */
        /* array suffixes */
        while (accept(TOP_LBRACK)) {
            CppExpr *sz = NULL;
            if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
            expect(TOP_RBRACK, "']' in member array");
            int64_t v = -1;
            if (sz && !eval_const(sz, &v)) {
                if (!expr_uses_tpl_value_param(sz))
                    cpp_die(cur()->line, "member array size is not a compile-time constant");
                if (!type.size_expr) type.size_expr = sz;
            }
            if (type.ndims < CPP_MAX_DIMS) type.dims[type.ndims++] = (int32_t)v;
            if (v < 0) type.dims[type.ndims - 1] = 1;
        }
        if (flags.is_static) {
            CppExpr *sinit = NULL;
            if (accept(TOP_ASSIGN)) sinit = parse_assign_expr();
            else if (cur()->kind == TOP_LBRACE) sinit = parse_primary();
            if (cur()->kind == TOP_COMMA)
                cpp_die(cur()->line, "multiple static declarators are not supported yet");
            {
                CppGlobal *g = global_register();
                s = &P->structs[sidx];
                cpp_ns_name(P, s->ns_id, s->name, g->ns, sizeof(g->ns));
                cf_str_copy(g->name, sizeof(g->name), mname);
                g->type = type;
                g->init = sinit;
                g->struct_id = (int)(s - P->structs);
                g->ns_id = s->ns_id;
                g->nctor_args = -1;
            }
            expect(TOP_SEMI, "';' after static member declaration");
            continue;
        }
        if (cur()->kind == TOP_LPAREN)
            cpp_die(cur()->line, "member functions are not supported yet (class support is a later phase)");
        /* default member initializer */
        CppExpr *def_init = NULL;
        if (accept(TOP_ASSIGN)) def_init = parse_assign_expr();
        else if (cur()->kind == TOP_LBRACE) def_init = parse_primary();
        s = &P->structs[sidx];
        if (s->nfields >= CPP_MAX_FIELDS) cpp_die(cur()->line, "too many struct fields");
        CppField *field = &s->fields[s->nfields++];
        memset(field, 0, sizeof(*field));
        cf_str_copy(field->name, sizeof(field->name), mname);
        field->type = type;
        field->access = cur_access;
        field->def_init = def_init;
        field->size = cpp_type_size(&type);
        uint32_t al = cpp_type_align(&type);
        if (!s->is_union) {
            s->size = align_up(s->size, al);
            field->offset = s->size;
            s->size += field->size;
        } else {
            field->offset = 0;
            if (field->size > s->size) s->size = field->size;
        }
        if (al > s->align) s->align = al;
        if (accept(TOP_COMMA)) {
            /* more declarators of the same declaration: re-enter via loop
             * by parsing remaining names as data members of same type */
            for (;;) {
                CppType t2 = type;
                while (accept(TOP_STAR)) { t2.ptr++; accept_ident("const"); }
                if (accept(TOP_LAND)) { t2.is_ref = 1; t2.ref_kind = 2; } else if (accept(TOP_AMP)) { t2.is_ref = 1; t2.ref_kind = 1; }
                if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected member name");
                char n2[256];
                snprintf(n2, sizeof(n2), "%s", cur()->text);
                advance();
                if (cur()->kind == TOP_LPAREN)
                    cpp_die(cur()->line, "member functions are not supported yet (class support is a later phase)");
                if (accept(TOP_COLON)) (void)parse_assign_expr();
                while (accept(TOP_LBRACK)) {
                    CppExpr *sz = NULL;
                    if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
                    expect(TOP_RBRACK, "']' in member array");
                    int64_t v = -1;
                    if (sz && !eval_const(sz, &v)) {
                        if (!expr_uses_tpl_value_param(sz))
                            cpp_die(cur()->line, "member array size is not a compile-time constant");
                        if (!t2.size_expr) t2.size_expr = sz;
                    }
                    if (t2.ndims < CPP_MAX_DIMS) t2.dims[t2.ndims++] = (int32_t)v;
                    if (v < 0) t2.dims[t2.ndims - 1] = 1;
                }
                CppExpr *def_init2 = NULL;
                if (accept(TOP_ASSIGN)) def_init2 = parse_assign_expr();
                else if (cur()->kind == TOP_LBRACE) def_init2 = parse_primary();
                if (s->nfields >= CPP_MAX_FIELDS) cpp_die(cur()->line, "too many struct fields");
                CppField *f2 = &s->fields[s->nfields++];
                memset(f2, 0, sizeof(*f2));
                cf_str_copy(f2->name, sizeof(f2->name), n2);
                f2->type = t2;
                f2->def_init = def_init2;
                f2->access = cur_access;
                f2->size = cpp_type_size(&t2);
                uint32_t al2 = cpp_type_align(&t2);
                if (!s->is_union) {
                    s->size = align_up(s->size, al2);
                    f2->offset = s->size;
                    s->size += f2->size;
                } else {
                    f2->offset = 0;
                    if (f2->size > s->size) s->size = f2->size;
                }
                if (al2 > s->align) s->align = al2;
                if (!accept(TOP_COMMA)) break;
            }
        }
        expect(TOP_SEMI, "';' after member declaration");
    }
    expect(TOP_RBRACE, "'}' after aggregate definition");
    parsing_struct_id = saved_parsing_struct;
    /* Polymorphic layout decision: a vptr slot at offset 0, inserted
     * after all members are known. Virtual dispatch itself is a later
     * layer; the slot is zeroed by construction (calloc/zero-init). */
    {
        bool polymorphic = s->has_virtual;
        for (int bi = 0; bi < s->nbases; bi++)
            if (P->structs[s->bases[bi].struct_id].has_virtual) polymorphic = false;
        if (polymorphic && !s->is_union && s->nfields < CPP_MAX_FIELDS) {
            memmove(&s->fields[1], &s->fields[0], (size_t)s->nfields * sizeof(CppField));
            CppField *vp = &s->fields[0];
            memset(vp, 0, sizeof(*vp));
            snprintf(vp->name, sizeof(vp->name), "__vptr");
            vp->type = cpp_type_scalar(TY_VOID);
            vp->type.ptr = 1;
            vp->size = 8;
            vp->offset = 0;
            vp->access = CPP_ACC_PRIVATE;
            s->nfields++;
            for (int i = 1; i < s->nfields; i++)
                s->fields[i].offset += 8;
            for (int bi = 0; bi < s->nbases; bi++)
                s->bases[bi].offset += 8;
            s->size += 8;
            if (s->align < 8) s->align = 8;
        }
    }
    /* drop synthesized inherited ctors shadowed by an own ctor with the
     * same signature: they share the mangled core name with the real
     * ctor, which would otherwise collide in core dedup */
    {
        CppStruct *ps = &P->structs[sidx];
        for (int i = 0; i < ps->nmethods; i++) {
            CppFunction *mf = &P->fns[ps->method_ids[i]];
            if (!mf->is_ctor || !mf->is_inherited_ctor) continue;
            bool shadowed = false;
            for (int j = 0; j < ps->nmethods && !shadowed; j++) {
                if (j == i) continue;
                CppFunction *of = &P->fns[ps->method_ids[j]];
                if (!of->is_ctor || of->is_inherited_ctor ||
                    of->nparams != mf->nparams) continue;
                bool same = true;
                for (int k = 1; k < mf->nparams; k++) {
                    CppType *a = &mf->params[k].type, *b = &of->params[k].type;
                    if (a->base != b->base || a->ptr != b->ptr ||
                        a->is_ref != b->is_ref || a->ref_kind != b->ref_kind ||
                        a->struct_id != b->struct_id || a->ndims != b->ndims ||
                        a->is_const != b->is_const || a->is_volatile != b->is_volatile) {
                        same = false; break;
                    }
                    for (int d = 0; d < a->ndims && d < CPP_MAX_DIMS; d++)
                        if (a->dims[d] != b->dims[d]) { same = false; break; }
                    if (!same) break;
                }
                if (same) shadowed = true;
            }
            if (shadowed) {
                mf->defined = false;
                snprintf(mf->name, sizeof(mf->name), "__cf_pruned_ctor");
                snprintf(mf->mangled, sizeof(mf->mangled),
                         "__cf_pruned_ctor_%d", ps->method_ids[i]);
                memmove(&ps->method_ids[i], &ps->method_ids[i + 1],
                        (size_t)(ps->nmethods - i - 1) * sizeof(int));
                ps->nmethods--;
                i--;
            }
        }
    }
    register_struct_ir(s);
}

/* Parse `<arg, ...>` (cursor at '<') into type/value argument arrays.
 * Consumes through the closing '>' (one RSHIFT may be split). */
/* Resolve a decltype type whose expression is a plain TU-global name (or
 * literal) at parse time, so class-template instantiation (e.g. prelude
 * partial-spec traits like is_pointer<T*>) sees the concrete type.
 * Locals and complex expressions stay deferred to lowering. */
static bool try_resolve_dt_simple(CppType *t) {
    int guard = 0;
    while (t->dt_expr && guard++ < 8) {
        CppExpr *e = t->dt_expr;
        int save_ptr = t->ptr;
        int save_ref = t->is_ref;
        int save_refk = t->ref_kind;
        bool save_const = t->is_const != 0;
        if (e->kind == CE_INT || e->kind == CE_FLOAT || e->kind == CE_CHAR) {
            CppType rt = e->type;
            if (e->kind == CE_INT) {
                if (rt.base == TY_I64 && e->ival >= INT32_MIN && e->ival <= INT32_MAX)
                    rt.base = TY_I32;
                else if (rt.base == TY_U64 && e->ival >= 0 && e->ival <= UINT32_MAX)
                    rt.base = TY_U32;
            }
            rt.ptr += save_ptr;
            if (save_ref) { rt.is_ref = 1; rt.ref_kind = (uint8_t)save_refk; }
            if (save_const) rt.is_const = 1;
            rt.dt_expr = NULL;
            *t = rt;
            return true;
        }
        if (e->kind == CE_CALL && e->a &&
            (e->a->kind == CE_IDENT || e->a->kind == CE_SCOPE_IDENT)) {
            /* decltype(f(...)) for a plain function with concrete return */
            const char *fnname = e->a->name;
            const char *lseg = fnname;
            for (const char *q = fnname; *q; q++)
                if (q[0] == ':' && q[1] == ':') lseg = q + 2;
            for (int fi = 0; fi < P->nfn; fi++) {
                CppFunction *fn = &P->fns[fi];
                if (strcmp(fn->name, lseg)) continue;
                if (fn->ret.is_auto || fn->ret.dt_expr || fn->ret.template_param >= 0)
                    continue;
                CppType rt = fn->ret;
                rt.ptr += save_ptr;
                if (save_ref) { rt.is_ref = 1; rt.ref_kind = (uint8_t)save_refk; }
                if (save_const) rt.is_const = 1;
                rt.dt_expr = NULL;
                *t = rt;
                return true;
            }
            return false;
        }
        if (e->kind != CE_IDENT && e->kind != CE_SCOPE_IDENT) return false;
        CppGlobal *gfound = NULL;
        if (strstr(e->name, "::")) {
            const char *name = CF_CSTR_PREFIX(e->name, "::") ? e->name + 2 : e->name;
            for (int i = 0; i < P->nglobal && !gfound; i++) {
                CppGlobal *g = &P->globals[i];
                if (cpp_name_matches(name, g->ns, g->name)) gfound = g;
            }
        } else {
            for (int ns = P->parse_cur_ns; ns >= 0 && !gfound;
                 ns = ns > 0 ? P->namespaces[ns].parent : -1) {
                for (int i = 0; i < P->nglobal && !gfound; i++) {
                    CppGlobal *g = &P->globals[i];
                    if (g->ns_id == ns && !strcmp(g->name, e->name)) gfound = g;
                }
            }
            if (!gfound) {
                for (int i = 0; i < P->nglobal; i++)
                    if (!strcmp(P->globals[i].name, e->name)) { gfound = &P->globals[i]; break; }
            }
        }
        if (!gfound) return false;
        if (gfound->type.dt_expr) {
            CppType nt = gfound->type;
            nt.ptr += save_ptr;
            if (save_ref) { nt.is_ref = 1; nt.ref_kind = (uint8_t)save_refk; }
            if (save_const || gfound->type.is_const) nt.is_const = 1;
            *t = nt;
            continue;
        }
        if (gfound->type.is_auto || gfound->type.is_decltype_auto) {
            if (!gfound->init) return false;
            CppType nt = cpp_type_scalar(TY_VOID);
            nt.dt_expr = gfound->init;
            nt.ptr += save_ptr;
            if (save_ref) { nt.is_ref = 1; nt.ref_kind = (uint8_t)save_refk; }
            if (save_const) nt.is_const = 1;
            *t = nt;
            continue;
        }
        {
            CppType rt = gfound->type;
            rt.ptr += save_ptr;
            if (save_ref) { rt.is_ref = 1; rt.ref_kind = (uint8_t)save_refk; }
            if (save_const) rt.is_const = 1;
            rt.dt_expr = NULL;
            *t = rt;
            return true;
        }
    }
    return t->dt_expr == NULL;
}

/* can this token start a function parameter? (speculation guard for
 * function-type suffixes in template arguments: `(1.0)` is a cast) */
static bool tok_can_start_param(const CppTok *t) {
    if (t->kind == TOP_RPAREN || t->kind == TOP_ELLIPSIS ||
        t->kind == TOP_STAR || t->kind == TOP_LAND)
        return true;
    if (t->kind != TOP_IDENT) return false;
    if (is_type_start_word(t->text)) return true;
    if (typedef_find_scoped(t->text)) return true;
    if (struct_find_scoped(t->text) >= 0) return true;
    for (int i = 0; i < tpl_active_count; i++)
        if (!tpl_active_is_value[i] && !strcmp(t->text, tpl_active_names[i]))
            return true;
    return false;
}

static bool parse_tpl_arg_list(CppType *targs, int64_t *tvals, uint8_t *isval,
                               CppExpr **texprs, int *ntpl_out) {
    advance(); /* '<' */
    int n = 0;
    if (accept_gt()) {
        *ntpl_out = 0;
        return true;
    }
    for (;;) {
        if (n >= 16) return false;
        if (cur()->kind == TOP_ELLIPSIS) return false;
        int save = tok_pos;
        bool force_value = false;
        if (cur()->kind == TOP_IDENT) {
            for (int pi = 0; pi < tpl_active_count; pi++)
                if (tpl_active_is_value[pi] &&
                    !strcmp(cur()->text, tpl_active_names[pi]))
                    force_value = true;
        }
        tpl_arg_depth++;
        bool ok = false;
        CppType tt = force_value ? cpp_type_scalar(TY_VOID) : parse_type_name(&ok);
        if (ok) {
            /* array template arguments: is_abstract<A[]>, has_x<int[4]> */
            while (cur()->kind == TOP_LBRACK) {
                advance();
                int64_t d = 0;
                if (cur()->kind != TOP_RBRACK) {
                    CppExpr *se = parse_assign_expr();
                    if (!eval_const(se, &d)) d = 0;
                }
                expect(TOP_RBRACK, "']' in template argument array type");
                if (tt.ndims < CPP_MAX_DIMS) tt.dims[tt.ndims++] = (int32_t)d;
            }
        }
        if (ok) {
            /* declarator suffixes in type arguments: function types
             * R(Args...), function pointers R(*)(Args...), and member
             * pointers R C::* / R (C::*)(Args...) */
            int sv9 = tok_pos;
            if (cur()->kind == TOP_LPAREN) {
                advance();
                if (cur()->kind == TOP_STAR) {
                    advance();
                    if (cur()->kind == TOP_IDENT) advance();
                    if (accept(TOP_RPAREN) && cur()->kind == TOP_LPAREN &&
                        tok_can_start_param(tok_at(1))) {
                        CppParam ps9[CPP_MAX_PARAMS];
                        int np9 = 0;
                        bool var9 = false;
                        parse_params(ps9, &np9, &var9);
                        int fs9 = register_fn_sig(ps9, np9, var9);
                        apply_fn_sig_ret(fs9, tt, 0, 0);
                        tt.fn_sig = fs9;
                        tt.ptr = 1;
                        tt.base = TY_VOID;
                        tt.struct_id = -1;
                    } else {
                        tok_seek(sv9);
                    }
                } else {
                    int msid9;
                    if (try_parse_member_ptr_class(&msid9)) {
                        if (accept(TOP_RPAREN) && cur()->kind == TOP_LPAREN &&
                            tok_can_start_param(tok_at(1))) {
                            CppParam ps9[CPP_MAX_PARAMS];
                            int np9 = 0;
                            bool var9 = false;
                            parse_params(ps9, &np9, &var9);
                            int fs9 = register_fn_sig(ps9, np9, var9);
                            apply_fn_sig_ret(fs9, tt, 0, 0);
                            tt.fn_sig = fs9;
                            tt.is_member_ptr = 2;
                            tt.member_class = msid9;
                            tt.ptr = 0;
                        } else {
                            tok_seek(sv9);
                        }
                    } else {
                        tok_seek(sv9);
                        if (cur()->kind == TOP_LPAREN &&
                            tok_can_start_param(tok_at(1))) {
                            CppParam ps9[CPP_MAX_PARAMS];
                            int np9 = 0;
                            bool var9 = false;
                            parse_params(ps9, &np9, &var9);
                            int fs9 = register_fn_sig(ps9, np9, var9);
                            apply_fn_sig_ret(fs9, tt, 0, 0);
                            tt.fn_sig = fs9;
                            tt.base = TY_VOID;
                            tt.struct_id = -1;
                        }
                    }
                }
            } else if (cur()->kind == TOP_IDENT) {
                int msid9;
                int sv10 = tok_pos;
                if (try_parse_member_ptr_class(&msid9)) {
                    tt.is_member_ptr = 1;
                    tt.member_class = msid9;
                    tt.ptr = 0;
                } else {
                    tok_seek(sv10);
                }
            }
        }
        if (ok && cur()->kind == TOP_ELLIPSIS) {
            advance();
            tt.is_pack_expansion = true;
        }
        bool type_ok = ok && (pending_gt > 0 || cur()->kind == TOP_COMMA ||
                              cur()->kind == TOP_GT || cur()->kind == TOP_RSHIFT);
        tpl_arg_depth--;
        if (type_ok) {
            if (tt.dt_expr) try_resolve_dt_simple(&tt);
            targs[n] = tt;
            isval[n] = 0;
            tvals[n] = 0;
            texprs[n] = NULL;
            n++;
        } else {
            tok_seek(save);
            CppExpr *ve = NULL;
            {
                int saved_floor = tpl_arg_paren_floor;
                tpl_arg_paren_floor = expr_paren_depth;
                tpl_arg_depth++;
                ve = parse_assign_expr();
                tpl_arg_depth--;
                tpl_arg_paren_floor = saved_floor;
                texprs[n] = ve;
            }
            isval[n] = 1;
            targs[n] = ve->type;
            if (ve->kind != CE_CAST) {
                /* literals are I64/U64 here; narrow like auto deduction
                 * so auto NTTP deduction sees int/unsigned int */
                int64_t vv9;
                if (eval_const(ve, &vv9)) {
                    if (targs[n].base == TY_I64 && vv9 >= -2147483648LL && vv9 <= 2147483647LL)
                        targs[n].base = TY_I32;
                    else if (targs[n].base == TY_U64 && vv9 >= 0 && vv9 <= 4294967295LL)
                        targs[n].base = TY_U32;
                }
            }
            {
                CppType fpt9;
                if (fn_ptr_type_for_expr(ve, &fpt9)) targs[n] = fpt9;
                else if (ctad_global_decay_type(ve, &fpt9)) targs[n] = fpt9;
            }
            if (targs[n].is_ref) { targs[n].is_ref = 0; targs[n].ref_kind = 0; }
            tvals[n] = 0;
            n++;
        }
        if (accept(TOP_COMMA)) continue;
        if (accept_gt()) break;
        return false;
    }
    *ntpl_out = n;
    return true;
}


/* Pointer-to-function type for a plain function name (used when a
 * function name appears as a non-type template argument: B<f>) */
static bool fn_ptr_type_for_name(const char *qname, CppType *out) {
    const char *last = qname;
    for (const char *q = qname; *q; q++)
        if (q[0] == ':' && q[1] == ':') last = q + 2;
    for (int i = 0; i < P->nfn; i++) {
        CppFunction *fn = &P->fns[i];
        if (fn->is_method || fn->is_tpl_prototype || strcmp(fn->name, last)) continue;
        if (last != qname && !cpp_name_matches(qname, fn->ns, fn->name)) continue;
        int np = fn->nparams;
        CppParam *ps = cpp_alloc(sizeof(CppParam) * (size_t)(np > 0 ? np : 1));
        for (int k = 0; k < np; k++) ps[k] = fn->params[k];
        int fs = register_fn_sig(ps, np, fn->variadic);
        apply_fn_sig_ret(fs, fn->ret, 0, 0);
        CppType t = cpp_type_scalar(TY_VOID);
        t.fn_sig = fs;
        t.ptr = 1;
        t.template_param = -1;
        *out = t;
        return true;
    }
    return false;
}

/* Decayed type of a global named by an identifier (array NTTP args
 * like B<ca> deduce const char*) */
static bool ctad_global_decay_type(CppExpr *e, CppType *out) {
    bool addr_of = false;
    if (e->kind == CE_UN && e->op == TOP_AMP) { e = e->a; addr_of = true; }
    if (e->kind != CE_IDENT && e->kind != CE_SCOPE_IDENT) return false;
    const char *want = e->name;
    if (want[0] == ':' && want[1] == ':') want += 2;
    for (int i = 0; i < P->nglobal; i++) {
        CppGlobal *g = &P->globals[i];
        if (strcmp(g->name, want) && !cpp_name_matches(want, g->ns, g->name)) continue;
        CppType t = g->type;
        if (t.ndims > 0 && addr_of) {
            t.ptr++;
            t.ptr_to_array = 1;
        } else if (t.ndims > 0) {
            t.ndims = 0;
            t.ptr++;
            t.is_decayed = 1;
        } else if (addr_of) {
            t.ptr++;
        }
        t.is_ref = 0;
        t.ref_kind = 0;
        t.template_param = -1;
        *out = t;
        return true;
    }
    return false;
}

static bool fn_ptr_type_for_expr(CppExpr *e, CppType *out) {
    if (e->kind == CE_UN && e->op == TOP_AMP) e = e->a;
    if (e->kind != CE_IDENT && e->kind != CE_SCOPE_IDENT) return false;
    return fn_ptr_type_for_name(e->name, out);
}

/* Deduced element type for class template argument deduction from a
 * braced/parenthesized argument expression (literals narrowed) */
static CppType ctad_deduced_scalar(CppExpr *e) {
    if (!e) return cpp_type_scalar(TY_I64);
    if (e->kind == CE_INITLIST) {
        if (e->nargs >= 2) {
            CppType a = ctad_deduced_scalar(e->args[0]);
            CppType b = ctad_deduced_scalar(e->args[1]);
            CppType pt = cpp_type_scalar(TY_VOID);
            pt.struct_id = make_pair_struct(a, b);
            pt.template_param = -1;
            return pt;
        }
        if (e->nargs == 1) return ctad_deduced_scalar(e->args[0]);
        return cpp_type_scalar(TY_I64);
    }
    if (e->kind == CE_STR) {
        CppType t = cpp_type_scalar(TY_I8);
        t.ptr = 1;
        t.is_const = 1;
        t.template_param = -1;
        return t;
    }
    CppType t = e->type;
    if (e->kind != CE_CAST) {
        int64_t vv;
        if (eval_const(e, &vv)) {
            if (t.base == TY_I64 && vv >= -2147483648LL && vv <= 2147483647LL)
                t.base = TY_I32;
            else if (t.base == TY_U64 && vv >= 0 && vv <= 4294967295LL)
                t.base = TY_U32;
        }
    }
    if (t.is_ref) { t.is_ref = 0; t.ref_kind = 0; }
    t.template_param = -1;
    return t;
}

static const char *ctad_seq_prefix(int kind) {
    return kind == 0 ? "list" : kind == 1 ? "set" : kind == 3 ? "forward_list"
           : kind == 4 ? "initializer_list" : kind == 5 ? "deque"
           : kind == 6 ? "queue" : kind == 7 ? "stack"
           : kind == 8 ? "priority_queue" : kind == 9 ? "unordered_set"
           : kind == 10 ? "unordered_map" : kind == 11 ? "multiset"
           : kind == 12 ? "multimap" : kind == 13 ? "unordered_multimap"
           : kind == 14 ? "unordered_multiset" : "map";
}

/* speculative CTAD parses; the caller rewinds tokens afterwards */
static CppType ctad_common_elem(CppExpr *e) {
    if (!e || e->kind != CE_INITLIST || e->nargs < 1)
        return cpp_type_scalar(TY_I64);
    CppType first = ctad_deduced_scalar(e->args[0]);
    if (first.struct_id >= 0 || first.ptr > 0) return first;
    /* numeric promotion across scalar elements (vector{1, 2.0}) */
    int rank = 0; /* 1 bool..9 f64 */
    for (int i = 0; i < e->nargs; i++) {
        CppType t = ctad_deduced_scalar(e->args[i]);
        if (t.struct_id >= 0 || t.ptr > 0 || t.ndims > 0) return first;
        int r = t.base == TY_F64 ? 9 : t.base == TY_F32 ? 8
              : t.base == TY_U64 ? 7 : t.base == TY_I64 ? 6
              : t.base == TY_U32 ? 5 : t.base == TY_I32 ? 4
              : t.base == TY_U16 ? 3 : t.base == TY_I16 ? 2 : 1;
        if (r > rank) rank = r;
    }
    CppType out = cpp_type_scalar(rank >= 9 ? TY_F64 : rank == 8 ? TY_F32
                                  : rank == 7 ? TY_U64 : rank == 6 ? TY_I64
                                  : rank == 5 ? TY_U32 : TY_I32);
    out.template_param = -1;
    return out;
}

static bool ctad_try_seq(int kind, CppType *out) {
    if (cur()->kind != TOP_LBRACE) return false;
    CppExpr *e = parse_primary();
    if (!e || e->kind != CE_INITLIST || e->nargs < 1) return false;
    if (e->args[0]->kind == CE_INITLIST) {
        CppType elem = ctad_deduced_scalar(e->args[0]);
        out->struct_id = make_seq_struct(elem, ctad_seq_prefix(kind), kind);
        out->template_param = -1;
        return true;
    }
    CppType elem = ctad_common_elem(e);
    out->struct_id = make_seq_struct(elem, ctad_seq_prefix(kind), kind);
    out->template_param = -1;
    return true;
}

static bool ctad_collect_args(CppExpr **args, int *nargs_out, int maxn) {
    int n = 0;
    if (cur()->kind == TOP_LBRACE) {
        CppExpr *e = parse_primary();
        if (!e || e->kind != CE_INITLIST) return false;
        for (int i = 0; i < e->nargs && n < maxn; i++) args[n++] = e->args[i];
    } else if (cur()->kind == TOP_LPAREN) {
        advance();
        if (cur()->kind == TOP_RPAREN) return false;
        for (;;) {
            if (n >= maxn) return false;
            args[n++] = parse_assign_expr();
            if (!accept(TOP_COMMA)) break;
        }
        if (!accept(TOP_RPAREN)) return false;
    } else return false;
    *nargs_out = n;
    return n > 0;
}

static bool ctad_try_pair(CppType *out) {
    CppExpr *args[4];
    int n = 0;
    if (!ctad_collect_args(args, &n, 4) || n < 2) return false;
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.struct_id = make_pair_struct(ctad_deduced_scalar(args[0]),
                                    ctad_deduced_scalar(args[1]));
    pt.template_param = -1;
    *out = pt;
    return true;
}

static bool ctad_try_tuple(CppType *out) {
    CppExpr *args[16];
    int n = 0;
    if (!ctad_collect_args(args, &n, 16)) return false;
    CppType elems[16];
    for (int i = 0; i < n; i++) elems[i] = ctad_deduced_scalar(args[i]);
    CppType pt = cpp_type_scalar(TY_VOID);
    pt.struct_id = cpp_make_tuple_struct_for(elems, n);
    pt.template_param = -1;
    *out = pt;
    return true;
}

/* CTAD: at entry the cursor is on the declarator name and the next
 * token opens the initializer; deduce from it (caller rewinds). */
static bool ctad_try_decl_args(const char *sub, CppType *out) {
    if (cur()->kind != TOP_IDENT) return false;
    if (tok_at(1)->kind != TOP_LPAREN && tok_at(1)->kind != TOP_LBRACE) return false;
    advance(); /* past declarator name */
    if (!strcmp(sub, "pair")) return ctad_try_pair(out);
    if (!strcmp(sub, "tuple")) return ctad_try_tuple(out);
    {
        int ctidx9 = cpp_find_class_template(sub);
        if (ctidx9 >= 0) {
            CppExpr *args9[16];
            int n9 = 0;
            if (ctad_collect_args(args9, &n9, 16)) {
                for (int gi9 = 0; gi9 < n_ded_guides; gi9++) {
                    CppDedGuide *gd9 = &ded_guides[gi9];
                    if (gd9->ctidx != ctidx9 || gd9->nparams != n9) continue;
                    CppStruct *rs9 = gd9->ret.struct_id >= 0 && gd9->ret.ptr == 0
                                         ? &P->structs[gd9->ret.struct_id] : NULL;
                    bool identity9 = false;
                    if (rs9) {
                        for (int ai9 = 0; ai9 < rs9->ntpl_args; ai9++) {
                            CppType *ta9 = &rs9->tpl_args[ai9];
                            if (ta9->base == TY_I64 && ta9->struct_id < 0 &&
                                ta9->template_param < 0 && !ta9->fn_sig && !ta9->ptr)
                                identity9 = true;
                        }
                    }
                    if (identity9 && rs9) {
                        CppType fargs9[16];
                        int64_t fvals9[16] = {0};
                        for (int ai9 = 0; ai9 < rs9->ntpl_args && ai9 < 16; ai9++) {
                            CppType *ta9 = &rs9->tpl_args[ai9];
                            if (ta9->base == TY_I64 && ta9->struct_id < 0 &&
                                ta9->template_param < 0 && !ta9->fn_sig && !ta9->ptr &&
                                ai9 < n9)
                                fargs9[ai9] = ctad_deduced_scalar(args9[ai9]);
                            else
                                fargs9[ai9] = *ta9;
                        }
                        out->struct_id = cpp_instantiate_class_template(
                            ctidx9, fargs9, fvals9, rs9->ntpl_args);
                        out->template_param = -1;
                        return true;
                    }
                    *out = gd9->ret;
                    return true;
                }
            }
            return false;
        }
    }
    int kind = !strcmp(sub, "list") ? 0 : !strcmp(sub, "set") ? 1
               : !strcmp(sub, "forward_list") ? 3 : !strcmp(sub, "deque") ? 5
               : !strcmp(sub, "unordered_set") ? 9 : !strcmp(sub, "unordered_map") ? 10
               : !strcmp(sub, "multiset") ? 11 : !strcmp(sub, "multimap") ? 12
               : !strcmp(sub, "unordered_multimap") ? 13 : !strcmp(sub, "unordered_multiset") ? 14
               : !strcmp(sub, "map") ? 2 : -1;
    if (!strcmp(sub, "vector")) {
        if (cur()->kind == TOP_LPAREN) {
            /* copy deduction: std::vector v(other) */
            char mname[128];
            snprintf(mname, sizeof(mname), "__cf_ctad_vector");
            int msid = cpp_struct_find(P, mname);
            if (msid < 0) {
                CppStruct *ms = struct_new(mname, false);
                msid = (int)(ms - P->structs);
                ms->is_vector = true;
                register_struct_ir(ms);
            }
            out->struct_id = msid;
            out->template_param = -1;
            return true;
        }
        if (cur()->kind != TOP_LBRACE) return false;
        CppExpr *e = parse_primary();
        if (!e || e->kind != CE_INITLIST || e->nargs < 1) return false;
        CppType elem = ctad_common_elem(e);
        out->struct_id = cpp_make_vector_struct_for(elem);
        out->template_param = -1;
        return true;
    }
    if (kind < 0) return false;
    if (cur()->kind == TOP_LPAREN) {
        /* copy deduction: std::map m(other) */
        char mname[128];
        snprintf(mname, sizeof(mname), "__cf_ctad_%s", sub);
        int msid = cpp_struct_find(P, mname);
        if (msid < 0) {
            CppStruct *ms = struct_new(mname, false);
            msid = (int)(ms - P->structs);
            register_struct_ir(ms);
            ms->is_map = (kind == 2 || kind == 10 || kind == 12 || kind == 13);
            ms->is_set = (kind == 1 || kind == 9 || kind == 11 || kind == 14);
            ms->is_list = (kind == 0);
            ms->is_deque = (kind == 5);
            ms->is_forward_list = (kind == 3);
            ms->is_unordered = (kind == 9 || kind == 10 || kind == 13 || kind == 14);
            ms->is_multi = (kind == 11 || kind == 12 || kind == 13 || kind == 14);
        }
        out->struct_id = msid;
        out->template_param = -1;
        return true;
    }
    return ctad_try_seq(kind, out);
}

/* Parse a declaration specifier sequence. Handles scalar keywords, typedef
 * names, std:: names, struct/union/class/enum. Sets *defined_something when
 * an inline aggregate definition was consumed. */
/* Nested type suffixes on builtin containers: T::iterator etc. */
static bool apply_seq_suffix(CppType base, const char *suffix, CppType *out) {
    if (base.struct_id < 0 || base.struct_id >= P->nstruct) return false;
    CppStruct *s = &P->structs[base.struct_id];
    bool isseq = s->is_vector || s->is_list || s->is_set || s->is_map ||
                 s->is_forward_list || s->is_initializer_list || s->is_bitset ||
                 s->is_string || s->is_array;
    CppType elem = s->vec_elem;
    if (isseq && (!strcmp(suffix, "iterator") || !strcmp(suffix, "const_iterator"))) {
        elem.is_ref = 0;
        elem.ptr++;
        elem.ndims = 0;
        *out = elem;
        return true;
    }
    if (isseq && !strcmp(suffix, "value_type")) { *out = elem; return true; }
    if (isseq && (!strcmp(suffix, "size_type") || !strcmp(suffix, "difference_type"))) {
        *out = cpp_type_scalar(TY_U64);
        return true;
    }
    if (s->is_bitset && !strcmp(suffix, "reference")) {
        CppType pt = cpp_type_scalar(TY_VOID);
        pt.struct_id = cpp_bitref_struct_id();
        *out = pt;
        return true;
    }
    if (s->is_bitset && !strcmp(suffix, "const_reference")) {
        *out = cpp_type_scalar(TY_BOOL);
        return true;
    }
    if (isseq && (!strcmp(suffix, "reference") || !strcmp(suffix, "const_reference"))) {
        elem.is_ref = 1;
        elem.ref_kind = 1;
        *out = elem;
        return true;
    }
    if (isseq && (!strcmp(suffix, "pointer") || !strcmp(suffix, "const_pointer"))) {
        elem.ptr++;
        *out = elem;
        return true;
    }
    if (!strcmp(suffix, "key_type") && s->is_map) {
        *out = P->structs[elem.struct_id].vec_elem;
        return true;
    }
    if (!strcmp(suffix, "mapped_type") && s->is_map) {
        *out = P->structs[elem.struct_id].vec_elem2;
        return true;
    }
    if ((!strcmp(suffix, "reverse_iterator") || !strcmp(suffix, "const_reverse_iterator")) &&
        isseq) {
        CppType it = cpp_type_scalar(TY_VOID);
        it.struct_id = make_reviter_struct(elem);
        *out = it;
        return true;
    }
    /* member typedef fallback: Class::name registered at parse */
    {
        char qn[300];
        const char *lastseg = s->name;
        char basebuf[192];
        cf_str_copy(basebuf, sizeof(basebuf), s->name);
        char *lt2 = strchr(basebuf, '<');
        if (lt2) *lt2 = '\0';
        snprintf(qn, sizeof(qn), "%s::%s", basebuf, suffix);
        (void)lastseg;
        for (int i = 0; i < P->ntypedef; i++) {
            if (!strcmp(P->typedefs[i].name, qn)) {
                if (s->tpl_template >= 0)
                    *out = cpp_subst_template_type(P->typedefs[i].type, s->tpl_template,
                                                   s->tpl_args, s->tpl_vals, s->ntpl_args);
                else
                    *out = P->typedefs[i].type;
                return true;
            }
        }
    }
    return false;
}


/* Consume a template-template parameter head:
 * `template <...> class` / `template <...> typename`. The inner
 * parameter list is skipped (kinds only); arity is not enforced. */
static void parse_template_template_head(int line) {
    advance(); /* template */
    expect(TOP_LT, "'<' in template template parameter");
    int depth = 1;
    while (depth > 0 && cur()->kind != TOP_EOF) {
        if (cur()->kind == TOP_LT) depth++;
        else if (cur()->kind == TOP_GT) {
            depth--;
            advance();
            continue;
        } else if (cur()->kind == TOP_RSHIFT) {
            depth -= 2;
            advance();
            continue;
        }
        advance();
    }
    if (!accept_ident("class") && !accept_ident("typename"))
        cpp_die(line, "expected 'class' or 'typename' after template parameter list");
}

/* Dependent instantiation headed by a template parameter, e.g.
 * T<U, N> where T is a template-template parameter: resolved by
 * subst_struct_id once T is bound to a concrete class template. */
static int make_param_dep_instantiation(int param_idx, CppType *targs,
                                        CppExpr **texprs, int nt) {
    if (nt > 8) cpp_die(cur()->line, "too many arguments in dependent template-id");
    char name[160];
    snprintf(name, sizeof(name), "__cf_depinst_tpl%d_%d", param_idx, P->nstruct);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    s->tpl_template = -2;
    s->dep_proto = -1;
    s->dep_tmpl_param = param_idx;
    s->ntpl_args = nt;
    s->ndep = nt;
    for (int i = 0; i < nt && i < 8; i++) {
        s->tpl_args[i] = targs[i];
        s->dep_exprs[i] = texprs[i];
    }
    s->is_class = true;
    s->size = 8;
    s->align = 8;
    register_struct_ir(s);
    return id;
}

/* Dependent instantiation of the class template currently being
 * defined (e.g. op<v2> inside op's own member template): clone the
 * proto's fields verbatim; subst_struct_id resolves it later. */
static int make_dep_instantiation(int proto_sid, CppType *targs, CppExpr **texprs, int nt) {
    char name[160];
    snprintf(name, sizeof(name), "__cf_depinst_%d_%d", proto_sid, P->nstruct);
    CppStruct *s = struct_new(name, false);
    int id = (int)(s - P->structs);
    s = &P->structs[id];
    CppStruct *proto = &P->structs[proto_sid];
    s->tpl_template = -2;
    s->dep_proto = proto_sid;
    s->ntpl_args = nt;
    s->ndep = nt;
    for (int i = 0; i < nt && i < 8; i++) {
        s->tpl_args[i] = targs[i];
        s->dep_exprs[i] = texprs[i];
    }
    s->is_class = proto->is_class;
    s->ns_id = proto->ns_id;
    s->nfields = proto->nfields;
    for (int i = 0; i < proto->nfields; i++) s->fields[i] = proto->fields[i];
    s->size = proto->size;
    s->align = proto->align;
    register_struct_ir(s);
    return id;
}

static CppExpr *parse_lambda(void) {
    int line = cur()->line;
    CppExpr *e = new_expr(CE_LAMBDA, line);
    e->lam_sid = -1;
    e->lam_fn = -1;
    e->lam_caps = cpp_alloc(sizeof(CppLambdaCapture) * 64);
    advance(); /* '[' */
    bool first = true;
    for (;;) {
        if (cur()->kind == TOP_RBRACK) { advance(); break; }
        if (cur()->kind == TOP_EOF) cpp_die(line, "unterminated lambda capture list");
        if (first && cur()->kind == TOP_ASSIGN &&
            (tok_at(1)->kind == TOP_RBRACK || tok_at(1)->kind == TOP_COMMA)) {
            e->lam_default = 1;
            advance();
            first = false;
            if (accept(TOP_COMMA)) continue;
            continue;
        }
        if (first && cur()->kind == TOP_AMP &&
            (tok_at(1)->kind == TOP_RBRACK || tok_at(1)->kind == TOP_COMMA)) {
            e->lam_default = 2;
            advance();
            first = false;
            if (accept(TOP_COMMA)) continue;
            continue;
        }
        first = false;
        if (e->nlam_caps >= 64) cpp_die(line, "too many lambda captures");
        CppLambdaCapture *cap = &e->lam_caps[e->nlam_caps];
        memset(cap, 0, sizeof(*cap));
        cap->mode = 0;
        if (cur()->kind == TOP_STAR) {
            advance();
            cap->mode = 3; /* [*this] */
            if (!is_ident("this")) cpp_die(line, "expected 'this' in lambda capture");
        } else if (cur()->kind == TOP_AMP) {
            advance();
            cap->mode = 1;
        }
        if (is_ident("this")) {
            snprintf(cap->name, sizeof(cap->name), "%s", "this");
            if (cap->mode == 0) cap->mode = 2;
            advance();
        } else if (cur()->kind == TOP_IDENT) {
            cf_str_copy(cap->name, sizeof(cap->name), cur()->text);
            advance();
        } else {
            cpp_die(cur()->line, "expected capture name in lambda");
        }
        if (accept(TOP_ASSIGN)) {
            cap->init = parse_assign_expr();
        } else if (cur()->kind == TOP_LBRACE) {
            cap->init = parse_primary();
        }
        accept(TOP_ELLIPSIS); /* pack expansion capture (elements captured individually at lowering) */
        e->nlam_caps++;
        if (accept(TOP_COMMA)) continue;
        if (cur()->kind == TOP_RBRACK) { advance(); break; }
        cpp_die(cur()->line, "expected ',' or ']' in lambda capture list");
    }
    if (cur()->kind == TOP_LPAREN) {
        e->lam_params = cpp_alloc(sizeof(CppParam) * CPP_MAX_PARAMS);
        parse_params(e->lam_params, &e->nlam_params, &e->lam_variadic);
    }
    for (;;) {
        if (is_ident("mutable")) { e->lam_mutable = true; advance(); continue; }
        if (is_ident("constexpr")) { advance(); continue; }
        if (is_ident("noexcept")) {
            advance();
            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
            continue;
        }
        if (is_ident("consteval")) { advance(); continue; }
        break;
    }
    if (cur()->kind == TOP_ARROW) {
        advance();
        SpecFlags fl3;
        memset(&fl3, 0, sizeof(fl3));
        bool def4 = false;
        e->lam_ret = parse_decl_type(&fl3, &def4);
        while (accept(TOP_STAR)) { e->lam_ret.ptr++; accept_ident("const"); }
        if (accept(TOP_LAND)) { e->lam_ret.is_ref = 1; e->lam_ret.ref_kind = 2; }
        else if (accept(TOP_AMP)) { e->lam_ret.is_ref = 1; e->lam_ret.ref_kind = 1; }
        e->lam_has_ret = true;
    }
    if (cur()->kind != TOP_LBRACE)
        cpp_die(cur()->line, "expected lambda body");
    e->stmt = parse_stmt();
    return e;
}

static CppType parse_decl_type(SpecFlags *flags, bool *defined_something) {
    CppType t = cpp_type_scalar(TY_VOID);
    bool seen = false;
    bool have_type = false; /* a concrete type word/name was consumed */
    int nsigned = 0; /* -1 unsigned, 1 signed, 0 unspecified */
    int nlong = 0;
    bool shorts = false, ints = false, chars = false, floats = false, doubles = false;
    bool want_complex = false;
    bool decl_const = false, decl_volatile = false;
    for (;;) {
        if (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK) {
            skip_attribute_spec();
            seen = true;
            continue;
        }
        /* a split '>' is the virtual current token: the type ends
         * here and the caller consumes the pending '>' */
        if (pending_gt > 0) break;
        /* nested type: Outer::Inner[<args>] */
        if (t.struct_id >= 0 && t.ptr == 0 && !t.is_ref &&
            cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            if (P->structs[t.struct_id].is_stringstream &&
                !strcmp(tok_at(1)->text, "sentry")) {
                advance();
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_sentry_struct();
                t.template_param = -1;
                continue;
            }
            /* seq container nested node handles */
            if ((P->structs[t.struct_id].is_set || P->structs[t.struct_id].is_map) &&
                (!strcmp(tok_at(1)->text, "node_type") ||
                 !strcmp(tok_at(1)->text, "insert_return_type"))) {
                bool is_node9 = !strcmp(tok_at(1)->text, "node_type");
                CppType elem9 = P->structs[t.struct_id].vec_elem;
                advance();
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = is_node9 ? make_node_type_struct(elem9)
                                       : make_insert_return_struct(elem9);
                t.template_param = -1;
                continue;
            }
            /* allocator_traits<Alloc>::nested defaults (pointer,
             * difference_type, is_always_equal, propagate_*) */
            {
                CppStruct *bs9 = &P->structs[t.struct_id];
                int at_idx9 = bs9->tpl_template;
                if (at_idx9 == -2 && bs9->dep_proto >= 0) {
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                        if (P->templates[ti9].is_class &&
                            P->templates[ti9].proto_struct == bs9->dep_proto) { at_idx9 = ti9; break; }
                }
                const char *mem9 = tok_at(1)->text;
                if (at_idx9 >= 0 && !strcmp(P->templates[at_idx9].name, "allocator_traits") &&
                    (!strcmp(mem9, "pointer") || !strcmp(mem9, "difference_type") ||
                     !strcmp(mem9, "is_always_equal") || !strcmp(mem9, "value_type") ||
                     CF_CSTR_PREFIX(mem9, "propagate_on_container_"))) {
                    CppType alloc9 = bs9->ntpl_args > 0 ? bs9->tpl_args[0]
                                                       : cpp_type_scalar(TY_VOID);
                    CppType result9;
                    bool have9 = false;
                    /* Alloc's own nested typedef wins */
                    if (alloc9.struct_id >= 0) {
                        char abase[256];
                        snprintf(abase, sizeof(abase), "%s", P->structs[alloc9.struct_id].name);
                        char *lt9 = strchr(abase, '<');
                        if (lt9) *lt9 = '\0';
                        char qn9[512];
                        cpp_qualify(qn9, sizeof(qn9), abase, mem9);
                        /* exact qualified match only: typedef_find_qname
                         * would fall back to any same-named member typedef */
                        CppTypedef *ntd9 = NULL;
                        for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                            if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                        if (ntd9) {
                            result9 = ntd9->type;
                            int it9 = P->structs[alloc9.struct_id].tpl_template;
                            if (it9 >= 0 && P->structs[alloc9.struct_id].ntpl_args > 0)
                                result9 = cpp_subst_template_type(result9, it9,
                                    P->structs[alloc9.struct_id].tpl_args,
                                    P->structs[alloc9.struct_id].tpl_vals,
                                    P->structs[alloc9.struct_id].ntpl_args);
                            have9 = true;
                        }
                    }
                    if (!have9 && !strcmp(mem9, "pointer")) {
                        CppType vt9 = alloc9;
                        if (alloc9.struct_id >= 0) {
                            char abase[256];
                            snprintf(abase, sizeof(abase), "%s", P->structs[alloc9.struct_id].name);
                            char *lt9 = strchr(abase, '<');
                            if (lt9) *lt9 = '\0';
                            char qn9[512];
                            snprintf(qn9, sizeof(qn9), "%s::value_type", abase);
                            CppTypedef *ntd9 = NULL;
                            for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                                if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                            if (ntd9) {
                                vt9 = ntd9->type;
                                int it9 = P->structs[alloc9.struct_id].tpl_template;
                                if (it9 >= 0 && P->structs[alloc9.struct_id].ntpl_args > 0)
                                    vt9 = cpp_subst_template_type(vt9, it9,
                                        P->structs[alloc9.struct_id].tpl_args,
                                        P->structs[alloc9.struct_id].tpl_vals,
                                        P->structs[alloc9.struct_id].ntpl_args);
                            }
                        }
                        result9 = vt9;
                        result9.is_ref = 0;
                        result9.ref_kind = 0;
                        result9.ptr++;
                        have9 = true;
                    } else if (!have9 && !strcmp(mem9, "difference_type")) {
                        result9 = cpp_type_scalar(TY_I64);
                        have9 = true;
                    } else if (!have9 && !strcmp(mem9, "value_type")) {
                        result9 = alloc9;
                        result9.ptr = 0;
                        result9.is_ref = 0;
                        result9.ref_kind = 0;
                        have9 = true;
                    } else if (!have9) {
                        bool empty9 = alloc9.struct_id >= 0 &&
                                      P->structs[alloc9.struct_id].nfields == 0;
                        const char *want9 = (CF_CSTR_PREFIX(mem9, "propagate_on_container_") || !empty9)
                                                ? "false_type" : "true_type";
                        CppTypedef *tt9 = typedef_find_qname(want9);
                        if (!tt9) {
                            char qn9[128];
                            snprintf(qn9, sizeof(qn9), "std::%s", want9);
                            tt9 = typedef_find_qname(qn9);
                        }
                        if (tt9) {
                            result9 = tt9->type;
                            have9 = true;
                        }
                    }
                    if (have9) {
                        advance();
                        advance();
                        t = result9;
                        seen = true;
                        have_type = true;
                        continue;
                    }
                }
            }
            int child9 = find_child_struct(t.struct_id, tok_at(1)->text);
            if (child9 < 0 &&
                ((!P->structs[t.struct_id].is_tpl_prototype &&
                  P->structs[t.struct_id].tpl_template >= 0 &&
                  P->structs[t.struct_id].tpl_template < P->ntemplate) ||
                 P->structs[t.struct_id].tpl_template == -2)) {
                /* nested type of a class-template instantiation (or of a
                 * dependent instantiation of one): the child is registered
                 * under the prototype; instantiate the synthetic nested
                 * template with the enclosing arguments (plus any own
                 * <args> for nested templates) */
                int proto9 = -1;
                CppType eargs9[16];
                int64_t evals9[16];
                int ne9 = 0;
                {
                    CppStruct *bs9 = &P->structs[t.struct_id];
                    if (bs9->tpl_template == -2) {
                        proto9 = bs9->dep_proto;
                        for (int ai9 = 0; ai9 < bs9->ntpl_args && ne9 < 16; ai9++) {
                            eargs9[ne9] = bs9->tpl_args[ai9];
                            evals9[ne9] = bs9->tpl_vals[ai9];
                            if (bs9->dep_exprs[ai9])
                                (void)eval_const(bs9->dep_exprs[ai9], &evals9[ne9]);
                            ne9++;
                        }
                    } else {
                        proto9 = P->templates[bs9->tpl_template].proto_struct;
                        for (int ai9 = 0; ai9 < bs9->ntpl_args && ne9 < 16; ai9++) {
                            eargs9[ne9] = bs9->tpl_args[ai9];
                            evals9[ne9] = bs9->tpl_vals[ai9];
                            ne9++;
                        }
                    }
                }
                int pchild9 = proto9 >= 0 ? find_child_struct(proto9, tok_at(1)->text) : -1;
                if (pchild9 >= 0) {
                    int ct9 = -1;
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                        if (P->templates[ti9].is_class &&
                            P->templates[ti9].proto_struct == pchild9 &&
                            P->templates[ti9].member_of == proto9) { ct9 = ti9; break; }
                    if (ct9 >= 0) {
                        CppType cargs9[16];
                        int64_t cvals9[16];
                        int nc9 = 0;
                        for (int ai9 = 0; ai9 < ne9 && nc9 < 16; ai9++) {
                            cargs9[nc9] = eargs9[ai9];
                            cvals9[nc9] = evals9[ai9];
                            nc9++;
                        }
                        advance();
                        advance();
                        if (cur()->kind == TOP_LT &&
                            P->templates[ct9].member_param_base > 0) {
                            CppType ta9[16];
                            int64_t tv9[16];
                            uint8_t ti9v[16];
                            CppExpr *te9[16];
                            int nt9 = 0;
                            if (parse_tpl_arg_list(ta9, tv9, ti9v, te9, &nt9)) {
                                for (int ai9 = 0; ai9 < nt9 && nc9 < 16; ai9++) {
                                    cargs9[nc9] = ta9[ai9];
                                    cvals9[nc9] = tv9[ai9];
                                    nc9++;
                                }
                            }
                        }
                        int nid9 = cpp_instantiate_class_template(ct9, cargs9, cvals9, nc9);
                        if (nid9 >= 0) {
                            t.struct_id = nid9;
                            t.template_param = -1;
                            t.dt_expr = NULL;
                            continue;
                        }
                    }
                }
            }
            if (child9 < 0) {
                /* allocator_traits<Alloc>::nested defaults (fallback path) */
                {
                    CppStruct *bs9 = &P->structs[t.struct_id];
                    int at_idx9 = bs9->tpl_template;
                    if (at_idx9 == -2 && bs9->dep_proto >= 0) {
                        for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                            if (P->templates[ti9].is_class &&
                                P->templates[ti9].proto_struct == bs9->dep_proto) { at_idx9 = ti9; break; }
                    }
                    const char *mem9 = tok_at(1)->text;
                    if (at_idx9 >= 0 && !strcmp(P->templates[at_idx9].name, "allocator_traits") &&
                        (!strcmp(mem9, "pointer") || !strcmp(mem9, "difference_type") ||
                         !strcmp(mem9, "is_always_equal") || !strcmp(mem9, "value_type") ||
                         !strcmp(mem9, "allocator_type") || !strcmp(mem9, "size_type") ||
                         CF_CSTR_PREFIX(mem9, "propagate_on_container_"))) {
                        CppType alloc9 = bs9->ntpl_args > 0 ? bs9->tpl_args[0]
                                                           : cpp_type_scalar(TY_VOID);
                        CppType result9;
                        bool have9 = false;
                        if (alloc9.struct_id >= 0) {
                            char abase[256];
                            snprintf(abase, sizeof(abase), "%s", P->structs[alloc9.struct_id].name);
                            char *lt9 = strchr(abase, '<');
                            if (lt9) *lt9 = '\0';
                            const char *want9 = mem9;
                            char qn9[512];
                            cpp_qualify(qn9, sizeof(qn9), abase, want9);
                            CppTypedef *ntd9 = NULL;
                            for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                                if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                            if (ntd9) {
                                result9 = ntd9->type;
                                int it9 = P->structs[alloc9.struct_id].tpl_template;
                                if (it9 >= 0 && P->structs[alloc9.struct_id].ntpl_args > 0)
                                    result9 = cpp_subst_template_type(result9, it9,
                                        P->structs[alloc9.struct_id].tpl_args,
                                        P->structs[alloc9.struct_id].tpl_vals,
                                        P->structs[alloc9.struct_id].ntpl_args);
                                have9 = true;
                            }
                        }
                        if (!have9 && !strcmp(mem9, "difference_type")) {
                            result9 = cpp_type_scalar(TY_I64);
                            have9 = true;
                        } else if (!have9 && !strcmp(mem9, "pointer")) {
                            CppType vt9 = alloc9;
                            if (alloc9.struct_id >= 0) {
                                char abase[256];
                                snprintf(abase, sizeof(abase), "%s", P->structs[alloc9.struct_id].name);
                                char *lt9 = strchr(abase, '<');
                                if (lt9) *lt9 = '\0';
                                char qn9[512];
                                snprintf(qn9, sizeof(qn9), "%s::value_type", abase);
                                CppTypedef *ntd9 = NULL;
                                for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                                    if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                                if (ntd9) {
                                    vt9 = ntd9->type;
                                    int it9 = P->structs[alloc9.struct_id].tpl_template;
                                    if (it9 >= 0 && P->structs[alloc9.struct_id].ntpl_args > 0)
                                        vt9 = cpp_subst_template_type(vt9, it9,
                                            P->structs[alloc9.struct_id].tpl_args,
                                            P->structs[alloc9.struct_id].tpl_vals,
                                            P->structs[alloc9.struct_id].ntpl_args);
                                }
                            }
                            result9 = vt9;
                            result9.is_ref = 0;
                            result9.ref_kind = 0;
                            result9.ptr++;
                            have9 = true;
                        } else if (!have9 && !strcmp(mem9, "value_type")) {
                            result9 = alloc9;
                            result9.ptr = 0;
                            result9.is_ref = 0;
                            result9.ref_kind = 0;
                            have9 = true;
                        } else if (!have9 && !strcmp(mem9, "allocator_type")) {
                            result9 = alloc9;
                            have9 = true;
                        } else if (!have9 && !strcmp(mem9, "size_type")) {
                            /* falls back to difference_type */
                            if (alloc9.struct_id >= 0) {
                                char abase[256];
                                snprintf(abase, sizeof(abase), "%s", P->structs[alloc9.struct_id].name);
                                char *lt9 = strchr(abase, '<');
                                if (lt9) *lt9 = '\0';
                                char qn9[512];
                                snprintf(qn9, sizeof(qn9), "%s::difference_type", abase);
                                for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--) {
                                    if (!strcmp(P->typedefs[ti9].name, qn9)) {
                                        result9 = P->typedefs[ti9].type;
                                        int it9 = P->structs[alloc9.struct_id].tpl_template;
                                        if (it9 >= 0 && P->structs[alloc9.struct_id].ntpl_args > 0)
                                            result9 = cpp_subst_template_type(result9, it9,
                                                P->structs[alloc9.struct_id].tpl_args,
                                                P->structs[alloc9.struct_id].tpl_vals,
                                                P->structs[alloc9.struct_id].ntpl_args);
                                        have9 = true;
                                        break;
                                    }
                                }
                            }
                            if (!have9) { result9 = cpp_type_scalar(TY_U64); have9 = true; }
                        } else if (!have9) {
                            bool empty9 = alloc9.struct_id >= 0 &&
                                          P->structs[alloc9.struct_id].nfields == 0;
                            const char *want9 = (CF_CSTR_PREFIX(mem9, "propagate_on_container_") || !empty9)
                                                    ? "false_type" : "true_type";
                            CppTypedef *tt9 = typedef_find_qname(want9);
                            if (!tt9) {
                                char qn9[128];
                                snprintf(qn9, sizeof(qn9), "std::%s", want9);
                                tt9 = typedef_find_qname(qn9);
                            }
                            if (tt9) {
                                result9 = tt9->type;
                                have9 = true;
                            }
                        }
                        if (have9) {
                            advance();
                            advance();
                            t = result9;
                            seen = true;
                            have_type = true;
                            continue;
                        }
                    }
                }
                /* nested typedef of an instantiation: Engine::result_type */
                char base9[256];
                int base_sid9 = t.struct_id;
                if (P->structs[base_sid9].tpl_template == -2 &&
                    P->structs[base_sid9].dep_proto >= 0)
                    base_sid9 = P->structs[base_sid9].dep_proto;
                snprintf(base9, sizeof(base9), "%s", P->structs[base_sid9].name);
                char *lt9 = strchr(base9, '<');
                if (lt9) *lt9 = '\0';
                char qn9[512];
                cpp_qualify(qn9, sizeof(qn9), base9, tok_at(1)->text);
                CppTypedef *ntd9 = typedef_find_qname(qn9);
                if (!ntd9) {
                    /* member typedefs are registered under the plain
                     * "<Struct>::<member>" name (not a namespace path) */
                    for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                        if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                }
                if (ntd9) {
                    CppType nt9 = ntd9->type;
                    int it9 = P->structs[t.struct_id].tpl_template;
                    if (it9 == -2 && P->structs[t.struct_id].dep_proto >= 0) {
                        for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                            if (P->templates[ti9].is_class &&
                                P->templates[ti9].proto_struct ==
                                    P->structs[t.struct_id].dep_proto) { it9 = ti9; break; }
                    }
                    if (it9 >= 0 && P->structs[t.struct_id].ntpl_args > 0)
                        nt9 = cpp_subst_template_type(nt9, it9,
                            P->structs[t.struct_id].tpl_args,
                            P->structs[t.struct_id].tpl_vals,
                            P->structs[t.struct_id].ntpl_args);
                    advance();
                    advance();
                    t = nt9;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            if (child9 >= 0) {
                advance();
                advance();
                t.struct_id = child9;
                t.template_param = -1;
                t.dt_expr = NULL;
                if (cur()->kind == TOP_LT) {
                    int ct9 = -1;
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                        if (P->templates[ti9].is_class &&
                            P->templates[ti9].proto_struct == child9) { ct9 = ti9; break; }
                    if (ct9 >= 0) {
                        CppType ta9[16];
                        int64_t tv9[16];
                        uint8_t ti9v[16];
                        CppExpr *te9[16];
                        int nt9 = 0;
                        if (parse_tpl_arg_list(ta9, tv9, ti9v, te9, &nt9)) {
                            bool dep9 = false;
                            for (int ai9 = 0; ai9 < nt9; ai9++) {
                                if (ti9v[ai9] && !eval_const(te9[ai9], &tv9[ai9])) dep9 = true;
                                else if (!ti9v[ai9] && (ta9[ai9].template_param >= 0 || ta9[ai9].dt_expr)) dep9 = true;
                            }
                            t.struct_id = dep9
                                ? make_dep_instantiation(child9, ta9, te9, nt9)
                                : cpp_instantiate_class_template(ct9, ta9, tv9, nt9);
                        }
                    } else {
                        skip_template_args();
                    }
                }
                continue;
            }
        }
        if (cur()->kind != TOP_IDENT) break;
        const char *w = cur()->text;
        if (!strcmp(w, "const") || !strcmp(w, "volatile") || !strcmp(w, "constexpr") ||
            !strcmp(w, "mutable") || !strcmp(w, "register")) {
            if (!strcmp(w, "const")) { t.is_const = 1; decl_const = true; }
            if (!strcmp(w, "volatile")) { t.is_volatile = 1; decl_volatile = true; }
            advance();
            seen = true;
            continue;
        }
        if ((!strcmp(w, "decltype") || !strcmp(w, "typeof") || !strcmp(w, "__typeof__")) &&
            tok_at(1)->kind == TOP_LPAREN && !have_type) {
            advance();
            advance(); /* '(' */
            if (is_ident("auto") && tok_at(1)->kind == TOP_RPAREN) {
                advance();
                advance();
                t.is_decltype_auto = true;
                t.is_auto = true;
            } else {
                t.dt_expr = parse_expr(true);
                expect(TOP_RPAREN, "')' after decltype");
            }
            seen = true;
            have_type = true;
            continue;
        }
        if (!strcmp(w, "alignas") && tok_at(1)->kind == TOP_LPAREN) {
            advance();
            skip_balanced(TOP_LPAREN, TOP_RPAREN);
            seen = true;
            continue;
        }
        if (!strcmp(w, "static")) { flags->is_static = true; advance(); seen = true; continue; }
        if (!strcmp(w, "thread_local") || !strcmp(w, "_Thread_local") ||
            !strcmp(w, "__thread")) {
            flags->is_thread_local = true;
            advance();
            seen = true;
            continue;
        }
        if (!strcmp(w, "explicit")) { advance(); seen = true; continue; }
        if (!strcmp(w, "typedef")) { flags->is_typedef = true; advance(); seen = true; continue; }
        if (!strcmp(w, "virtual")) {
            flags->is_virtual = true;
            advance();
            seen = true;
            continue;
        }
        if (!strcmp(w, "extern") || !strcmp(w, "inline")) {
            advance();
            seen = true;
            continue;
        }
        if (!strcmp(w, "_Complex") || !strcmp(w, "__complex__")) {
            want_complex = true;
            advance();
            seen = true;
            continue;
        }
        if (!strcmp(w, "friend")) cpp_die(cur()->line, "'friend' is not supported yet");
        if (tpl_active_count > 0 && cur()->kind == TOP_IDENT) {
            bool matched_param = false;
            for (int pi = 0; pi < tpl_active_count; pi++) {
                if (tpl_active_names[pi][0] && !strcmp(w, tpl_active_names[pi])) {
                    t.template_param = pi;
                    {
                        /* dependent nested type: Param::member[::member...]
                         * (also Param::template member) -> dt_expr chain,
                         * resolved by subst_type at instantiation */
                        int save_pi = pi;
                        char pname2[128];
                        cf_str_copy(pname2, sizeof(pname2), w);
                        advance();
                        if (!tpl_active_is_value[save_pi]) {
                            while (cur()->kind == TOP_COLONCOLON &&
                                   tok_at(1)->kind == TOP_IDENT) {
                                const char *mname = tok_at(1)->text;
                                int advn = 2;
                                if (!strcmp(mname, "template") &&
                                    tok_at(2)->kind == TOP_IDENT) {
                                    mname = tok_at(2)->text;
                                    advn = 3;
                                }
                                CppExpr *base_e;
                                if (t.dt_expr) {
                                    base_e = t.dt_expr;
                                } else {
                                    base_e = new_expr(CE_IDENT, cur()->line);
                                    snprintf(base_e->name, sizeof(base_e->name), "%s", pname2);
                                }
                                CppExpr *me = new_expr(CE_MEMBER, cur()->line);
                                me->a = base_e;
                                cf_str_copy(me->name, sizeof(me->name), mname);
                                t.dt_expr = me;
                                for (int k = 0; k < advn; k++) advance();
                            }
                        }
                        if (!tpl_active_is_value[save_pi] && !t.dt_expr &&
                            cur()->kind == TOP_LT) {
                            /* Param<args>: instantiation headed by a
                             * template parameter (template-template) */
                            CppType targs2[16];
                            int64_t tvals2[16];
                            uint8_t isval2[16];
                            CppExpr *texprs2[16];
                            int ntargs2 = 0;
                            bool atr2 = parse_tpl_arg_list(targs2, tvals2, isval2, texprs2, &ntargs2);
                            if (atr2) {
                                int dep_sid2 = make_param_dep_instantiation(
                                    save_pi, targs2, texprs2, ntargs2);
                                t.struct_id = dep_sid2;
                                t.template_param = -1;
                            }
                        }
                        seen = true;
                        have_type = true;
                        matched_param = true;
                        break;
                    }
                }
            }
            if (matched_param) continue;
        }
        /* nested type of the enclosing struct referenced by its bare
         * name (preferred over same-named nested types elsewhere);
         * walk the enclosing chain so that e.g. `param_type` inside
         * DistB::param_type refers to DistB's own nested type, not an
         * earlier-registered same-named nested type of another class */
        if (parsing_struct_id >= 0 && cur()->kind == TOP_IDENT &&
            tok_at(1)->kind != TOP_LT) {
            int child9 = -1;
            for (int anc9 = parsing_struct_id; anc9 >= 0 && child9 < 0;
                 anc9 = P->structs[anc9].parent_struct) {
                if (!strcmp(P->structs[anc9].name, w)) child9 = anc9;
                else child9 = find_child_struct(anc9, w);
            }
            if (child9 >= 0) {
                advance();
                t.struct_id = child9;
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
        }
        if (!strcmp(w, "typename")) { advance(); seen = true; continue; }
        if (is_type_start_word(w) && strcmp(w, "typename")) {
            /* handled below for aggregates/enums; scalars here */
            if (!strcmp(w, "void")) { t.base = TY_VOID; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "bool")) { t.base = TY_BOOL; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "char")) { chars = true; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "char8_t")) { chars = true; advance(); seen = true; continue; }
            if (!strcmp(w, "char16_t") || !strcmp(w, "char32_t") || !strcmp(w, "wchar_t")) {
                /* distinct bases: values coincide with unsigned short /
                 * unsigned int / int on this platform, which keeps
                 * template-specialization matching (keyed on the base)
                 * correct for wide-character types too */
                t.base = !strcmp(w, "wchar_t") ? TY_I32
                         : !strcmp(w, "char16_t") ? TY_U16 : TY_U32;
                advance();
                seen = true;
                continue;
            }
            if (!strcmp(w, "short")) { shorts = true; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "int")) { ints = true; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "long")) { nlong++; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "float")) { floats = true; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "double")) { doubles = true; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "signed")) { nsigned = 1; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "unsigned")) { nsigned = -1; advance(); seen = true; have_type = true; continue; }
            if (!strcmp(w, "auto")) {
                flags->is_auto = true;
                t.is_auto = 1;
                advance();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(w, "struct") || !strcmp(w, "union") || !strcmp(w, "class")) {
                bool is_union = !strcmp(w, "union");
                int enclosing_sid9 = parsing_struct_id;
                int enclosing_tpl9 = tpl_active_count;
                advance();
                while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
                    skip_attribute_spec();
                char name[256] = "";
                if (cur()->kind == TOP_IDENT) {
                    snprintf(name, sizeof(name), "%s", cur()->text);
                    advance();
                }
                bool spec_final = accept_ident("final");
                /* elaborated specifier `struct S` without body */
                if (cur()->kind != TOP_LBRACE && cur()->kind != TOP_COLON) {
                    int id = name[0] ? struct_find_qname(name) : -1;
                    if (id < 0 && name[0]) {
                        /* forward declaration / opaque use */
                        CppStruct *s = struct_new(name, is_union);
                        id = (int)(s - P->structs);
                        s->size = 8;
                    }
                    if (spec_final && id >= 0) P->structs[id].is_final_spec = true;
                    if (id >= 0 && parsing_struct_id >= 0 && id != parsing_struct_id &&
                        P->structs[id].parent_struct < 0)
                        P->structs[id].parent_struct = parsing_struct_id;
                    t.struct_id = id;
                    seen = true;
                    continue;
                }
                /* inheritance: copy base fields (data layout subset) */
                CppStruct *self = NULL;
                int self_id = name[0] ? struct_find_qname(name) : -1;
                /* a definition in a nested namespace shadows a
                 * same-named struct from an enclosing namespace; a
                 * nested class definition likewise shadows a same-named
                 * class nested in a different enclosing struct */
                if (self_id >= 0 && parsing_struct_id < 0 &&
                    P->structs[self_id].ns_id != P->parse_cur_ns)
                    self_id = -1;
                if (self_id >= 0 && parsing_struct_id >= 0 &&
                    P->structs[self_id].parent_struct >= 0 &&
                    P->structs[self_id].parent_struct != parsing_struct_id)
                    self_id = -1;
                if (self_id < 0) {
                    self = struct_new(name[0] ? name : "", is_union);
                    self_id = (int)(self - P->structs);
                } else self = &P->structs[self_id];
                if (parsing_struct_id >= 0 && self_id != parsing_struct_id &&
                    P->structs[self_id].parent_struct < 0)
                    P->structs[self_id].parent_struct = parsing_struct_id;
                if (enclosing_sid9 >= 0 && enclosing_tpl9 > 0 && self_id != enclosing_sid9) {
                    /* nested type defined inside a class template:
                     * register a dependent class template over the
                     * enclosing parameters so substitutions instantiate it */
                    int exists9 = 0;
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++)
                        if (P->templates[ti9].is_class &&
                            P->templates[ti9].proto_struct == self_id) { exists9 = 1; break; }
                    if (!exists9) {
                        if (P->ntemplate == P->template_cap) {
                            P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                            P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                        }
                        int nti9 = P->ntemplate++;
                        CppTemplate *nt9 = &P->templates[nti9];
                        memset(nt9, 0, sizeof(*nt9));
                        nt9->is_class = true;
                        nt9->member_of = enclosing_sid9;
                        nt9->member_param_base = 0;
                        nt9->nparams = enclosing_tpl9;
                        for (int pi9 = 0; pi9 < enclosing_tpl9 && pi9 < CPP_MAX_TPL_PARAMS; pi9++) {
                            nt9->param_is_value[pi9] = tpl_active_is_value[pi9] ? 1 : 0;
                            cf_str_copy(nt9->param_names[pi9], sizeof(nt9->param_names[0]), tpl_active_names[pi9]);
                        }
                        nt9->proto_struct = self_id;
                        cf_str_copy(nt9->name, sizeof(nt9->name), P->structs[self_id].name);
                        nt9->ns_id = P->structs[self_id].ns_id;
                        P->structs[self_id].tpl_template = nti9;
                        P->structs[self_id].is_tpl_prototype = true;
                    }
                }
                if (tpl_active_count > 0) tpl_defining_proto = self_id;
                P->structs[self_id].is_class = !strcmp(w, "class");
                if (spec_final) P->structs[self_id].is_final_spec = true;
                int bases[16];
                int nbases = 0;
                if (accept(TOP_COLON)) {
                    for (;;) {
                        uint8_t baccess = P->structs[self_id].is_class ? CPP_ACC_PRIVATE : CPP_ACC_PUBLIC;
                        bool bvirtual = false;
                        if (accept_ident("public")) baccess = CPP_ACC_PUBLIC;
                        else if (accept_ident("private")) baccess = CPP_ACC_PRIVATE;
                        else if (accept_ident("protected")) baccess = CPP_ACC_PROTECTED;
                        if (accept_ident("virtual")) bvirtual = true;
                        if (accept_ident("public")) baccess = CPP_ACC_PUBLIC;
                        else if (accept_ident("private")) baccess = CPP_ACC_PRIVATE;
                        else if (accept_ident("protected")) baccess = CPP_ACC_PROTECTED;
                        if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected base class name");
                        char bname[256];
                        snprintf(bname, sizeof(bname), "%s", cur()->text);
                        advance();
                        while (cur()->kind == TOP_COLONCOLON) {
                            advance();
                            if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected base class name segment");
                            append_name(bname, sizeof(bname), cur()->text);
                            advance();
                        }
                        int bid = -1;
                        {
                            const char *lseg9 = bname;
                            for (const char *q9 = bname; *q9; q9++)
                                if (q9[0] == ':' && q9[1] == ':') lseg9 = q9 + 2;
                            if (!strcmp(lseg9, "basic_streambuf") &&
                                cur()->kind == TOP_LT) {
                                int ln9 = cur()->line;
                                CppType el9 = cpp_type_scalar(TY_I8);
                                advance();
                                el9 = parse_tpl_component_type(ln9);
                                if (!accept_gt())
                                    cpp_die(ln9, "expected '>' after basic_streambuf arguments");
                                bid = make_streambuf_struct(el9);
                            } else if (!strcmp(lseg9, "streambuf")) {
                                bid = make_streambuf_struct(cpp_type_scalar(TY_I8));
                            } else if (!strcmp(lseg9, "ios") || !strcmp(lseg9, "ios_base")) {
                                bid = make_ios_struct();
                            }
                        }
                        if (cur()->kind == TOP_LT && bid < 0) {
                            int tidx = cpp_find_class_template(bname);
                            if (tidx < 0)
                                cpp_die(cur()->line, "base class '%s' is not defined", bname);
                            CppType targs[16];
                            int64_t tvals[16] = {0};
                            uint8_t isval[16];
                            CppExpr *texprs[16];
                            int ntargs = 0;
                            if (!parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs))
                                cpp_die(cur()->line, "bad template arguments for base class '%s'", bname);
                            for (int ai = 0; ai < ntargs; ai++)
                                if (isval[ai] && texprs[ai]) eval_const(texprs[ai], &tvals[ai]);
                            bid = cpp_instantiate_class_template(tidx, targs, tvals, ntargs);
                        } else if (bid < 0) {
                            bid = struct_find_qname(bname);
                        }
                        if (bid < 0) cpp_die(cur()->line, "base class '%s' is not defined", bname);
                        if (nbases < 16) bases[nbases++] = bid;
                        {
                            CppStruct *self2 = &P->structs[self_id];
                            if (self2->nbases < 16) {
                                self2->bases[self2->nbases].struct_id = bid;
                                self2->bases[self2->nbases].access = baccess;
                                /* AUDIT[RED] CPP-12 (source): virtual base inheritance recorded then ignored */
                                self2->bases[self2->nbases].is_virtual = bvirtual;
                                self2->nbases++;
                            }
                        }
                        if (!accept(TOP_COMMA)) break;
                    }
                }
                expect(TOP_LBRACE, "'{' in aggregate definition");
                self = &P->structs[self_id]; /* bases may have realloc'd */
                /* lay out base fields first; record each base subobject
                 * offset for this-adjustment during member lookup */
                for (int bi = 0; bi < nbases; bi++) {
                    CppStruct *b = &P->structs[bases[bi]];
                    {
                        /* AUDIT[BLACK] CPP-06 (source): MI base offset diverges from field placement (OOB) */
                        uint32_t boff = self->is_union ? 0 : align_up(self->size, b->align);
                        if (bi < self->nbases) self->bases[bi].offset = boff;
                    }
                    for (int fi = 0; fi < b->nfields; fi++) {
                        if (self->nfields >= CPP_MAX_FIELDS) break;
                        CppField *dst = &self->fields[self->nfields++];
                        *dst = b->fields[fi];
                        dst->inherited = true;
                        uint32_t al = cpp_type_align(&dst->type);
                        if (!self->is_union) {
                            self->size = align_up(self->size, al);
                            dst->offset = self->size;
                            self->size += dst->size;
                        }
                        if (al > self->align) self->align = al;
                    }
                }
                parse_aggregate_members(self_id);
                if (defined_something) *defined_something = true;
                t.struct_id = self_id;
                seen = true;
                continue;
            }
            if (!strcmp(w, "enum")) {
                advance();
                bool scoped_enum = accept_ident("class");
                scoped_enum = accept_ident("struct") || scoped_enum;
                while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
                    skip_attribute_spec();
                char name[256] = "";
                if (cur()->kind == TOP_IDENT) {
                    snprintf(name, sizeof(name), "%s", cur()->text);
                    advance();
                }
                /* underlying type `enum E : int` */
                {
                    CppType ut9 = cpp_type_scalar(TY_I32);
                    if (accept(TOP_COLON)) {
                        ut9 = parse_decl_type(flags, defined_something);
                        ut9.ptr = 0;
                        ut9.is_ref = 0;
                        ut9.ref_kind = 0;
                        ut9.ndims = 0;
                    }
                    if (name[0]) {
                        char nspath9[256] = "";
                        cpp_ns_path(P, P->parse_cur_ns, nspath9, sizeof(nspath9), false);
                        if (nspath9[0]) {
                            char qn9[512];
                            snprintf(qn9, sizeof(qn9), "%s::%s", nspath9, name);
                            enum_under_add(qn9, ut9);
                        }
                        if (parsing_struct_id >= 0) {
                            char qn9[512];
                            snprintf(qn9, sizeof(qn9), "%s::%s",
                                     P->structs[parsing_struct_id].name, name);
                            enum_under_add(qn9, ut9);
                        }
                        enum_under_add(name, ut9);
                    }
                }
                if (accept(TOP_LBRACE)) parse_enum_body(name, scoped_enum);
                if (name[0]) {
                    typedef_add(name, cpp_type_scalar(TY_I32));
                    if (parsing_struct_id >= 0) {
                        char qn9[384];
                        snprintf(qn9, sizeof(qn9), "%s::%s", P->structs[parsing_struct_id].name, name);
                        typedef_add(qn9, cpp_type_scalar(TY_I32));
                    }
                }
                t.base = TY_I32;
                seen = true;
                continue;
            }
            if (!strcmp(w, "typename")) { advance(); seen = true; continue; }
        }
        bool chrono_prelude9 = false;
        if (!strcmp(w, "std") && tok_at(1)->kind == TOP_COLONCOLON &&
            tok_at(2)->kind == TOP_IDENT && !strcmp(tok_at(2)->text, "chrono") &&
            tok_at(3)->kind == TOP_COLONCOLON && tok_at(4)->kind == TOP_IDENT) {
            char qn9[300];
            snprintf(qn9, sizeof(qn9), "std::chrono::%s", tok_at(4)->text);
            chrono_prelude9 = cpp_find_class_template(qn9) >= 0 ||
                              cpp_find_function_template(tok_at(4)->text) >= 0 ||
                              typedef_find_scoped(tok_at(4)->text) != NULL ||
                              struct_find_qname(qn9) >= 0;
        }
        if (!chrono_prelude9 && !strcmp(w, "std") && tok_at(1)->kind == TOP_COLONCOLON &&
            tok_at(2)->kind == TOP_IDENT) {
            char sub[128];
            cf_str_copy(sub, sizeof(sub), tok_at(2)->text);
            CppTypedef *td = typedef_find_scoped(sub);
            advance();
            advance();
            advance();
            if (td && !seen) {
                t = td->type;
                seen = true;
                continue;
            }
            if (td) { t = td->type; seen = true; continue; }
            if (!have_type && !seen) {
                int sv9 = tok_pos;
                CppType ct9;
                bool ok9 = ctad_try_decl_args(sub, &ct9);
                tok_seek(sv9);
                if (ok9) {
                    t = ct9;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            {
                char sqn9[256];
                snprintf(sqn9, sizeof(sqn9), "std::%s", sub);
                int ssid9 = struct_find_qname(sqn9);
                if (ssid9 >= 0 && cur()->kind == TOP_COLONCOLON &&
                    tok_at(1)->kind == TOP_IDENT && !have_type) {
                    /* std::Class::nested-type: only when the nested name
                     * actually resolves to a type of the class */
                    char qn9[300];
                    cpp_qualify(qn9, sizeof(qn9), sub, tok_at(1)->text);
                    bool nested_type9 = find_child_struct(ssid9, tok_at(1)->text) >= 0;
                    if (!nested_type9) {
                        for (int ti9 = 0; ti9 < P->ntypedef; ti9++)
                            if (!strcmp(P->typedefs[ti9].name, qn9)) { nested_type9 = true; break; }
                    }
                    if (nested_type9) {
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = ssid9;
                        t.template_param = -1;
                        seen = true;
                        have_type = true;
                        continue;
                    }
                }
            }
            if (!strcmp(sub, "vector") && cur()->kind == TOP_LT && !have_type) {
                t = parse_vector_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!have_type && cur()->kind == TOP_LBRACE &&
                (!strcmp(sub, "list") || !strcmp(sub, "set") || !strcmp(sub, "map") ||
                 !strcmp(sub, "deque") || !strcmp(sub, "forward_list") || !strcmp(sub, "vector") ||
                 !strcmp(sub, "unordered_set") || !strcmp(sub, "unordered_map") ||
                 !strcmp(sub, "multiset") || !strcmp(sub, "multimap") ||
                 !strcmp(sub, "unordered_multimap") || !strcmp(sub, "unordered_multiset"))) {
                int k9 = !strcmp(sub, "list") ? 0 : !strcmp(sub, "set") ? 1
                         : !strcmp(sub, "forward_list") ? 3 : !strcmp(sub, "deque") ? 5
                         : !strcmp(sub, "unordered_set") ? 9 : !strcmp(sub, "unordered_map") ? 10
                         : !strcmp(sub, "multiset") ? 11 : !strcmp(sub, "multimap") ? 12
                         : !strcmp(sub, "unordered_multimap") ? 13 : !strcmp(sub, "unordered_multiset") ? 14
                         : !strcmp(sub, "vector") ? 0 : 2;
                /* vector uses kind 0 prefix slot in make_seq_struct via
                 * its own maker; map kind 2 for map/multimap handled above */
                int sv9 = tok_pos;
                CppType ct9;
                const char *pfx9 = !strcmp(sub, "map") ? "map" : !strcmp(sub, "vector") ? "vector" : ctad_seq_prefix(k9);
                CppType elem9;
                bool ok9 = false;
                {
                    CppExpr *e9 = parse_primary();
                    if (e9 && e9->kind == CE_INITLIST && e9->nargs >= 1) {
                        elem9 = ctad_deduced_scalar(e9->args[0]);
                        ok9 = true;
                    }
                }
                tok_seek(sv9);
                (void)ct9;
                if (ok9) {
                    t = cpp_type_scalar(TY_VOID);
                    t.struct_id = !strcmp(sub, "vector")
                                      ? make_seq_struct(elem9, "vector", 15)
                                      : make_seq_struct(elem9, pfx9, k9);
                    t.template_param = -1;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            if ((!strcmp(sub, "list") || !strcmp(sub, "set") || !strcmp(sub, "map") ||
                 !strcmp(sub, "deque") || !strcmp(sub, "queue") || !strcmp(sub, "stack") ||
                 !strcmp(sub, "priority_queue") || !strcmp(sub, "forward_list") || !strcmp(sub, "initializer_list") ||
                 !strcmp(sub, "unordered_set") || !strcmp(sub, "unordered_map") ||
                 !strcmp(sub, "multiset") || !strcmp(sub, "multimap") ||
                 !strcmp(sub, "unordered_multimap") || !strcmp(sub, "unordered_multiset")) && cur()->kind == TOP_LT && !have_type) {
                int kind = !strcmp(sub, "list") ? 0 : !strcmp(sub, "set") ? 1
                           : !strcmp(sub, "forward_list") ? 3 : !strcmp(sub, "initializer_list") ? 4
                           : !strcmp(sub, "deque") ? 5 : !strcmp(sub, "queue") ? 6
                           : !strcmp(sub, "stack") ? 7 : !strcmp(sub, "priority_queue") ? 8
                           : !strcmp(sub, "unordered_set") ? 9 : !strcmp(sub, "unordered_map") ? 10
                           : !strcmp(sub, "multiset") ? 11 : !strcmp(sub, "multimap") ? 12
                           : !strcmp(sub, "unordered_multimap") ? 13 : !strcmp(sub, "unordered_multiset") ? 14 : 2;
                t = parse_seq_type(kind);
                seen = true;
                have_type = true;
                continue;
            }
            if (trait_name_is_builtin(sub) && cur()->kind == TOP_LT && !have_type) {
                t = parse_trait_type(sub);
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "istream") || !strcmp(sub, "ostream") ||
                 !strcmp(sub, "iostream") || !strcmp(sub, "wistream") ||
                 !strcmp(sub, "wostream") || !strcmp(sub, "wiostream")) && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_stringstream_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "fstream") || !strcmp(sub, "ifstream") ||
                 !strcmp(sub, "ofstream") || !strcmp(sub, "wfstream") ||
                 !strcmp(sub, "wifstream") || !strcmp(sub, "wofstream")) && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_fstream_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "ios") || !strcmp(sub, "ios_base")) && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_ios_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "streambuf") && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_streambuf_struct(cpp_type_scalar(TY_I8));
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "basic_streambuf") && cur()->kind == TOP_LT && !have_type) {
                int ln3 = cur()->line;
                expect(TOP_LT, "'<' after basic_streambuf");
                CppType el3 = parse_tpl_component_type(ln3);
                if (!accept_gt()) cpp_die(ln3, "expected '>' after basic_streambuf argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_streambuf_struct(el3);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "reference_wrapper") && cur()->kind == TOP_LT && !have_type) {
                t = parse_refwrap_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (insert_iter_kind_of(sub) && cur()->kind == TOP_LT && !have_type) {
                t = parse_insert_iter_type(sub);
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "function") || !strcmp(sub, "packaged_task")) &&
                cur()->kind == TOP_LT && !have_type) {
                t = parse_function_sig_type(!strcmp(sub, "packaged_task"));
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "bitset") && cur()->kind == TOP_LT && !have_type) {
                t = parse_bitset_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "common_type") && cur()->kind == TOP_LT && !have_type) {
                t = parse_common_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "integer_sequence") && cur()->kind == TOP_LT && !have_type) {
                t = parse_integer_sequence(false);
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "make_integer_sequence") && cur()->kind == TOP_LT && !have_type) {
                t = parse_integer_sequence(true);
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "tuple_size") && cur()->kind == TOP_LT && !have_type) {
                int ln2 = cur()->line;
                expect(TOP_LT, "'<' after tuple_size");
                CppType targ = parse_tpl_component_type(ln2);
                if (!accept_gt()) cpp_die(ln2, "expected '>' after tuple_size argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_tuple_size_struct(targ);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "chrono") && cur()->kind == TOP_COLONCOLON &&
                tok_at(1)->kind == TOP_IDENT && !have_type) {
                advance(); /* :: */
                char dname[128];
                cf_str_copy(dname, sizeof(dname), cur()->text);
                advance();
                if (cur()->kind == TOP_LT) {
                    /* duration<Rep, Period>: skip the argument list */
                    skip_template_args();
                }
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_chrono_struct(dname);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "reverse_iterator") || !strcmp(sub, "const_reverse_iterator")) &&
                cur()->kind == TOP_LT && !have_type) {
                t = parse_reviter_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "messages_base") && cur()->kind == TOP_COLONCOLON &&
                tok_at(1)->kind == TOP_IDENT && !strcmp(tok_at(1)->text, "catalog") && !have_type) {
                advance();
                advance();
                t = cpp_type_scalar(TY_I32);
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "nullptr_t") && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.ptr = 1;
                t.is_nullptr_t = true;
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "tuple_element") || !strcmp(sub, "tuple_element_t")) &&
                cur()->kind == TOP_LT && !have_type) {
                t = parse_tuple_element(!strcmp(sub, "tuple_element_t"));
                seen = true;
                have_type = true;
                continue;
            }
            if ((CF_CSTR_PREFIX(sub, "codecvt")) && cur()->kind == TOP_LT && !have_type) {
                /* codecvt<...> / codecvt_utf8<Elem> etc: identity facet */
                char dn2[160];
                snprintf(dn2, sizeof(dn2), "%s", sub);
                /* cursor is at '<' (name already consumed): skip args */
                skip_template_args();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_codecvt_struct(dn2[0] ? dn2 : "codecvt", cpp_type_scalar(TY_I32));
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "wstring_convert") || !strcmp(sub, "wbuffer_convert")) &&
                cur()->kind == TOP_LT && !have_type) {
                char dn3[160];
                snprintf(dn3, sizeof(dn3), "%s", sub);
                /* args: first is the codecvt type; parse generically */
                int ln3 = cur()->line;
                expect(TOP_LT, "'<' after wstring_convert");
                CppType cvt = parse_tpl_component_type(ln3);
                while (accept(TOP_COMMA)) (void)parse_tpl_component_type(ln3);
                if (!accept_gt()) cpp_die(ln3, "expected '>' after wstring_convert arguments");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_wconv_struct(dn3, cvt);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "shared_ptr") || !strcmp(sub, "unique_ptr") ||
                 !strcmp(sub, "weak_ptr")) && cur()->kind == TOP_LT && !have_type) {
                t = parse_smart_ptr_type(sub);
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "regex_traits") && cur()->kind == TOP_LT && !have_type) {
                int ln9 = cur()->line;
                advance();
                CppType elem9 = parse_tpl_component_type(ln9);
                if (!accept_gt()) cpp_die(ln9, "expected '>' after regex_traits argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_regex_traits_struct(elem9);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "regex") || !strcmp(sub, "basic_regex")) && !have_type) {
                if (cur()->kind == TOP_LT) skip_template_args();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_regex_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "sub_match") && cur()->kind == TOP_LT && !have_type) {
                int ln9 = cur()->line;
                advance();
                CppType it9 = parse_tpl_component_type(ln9);
                if (!accept_gt()) cpp_die(ln9, "expected '>' after sub_match argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_sub_match_struct(it9);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "cmatch") && !have_type) {
                CppType it = cpp_type_scalar(TY_I8);
                it.is_const = 1;
                it.ptr = 1;
                it.template_param = -1;
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_match_results_struct(it);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "regex_constants") && cur()->kind == TOP_COLONCOLON &&
                tok_at(1)->kind == TOP_IDENT && !strcmp(tok_at(1)->text, "syntax_option_type") &&
                !have_type) {
                advance();
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_syntax_option_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "match_results") && cur()->kind == TOP_LT && !have_type) {
                int ln4 = cur()->line;
                expect(TOP_LT, "'<' after match_results");
                CppType it = parse_tpl_component_type(ln4);
                if (!accept_gt()) cpp_die(ln4, "expected '>' after match_results argument");
                int msid = make_match_results_struct(it);
                /* nested suffixes */
                if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
                    const char *suf = tok_at(1)->text;
                    CppType pt = it;
                    pt.ptr = 0;
                    pt.ndims = 0;
                    pt.dims[0] = 0;
                    if (!strcmp(suf, "reference")) {
                        pt.is_ref = 1;
                        pt.ref_kind = 1;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "const_reference")) {
                        pt.is_const = 1;
                        pt.is_ref = 1;
                        pt.ref_kind = 1;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "value_type")) {
                        pt.is_const = 0;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "iterator") || !strcmp(suf, "const_iterator")) {
                        advance(); advance();
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = make_match_iter_struct(it);
                        t.template_param = -1;
                    } else if (!strcmp(suf, "size_type")) {
                        advance(); advance();
                        t = cpp_type_scalar(TY_U64);
                    } else if (!strcmp(suf, "difference_type")) {
                        advance(); advance();
                        t = cpp_type_scalar(TY_I64);
                    } else {
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = msid;
                        t.template_param = -1;
                    }
                } else {
                    t = cpp_type_scalar(TY_VOID);
                    t.struct_id = msid;
                    t.template_param = -1;
                }
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "valarray") && cur()->kind == TOP_LT && !have_type) {
                t = parse_valarray_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "type_info") && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = cpp_make_typeinfo_struct_for();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "type_index") && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = cpp_make_typeinfo_struct_for();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "complex") && cur()->kind == TOP_LT && !have_type) {
                t = parse_complex_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "pair") && !have_type &&
                (cur()->kind == TOP_LPAREN || cur()->kind == TOP_LBRACE)) {
                int sv9 = tok_pos;
                CppType ct9;
                bool ok9 = ctad_try_pair(&ct9);
                tok_seek(sv9);
                if (ok9) {
                    t = ct9;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            if (!strcmp(sub, "pair") && cur()->kind == TOP_LT && !have_type) {
                t = parse_pair_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "tuple") && !have_type &&
                (cur()->kind == TOP_LPAREN || cur()->kind == TOP_LBRACE)) {
                int sv9 = tok_pos;
                CppType ct9;
                bool ok9 = ctad_try_tuple(&ct9);
                tok_seek(sv9);
                if (ok9) {
                    t = ct9;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            if (!strcmp(sub, "tuple") && cur()->kind == TOP_LT && !have_type) {
                t = parse_tuple_type();
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "string") || !strcmp(sub, "wstring")) && !have_type) {
                t = parse_string_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "basic_string") && cur()->kind == TOP_LT && !have_type) {
                skip_template_args();
                t = parse_string_type();
                seen = true;
                have_type = true;
                continue;
            }
            if ((!strcmp(sub, "stringstream") || !strcmp(sub, "wstringstream") ||
                 !strcmp(sub, "istringstream") || !strcmp(sub, "ostringstream") ||
                 !strcmp(sub, "wistringstream") || !strcmp(sub, "wostringstream") ||
                 !strcmp(sub, "basic_stringstream") || !strcmp(sub, "basic_istringstream") ||
                 !strcmp(sub, "basic_ostringstream")) && !have_type) {
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_stringstream_struct();
                seen = true;
                have_type = true;
                continue;
            }
            if (!strcmp(sub, "array") && cur()->kind == TOP_LT && !have_type) {
                t = parse_array_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (!have_type && cur()->kind != TOP_LT) {
                /* plain std type from a prelude (std::mutex, std::thread) */
                char qn[160];
                snprintf(qn, sizeof(qn), "std::%s", sub);
                int sid = struct_find_qname(qn);
                if (sid >= 0) {
                    t = cpp_type_scalar(TY_VOID);
                    t.struct_id = sid;
                    seen = true;
                    have_type = true;
                    continue;
                }
            }
            if (cur()->kind == TOP_LT && !have_type) {
                int save_std = tok_pos;
                CppType targs[16];
                int64_t tvals[16];
                uint8_t isval[16];
                CppExpr *texprs[16];
                int ntargs = 0;
                if (parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs)) {
                    int tidx = cpp_find_class_template(sub);
                    if (tidx >= 0) {
                        bool dep = false;
                        for (int ai = 0; ai < ntargs; ai++) {
                            if (isval[ai]) {
                                int64_t vv;
                                if (!eval_const(texprs[ai], &vv)) {
                                    CppType fpt9;
                                    if (fn_ptr_type_for_expr(texprs[ai], &fpt9)) {
                                        targs[ai] = fpt9;
                                        tvals[ai] = 0;
                                        } else if (ctad_global_decay_type(texprs[ai], &fpt9)) {
                                        targs[ai] = fpt9;
                                        tvals[ai] = 0;
                                        } else dep = true;
                                } else tvals[ai] = vv;
                            } else if (targs[ai].template_param >= 0 || targs[ai].dt_expr) dep = true;
                        }
                        int sid2 = dep
                            ? make_dep_instantiation(P->templates[tidx].proto_struct,
                                                     targs, texprs, ntargs)
                            : cpp_instantiate_class_template(tidx, targs, tvals, ntargs);
                        /* nested member type: Class<Args>::name */
                        if (cur()->kind == TOP_COLONCOLON &&
                            tok_at(1)->kind == TOP_IDENT) {
                            const char *last = sub;
                            for (const char *q2 = sub; *q2; q2++)
                                if (q2[0] == ':' && q2[1] == ':') last = q2 + 2;
                            char qn2[300];
                            cpp_qualify(qn2, sizeof(qn2), last, tok_at(1)->text);
                            /* exact qualified match only: plain-name
                             * fallbacks would match another class's
                             * same-named member typedef */
                            CppTypedef *ntd = NULL;
                            for (int ti9 = 0; ti9 < P->ntypedef; ti9++)
                                if (!strcmp(P->typedefs[ti9].name, qn2)) { ntd = &P->typedefs[ti9]; break; }
                            if (ntd) {
                                t = cpp_subst_template_type(ntd->type, tidx, targs, tvals, ntargs);
                                advance();
                                advance();
                                seen = true;
                                have_type = true;
                                continue;
                            }
                        }
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = sid2;
                        seen = true;
                        have_type = true;
                        continue;
                    }
                }
                tok_seek(save_std);
            }
            /* std::string / other std types: mark unsupported sentinel;
             * consume any template argument list. */
            if (cur()->kind == TOP_LT) skip_template_args();
            t.base = 0xFFFE;
            seen = true;
            continue;
        }
        if (!have_type && (tok_at(1)->kind == TOP_LT || tok_at(1)->kind == TOP_COLONCOLON)) {
            int save_tid = tok_pos;
            char qq[256] = "";
            bool saw_lt = false;
            while (cur()->kind == TOP_IDENT) {
                append_name(qq, sizeof(qq), cur()->text);
                advance();
                if (cur()->kind == TOP_LT) { saw_lt = true; break; }
                if (cur()->kind != TOP_COLONCOLON) break;
                advance();
            }
            if (saw_lt) {
                CppType targs[16];
                int64_t tvals[16];
                uint8_t isval[16];
                CppExpr *texprs[16];
                int ntargs = 0;
                bool atok = parse_tpl_arg_list(targs, tvals, isval, texprs, &ntargs);
                if (atok) {
                    int tidx = cpp_find_class_template(qq);
                    if (tidx < 0 && tpl_defining_proto >= 0 &&
                        struct_find_scoped(qq) == tpl_defining_proto) {
                        int dep_sid = make_dep_instantiation(tpl_defining_proto, targs, texprs, ntargs);
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = dep_sid;
                        seen = true;
                        have_type = true;
                        continue;
                    }
                    if (tidx >= 0) {
                        bool dep = false;
                        for (int ai = 0; ai < ntargs; ai++) {
                            if (isval[ai]) {
                                int64_t vv;
                                if (!eval_const(texprs[ai], &vv)) {
                                    CppType fpt9;
                                    if (fn_ptr_type_for_expr(texprs[ai], &fpt9)) {
                                        targs[ai] = fpt9;
                                        tvals[ai] = 0;
                                        } else if (ctad_global_decay_type(texprs[ai], &fpt9)) {
                                        targs[ai] = fpt9;
                                        tvals[ai] = 0;
                                        } else dep = true;
                                } else tvals[ai] = vv;
                            } else if (targs[ai].template_param >= 0 || targs[ai].dt_expr) dep = true;
                        }
                        int sid2 = dep
                            ? make_dep_instantiation(P->templates[tidx].proto_struct,
                                                     targs, texprs, ntargs)
                            : cpp_instantiate_class_template(tidx, targs, tvals, ntargs);
                        if (cur()->kind == TOP_COLONCOLON &&
                            tok_at(1)->kind == TOP_IDENT) {
                            const char *last = qq;
                            for (const char *q2 = qq; *q2; q2++)
                                if (q2[0] == ':' && q2[1] == ':') last = q2 + 2;
                            char qn2[300];
                            snprintf(qn2, sizeof(qn2), "%s::%s", last, tok_at(1)->text);
                            CppTypedef *ntd = typedef_find_qname(qn2);
                            if (!ntd) ntd = typedef_find_scoped(tok_at(1)->text);
                            if (!ntd) {
                                for (int ti9 = 0; ti9 < P->ntypedef; ti9++)
                                    if (!strcmp(P->typedefs[ti9].name, qn2)) { ntd = &P->typedefs[ti9]; break; }
                            }
                            if (ntd) {
                                t = cpp_subst_template_type(ntd->type, tidx, targs, tvals, ntargs);
                                advance();
                                advance();
                                seen = true;
                                have_type = true;
                                continue;
                            }
                        }
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = sid2;
                        seen = true;
                        have_type = true;
                        continue;
                    }
                }
            }
            tok_seek(save_tid);
        }
        if (!have_type && tok_at(1)->kind == TOP_COLONCOLON) {
            /* qualified type name: ns::...::Type */
            char qq[256] = "";
            const CppTok *tt = cur();
            int ntok = 0;
            while (tt->kind == TOP_IDENT && ntok < 24) {
                append_name(qq, sizeof(qq), tt->text);
                ntok++;
                tt = tok_at(ntok);
                if (tt->kind == TOP_COLONCOLON) { ntok++; tt = tok_at(ntok); }
                else break;
            }
            int qsid = struct_find_qname(qq);
            CppTypedef *qtd = qsid < 0 ? typedef_find_qname(qq) : NULL;
            if (qsid < 0 && !qtd) {
                /* ns::Class::NestedType: prefix resolves to a struct and
                 * the final segment is a nested type of it */
                const char *lsep9 = NULL;
                for (const char *q9 = qq; q9[0] && q9[1]; q9++)
                    if (q9[0] == ':' && q9[1] == ':') lsep9 = q9;
                if (lsep9) {
                    char pref9[256];
                    size_t pl9 = (size_t)(lsep9 - qq);
                    if (pl9 < sizeof(pref9)) {
                        memcpy(pref9, qq, pl9);
                        pref9[pl9] = '\0';
                        const char *member9 = lsep9 + 2;
                        int psid9 = struct_find_qname(pref9);
                        if (psid9 >= 0) {
                            bool nested9 = find_child_struct(psid9, member9) >= 0;
                            if (!nested9) {
                                char qn9[300];
                                snprintf(qn9, sizeof(qn9), "%s::%s", P->structs[psid9].name, member9);
                                for (int ti9 = 0; ti9 < P->ntypedef; ti9++)
                                    if (!strcmp(P->typedefs[ti9].name, qn9)) { nested9 = true; break; }
                            }
                            if (nested9) {
                                int adv9 = 1;
                                for (const char *q9 = pref9; *q9; q9++)
                                    if (q9[0] == ':' && q9[1] == ':') adv9 += 2;
                                for (int k9 = 0; k9 < adv9; k9++) advance();
                                t = cpp_type_scalar(TY_VOID);
                                t.struct_id = psid9;
                                t.template_param = -1;
                                seen = true;
                                have_type = true;
                                continue;
                            }
                        }
                    }
                }
            }
            if (qsid >= 0 || qtd) {
                if (qsid >= 0) {
                    t = cpp_type_scalar(TY_VOID);
                    t.struct_id = qsid;
                } else {
                    t = qtd->type;
                }
                for (int k = 0; k < ntok; k++) advance();
                seen = true;
                continue;
            }
        }
        int sid = struct_find_scoped(w);
        if (sid >= 0 && !have_type) {
            t.struct_id = sid;
            advance();
            seen = true;
            have_type = true;
            if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
                CppType suff_t;
                CppType bt2 = cpp_type_scalar(TY_VOID);
                bt2.struct_id = sid;
                if (apply_seq_suffix(bt2, tok_at(1)->text, &suff_t)) {
                    advance();
                    advance();
                    t = suff_t;
                }
            }
            continue;
        }
        /* known STL names imported by `using namespace std;` */
        {
            bool is_stl = is_stl_name(w);
            if (is_stl && !strcmp(w, "vector") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_vector_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "list") || !strcmp(w, "set") || !strcmp(w, "map") ||
                !strcmp(w, "deque") || !strcmp(w, "queue") || !strcmp(w, "stack") ||
                !strcmp(w, "priority_queue") || !strcmp(w, "forward_list") || !strcmp(w, "initializer_list") ||
                !strcmp(w, "unordered_set") || !strcmp(w, "unordered_map") ||
                !strcmp(w, "multiset") || !strcmp(w, "multimap") ||
                !strcmp(w, "unordered_multimap") || !strcmp(w, "unordered_multiset")) && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                int kind = !strcmp(w, "list") ? 0 : !strcmp(w, "set") ? 1
                           : !strcmp(w, "forward_list") ? 3 : !strcmp(w, "initializer_list") ? 4
                           : !strcmp(w, "deque") ? 5 : !strcmp(w, "queue") ? 6
                           : !strcmp(w, "stack") ? 7 : !strcmp(w, "priority_queue") ? 8
                           : !strcmp(w, "unordered_set") ? 9 : !strcmp(w, "unordered_map") ? 10
                           : !strcmp(w, "multiset") ? 11 : !strcmp(w, "multimap") ? 12
                           : !strcmp(w, "unordered_multimap") ? 13 : !strcmp(w, "unordered_multiset") ? 14 : 2;
                t = parse_seq_type(kind);
                seen = true;
                have_type = true;
                continue;
            }
            if (trait_name_is_builtin(w) && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_trait_type(w);
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "bitset") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_bitset_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "common_type") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_common_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "integer_sequence") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_integer_sequence(false);
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "make_integer_sequence") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_integer_sequence(true);
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "reverse_iterator") || !strcmp(w, "const_reverse_iterator")) &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_reviter_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "tuple_element") || !strcmp(w, "tuple_element_t")) &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_tuple_element(!strcmp(w, "tuple_element_t"));
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && CF_CSTR_PREFIX(w, "codecvt") && tok_at(1)->kind == TOP_LT && !have_type) {
                char dn2[160];
                cf_str_copy(dn2, sizeof(dn2), w);
                advance();
                skip_template_args();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_codecvt_struct(dn2, cpp_type_scalar(TY_I32));
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "wstring_convert") || !strcmp(w, "wbuffer_convert")) &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                char dn3[160];
                cf_str_copy(dn3, sizeof(dn3), w);
                advance();
                int ln3 = cur()->line;
                expect(TOP_LT, "'<' after wstring_convert");
                CppType cvt = parse_tpl_component_type(ln3);
                while (accept(TOP_COMMA)) (void)parse_tpl_component_type(ln3);
                if (!accept_gt()) cpp_die(ln3, "expected '>' after wstring_convert arguments");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_wconv_struct(dn3, cvt);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "istream") || !strcmp(w, "ostream") ||
                           !strcmp(w, "iostream") || !strcmp(w, "wistream") ||
                           !strcmp(w, "wostream") || !strcmp(w, "wiostream")) && !have_type) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_stringstream_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "fstream") || !strcmp(w, "ifstream") ||
                           !strcmp(w, "ofstream") || !strcmp(w, "wfstream") ||
                           !strcmp(w, "wifstream") || !strcmp(w, "wofstream")) && !have_type) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_fstream_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "ios") || !strcmp(w, "ios_base")) && !have_type) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_ios_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "streambuf") && !have_type) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_streambuf_struct(cpp_type_scalar(TY_I8));
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "basic_streambuf") &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                int ln3 = cur()->line;
                expect(TOP_LT, "'<' after basic_streambuf");
                CppType el3 = parse_tpl_component_type(ln3);
                if (!accept_gt()) cpp_die(ln3, "expected '>' after basic_streambuf argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_streambuf_struct(el3);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "reference_wrapper") &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_refwrap_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && insert_iter_kind_of(w) &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_insert_iter_type(w);
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "function") || !strcmp(w, "packaged_task")) &&
                tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_function_sig_type(!strcmp(w, "packaged_task"));
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "shared_ptr") || !strcmp(w, "unique_ptr") ||
                           !strcmp(w, "weak_ptr")) && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_smart_ptr_type(w);
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "regex_traits") && tok_at(1)->kind == TOP_LT && !have_type) {
                int ln9 = cur()->line;
                advance();
                advance();
                CppType elem9 = parse_tpl_component_type(ln9);
                if (!accept_gt()) cpp_die(ln9, "expected '>' after regex_traits argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_regex_traits_struct(elem9);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "regex") || !strcmp(w, "basic_regex")) && !have_type) {
                advance();
                if (cur()->kind == TOP_LT) skip_template_args();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_regex_struct();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "match_results") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                int ln4 = cur()->line;
                expect(TOP_LT, "'<' after match_results");
                CppType it = parse_tpl_component_type(ln4);
                if (!accept_gt()) cpp_die(ln4, "expected '>' after match_results argument");
                int msid = make_match_results_struct(it);
                if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
                    const char *suf = tok_at(1)->text;
                    CppType pt = it;
                    pt.ptr = 0;
                    pt.ndims = 0;
                    pt.dims[0] = 0;
                    if (!strcmp(suf, "reference")) {
                        pt.is_ref = 1;
                        pt.ref_kind = 1;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "const_reference")) {
                        pt.is_const = 1;
                        pt.is_ref = 1;
                        pt.ref_kind = 1;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "value_type")) {
                        pt.is_const = 0;
                        advance(); advance();
                        t = pt;
                    } else if (!strcmp(suf, "iterator") || !strcmp(suf, "const_iterator")) {
                        advance(); advance();
                        t = it;
                    } else if (!strcmp(suf, "size_type")) {
                        advance(); advance();
                        t = cpp_type_scalar(TY_U64);
                    } else if (!strcmp(suf, "difference_type")) {
                        advance(); advance();
                        t = cpp_type_scalar(TY_I64);
                    } else {
                        t = cpp_type_scalar(TY_VOID);
                        t.struct_id = msid;
                        t.template_param = -1;
                    }
                } else {
                    t = cpp_type_scalar(TY_VOID);
                    t.struct_id = msid;
                    t.template_param = -1;
                }
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "sub_match") && tok_at(1)->kind == TOP_LT && !have_type) {
                int ln9 = cur()->line;
                advance();
                advance();
                CppType it9 = parse_tpl_component_type(ln9);
                if (!accept_gt()) cpp_die(ln9, "expected '>' after sub_match argument");
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_sub_match_struct(it9);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "cmatch") && !have_type) {
                advance();
                CppType it = cpp_type_scalar(TY_I8);
                it.is_const = 1;
                it.ptr = 1;
                it.template_param = -1;
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_match_results_struct(it);
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "valarray") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_valarray_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "type_index") && !have_type &&
                tok_at(1)->kind != TOP_LT) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = cpp_make_typeinfo_struct_for();
                t.template_param = -1;
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "complex") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance();
                t = parse_complex_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "pair") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_pair_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "tuple") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_tuple_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "string") || !strcmp(w, "wstring")) && !have_type) {
                advance();
                t = parse_string_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "basic_string") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                skip_template_args();
                t = parse_string_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && (!strcmp(w, "stringstream") || !strcmp(w, "wstringstream") ||
                           !strcmp(w, "istringstream") || !strcmp(w, "ostringstream") ||
                           !strcmp(w, "wistringstream") || !strcmp(w, "wostringstream") ||
                           !strcmp(w, "basic_stringstream") || !strcmp(w, "basic_istringstream") ||
                           !strcmp(w, "basic_ostringstream")) && !have_type) {
                advance();
                t = cpp_type_scalar(TY_VOID);
                t.struct_id = make_stringstream_struct();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && !strcmp(w, "array") && tok_at(1)->kind == TOP_LT && !have_type) {
                advance(); /* name */
                t = parse_array_type();
                seen = true;
                have_type = true;
                continue;
            }
            if (is_stl && tok_at(1)->kind == TOP_LT) {
                advance(); /* name */
                skip_template_args();
                t.base = 0xFFFE;
                seen = true;
                continue;
            }
            if (is_stl && !seen) {
                advance();
                t.base = 0xFFFE;
                seen = true;
                continue;
            }
        }
        CppTypedef *td = typedef_find_scoped(w);
        if (td && !have_type) {
            CppType base = td->type;
            advance();
            if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
                CppType suff_t;
                if (apply_seq_suffix(base, tok_at(1)->text, &suff_t)) {
                    advance();
                    advance();
                    base = suff_t;
                } else if (base.struct_id >= 0) {
                    /* nested member typedef: <Struct>::<member> */
                    char bn9[256];
                    snprintf(bn9, sizeof(bn9), "%s", P->structs[base.struct_id].name);
                    char *lt9 = strchr(bn9, '<');
                    if (lt9) *lt9 = '\0';
                    char qn9[sizeof(bn9) + sizeof(tok_at(1)->text) + 1];
                    cpp_qualify(qn9, sizeof(qn9), bn9, tok_at(1)->text);
                    CppTypedef *ntd9 = typedef_find_qname(qn9);
                    if (!ntd9) {
                        for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                            if (!strcmp(P->typedefs[ti9].name, qn9)) { ntd9 = &P->typedefs[ti9]; break; }
                    }
                    if (ntd9) {
                        advance();
                        advance();
                        base = ntd9->type;
                    }
                }
            }
            if (!seen) t = base;
            else {
                /* typedef name followed by more specifiers is unusual; keep */
                t = base;
            }
            seen = true;
            have_type = true; /* a typedef name is a complete type: a following ident is the declarator name */
            continue;
        }
        break;
    }
    if (!seen) {
        return t; /* TY_VOID with no words consumed; caller checks */
    }
    if (t.base != TY_VOID || floats || doubles || shorts || ints || chars || nlong > 0 || nsigned != 0) {
        if (floats) t.base = TY_F32;
        else if (doubles) t.base = nlong > 0 ? TY_F64 : TY_F64;
        else if (chars) t.base = nsigned < 0 ? TY_U8 : TY_I8;
        else if (shorts) t.base = nsigned < 0 ? TY_U16 : TY_I16;
        else if (nlong >= 1) t.base = nsigned < 0 ? TY_U64 : TY_I64;
        else if (ints || nsigned != 0) t.base = nsigned < 0 ? TY_U32 : TY_I32;
        /* plain void stays TY_VOID unless contradicted above */
        if (t.base == TY_VOID && (ints || chars)) t.base = TY_I32;
    }
    if (decl_const) t.is_const = 1;
    if (decl_volatile) t.is_volatile = 1;
    if (want_complex && t.struct_id < 0 && t.base != TY_VOID) {
        CppType et = t;
        et.ptr = 0;
        et.is_ref = 0;
        et.ref_kind = 0;
        et.template_param = -1;
        CppType ct = cpp_type_scalar(TY_VOID);
        ct.struct_id = make_complex_struct(et);
        ct.template_param = -1;
        ct.is_const = t.is_const;
        t = ct;
    }
    return t;
}

/* Speculatively parse `Class::*` (or `vector<Elem>::*`) at the cursor.
 * On success consumes through the '*' and returns the class index. */
static bool try_parse_member_ptr_class(int *sid_out) {
    int save = tok_pos;
    if (cur()->kind != TOP_IDENT) return false;
    char first[128];
    cf_str_copy(first, sizeof(first), cur()->text);
    if (tok_at(1)->kind == TOP_LT) {
        advance();
        advance(); /* '<' */
        bool ok = false;
        CppType elem = parse_type_name(&ok);
        if (!ok || !accept_gt()) { tok_seek(save); return false; }
        if (!strcmp(first, "vector") && cur()->kind == TOP_COLONCOLON &&
            tok_at(1)->kind == TOP_STAR) {
            advance();
            advance();
            *sid_out = make_vector_struct(elem);
            return true;
        }
        tok_seek(save);
        return false;
    }
    char qq[256] = "";
    while (cur()->kind == TOP_IDENT) {
        char seg[128];
        cf_str_copy(seg, sizeof(seg), cur()->text);
        if (qq[0]) strncat(qq, "::", sizeof(qq) - strlen(qq) - 1);
        strncat(qq, seg, sizeof(qq) - strlen(qq) - 1);
        advance();
        if (cur()->kind == TOP_LT) {
            int save2 = tok_pos;
            advance();
            bool ok2 = false;
            CppType elem2 = parse_type_name(&ok2);
            if (ok2 && accept_gt()) {
                if (!strcmp(seg, "vector") && cur()->kind == TOP_COLONCOLON &&
                    tok_at(1)->kind == TOP_STAR) {
                    advance();
                    advance();
                    *sid_out = make_vector_struct(elem2);
                    return true;
                }
                /* other template-id segment: keep scanning (find will fail) */
            } else {
                tok_seek(save2);
            }
        }
        if (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_STAR) {
            advance();
            advance();
            int sid = struct_find_qname(qq);
            if (sid < 0) { tok_seek(save); return false; }
            *sid_out = sid;
            return true;
        }
        if (cur()->kind != TOP_COLONCOLON) break;
        advance(); /* consume '::', loop expects an identifier segment */
    }
    tok_seek(save);
    return false;
}

/* abstract declarator suffixes shared by try_parse_type and
 * trailing-return parsing: R(*)(Args), R(&)[N], R[N], R(Args) */
static void apply_abstract_suffixes(CppType *tp) {
    CppType t = *tp;
    /* parenthesized abstract declarator: R(*)(Args), R(&)[N], R(*) */
    if (cur()->kind == TOP_LPAREN) {
        int sv9 = tok_pos;
        advance();
        int inner_ptr9 = 0;
        bool inner_ref9 = false;
        int inner_refkind9 = 0;
        while (accept(TOP_STAR)) {
            inner_ptr9++;
            accept_ident("const");
        }
        if (accept(TOP_LAND)) { inner_ref9 = true; inner_refkind9 = 2; }
        else if (accept(TOP_AMP)) { inner_ref9 = true; inner_refkind9 = 1; }
        if (accept(TOP_RPAREN) && (inner_ptr9 > 0 || inner_ref9)) {
            if (cur()->kind == TOP_LPAREN && tok_can_start_param(tok_at(1))) {
                CppParam ps9[CPP_MAX_PARAMS];
                int np9 = 0;
                bool var9 = false;
                parse_params(ps9, &np9, &var9);
                int fs9 = register_fn_sig(ps9, np9, var9);
                if (accept_ident("noexcept") && fs9 > 0 && fs9 <= P->nfn_sig)
                    P->fn_sigs[fs9 - 1].is_noexcept = true;
                if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
                apply_fn_sig_ret(fs9, t, 0, 0);
                t.fn_sig = fs9;
                t.base = TY_VOID;
                t.struct_id = -1;
                t.template_param = -1;
                t.ptr = inner_ptr9;
                if (inner_ref9) { t.is_ref = 1; t.ref_kind = inner_refkind9; }
            } else if (cur()->kind == TOP_LBRACK) {
                t.ptr = inner_ptr9;
                if (inner_ref9) { t.is_ref = 1; t.ref_kind = inner_refkind9; }
                t.ptr_to_array = 1;
                while (cur()->kind == TOP_LBRACK) {
                    advance();
                    int64_t d9 = 0;
                    if (cur()->kind != TOP_RBRACK) {
                        CppExpr *se9 = parse_assign_expr();
                        if (!eval_const(se9, &d9)) {
                            d9 = -1;
                            if (!t.size_expr) t.size_expr = se9;
                        }
                    }
                    expect(TOP_RBRACK, "']' in array type");
                    if (t.ndims < CPP_MAX_DIMS) t.dims[t.ndims++] = (int32_t)d9;
                }
            } else {
                t.ptr += inner_ptr9;
                if (inner_ref9) { t.is_ref = 1; t.ref_kind = inner_refkind9; }
            }
            *tp = t;
            return;
        }
        tok_seek(sv9);
    }
    /* plain suffixes: R[N] array, R(Args) function type */
    while (cur()->kind == TOP_LBRACK) {
        advance();
        int64_t d9 = 0;
        if (cur()->kind != TOP_RBRACK) {
            CppExpr *se9 = parse_assign_expr();
            if (!eval_const(se9, &d9)) {
                d9 = -1;
                if (!t.size_expr) t.size_expr = se9;
            }
        }
        expect(TOP_RBRACK, "']' in array type");
        if (t.ndims < CPP_MAX_DIMS) t.dims[t.ndims++] = (int32_t)d9;
    }
    *tp = t;
}

static bool try_parse_type(CppType *out) {
    int save = tok_pos;
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType t = parse_decl_type(&flags, &defined);
    /* a value template parameter is not a type name */
    if (t.template_param >= 0 && t.template_param < tpl_active_count &&
        tpl_active_is_value[t.template_param]) {
        tok_seek(save);
        return false;
    }
    if (defined || t.base == 0xFFFE || (t.base == TY_VOID && !flags.is_auto && tok_pos == save)) {
        tok_seek(save);
        return false;
    }
    /* abstract declarator stars/refs */
    while (accept(TOP_STAR)) {
        t.ptr++;
        for (;;) {
            if (accept_ident("const")) { t.is_const = 1; continue; }
            if (accept_ident("volatile")) { t.is_volatile = 1; continue; }
            break;
        }
    }
    if (accept(TOP_LAND)) { t.is_ref = 1; t.ref_kind = 2; } else if (accept(TOP_AMP)) { t.is_ref = 1; t.ref_kind = 1; }
    {
        int msid;
        if (try_parse_member_ptr_class(&msid)) {
            t.member_class = msid;
            t.is_member_ptr = 1;
            t.struct_id = -1;
            t.ptr = 0;
        }
    }
    apply_abstract_suffixes(&t);
    *out = t;
    return true;
}

static CppType parse_type_name(bool *ok) {
    CppType t;
    *ok = try_parse_type(&t);
    return t;
}

/* declarator suffixes for functions */
static bool parse_params(CppParam *params, int *nparams, bool *variadic) {
    *nparams = 0;
    *variadic = false;
    expect(TOP_LPAREN, "'(' in parameter list");
    if (accept(TOP_RPAREN)) return true;
    if (is_ident("void") && tok_at(1)->kind == TOP_RPAREN) {
        advance();
        advance();
        return true;
    }
    for (;;) {
        if (cur()->kind == TOP_ELLIPSIS) {
            advance();
            *variadic = true;
            break;
        }
        SpecFlags flags;
        memset(&flags, 0, sizeof(flags));
        bool defined = false;
        CppType type = parse_decl_type(&flags, &defined);
        CppType base0 = type;
        /* declarator: stars, name?, arrays, function-pointer declarators */
        while (accept(TOP_STAR)) {
            type.ptr++;
            accept_ident("const");
        }
        if (accept(TOP_LAND)) { type.is_ref = 1; type.ref_kind = 2; } else if (accept(TOP_AMP)) { type.is_ref = 1; type.ref_kind = 1; }
        accept(TOP_AMP);
        {
            int msid;
            if (try_parse_member_ptr_class(&msid)) {
                type.member_class = msid;
                type.is_member_ptr = 1;
                type.struct_id = -1;
                type.ptr = 0;
            }
        }
        char pname[128] = "";
        if (cur()->kind == TOP_LPAREN) {
            int savep = tok_pos;
            advance();
            int msid2;
            if (try_parse_member_ptr_class(&msid2)) {
                type.member_class = msid2;
                type.is_member_ptr = 1;
                type.struct_id = -1;
                type.ptr = 0;
                if (cur()->kind == TOP_IDENT) {
                    cf_str_copy(pname, sizeof(pname), cur()->text);
                    advance();
                }
                expect(TOP_RPAREN, "')' in member pointer parameter");
                if (cur()->kind == TOP_LPAREN) {
                    CppParam disc[CPP_MAX_PARAMS];
                    int nd = 0;
                    bool vd = false;
                    parse_params(disc, &nd, &vd);
                    type.is_member_ptr = 2;
                }
            } else if (cur()->kind == TOP_STAR) {
                /* function-pointer parameter: (*name)(params) */
                int ret_ptr = type.ptr;
                int ret_ref = type.is_ref ? type.ref_kind : 0;
                int inner_ptr = 0;
                bool inner_ref = false;
                while (accept(TOP_STAR)) { inner_ptr++; accept_ident("const"); }
                if (accept(TOP_LAND)) inner_ref = true;
                else if (accept(TOP_AMP)) inner_ref = true;
                if (cur()->kind == TOP_IDENT) {
                    cf_str_copy(pname, sizeof(pname), cur()->text);
                    advance();
                }
                while (cur()->kind == TOP_LBRACK) {
                    advance();
                    CppExpr *sz = NULL;
                    if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
                    expect(TOP_RBRACK, "']' in parameter");
                    int64_t dv = -1;
                    if (sz && !eval_const(sz, &dv)) dv = -1;
                    if (type.ndims < CPP_MAX_DIMS) type.dims[type.ndims++] = (int32_t)dv;
                }
                expect(TOP_RPAREN, "')' in function-pointer parameter");
                type.ptr = inner_ptr;
                if (inner_ref) { type.is_ref = 1; type.ref_kind = 1; }
                if (cur()->kind == TOP_LPAREN) {
                    CppParam fparams[CPP_MAX_PARAMS];
                    int fnp = 0;
                    bool fvar = false;
                    parse_params(fparams, &fnp, &fvar);
                    type.fn_sig = register_fn_sig(fparams, fnp, fvar);
                    apply_fn_sig_ret(type.fn_sig, base0, ret_ptr, ret_ref);
                    type.base = TY_VOID;
                    type.struct_id = -1;
                    type.template_param = -1;
                }
            } else if (cur()->kind == TOP_AMP || cur()->kind == TOP_LAND ||
                       cur()->kind == TOP_IDENT) {
                /* array (reference) parameter: (&name)[dims] or (name)[dims] */
                if (accept(TOP_LAND)) { type.is_ref = 1; type.ref_kind = 2; }
                else if (accept(TOP_AMP)) { type.is_ref = 1; type.ref_kind = 1; }
                if (cur()->kind == TOP_IDENT) {
                    cf_str_copy(pname, sizeof(pname), cur()->text);
                    advance();
                }
                expect(TOP_RPAREN, "')' in array parameter");
                while (cur()->kind == TOP_LBRACK) {
                    advance();
                    CppExpr *sz = NULL;
                    if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
                    expect(TOP_RBRACK, "']' in parameter");
                    int64_t dv = -1;
                    if (sz && !eval_const(sz, &dv)) dv = -1;
                    if (type.ndims == 0 && sz) type.size_expr = sz;
                    if (type.ndims < CPP_MAX_DIMS) type.dims[type.ndims++] = (int32_t)dv;
                }
            } else {
                tok_seek(savep);
                cpp_die(cur()->line, "function-pointer parameters are not supported yet");
            }
        }
        /* parameter pack: `auto&&...args` / `Args... args` — the pack
         * is modelled as one parameter plus a C-style variadic tail */
        if (cur()->kind == TOP_ELLIPSIS) {
            advance();
            *variadic = true;
        }
        if (cur()->kind == TOP_IDENT && !is_type_start_word(cur()->text)) {
            cf_str_copy(pname, sizeof(pname), cur()->text);
            advance();
        }
        while (accept(TOP_LBRACK)) {
            CppExpr *sz = NULL;
            if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
            expect(TOP_RBRACK, "']' in parameter");
            int64_t v = -1;
            if (sz && !eval_const(sz, &v)) v = -1;
            if (type.ndims < CPP_MAX_DIMS) type.dims[type.ndims++] = (int32_t)v;
        }
        if (cur()->kind == TOP_LPAREN && !type.fn_sig) {
            /* function-type parameter decays to a function pointer */
            CppParam fparams[CPP_MAX_PARAMS];
            int fnp = 0;
            bool fvar = false;
            parse_params(fparams, &fnp, &fvar);
            CppType fret = type;
            type.fn_sig = register_fn_sig(fparams, fnp, fvar);
            apply_fn_sig_ret(type.fn_sig, fret, 0, 0);
            type.base = TY_VOID;
            type.struct_id = -1;
            type.template_param = -1;
            type.ptr = 1;
            type.is_ref = 0;
            type.ref_kind = 0;
        }
        if (*nparams >= CPP_MAX_PARAMS) cpp_die(cur()->line, "too many parameters");
        CppParam *p = &params[*nparams];
        memset(p, 0, sizeof(*p));
        snprintf(p->name, sizeof(p->name), "%s", pname);
        p->type = type;
        if (accept(TOP_ASSIGN)) p->deflt = parse_assign_expr();
        (*nparams)++;
        if (accept(TOP_COMMA)) continue;
        break;
    }
    expect(TOP_RPAREN, "')' after parameter list");
    return true;
}



/* Speculatively parse a conversion-operator target type at the cursor
 * (just after `operator`). On success the cursor sits at '(' and *out
 * holds the target type; on failure the cursor is restored. */
static bool try_parse_conversion_type(CppType *out) {
    int save = tok_pos;
    if (is_ident("auto") && tok_at(1)->kind == TOP_LPAREN) {
        advance();
        CppType t = cpp_type_scalar(TY_VOID);
        t.is_auto = 1;
        t.is_decltype_auto = true;
        *out = t;
        return true;
    }
    SpecFlags fl;
    memset(&fl, 0, sizeof(fl));
    bool defined = false;
    CppType t = parse_decl_type(&fl, &defined);
    while (accept(TOP_STAR)) { t.ptr++; accept_ident("const"); }
    if (accept(TOP_LAND)) { t.is_ref = 1; t.ref_kind = 2; }
    else if (accept(TOP_AMP)) { t.is_ref = 1; t.ref_kind = 1; }
    if (tok_pos == save ||
        (t.struct_id < 0 && t.base == TY_VOID && t.ptr == 0 && !t.is_ref &&
         !t.dt_expr && !t.is_decltype_auto && !t.is_auto && t.template_param < 0)) {
        tok_seek(save);
        return false;
    }
    /* a lone identifier that is not a type name consumed nothing */
    if (!defined && tok_pos == save) { tok_seek(save); return false; }
    if (cur()->kind != TOP_LPAREN) { tok_seek(save); return false; }
    *out = t;
    return true;
}

/* A '<' after a declarator name segment: an owner segment
 * (Class<...>::member) is skipped; a final segment captures its
 * template arguments (variable-template partial specializations). */
static void decl_segment_tpl_args(Declarator *d) {
    if (cur()->kind != TOP_LT) return;
    if (tpl_args_followed_by_scope()) {
        if (d->own_n == 0) {
            CppType ta[16];
            int64_t tv[16];
            uint8_t ti[16];
            CppExpr *te2[16];
            int nt2 = 0;
            if (parse_tpl_arg_list(ta, tv, ti, te2, &nt2)) {
                d->own_n = nt2 < 8 ? nt2 : 8;
                for (int ai = 0; ai < d->own_n; ai++) {
                    d->own_args[ai] = ta[ai];
                    d->own_vals[ai] = tv[ai];
                    d->own_isval[ai] = ti[ai];
                    d->own_exprs[ai] = te2[ai];
                }
                return;
            }
        }
        skip_template_args();
        return;
    }
    if (d->tpl_pat_n > 0) { skip_template_args(); return; }
    CppType ta[16];
    int64_t tv[16];
    uint8_t ti[16];
    CppExpr *te2[16];
    int nt2 = 0;
    if (parse_tpl_arg_list(ta, tv, ti, te2, &nt2)) {
        d->tpl_pat_n = nt2 < 8 ? nt2 : 8;
        for (int ai = 0; ai < d->tpl_pat_n; ai++) {
            d->tpl_pat_args[ai] = ta[ai];
            d->tpl_pat_vals[ai] = tv[ai];
            d->tpl_pat_isval[ai] = ti[ai];
            d->tpl_pat_exprs[ai] = te2[ai];
        }
    } else {
        skip_template_args();
    }
}

static void parse_declarator(Declarator *d, bool allow_function) {
    memset(d, 0, sizeof(*d));
    d->type = cpp_type_scalar(TY_VOID);
    /* pointers and references before the name; grouped declarators
     * `( *name )` are only needed for function pointers: diagnose. */
    while (cur()->kind == TOP_STAR || cur()->kind == TOP_AMP || cur()->kind == TOP_LAND) {
        if (cur()->kind == TOP_STAR) {
            d->type.ptr++;
            advance();
            accept_ident("const");
            accept_ident("volatile");
            accept_ident("restrict");
        } else if (cur()->kind == TOP_LAND) {
            advance(); /* '&&' is a single lexer token */
            d->type.is_ref = 1;
            d->type.ref_kind = 2;
            accept_ident("const");
        } else {
            advance();
            if (cur()->kind == TOP_AMP) {
                advance();
                d->type.is_ref = 1;
                d->type.ref_kind = 2;
            } else {
                d->type.is_ref = 1; d->type.ref_kind = 1;
            }
            accept_ident("const");
        }
    }
    while (is_ident("alignas") && tok_at(1)->kind == TOP_LPAREN) {
        advance();
        skip_balanced(TOP_LPAREN, TOP_RPAREN);
    }
    {
        int msid;
        if (try_parse_member_ptr_class(&msid)) {
            d->type.member_class = msid;
            d->type.is_member_ptr = 1;
            d->type.struct_id = -1;
            d->type.ptr = 0;
        }
    }
    if (cur()->kind == TOP_LPAREN) {
        int save_pt = tok_pos;
        advance(); /* '(' */
        int msid2;
        if (try_parse_member_ptr_class(&msid2)) {
            d->type.member_class = msid2;
            d->type.is_member_ptr = 1;
            d->type.struct_id = -1;
            d->type.ptr = 0;
            if (cur()->kind == TOP_IDENT) {
                snprintf(d->name, sizeof(d->name), "%s", cur()->text);
                advance();
            }
            expect(TOP_RPAREN, "')' in member pointer declarator");
            if (cur()->kind == TOP_LPAREN) {
                CppParam disc[CPP_MAX_PARAMS];
                int nd = 0;
                bool vd = false;
                parse_params(disc, &nd, &vd);
                d->type.is_member_ptr = 2;
            }
            goto suffixes;
        }
        tok_seek(save_pt);
        if (tok_at(1)->kind == TOP_STAR) {
            /* function pointer / pointer-to-array declarator: (*name) suffixes */
            int ret_ptr = d->type.ptr;
            int ret_ref = d->type.is_ref ? d->type.ref_kind : 0;
            advance(); /* '(' */
            int inner_ptr = 0;
            bool inner_ref = false;
            while (cur()->kind == TOP_STAR) { inner_ptr++; advance(); accept_ident("const"); }
            if (accept(TOP_LAND)) inner_ref = true;
            else if (accept(TOP_AMP)) inner_ref = true;
            if (cur()->kind == TOP_IDENT) {
                snprintf(d->name, sizeof(d->name), "%s", cur()->text);
                advance();
            }
            while (cur()->kind == TOP_LBRACK) {
                advance();
                CppExpr *sz = NULL;
                if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
                expect(TOP_RBRACK, "']' in declarator");
                if (d->nsize < CPP_MAX_DIMS) d->size_exprs[d->nsize++] = sz;
                if (d->type.ndims < CPP_MAX_DIMS) {
                    d->type.dims[d->type.ndims] = -1;
                    d->type.ndims++;
                }
            }
            expect(TOP_RPAREN, "')' in function-pointer declarator");
            if (cur()->kind == TOP_LBRACK && inner_ptr > 0) d->type.ptr_to_array = true;
            d->fn_ret_ptr = ret_ptr;
            d->fn_ret_ref = ret_ref;
            d->type.ptr = inner_ptr;
            if (inner_ref) { d->type.is_ref = 1; d->type.ref_kind = 1; }
            if (cur()->kind == TOP_LPAREN) {
                CppParam fparams[CPP_MAX_PARAMS];
                int fnp = 0;
                bool fvar = false;
                parse_params(fparams, &fnp, &fvar);
                d->fn_sig = register_fn_sig(fparams, fnp, fvar);
                d->type.fn_sig = d->fn_sig;
                d->type.base = TY_VOID;
                d->type.struct_id = -1;
                d->type.template_param = -1;
            }
            goto suffixes;
        }
        /* parenthesised declarator: (name) suffixes... */
        advance();
        parse_declarator(d, allow_function);
        expect(TOP_RPAREN, "')' in declarator");
        d->type.is_const = d->type.is_const;
    } else {
        /* qualified name (out-of-line member / namespace) */
        if (cur()->kind != TOP_IDENT)
            cpp_die(cur()->line, "expected declarator name");
        snprintf(d->name, sizeof(d->name), "%s", cur()->text);
        advance();
        if (!strcmp(d->name, "operator")) {
            CppType ct;
            if (try_parse_conversion_type(&ct)) {
                char key[128];
                elem_key(&ct, key, sizeof(key));
                snprintf(d->name, sizeof(d->name), "operator#%s", key);
                d->is_conv = true;
                d->conv_type = ct;
            } else {
                append_operator_name(d->name, sizeof(d->name));
            }
        }
        if (cur()->kind == TOP_LT && strcmp(d->name, "operator"))
            decl_segment_tpl_args(d);
        while (cur()->kind == TOP_COLONCOLON) {
            advance();
            if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected name after '::'");
            bool seg_is_operator = !strcmp(cur()->text, "operator");
            append_name(d->name, sizeof(d->name), cur()->text);
            advance();
            if (seg_is_operator) {
                CppType ct;
                if (try_parse_conversion_type(&ct)) {
                    char key[128];
                    elem_key(&ct, key, sizeof(key));
                    strncat(d->name, "#", sizeof(d->name) - strlen(d->name) - 1);
                    strncat(d->name, key, sizeof(d->name) - strlen(d->name) - 1);
                    d->is_conv = true;
                    d->conv_type = ct;
                    break;
                }
                append_operator_name(d->name, sizeof(d->name));
                /* append_operator_name appended after "operator" text
                 * already present; symbolic ops need no break */
            }
            /* template-id segment in a qualified declarator name
             * (X<T>::member): the arguments belong to the enclosing
             * class template, whose parameters are already active */
            if (cur()->kind == TOP_LT && !seg_is_operator) decl_segment_tpl_args(d);
        }
    }
suffixes:
    /* suffixes: arrays and (for functions) parameter lists */
    for (;;) {
        if (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK) {
            skip_attribute_spec();
            continue;
        }
        if (is_ident("alignas") && tok_at(1)->kind == TOP_LPAREN) {
            advance();
            skip_balanced(TOP_LPAREN, TOP_RPAREN);
            continue;
        }
        if (cur()->kind == TOP_LBRACK) {
            advance();
            CppExpr *sz = NULL;
            if (cur()->kind != TOP_RBRACK) sz = parse_expr(true);
            expect(TOP_RBRACK, "']' in declarator");
            if (d->nsize < CPP_MAX_DIMS) d->size_exprs[d->nsize++] = sz;
            if (d->type.ndims < CPP_MAX_DIMS) {
                d->type.dims[d->type.ndims] = -1;
                d->type.ndims++;
            }
        } else if (cur()->kind == TOP_LPAREN && allow_function && !d->is_function) {
            d->is_function = true;
            parse_params(d->params, &d->nparams, &d->variadic);
        } else break;
    }
    /* trailing qualifiers on functions */
    if ((d->is_function || d->fn_sig) && cur()->kind == TOP_ARROW) {
        advance();
        SpecFlags tfl;
        memset(&tfl, 0, sizeof(tfl));
        bool tdef = false;
        d->trail_ret = parse_decl_type(&tfl, &tdef);
        while (accept(TOP_STAR)) { d->trail_ret.ptr++; accept_ident("const"); }
        if (accept(TOP_LAND)) { d->trail_ret.is_ref = 1; d->trail_ret.ref_kind = 2; }
        else if (accept(TOP_AMP)) { d->trail_ret.is_ref = 1; d->trail_ret.ref_kind = 1; }
        apply_abstract_suffixes(&d->trail_ret);
        d->has_trail_ret = true;
    }
    if (d->is_function || d->fn_sig) {
        if (accept_ident("const")) d->is_const_method = true;
        accept_ident("volatile");
        if (accept_ident("noexcept")) {
            d->is_noexcept = true;
            if (d->fn_sig > 0 && d->fn_sig <= P->nfn_sig)
                P->fn_sigs[d->fn_sig - 1].is_noexcept = true;
        }
        if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN); /* noexcept(...) */
        skip_throw_spec();
        accept_ident("override");
        accept_ident("final");
        if (is_ident("decltype")) { advance(); if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN); }
    }
}

static CppExpr *parse_initializer(CppType *type) {
    if (accept(TOP_ASSIGN)) {
        if (cur()->kind == TOP_LBRACE) {
            CppExpr *le9 = parse_primary();
            if (le9) le9->copy_list = true;
            return le9;
        }
        return parse_assign_expr();
    }
    if (cur()->kind == TOP_LBRACE) return parse_primary();
    if (cur()->kind == TOP_LPAREN) {
        /* direct-initialisation Type(name) for variables: parse the expr */
        advance();
        CppExpr *e = NULL;
        if (cur()->kind != TOP_RPAREN) e = parse_expr(true);
        expect(TOP_RPAREN, "')' in initializer");
        (void)type;
        return e;
    }
    return NULL;
}

static void resolve_dims(CppType *type, CppExpr **size_exprs, int nsize, int line) {
    (void)line;
    for (int i = 0; i < type->ndims && i < nsize; i++) {
        if (size_exprs[i]) {
            int64_t v;
            if (eval_const(size_exprs[i], &v))
                type->dims[i] = (int32_t)v;
            /* else: leave -1; lowering resolves local/global consts and
             * diagnoses true variable-length arrays there. */
        } else {
            /* deduced from an initializer list where present; left as -1 */
            type->dims[i] = -1;
        }
    }
}

static bool is_decl_start(void) {
    const CppTok *t = cur();
    if (t->kind != TOP_IDENT) return false;
    if (is_type_start_word(t->text)) return true;
    if (!strcmp(t->text, "alignas") && tok_at(1)->kind == TOP_LPAREN) return true;
    if ((!strcmp(t->text, "decltype") || !strcmp(t->text, "typeof") ||
         !strcmp(t->text, "__typeof__")) && tok_at(1)->kind == TOP_LPAREN) return true;
    /* functional-cast prvalue `Type(args).member(...)` / `Type(a, b);`:
     * a type name immediately followed by '(' whose matching ')' is
     * followed by '.', '->', '[' or '(' (or whose contents contain a
     * top-level comma, which no declarator allows) is an expression */
    {
        int off = 1;
        for (;;) {
            if (tok_at(off)->kind == TOP_COLONCOLON &&
                tok_at(off + 1)->kind == TOP_IDENT) { off += 2; continue; }
            if (tok_at(off)->kind == TOP_LT) {
                int depth = 0;
                while (tok_at(off)->kind != TOP_EOF) {
                    int tk = tok_at(off)->kind;
                    off++;
                    if (tk == TOP_LT) depth++;
                    else if (tk == TOP_GT) { if (--depth <= 0) break; }
                    else if (tk == TOP_RSHIFT) { depth -= 2; if (depth <= 0) break; }
                }
                continue;
            }
            break;
        }
        if (tok_at(off)->kind == TOP_LPAREN) {
            int inner = tok_at(off + 1)->kind;
            if (inner != TOP_STAR && inner != TOP_AMP && inner != TOP_LAND) {
                int depth = 0, j = off;
                bool comma_top = false;
                while (tok_at(j)->kind != TOP_EOF) {
                    int tk = tok_at(j)->kind;
                    if (tk == TOP_LPAREN) depth++;
                    else if (tk == TOP_RPAREN) { if (--depth <= 0) break; }
                    else if (tk == TOP_COMMA && depth == 1) comma_top = true;
                    j++;
                }
                if (depth == 0) {
                    int after = tok_at(j + 1)->kind;
                    if (after == TOP_DOT || after == TOP_ARROW ||
                        after == TOP_LBRACK || after == TOP_LPAREN)
                        return false;
                    if (comma_top) return false;
                }
            }
        }
    }
    if (typedef_find_scoped(t->text)) return true;
    /* qualified call `A::f(...)` / member access `A::x<T>.m` is an
     * expression, not a declaration */
    if (tok_at(1)->kind == TOP_COLONCOLON) {
        int off = 1;
        for (;;) {
            if (tok_at(off)->kind != TOP_COLONCOLON || tok_at(off + 1)->kind != TOP_IDENT)
                break;
            off += 2;
            if (tok_at(off)->kind == TOP_LT) {
                int depth = 0;
                while (tok_at(off)->kind != TOP_EOF) {
                    int tk = tok_at(off)->kind;
                    off++;
                    if (tk == TOP_LT) depth++;
                    else if (tk == TOP_GT) { if (--depth <= 0) break; }
                    else if (tk == TOP_RSHIFT) { depth -= 2; if (depth <= 0) break; }
                }
            }
        }
        {
            int tk9 = tok_at(off)->kind;
            if (tk9 != TOP_IDENT && tk9 != TOP_STAR && tk9 != TOP_AMP &&
                tk9 != TOP_LAND && tk9 != TOP_LPAREN)
                return false; /* A::x = ..., A::x; -- expression */
            if (tk9 == TOP_LPAREN) {
                /* A::f(...) call vs Type (*name) declarator */
                int tk10 = tok_at(off + 1)->kind;
                if (tk10 != TOP_STAR && tk10 != TOP_AMP && tk10 != TOP_LAND)
                    return false;
            }
        }
    }
    if (tok_at(1)->kind == TOP_LT && cpp_find_class_template(t->text) >= 0) {
        /* `X<...>::member<...>.foo()` is a qualified access expression,
         * while `X<...>::Nested v;` is a declaration: scan the chain */
        int off = 1;
        for (;;) {
            if (tok_at(off)->kind == TOP_LT) {
                int depth = 0;
                while (tok_at(off)->kind != TOP_EOF) {
                    int tk = tok_at(off)->kind;
                    off++;
                    if (tk == TOP_LT) depth++;
                    else if (tk == TOP_GT) { if (--depth <= 0) break; }
                    else if (tk == TOP_RSHIFT) { depth -= 2; if (depth <= 0) break; }
                }
            }
            if (tok_at(off)->kind == TOP_COLONCOLON &&
                tok_at(off + 1)->kind == TOP_IDENT) { off += 2; continue; }
            break;
        }
        int tk = tok_at(off)->kind;
        if (tk == TOP_IDENT || tk == TOP_STAR || tk == TOP_AMP ||
            tk == TOP_LAND || tk == TOP_LPAREN) return true;
        return false;
    }
    if (struct_find_scoped(t->text) >= 0) return true;
    if (!strcmp(t->text, "std") && tok_at(1)->kind == TOP_COLONCOLON &&
        tok_at(2)->kind == TOP_IDENT &&
        (typedef_find_scoped(tok_at(2)->text) || is_stl_name(tok_at(2)->text) ||
         (tok_at(3)->kind == TOP_LT && cpp_find_class_template(tok_at(2)->text) >= 0))) return true;
    if (tpl_active_count > 0) {
        for (int i = 0; i < tpl_active_count; i++)
            if (!strcmp(t->text, tpl_active_names[i])) return true;
    }
    if (!strcmp(t->text, "vector") && tok_at(1)->kind == TOP_LT) return true;
    if (!strcmp(t->text, "array") && tok_at(1)->kind == TOP_LT) return true;
    if ((!strcmp(t->text, "list") || !strcmp(t->text, "set") || !strcmp(t->text, "deque") ||
         !strcmp(t->text, "queue") || !strcmp(t->text, "stack") || !strcmp(t->text, "priority_queue") ||
         !strcmp(t->text, "map") || !strcmp(t->text, "pair") ||
         !strcmp(t->text, "forward_list") || !strcmp(t->text, "initializer_list") ||
         !strcmp(t->text, "bitset") || !strcmp(t->text, "valarray") ||
         !strcmp(t->text, "shared_ptr") || !strcmp(t->text, "unique_ptr") ||
         !strcmp(t->text, "weak_ptr") ||
         !strcmp(t->text, "codecvt_utf8") || !strcmp(t->text, "codecvt_utf16") ||
         !strcmp(t->text, "codecvt_utf32") || !strcmp(t->text, "codecvt_utf8_utf16") ||
         !strcmp(t->text, "codecvt") || !strcmp(t->text, "wstring_convert") ||
         !strcmp(t->text, "wbuffer_convert")) &&
        tok_at(1)->kind == TOP_LT) return true;
    if (is_stl_name(t->text) &&
        (tok_at(1)->kind == TOP_IDENT || tok_at(1)->kind == TOP_STAR)) return true;
    if (tok_at(1)->kind == TOP_COLONCOLON) {
        char qq[256] = "";
        const CppTok *tt = t;
        int off = 0;
        while (tt->kind == TOP_IDENT && off < 24) {
            append_name(qq, sizeof(qq), tt->text);
            off++;
            tt = tok_at(off);
            if (tt->kind == TOP_COLONCOLON) { off++; tt = tok_at(off); }
            else break;
        }
        if (struct_find_qname(qq) >= 0 || typedef_find_qname(qq) ||
            cpp_find_class_template(qq) >= 0) return true;
        {
            /* std::Struct::nested: the prefix (up to the last ::) is a
             * known struct, or the suffix is a registered nested typedef */
            char qq3[256];
            snprintf(qq3, sizeof(qq3), "%s", qq);
            char *cc3 = NULL;
            for (char *q9 = qq3; *q9; q9++)
                if (q9[0] == ':' && q9[1] == ':') cc3 = q9;
            if (cc3) {
                char saved9 = cc3[0];
                cc3[0] = '\0';
                if (struct_find_qname(qq3) >= 0) return true;
                cc3[0] = saved9;
                /* suffix after the FIRST :: as plain "<Struct>::<member>" */
                const char *fc9 = strstr(qq, "::");
                if (fc9) {
                    for (int ti9 = P->ntypedef - 1; ti9 >= 0; ti9--)
                        if (!strcmp(P->typedefs[ti9].name, fc9 + 2)) return true;
                }
            }
        }
    }
    return false;
}

/* parse `(cond [, msg]) ;` after static_assert keyword; returns cond */
static CppExpr *parse_static_assert_tail(int line, char *msg, size_t msgcap) {
    if (msg && msgcap) msg[0] = '\0';
    expect(TOP_LPAREN, "'(' after static_assert");
    CppExpr *cond = parse_assign_expr();
    if (accept(TOP_COMMA)) {
        CppExpr *m = parse_assign_expr();
        if (msg && m->kind == CE_STR) {
            size_t n = m->slen < msgcap - 1 ? m->slen : msgcap - 1;
            memcpy(msg, m->name, n);
            msg[n] = '\0';
        }
    }
    expect(TOP_RPAREN, "')' after static_assert");
    expect(TOP_SEMI, "';' after static_assert");
    (void)line;
    return cond;
}

static bool expr_has_noexcept(CppExpr *e) {
    if (!e) return false;
    if (e->kind == CE_NOEXCEPT) return true;
    if (expr_has_noexcept(e->a) || expr_has_noexcept(e->b) || expr_has_noexcept(e->c))
        return true;
    for (int i = 0; i < e->nargs && e->args; i++)
        if (expr_has_noexcept(e->args[i])) return true;
    return false;
}

static void check_static_assert_now(CppExpr *cond, const char *msg, int line) {
    int64_t v;
    if (cond && expr_has_noexcept(cond)) {
        /* undecidable at parse time; recorded below for lowering */
    } else if (cond && cpp_const_eval_expr(cond, &v) && !v)
        cpp_die(line, "static_assert failed: %s", msg && msg[0] ? msg : "(no message)");
    if (cond && tpl_active_count == 0 && expr_has_noexcept(cond)) {
        /* cannot decide at parse time (needs types): defer to lowering */
        if (P->ndef_assert >= P->def_assert_cap) {
            P->def_assert_cap = P->def_assert_cap ? P->def_assert_cap * 2 : 8;
            P->deferred_asserts = realloc(P->deferred_asserts,
                                          (size_t)P->def_assert_cap * sizeof(CppExpr *));
        }
        if (msg && cond->kind != CE_IDENT && cond->kind != CE_SCOPE_IDENT &&
            cond->kind != CE_CALL && cond->kind != CE_MEMBER)
            snprintf(cond->name, sizeof(cond->name), "%s", msg);
        cond->line = line;
        P->deferred_asserts[P->ndef_assert++] = cond;
    }
}

static CppStmt *new_stmt(int kind, int line) {
    CppStmt *s = cpp_alloc(sizeof(*s));
    s->kind = kind;
    s->line = line;
    return s;
}

static void stmt_push(CppStmt *parent, CppStmt *child) {
    parent->body = realloc(parent->body, sizeof(CppStmt *) * (size_t)(parent->nbody + 1));
    parent->body[parent->nbody++] = child;
}

static CppDeclarator *parse_declaration_into(CppStmt *s, int line) {
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType base = parse_decl_type(&flags, &defined);
    if (base.base == 0xFFFE)
        cpp_die(line, "variables of this std type are not supported yet");
    if (base.struct_id >= 0 && P->structs[base.struct_id].is_tpl_prototype &&
        cur()->kind == TOP_IDENT &&
        (tok_at(1)->kind == TOP_LPAREN || tok_at(1)->kind == TOP_LBRACE)) {
        int sv9 = tok_pos;
        CppType ct9;
        bool ok9 = ctad_try_decl_args(P->structs[base.struct_id].name, &ct9);
        tok_seek(sv9);
        if (ok9) base = ct9;
    }
    if (cur()->kind == TOP_SEMI) {
        advance();
        s->ndecls = 0;
        return NULL;
    }
    int cap = 0;
    for (;;) {
        /* structured binding: [name, ...] = init (after type and
         * any leading pointer/reference declarator qualifiers) */
        {
            int off9 = 0;
            while (tok_at(off9)->kind == TOP_STAR || tok_at(off9)->kind == TOP_AMP ||
                   tok_at(off9)->kind == TOP_LAND) off9++;
            if (tok_at(off9)->kind == TOP_LBRACK) {
                CppType dtype9 = cpp_type_scalar(TY_VOID);
                while (cur()->kind == TOP_STAR || cur()->kind == TOP_AMP ||
                       cur()->kind == TOP_LAND) {
                    if (cur()->kind == TOP_STAR) { dtype9.ptr++; advance(); }
                    else if (cur()->kind == TOP_LAND) {
                        advance();
                        dtype9.is_ref = 1; dtype9.ref_kind = 2;
                    } else {
                        advance();
                        if (cur()->kind == TOP_AMP) {
                            advance();
                            dtype9.is_ref = 1; dtype9.ref_kind = 2;
                        } else {
                            dtype9.is_ref = 1; dtype9.ref_kind = 1;
                        }
                    }
                    accept_ident("const");
                }
                expect(TOP_LBRACK, "'[' in structured binding");
                char sbnames[64][128];
                int nn9 = 0;
                for (;;) {
                    if (cur()->kind != TOP_IDENT)
                        cpp_die(line, "expected binding name in structured binding");
                    if (nn9 >= 64) cpp_die(line, "too many structured bindings");
                    cf_str_copy(sbnames[nn9++], sizeof(sbnames[0]), cur()->text);
                    advance();
                    if (!accept(TOP_COMMA)) break;
                }
                expect(TOP_RBRACK, "']' in structured binding");
                CppExpr *sbinit9 = NULL;
                if (accept(TOP_ASSIGN)) sbinit9 = parse_assign_expr();
                else if (cur()->kind == TOP_LBRACE) sbinit9 = parse_primary();
                else cpp_die(line, "structured binding requires an initializer");
                expect(TOP_SEMI, "';' after structured binding declaration");
                CppType type9 = dtype9;
                type9.base = base.base;
                type9.struct_id = base.struct_id;
                type9.template_param = base.template_param;
                type9.ptr += base.ptr;
                type9.dt_expr = base.dt_expr;
                if (base.is_decltype_auto) type9.is_decltype_auto = 1;
                if (base.is_auto) type9.is_auto = 1;
                if (base.is_const) type9.is_const = 1;
                if (base.is_volatile) type9.is_volatile = 1;
                static int sb_counter = 0;
                char tempname9[128];
                snprintf(tempname9, sizeof(tempname9), "__cf_sb_%d", sb_counter++);
                /* hidden temporary holding the initializer */
                if (s->ndecls + 1 + nn9 > cap) {
                    cap = (s->ndecls + 1 + nn9) * 2;
                    s->decls = realloc(s->decls, (size_t)cap * sizeof(CppDeclarator));
                }
                CppDeclarator *cd0 = &s->decls[s->ndecls++];
                memset(cd0, 0, sizeof(*cd0));
                snprintf(cd0->name, sizeof(cd0->name), "%s", tempname9);
                cd0->type = type9;
                cd0->init = sbinit9;
                cd0->nctor_args = -1;
                cd0->is_static = flags.is_static;
                cd0->is_ref = type9.is_ref;
                for (int bi9 = 0; bi9 < nn9; bi9++) {
                    CppDeclarator *cd9 = &s->decls[s->ndecls++];
                    memset(cd9, 0, sizeof(*cd9));
                    cf_str_copy(cd9->name, sizeof(cd9->name), sbnames[bi9]);
                    cd9->type = type9;
                    cd9->nctor_args = -1;
                    cd9->is_ref = dtype9.is_ref;
                    snprintf(cd9->sb_temp, sizeof(cd9->sb_temp), "%s", tempname9);
                    cd9->sb_index = bi9;
                }
                return s->decls;
            }
        }
        Declarator d;
        parse_declarator(&d, false);
        if (d.is_function) cpp_die(line, "function declarations are not supported here");
        CppType type = d.type;
        type.base = base.base;
        type.struct_id = base.struct_id;
        type.template_param = base.template_param;
        if (!d.fn_sig) type.ptr += base.ptr;
        if (!d.fn_sig && base.fn_sig) type.fn_sig = base.fn_sig;
        apply_fn_sig_ret(d.fn_sig, base, d.fn_ret_ptr, d.fn_ret_ref);
        type.dt_expr = base.dt_expr;
        if (base.is_decltype_auto) type.is_decltype_auto = 1;
        if (base.is_ref) { type.is_ref = 1; type.ref_kind = base.ref_kind; }
        if (base.is_auto) type.is_auto = 1;
        if (base.is_const) type.is_const = 1;
        if (base.is_volatile) type.is_volatile = 1;
        if (d.type.ndims > 0) {
            type.ndims = d.type.ndims;
            memcpy(type.dims, d.type.dims, sizeof(type.dims));
        } else if (base.ndims > 0) {
            type.ndims = base.ndims;
            memcpy(type.dims, base.dims, sizeof(type.dims));
        }
        CppExpr *init = NULL;
        CppExpr **ctor_args = NULL;
        int nctor_args = 0;
        bool has_ctor_args = false;
        if (cur()->kind == TOP_LPAREN && !flags.is_typedef) {
            has_ctor_args = true;
            advance();
            ctor_args = cpp_alloc(sizeof(CppExpr *) * 64);
            if (cur()->kind != TOP_RPAREN) {
                for (;;) {
                    if (nctor_args >= 64) cpp_die(line, "too many constructor arguments");
                    ctor_args[nctor_args++] = parse_assign_expr();
                    if (!accept(TOP_COMMA)) break;
                }
            }
            expect(TOP_RPAREN, "')' in direct initializer");
        } else {
            init = parse_initializer(&type);
        }
        resolve_dims(&type, d.size_exprs, d.nsize, line);
        if (s->ndecls == cap) {
            cap = cap ? cap * 2 : 4;
            s->decls = realloc(s->decls, (size_t)cap * sizeof(CppDeclarator));
        }
        CppDeclarator *cd = &s->decls[s->ndecls++];
        memset(cd, 0, sizeof(*cd));
        cf_str_copy(cd->name, sizeof(cd->name), d.name);
        cd->type = type;
        cd->init = init;
        cd->ctor_args = ctor_args;
        cd->nctor_args = has_ctor_args ? nctor_args : -1;
        for (int si = 0; si < CPP_MAX_DIMS; si++) cd->size_exprs[si] = d.size_exprs[si];
        if (flags.is_typedef) {
            /* registered above; drop the storage slot and fall through to
             * the comma handling below */
            typedef_add(d.name, type);
            s->ndecls--;
        }
        cd->is_static = flags.is_static;
        cd->is_ref = type.is_ref;
        if (accept(TOP_COMMA)) continue;
        break;
    }
    expect(TOP_SEMI, "';' after declaration");
    return s->decls;
}

/* Speculative range-for: `for (decl : container) body`. Rewinds and
 * returns false when the clause is not a range-for declaration. */
static bool try_parse_range_for(CppStmt *s, int line) {
    int save = tok_pos;
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType type = parse_decl_type(&flags, &defined);
    if (tok_pos == save || type.base == 0xFFFE) { tok_seek(save); return false; }
    while (accept(TOP_STAR)) {
        type.ptr++;
        accept_ident("const");
    }
    if (accept(TOP_LAND)) { type.is_ref = 1; type.ref_kind = 2; } else if (accept(TOP_AMP)) { type.is_ref = 1; type.ref_kind = 1; }
    accept(TOP_AMP);
    if (cur()->kind == TOP_LBRACK && tok_at(1)->kind != TOP_LBRACK) {
        /* structured binding range-for: for (auto&& [k, v] : container) */
        advance();
        const CppTok *sbnames9[64];
        int nn9 = 0;
        for (;;) {
            if (cur()->kind != TOP_IDENT) { tok_seek(save); return false; }
            if (nn9 >= 64) cpp_die(line, "too many structured bindings");
            sbnames9[nn9++] = cur();
            advance();
            if (!accept(TOP_COMMA)) break;
        }
        if (cur()->kind != TOP_RBRACK) { tok_seek(save); return false; }
        advance();
        if (cur()->kind != TOP_COLON) { tok_seek(save); return false; }
        advance();
        if (flags.is_auto) type.is_auto = 1;
        s->is_range_for = true;
        CppStmt *decl = new_stmt(CS_DECL, line);
        decl->decls = cpp_alloc(sizeof(CppDeclarator) * (size_t)(nn9 + 1));
        char tname9[128];
        snprintf(tname9, sizeof(tname9), "__cf_sb_%d", ++P->anon_counter);
        CppDeclarator *cd0 = &decl->decls[0];
        memset(cd0, 0, sizeof(*cd0));
        snprintf(cd0->name, sizeof(cd0->name), "%s", tname9);
        cd0->type = type;
        cd0->is_ref = type.is_ref;
        cd0->nctor_args = -1;
        for (int bi9 = 0; bi9 < nn9; bi9++) {
            CppDeclarator *cd9 = &decl->decls[1 + bi9];
            memset(cd9, 0, sizeof(*cd9));
            copy_ident(cd9->name, sizeof(cd9->name), sbnames9[bi9]);
            cd9->type = type;
            cd9->is_ref = type.is_ref;
            cd9->nctor_args = -1;
            snprintf(cd9->sb_temp, sizeof(cd9->sb_temp), "%s", tname9);
            cd9->sb_index = bi9;
        }
        decl->ndecls = nn9 + 1;
        s->s3 = decl;
        s->decls = decl->decls;
        s->ndecls = nn9 + 1;
        s->expr2 = parse_assign_expr();
        expect(TOP_RPAREN, "')' after range-for container");
        s->s1 = parse_stmt();
        return true;
    }
    if (cur()->kind != TOP_IDENT) { tok_seek(save); return false; }
    char name[256];
    snprintf(name, sizeof(name), "%s", cur()->text);
    advance();
    if (cur()->kind != TOP_COLON) { tok_seek(save); return false; }
    advance(); /* ':' */
    s->is_range_for = true;
    CppStmt *decl = new_stmt(CS_DECL, line);
    decl->decls = cpp_alloc(sizeof(CppDeclarator));
    CppDeclarator *cd = decl->decls;
    memset(cd, 0, sizeof(*cd));
    cf_str_copy(cd->name, sizeof(cd->name), name);
    if (flags.is_auto) type.is_auto = 1;
    cd->type = type;
    cd->is_ref = type.is_ref;
    cd->nctor_args = -1;
    decl->ndecls = 1;
    s->s3 = decl;
    s->decls = decl->decls;
    s->ndecls = 1;
    s->expr2 = parse_assign_expr();
    expect(TOP_RPAREN, "')' after range-for container");
    s->s1 = parse_stmt();
    return true;
}

/* Condition declaration: `if (Type name = init)` / `while (Type name(init))`.
 * On success *decl_out gets a CS_DECL stmt and *cond_out an ident expr;
 * the closing ')' is NOT consumed. On failure the token stream is
 * restored and false is returned. */
static bool parse_condition_decl(CppStmt **decl_out, CppExpr **cond_out, int line) {
    int save = tok_pos;
    if (!is_decl_start()) return false;
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    CppType base = parse_decl_type(&flags, &defined);
    if (tok_pos == save || base.base == 0xFFFE) { tok_seek(save); return false; }
    /* must look like a declarator: (*|&)* ident then = { ( or ) */
    {
        int pp = 0;
        while (tok_at(pp)->kind == TOP_STAR || tok_at(pp)->kind == TOP_AMP ||
               tok_at(pp)->kind == TOP_LAND)
            pp++;
        if (tok_at(pp)->kind != TOP_IDENT) { tok_seek(save); return false; }
        int nk = tok_at(pp + 1)->kind;
        if (nk != TOP_ASSIGN && nk != TOP_LBRACE && nk != TOP_LPAREN && nk != TOP_RPAREN) {
            tok_seek(save);
            return false;
        }
    }
    Declarator d;
    memset(&d, 0, sizeof(d));
    parse_declarator(&d, false);
    if (d.is_function) { tok_seek(save); return false; }
    CppType type = d.type;
    type.base = base.base;
    type.struct_id = base.struct_id;
    type.template_param = base.template_param;
    if (!d.fn_sig) type.ptr += base.ptr;
    if (!d.fn_sig && base.fn_sig) type.fn_sig = base.fn_sig;
    type.dt_expr = base.dt_expr;
    if (base.is_decltype_auto) type.is_decltype_auto = 1;
    if (base.is_auto) type.is_auto = 1;
    if (base.is_const) type.is_const = 1;
    if (base.is_volatile) type.is_volatile = 1;
    if (d.type.ndims > 0) {
        type.ndims = d.type.ndims;
        memcpy(type.dims, d.type.dims, sizeof(type.dims));
    } else if (base.ndims > 0) {
        type.ndims = base.ndims;
        memcpy(type.dims, base.dims, sizeof(type.dims));
    }
    CppExpr *init = NULL;
    CppExpr **ctor_args = NULL;
    int nctor_args = 0;
    bool has_ctor_args = false;
    if (cur()->kind == TOP_LPAREN) {
        has_ctor_args = true;
        advance();
        ctor_args = cpp_alloc(sizeof(CppExpr *) * 64);
        if (cur()->kind != TOP_RPAREN) {
            for (;;) {
                if (nctor_args >= 64) { tok_seek(save); return false; }
                ctor_args[nctor_args++] = parse_assign_expr();
                if (!accept(TOP_COMMA)) break;
            }
        }
        expect(TOP_RPAREN, "')' in condition declaration");
    } else {
        init = parse_initializer(&type);
    }
    if (cur()->kind != TOP_RPAREN) { tok_seek(save); return false; }
    CppStmt *ds = new_stmt(CS_DECL, line);
    ds->decls = cpp_alloc(sizeof(CppDeclarator));
    CppDeclarator *cd = &ds->decls[0];
    memset(cd, 0, sizeof(*cd));
    snprintf(cd->name, sizeof(cd->name), "%s", d.name);
    cd->type = type;
    cd->init = init;
    cd->ctor_args = ctor_args;
    cd->nctor_args = has_ctor_args ? nctor_args : -1;
    for (int si = 0; si < CPP_MAX_DIMS; si++) cd->size_exprs[si] = d.size_exprs[si];
    cd->is_static = flags.is_static;
    cd->is_ref = type.is_ref;
    ds->ndecls = 1;
    CppExpr *cond = new_expr(CE_IDENT, line);
    snprintf(cond->name, sizeof(cond->name), "%s", d.name);
    *decl_out = ds;
    *cond_out = cond;
    return true;
}

/* cursor is just past '(' of an if/switch condition: is there a
 * top-level ';' (an init-statement) before the matching ')'? */
static bool cond_has_init_semi(void) {
    int paren = 1, brack = 0, brace = 0;
    for (int i = 0;; i++) {
        const CppTok *tk = tok_at(i);
        if (tk->kind == TOP_EOF) return false;
        if (tk->kind == TOP_LPAREN) paren++;
        else if (tk->kind == TOP_RPAREN) { if (--paren <= 0) return false; }
        else if (tk->kind == TOP_LBRACK) brack++;
        else if (tk->kind == TOP_RBRACK) brack--;
        else if (tk->kind == TOP_LBRACE) brace++;
        else if (tk->kind == TOP_RBRACE) brace--;
        else if (tk->kind == TOP_SEMI && paren == 1 && brack == 0 && brace == 0)
            return true;
        if (i > 2000) return false;
    }
}

static CppStmt *parse_stmt(void) {
    const CppTok *t = cur();
    int line = t->line;
    if (t->kind == TOP_LBRACE) {
        advance();
        CppStmt *s = new_stmt(CS_BLOCK, line);
        while (cur()->kind != TOP_RBRACE && cur()->kind != TOP_EOF)
            stmt_push(s, parse_stmt());
        expect(TOP_RBRACE, "'}' after block");
        return s;
    }
    if (t->kind == TOP_SEMI) {
        advance();
        return new_stmt(CS_EMPTY, line);
    }
    while (t->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK) {
        skip_attribute_spec();
        if (cur()->kind == TOP_SEMI) {
            advance();
            return new_stmt(CS_EMPTY, line);
        }
        t = cur();
    }
    if (is_ident("static_assert") || is_ident("_Static_assert")) {
        advance();
        CppStmt *s = new_stmt(CS_STATIC_ASSERT, line);
        s->expr = parse_static_assert_tail(line, s->label, sizeof(s->label));
        return s;
    }
    if (t->kind == TOP_IDENT) {
        const char *w = t->text;
        if (!strcmp(w, "if")) {
            advance();
            accept_ident("constexpr");
            expect(TOP_LPAREN, "'(' after if");
            if (cond_has_init_semi()) {
                CppStmt *init9 = parse_stmt();
                CppStmt *s = new_stmt(CS_IF, line);
                if (!parse_condition_decl(&s->s3, &s->expr, line))
                    s->expr = parse_expr(true);
                expect(TOP_RPAREN, "')' after if condition");
                s->s1 = parse_stmt();
                if (accept_ident("else")) s->s2 = parse_stmt();
                CppStmt *blk9 = new_stmt(CS_BLOCK, line);
                blk9->body = cpp_alloc(sizeof(CppStmt *) * 2);
                blk9->body[0] = init9;
                blk9->body[1] = s;
                blk9->nbody = 2;
                return blk9;
            }
            {
                CppStmt *s = new_stmt(CS_IF, line);
                if (!parse_condition_decl(&s->s3, &s->expr, line))
                    s->expr = parse_expr(true);
                expect(TOP_RPAREN, "')' after if condition");
                s->s1 = parse_stmt();
                if (accept_ident("else")) s->s2 = parse_stmt();
                return s;
            }
        }
        if (!strcmp(w, "while")) {
            advance();
            CppStmt *s = new_stmt(CS_WHILE, line);
            expect(TOP_LPAREN, "'(' after while");
            if (!parse_condition_decl(&s->s3, &s->expr, line))
                s->expr = parse_expr(true);
            expect(TOP_RPAREN, "')' after while condition");
            s->s1 = parse_stmt();
            return s;
        }
        if (!strcmp(w, "do")) {
            advance();
            CppStmt *s = new_stmt(CS_DO, line);
            s->s1 = parse_stmt();
            if (!accept_ident("while")) cpp_die(line, "expected 'while' after do body");
            expect(TOP_LPAREN, "'(' after do-while");
            s->expr = parse_expr(true);
            expect(TOP_RPAREN, "')' after do-while condition");
            expect(TOP_SEMI, "';' after do-while");
            return s;
        }
        if (!strcmp(w, "for")) {
            advance();
            CppStmt *s = new_stmt(CS_FOR, line);
            expect(TOP_LPAREN, "'(' after for");
            if (accept(TOP_SEMI)) {
                /* no initializer */
            } else if (is_decl_start() && try_parse_range_for(s, line)) {
                return s;
            } else if (is_decl_start()) {
                CppStmt *init = new_stmt(CS_DECL, line);
                parse_declaration_into(init, line); /* consumes ';' */
                s->s3 = init;
                s->ndecls = init->ndecls;
                s->decls = init->decls;
                if (cur()->kind == TOP_COLON)
                    cpp_die(line, "range-for loops are not supported yet");
            } else {
                s->expr2 = parse_expr(true); /* init expression */
                if (cur()->kind == TOP_COLON)
                    cpp_die(line, "range-for loops are not supported yet");
                expect(TOP_SEMI, "';' after for initializer");
            }
            if (cur()->kind != TOP_SEMI) s->expr = parse_expr(true); /* condition */
            expect(TOP_SEMI, "';' after for condition");
            if (cur()->kind != TOP_RPAREN) {
                CppStmt *step = new_stmt(CS_EXPR, line);
                step->expr = parse_expr(true);
                s->s2 = step;
            }
            expect(TOP_RPAREN, "')' after for clauses");
            s->s1 = parse_stmt();
            return s;
        }
        if (!strcmp(w, "switch")) {
            advance();
            accept_ident("constexpr");
            expect(TOP_LPAREN, "'(' after switch");
            if (cond_has_init_semi()) {
                CppStmt *init9 = parse_stmt();
                CppStmt *s = new_stmt(CS_SWITCH, line);
                if (!parse_condition_decl(&s->s3, &s->expr, line))
                    s->expr = parse_expr(true);
                expect(TOP_RPAREN, "')' after switch value");
                s->s1 = parse_stmt();
                CppStmt *blk9 = new_stmt(CS_BLOCK, line);
                blk9->body = cpp_alloc(sizeof(CppStmt *) * 2);
                blk9->body[0] = init9;
                blk9->body[1] = s;
                blk9->nbody = 2;
                return blk9;
            }
            {
                CppStmt *s = new_stmt(CS_SWITCH, line);
                if (!parse_condition_decl(&s->s3, &s->expr, line))
                    s->expr = parse_expr(true);
                expect(TOP_RPAREN, "')' after switch value");
                s->s1 = parse_stmt();
                return s;
            }
        }
        if (!strcmp(w, "case")) {
            advance();
            CppStmt *s = new_stmt(CS_CASE, line);
            CppExpr *e = parse_assign_expr();
            int64_t v;
            if (eval_const(e, &v)) {
                s->case_value = v;
            } else {
                /* defer: may depend on local const variables */
                s->expr = e;
            }
            s->case_is_default = false;
            expect(TOP_COLON, "':' after case value");
            return s;
        }
        if (!strcmp(w, "default")) {
            advance();
            CppStmt *s = new_stmt(CS_CASE, line);
            s->case_is_default = true;
            expect(TOP_COLON, "':' after default");
            return s;
        }
        if (!strcmp(w, "return")) {
            advance();
            CppStmt *s = new_stmt(CS_RETURN, line);
            if (cur()->kind != TOP_SEMI) s->expr = parse_expr(true);
            expect(TOP_SEMI, "';' after return");
            return s;
        }
        if (!strcmp(w, "break")) {
            advance();
            expect(TOP_SEMI, "';' after break");
            return new_stmt(CS_BREAK, line);
        }
        if (!strcmp(w, "continue")) {
            advance();
            expect(TOP_SEMI, "';' after continue");
            return new_stmt(CS_CONTINUE, line);
        }
        if (!strcmp(w, "using")) {
            advance();
            CppStmt *s = new_stmt(CS_USING, line);
            if (accept_ident("namespace")) {
                s->using_is_namespace = true;
            } else if (cur()->kind == TOP_IDENT && tok_at(1)->kind == TOP_ASSIGN) {
                /* block-scope using alias: register the typedef now */
                char tname[128];
                cf_str_copy(tname, sizeof(tname), cur()->text);
                advance();
                advance();
                bool ok = false;
                CppType tt = parse_type_name(&ok);
                while (accept(TOP_STAR)) tt.ptr++;
                if (!ok) cpp_die(line, "expected type in using alias");
                typedef_add(tname, tt);
                expect(TOP_SEMI, "';' after using alias");
                s->kind = CS_EMPTY;
                return s;
            }
            for (;;) {
                if (accept(TOP_COLONCOLON)) strncat(s->using_qname, "::", sizeof(s->using_qname) - strlen(s->using_qname) - 1);
                while (cur()->kind == TOP_IDENT) {
                    append_name(s->using_qname, sizeof(s->using_qname), cur()->text);
                    advance();
                    if (!accept(TOP_COLONCOLON)) break;
                }
                if (!accept(TOP_COMMA)) break;
                strncat(s->using_qname, ",", sizeof(s->using_qname) - strlen(s->using_qname) - 1);
            }
            expect(TOP_SEMI, "';' after using directive/declaration");
            return s;
        }
        if (!strcmp(w, "goto")) {
            advance();
            CppStmt *s = new_stmt(CS_GOTO, line);
            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected label name after 'goto'");
            cf_str_copy(s->label, sizeof(s->label), cur()->text);
            advance();
            expect(TOP_SEMI, "';' after goto");
            return s;
        }
        if (!strcmp(w, "try")) {
            advance();
            CppStmt *s = new_stmt(CS_TRY, line);
            s->s1 = parse_stmt();
            if (s->s1->kind != CS_BLOCK)
                cpp_die(line, "'try' body must be a compound statement");
            int nhandlers = 0;
            while (is_ident("catch")) {
                advance();
                CppStmt *h = new_stmt(CS_CATCH, cur()->line);
                expect(TOP_LPAREN, "'(' after catch");
                if (accept(TOP_ELLIPSIS)) {
                    h->case_is_default = true; /* catch (...) */
                } else {
                    SpecFlags cfl;
                    memset(&cfl, 0, sizeof(cfl));
                    bool cdef = false;
                    CppType cbase = parse_decl_type(&cfl, &cdef);
                    Declarator d;
                    d.type = cpp_type_scalar(TY_VOID);
                    /* minimal declarator: stars/refs + optional name */
                    memset(&d, 0, sizeof(d));
                    d.type = cpp_type_scalar(TY_VOID);
                    while (accept(TOP_STAR)) d.type.ptr++;
                    if (accept(TOP_AMP)) { d.type.is_ref = 1; d.type.ref_kind = 1; }
                    else if (accept(TOP_LAND)) { d.type.is_ref = 1; d.type.ref_kind = 2; }
                    if (cur()->kind == TOP_IDENT && !is_type_start_word(cur()->text)) {
                        snprintf(d.name, sizeof(d.name), "%s", cur()->text);
                        advance();
                    }
                    CppType ctype = cbase;
                    ctype.ptr += d.type.ptr;
                    if (d.type.is_ref) ctype.is_ref = 1;
                    if (d.type.ref_kind) ctype.ref_kind = d.type.ref_kind;
                    h->decls = cpp_alloc(sizeof(CppDeclarator));
                    CppDeclarator *cd = h->decls;
                    memset(cd, 0, sizeof(*cd));
                    snprintf(cd->name, sizeof(cd->name), "%s", d.name);
                    cd->type = ctype;
                    cd->is_ref = ctype.is_ref;
                    cd->nctor_args = -1;
                    h->ndecls = 1;
                }
                expect(TOP_RPAREN, "')' after catch parameter");
                h->s1 = parse_stmt();
                if (h->s1->kind != CS_BLOCK)
                    cpp_die(line, "'catch' body must be a compound statement");
                stmt_push(s, h);
                nhandlers++;
            }
            if (nhandlers == 0)
                cpp_die(line, "'try' without any 'catch' handler");
            return s;
        }
        if (!strcmp(w, "throw")) {
            advance();
            CppStmt *s = new_stmt(CS_THROW, line);
            if (cur()->kind != TOP_SEMI) s->expr = parse_assign_expr();
            expect(TOP_SEMI, "';' after throw");
            return s;
        }
        /* label: name ':' (but not '::' and not a declaration) */
        if (tok_at(1)->kind == TOP_COLON && !typedef_find_scoped(w) && !is_type_start_word(w)) {
            CppStmt *s = new_stmt(CS_LABEL, line);
            cf_str_copy(s->label, sizeof(s->label), w);
            advance();
            advance();
            return s;
        }
        if (is_decl_start()) {
            CppStmt *s = new_stmt(CS_DECL, line);
            parse_declaration_into(s, line);
            return s;
        }
    }
    /* expression statement */
    {
        CppStmt *s = new_stmt(CS_EXPR, line);
        s->expr = parse_expr(true);
        expect(TOP_SEMI, "';' after expression");
        return s;
    }
}

/* ---- mangling (Itanium subset) ---- */
/* append one length-prefixed segment */
static void mangle_seg(char *out, size_t cap, const char *seg) {
    size_t n = strlen(out);
    if (n < cap) snprintf(out + n, cap - n, "%zu%s", strlen(seg), seg);
}

static void mangle_path(char *path, char *out, size_t cap) {
    while (path && *path) {
        char *sep = strstr(path, "::");
        if (sep) *sep = '\0';
        mangle_seg(out, cap, path);
        path = sep ? sep + 2 : NULL;
    }
}

/* enclosing-class segments for a nested struct (outermost first), so
 * same-named nested types of different enclosing classes (e.g. several
 * distributions' param_type<double>) mangle distinctly */
static void mangle_parent_segments(int sid, char *out, size_t cap) {
    int chain[16];
    int n = 0;
    for (int s = P->structs[sid].parent_struct; s >= 0 && n < 16;
         s = P->structs[s].parent_struct)
        chain[n++] = s;
    while (n) mangle_seg(out, cap, P->structs[chain[--n]].name);
}

static void mangle_struct_name(int sid, char *out, size_t cap) {
    CppStruct *s = &P->structs[sid];
    char path[256];
    cpp_ns_path(P, s->ns_id, path, sizeof(path), true);
    cf_str_copy(out, cap, "N");
    mangle_path(path, out, cap);
    mangle_parent_segments(sid, out, cap);
    mangle_seg(out, cap, s->name);
    strncat(out, "E", cap - strlen(out) - 1);
}

static void mangle_type(const CppType *t, char *out, size_t cap) {
    if (t->fn_sig > 0 && P && t->fn_sig <= P->nfn_sig) {
        /* function type: F<ret><params>E, pointer wraps with P */
        CppFnSig *sig = &P->fn_sigs[t->fn_sig - 1];
        char rbuf[256];
        mangle_type(&sig->ret, rbuf, sizeof(rbuf));
        out[0] = '\0';
        if (t->ptr > 0) strncat(out, "P", cap - strlen(out) - 1);
        strncat(out, "F", cap - strlen(out) - 1);
        strncat(out, rbuf, cap - strlen(out) - 1);
        if (sig->nparams == 0) strncat(out, "v", cap - strlen(out) - 1);
        for (int i = 0; i < sig->nparams; i++) {
            char pbuf[256];
            mangle_type(&sig->params[i], pbuf, sizeof(pbuf));
            strncat(out, pbuf, cap - strlen(out) - 1);
        }
        if (sig->variadic) strncat(out, "z", cap - strlen(out) - 1);
        strncat(out, "E", cap - strlen(out) - 1);
        return;
    }
    if (t->ptr > 0 || t->ndims > 0) {
        CppType inner = *t;
        if (t->ptr > 0) inner.ptr--;
        inner.ndims = 0;
        inner.is_const = 0;
        char innerbuf[256];
        mangle_type(&inner, innerbuf, sizeof(innerbuf));
        snprintf(out, cap, "P%s%s", t->is_const ? "K" : "", innerbuf);
        return;
    }
    if (t->is_ref) {
        CppType inner = *t;
        inner.is_ref = 0;
        inner.ref_kind = 0;
        char innerbuf[256];
        mangle_type(&inner, innerbuf, sizeof(innerbuf));
        snprintf(out, cap, "%s%s", t->ref_kind == 2 ? "O" : "R", innerbuf);
        return;
    }
    if (t->struct_id >= 0 && P && t->struct_id < P->nstruct) {
        mangle_struct_name(t->struct_id, out, cap);
        return;
    }
    const char *code = "v";
    switch (t->base) {
    case TY_VOID: code = "v"; break;
    case TY_BOOL: code = "b"; break;
    case TY_I8: code = "c"; break;
    case TY_U8: code = "h"; break;
    case TY_I16: code = "s"; break;
    case TY_U16: code = "t"; break;
    case TY_I32: code = "i"; break;
    case TY_U32: code = "j"; break;
    case TY_I64: code = "l"; break;
    case TY_U64: code = "m"; break;
    case TY_F32: code = "f"; break;
    case TY_F64: code = "d"; break;
    default: code = "v"; break;
    }
    snprintf(out, cap, "%s", code);
}

static void mangle_params(const CppFunction *fn, char *out, size_t cap) {
    out[0] = '\0';
    int first = (fn->is_method && !fn->is_static_member) ? 1 : 0; /* skip implicit this */
    int nexplicit = fn->nparams - first;
    if (nexplicit <= 0 && !fn->variadic) {
        snprintf(out, cap, "v");
        return;
    }
    for (int i = first; i < fn->nparams; i++) {
        char buf[384];
        mangle_type(&fn->params[i].type, buf, sizeof(buf));
        strncat(out, buf, cap - strlen(out) - 1);
    }
    if (fn->variadic) strncat(out, "z", cap - strlen(out) - 1);
}

static void mangle_tpl_suffix(const CppFunction *fn, char *out, size_t cap) {
    strncat(out, "I", cap - strlen(out) - 1);
    for (int i = 0; i < fn->ntpl_args && i < 8; i++) {
        char buf[384];
        if (P->templates[fn->tpl_template].param_is_value[i])
            snprintf(buf, sizeof(buf), "L%lldE", (long long)fn->tpl_vals[i]);
        else
            mangle_type(&fn->tpl_args[i], buf, sizeof(buf));
        strncat(out, buf, cap - strlen(out) - 1);
    }
    strncat(out, "E", cap - strlen(out) - 1);
}

void cpp_mangle_function(const CppFunction *fn, char *out, size_t cap) {
    if (fn->extern_id == -2 || (!strcmp(fn->name, "main") && !fn->is_method && fn->ns_id == 0)) {
        cf_str_copy(out, cap, fn->name);
        return;
    }
    char params[768], path[256];
    mangle_params(fn, params, sizeof(params));
    cpp_ns_path(P, fn->ns_id, path, sizeof(path), true);
    bool nested = fn->is_method || path[0];
    /* Function/member template instantiations: append I<args>E after
     * the name so distinct instantiations whose parameter lists
     * coincide (Box::get<int> vs Box::get<double>) get distinct symbols.
     * Class-template clones are excluded: their this_struct name already
     * carries the class arguments. */
    bool tpl_suffix = fn->tpl_template >= 0 && fn->tpl_template < P->ntemplate &&
                      fn->ntpl_args > 0 &&
                      !P->templates[fn->tpl_template].is_class;
    cf_str_copy(out, cap, nested ? (fn->is_const_method ? "_ZNK" : "_ZN") : "_Z");
    mangle_path(path, out, cap);
    if (fn->is_method && fn->this_struct >= 0 && fn->this_struct < P->nstruct) {
        mangle_parent_segments(fn->this_struct, out, cap);
        mangle_seg(out, cap, P->structs[fn->this_struct].name);
    }
    mangle_seg(out, cap, fn->name);
    if (tpl_suffix) mangle_tpl_suffix(fn, out, cap);
    if (nested) strncat(out, "E", cap - strlen(out) - 1);
    strncat(out, params, cap - strlen(out) - 1);
}

void cpp_mangle_global(const CppGlobal *g, char *out, size_t cap) {
    if (g->struct_id < 0 && g->is_static) {
        snprintf(out, cap, "__cf_cpp_static_%d_%s", g->ns_id, g->name);
        return;
    }
    CppStruct *owner = g->struct_id >= 0 ? &P->structs[g->struct_id] : NULL;
    bool nested = owner || g->ns_id != 0 || g->ns[0];
    cf_str_copy(out, cap, nested ? "_ZN" : "_Z");
    if (nested) {
        char path[sizeof(g->ns)];
        if (!owner && g->ns_id <= 0) cf_str_copy(path, sizeof(path), g->ns);
        else cpp_ns_path(P, owner ? owner->ns_id : g->ns_id, path, sizeof(path), true);
        mangle_path(path, out, cap);
        if (owner) {
            mangle_parent_segments(g->struct_id, out, cap);
            mangle_seg(out, cap, owner->name);
        }
    }
    mangle_seg(out, cap, g->name);
    if (nested) strncat(out, "E", cap - strlen(out) - 1);
}

/* ---- TU parsing ---- */
static char cur_ns[128];
static bool cur_extern_c;

static void set_cur_ns(int ns_id) {
    P->parse_cur_ns = ns_id;
    cpp_ns_path(P, ns_id, cur_ns, sizeof(cur_ns), false);
}

static CppFunction *fn_register(void) {
    if (P->nfn == P->fn_cap) {
        P->fn_cap = P->fn_cap ? P->fn_cap * 2 : 32;
        P->fns = realloc(P->fns, (size_t)P->fn_cap * sizeof(CppFunction));
    }
    CppFunction *fn = &P->fns[P->nfn++];
    memset(fn, 0, sizeof(*fn));
    fn->core = -1;
    fn->extern_id = -1;
    fn->this_struct = -1;
    fn->tpl_template = -1;
    fn->ret = cpp_type_scalar(TY_VOID);
    return fn;
}

static CppFunction *fn_find(const char *ns, const char *name, const char *mangled) {
    for (int i = 0; i < P->nfn; i++) {
        CppFunction *f = &P->fns[i];
        if (!strcmp(f->ns, ns) && !strcmp(f->name, name) && !strcmp(f->mangled, mangled))
            return f;
    }
    return NULL;
}

static CppGlobal *global_register(void) {
    if (P->nglobal == P->global_cap) {
        P->global_cap = P->global_cap ? P->global_cap * 2 : 32;
        P->globals = realloc(P->globals, (size_t)P->global_cap * sizeof(CppGlobal));
    }
    CppGlobal *g = &P->globals[P->nglobal++];
    memset(g, 0, sizeof(*g));
    g->type = cpp_type_scalar(TY_I64);
    g->struct_id = -1;
    g->var_tmpl = -1;
    g->var_owner = -1;
    return g;
}

static void split_qualified(const char *full, char *ns_out, size_t ns_cap,
                            char *name_out, size_t name_cap) {
    const char *last = NULL;
    for (const char *p = full; *p; p++)
        if (p[0] == ':' && p[1] == ':') last = p;
    if (last) {
        size_t nl = (size_t)(last - full);
        if (nl >= ns_cap) nl = ns_cap - 1;
        memcpy(ns_out, full, nl);
        ns_out[nl] = '\0';
        snprintf(name_out, name_cap, "%s", last + 2);
    } else {
        ns_out[0] = '\0';
        snprintf(name_out, name_cap, "%s", full);
    }
}

static void parse_tu_items(bool in_block);

static void parse_ctor_init_list(CppCtorInit *inits, int *ninits) {
    *ninits = 0;
    if (!accept(TOP_COLON)) return;
    for (;;) {
        if (cur()->kind != TOP_IDENT) cpp_die(cur()->line, "expected member/base name in ctor initializer");
        if (*ninits >= 32) cpp_die(cur()->line, "too many ctor initializers");
        CppCtorInit *ci = &inits[(*ninits)++];
        memset(ci, 0, sizeof(*ci));
        cf_str_copy(ci->field, sizeof(ci->field), cur()->text);
        advance();
        while (cur()->kind == TOP_COLONCOLON && tok_at(1)->kind == TOP_IDENT) {
            append_name(ci->field, sizeof(ci->field), tok_at(1)->text);
            advance();
            advance();
        }
        if (accept(TOP_LPAREN)) {
            ci->args = cpp_alloc(sizeof(CppExpr *) * 64);
            if (cur()->kind != TOP_RPAREN) {
                for (;;) {
                    if (ci->nargs >= 64) cpp_die(cur()->line, "too many ctor initializer arguments");
                    ci->args[ci->nargs++] = parse_assign_expr();
                    if (!accept(TOP_COMMA)) break;
                }
            }
            expect(TOP_RPAREN, "')' in ctor initializer");
        } else if (cur()->kind == TOP_LBRACE) {
            ci->expr = parse_primary();
        } else cpp_die(cur()->line, "expected '(' or '{' in ctor initializer");
        if (!accept(TOP_COMMA)) break;
    }
}

static void register_function_from(Declarator *d, CppType base, SpecFlags *flags) {
    char qns[128], shortname[128];
    split_qualified(d->name, qns, sizeof(qns), shortname, sizeof(shortname));
    int this_sid = qns[0] ? cpp_struct_find(P, qns) : -1;
    bool is_out_method = this_sid >= 0;
    bool is_ctor = is_out_method && !strcmp(shortname, qns);
    /* follower qualifiers consumed in declarator */
    bool has_body = false;
    CppStmt *body = NULL;
    bool pure_or_defaulted = false;
    bool saw_delete9 = false;
    CppCtorInit inits[32];
    int ninits = 0;
    memset(inits, 0, sizeof(inits));
    if (cur()->kind == TOP_COLON) {
        if (!is_ctor)
            cpp_die(cur()->line, "constructor-initializer on a non-constructor");
        parse_ctor_init_list(inits, &ninits);
    }
    if (accept(TOP_ASSIGN)) {
        /* = 0 / = default / = delete */
        pure_or_defaulted = is_ident("default");
        saw_delete9 = is_ident("delete");
        advance();
        expect(TOP_SEMI, "';' after function declaration");
    } else if (cur()->kind == TOP_SEMI) {
        advance();
    } else if (cur()->kind == TOP_LBRACE) {
        has_body = true;
        body = parse_stmt();
    } else {
        cpp_die(cur()->line, "expected function body or ';'");
    }
    CppType ret = base;
    ret.ptr += d->type.ptr;
    ret.is_ref = d->type.is_ref;
    ret.ndims = 0;
    if (d->is_conv) ret = d->conv_type;
    if (d->has_trail_ret) ret = d->trail_ret;
    if (is_ctor) ret = cpp_type_scalar(TY_VOID);
    /* find or create (methods carry an implicit this parameter in the
     * signature so in-class and out-of-line declarations mangle alike) */
    char mangled[1024];
    int this_off = is_out_method ? 1 : 0;
    {
        CppFunction probe;
        memset(&probe, 0, sizeof(probe));
        probe.this_struct = this_sid;
        probe.is_method = is_out_method;
        probe.ns_id = is_out_method && this_sid >= 0 ? P->structs[this_sid].ns_id
                      : (qns[0] ? cpp_ns_resolve(P, qns, P->parse_cur_ns) : P->parse_cur_ns);
        if (probe.ns_id < 0) probe.ns_id = P->parse_cur_ns;
        snprintf(probe.name, sizeof(probe.name), "%s", shortname);
        if (qns[0]) snprintf(probe.ns, sizeof(probe.ns), "%s", qns);
        else snprintf(probe.ns, sizeof(probe.ns), "%s", cur_ns);
        probe.nparams = d->nparams + this_off;
        probe.variadic = d->variadic;
        probe.is_const_method = d->is_const_method;
        if (is_out_method) {
            probe.params[0].type = cpp_type_scalar(TY_VOID);
            probe.params[0].type.struct_id = this_sid;
            probe.params[0].type.ptr = 1;
            snprintf(probe.params[0].name, sizeof(probe.params[0].name), "this");
        }
        for (int i = 0; i < d->nparams; i++) probe.params[i + this_off] = d->params[i];
        if (cur_extern_c) probe.extern_id = -2;
        cpp_mangle_function(&probe, mangled, sizeof(mangled));
        CppFunction *existing = fn_find(probe.ns, probe.name, mangled);
        if (existing) {
            if (has_body && existing->defined)
                cpp_die(cur()->line, "redefinition of '%s'", shortname);
            /* merge parameter names/defaults (skipping the this slot) */
            for (int i = 0; i < d->nparams; i++) {
                if (!existing->params[i + this_off].name[0] && d->params[i].name[0])
                    snprintf(existing->params[i + this_off].name,
                             sizeof(existing->params[i + this_off].name), "%s", d->params[i].name);
                if (d->params[i].deflt && !existing->params[i + this_off].deflt)
                    existing->params[i + this_off].deflt = d->params[i].deflt;
            }
            if (has_body) {
                existing->body = body;
                existing->defined = true;
            }
            if (ninits > 0) {
                for (int i = 0; i < ninits; i++) existing->ctor_inits[i] = inits[i];
                existing->nctor_inits = ninits;
            }
            if (pure_or_defaulted && is_ctor) {
                existing->defaulted = true;
                existing->defined = true;
            }
            if (saw_delete9) existing->is_deleted = true;
            if (d->is_conv) existing->is_conversion = true;
            return;
        }
    }
    CppFunction *fn = fn_register();
    snprintf(fn->name, sizeof(fn->name), "%s", shortname);
    if (qns[0]) snprintf(fn->ns, sizeof(fn->ns), "%s", qns);
    else snprintf(fn->ns, sizeof(fn->ns), "%s", cur_ns);
    fn->ret = ret;
    fn->is_method = is_out_method;
    fn->is_ctor = is_ctor;
    fn->ns_id = is_out_method && this_sid >= 0 ? P->structs[this_sid].ns_id
              : (qns[0] ? cpp_ns_resolve(P, qns, P->parse_cur_ns) : P->parse_cur_ns);
    fn->this_struct = this_sid;
    fn->nparams = d->nparams + this_off;
    if (is_out_method) {
        fn->params[0].type = cpp_type_scalar(TY_VOID);
        fn->params[0].type.struct_id = this_sid;
        fn->params[0].type.ptr = 1;
        snprintf(fn->params[0].name, sizeof(fn->params[0].name), "this");
    }
    fn->variadic = d->variadic;
    fn->is_conversion = d->is_conv;
    fn->is_noexcept = d->is_noexcept;
    fn->is_const_method = d->is_const_method;
    for (int i = 0; i < d->nparams; i++) fn->params[i + this_off] = d->params[i];
    fn->body = body;
    fn->defined = has_body || (pure_or_defaulted && is_ctor);
    fn->defaulted = pure_or_defaulted && is_ctor;
    fn->is_deleted = saw_delete9;
    for (int i = 0; i < ninits; i++) fn->ctor_inits[i] = inits[i];
    fn->nctor_inits = ninits;
    if (cur_extern_c) fn->extern_id = -2;
    fn->linkage = flags->is_static ? 1 : 0;
    cpp_mangle_function(fn, fn->mangled, sizeof(fn->mangled));
    if (is_out_method) {
        CppStruct *s = &P->structs[this_sid];
        bool present = false;
        for (int i = 0; i < s->nmethods; i++)
            if (!strcmp(P->fns[s->method_ids[i]].mangled, fn->mangled)) present = true;
        if (!present && s->nmethods < 64)
            s->method_ids[s->nmethods++] = (int)(fn - P->fns);
    }
    (void)flags;
}

/* Deduction guide: Name(params) -> RetType; (cursor at the name) */
static bool try_parse_deduction_guide(void) {
    if (cur()->kind != TOP_IDENT || tok_at(1)->kind != TOP_LPAREN) return false;
    int gctidx = cpp_find_class_template(cur()->text);
    if (gctidx < 0) return false;
    int gsave = tok_pos;
    advance(); /* class name */
    CppParam gparams[CPP_MAX_PARAMS];
    int gnparams = 0;
    bool gvar = false;
    parse_params(gparams, &gnparams, &gvar);
    accept_ident("const");
    if (!accept(TOP_ARROW)) { tok_seek(gsave); return false; }
    SpecFlags gfl;
    memset(&gfl, 0, sizeof(gfl));
    bool gdef = false;
    CppType gret = parse_decl_type(&gfl, &gdef);
    while (accept(TOP_STAR)) { gret.ptr++; accept_ident("const"); }
    if (accept(TOP_LAND)) { gret.is_ref = 1; gret.ref_kind = 2; }
    else if (accept(TOP_AMP)) { gret.is_ref = 1; gret.ref_kind = 1; }
    apply_abstract_suffixes(&gret);
    if (!accept(TOP_SEMI)) { tok_seek(gsave); return false; }
    if (n_ded_guides < 64) {
        ded_guides[n_ded_guides].ctidx = gctidx;
        ded_guides[n_ded_guides].ret = gret;
        ded_guides[n_ded_guides].nparams = gnparams;
        n_ded_guides++;
    }
    return true;
}

static void parse_general_decl(void) {
    if (try_parse_deduction_guide()) return;
    SpecFlags flags;
    memset(&flags, 0, sizeof(flags));
    bool defined = false;
    int save = tok_pos;
    CppType base = parse_decl_type(&flags, &defined);
    if (tok_pos == save) cpp_die(cur()->line, "expected declaration");
    if (accept(TOP_SEMI)) return; /* standalone type definition */
    if (base.struct_id >= 0 && P->structs[base.struct_id].is_tpl_prototype &&
        cur()->kind == TOP_IDENT &&
        (tok_at(1)->kind == TOP_LPAREN || tok_at(1)->kind == TOP_LBRACE)) {
        int sv9 = tok_pos;
        CppType ct9;
        bool ok9 = ctad_try_decl_args(P->structs[base.struct_id].name, &ct9);
        tok_seek(sv9);
        if (ok9) base = ct9;
    }
    /* out-of-line conversion operator: S::operator T(params) ... */
    if (base.struct_id >= 0 && cur()->kind == TOP_COLONCOLON &&
        tok_at(1)->kind == TOP_IDENT &&
        !strcmp(tok_at(1)->text, "operator")) {
        int savep = tok_pos;
        advance(); /* :: */
        advance(); /* operator */
        CppType ct;
        if (!try_parse_conversion_type(&ct)) {
            tok_seek(savep);
        } else {
            Declarator d;
            memset(&d, 0, sizeof(d));
            char op[160] = "operator#";
            size_t prefix = strlen(op);
            elem_key(&ct, op + prefix, sizeof(op) - prefix);
            cpp_qualify(d.name, sizeof(d.name), P->structs[base.struct_id].name, op);
            d.type = cpp_type_scalar(TY_VOID);
            d.is_function = true;
            d.is_conv = true;
            d.conv_type = ct;
            parse_params(d.params, &d.nparams, &d.variadic);
            if (accept_ident("const")) d.is_const_method = true;
            register_function_from(&d, base, &flags);
            return;
        }
    }
    /* out-of-line constructor with no return type: S::S(params) ... */
    if (base.struct_id >= 0 && cur()->kind == TOP_COLONCOLON &&
        tok_at(1)->kind == TOP_IDENT &&
        !strcmp(tok_at(1)->text, P->structs[base.struct_id].name) &&
        tok_at(2)->kind == TOP_LPAREN) {
        Declarator d;
        memset(&d, 0, sizeof(d));
        const char *name = P->structs[base.struct_id].name;
        cpp_qualify(d.name, sizeof(d.name), name, name);
        d.type = cpp_type_scalar(TY_VOID);
        d.is_function = true;
        advance(); /* :: */
        advance(); /* ctor name */
        parse_params(d.params, &d.nparams, &d.variadic);
        register_function_from(&d, base, &flags);
        return;
    }
    Declarator d;
    parse_declarator(&d, true);
    if (d.is_function) {
        if (flags.is_typedef) {
            /* function-type typedef: Type name(params); */
            CppType fret = base;
            fret.ptr += d.type.ptr;
            int fsig = register_fn_sig(d.params, d.nparams, d.variadic);
            apply_fn_sig_ret(fsig, fret, 0, 0);
            P->fn_sigs[fsig - 1].ret = fret;
            CppType ftype = cpp_type_scalar(TY_VOID);
            ftype.fn_sig = fsig;
            ftype.template_param = -1;
            typedef_add(d.name, ftype);
            expect(TOP_SEMI, "';' after function typedef");
            return;
        }
        register_function_from(&d, base, &flags);
        return;
    }
    /* variable(s) */
    for (;;) {
        CppType type = base;
        if (!d.fn_sig) type.ptr += d.type.ptr;
        else {
            type.fn_sig = d.fn_sig;
            type.base = TY_VOID;
            type.struct_id = -1;
            type.ptr = d.type.ptr;
            apply_fn_sig_ret(d.fn_sig, base, d.fn_ret_ptr, d.fn_ret_ref);
        }
        type.is_ref = d.type.is_ref;
        if (d.type.ndims > 0) {
            type.ndims = d.type.ndims;
            memcpy(type.dims, d.type.dims, sizeof(type.dims));
        }
        if (base.is_const) type.is_const = 1;
        if (base.is_volatile) type.is_volatile = 1;
        CppExpr *init = NULL;
        CppExpr **ctor_args = NULL;
        int nctor_args = 0;
        bool has_ctor_args = false;
        if (cur()->kind == TOP_LPAREN) {
            has_ctor_args = true;
            advance();
            ctor_args = cpp_alloc(sizeof(CppExpr *) * 64);
            if (cur()->kind != TOP_RPAREN) {
                for (;;) {
                    if (nctor_args >= 64) cpp_die(cur()->line, "too many constructor arguments");
                    ctor_args[nctor_args++] = parse_assign_expr();
                    if (!accept(TOP_COMMA)) break;
                }
            }
            expect(TOP_RPAREN, "')' in direct initializer");
        } else {
            init = parse_initializer(&type);
        }
        resolve_dims(&type, d.size_exprs, d.nsize, cur()->line);
        if (type.ndims > 0 && type.dims[0] < 0) {
            if (init && init->kind == CE_INITLIST) type.dims[0] = init->nargs;
            else if (init && init->kind == CE_STR && type.base == TY_I8)
                type.dims[0] = (int32_t)init->slen + 1;
        }
        char qns[128], shortname[128];
        split_qualified(d.name, qns, sizeof(qns), shortname, sizeof(shortname));
        if (qns[0]) {
            int msid = struct_find_qname(qns);
            if (msid >= 0) {
                bool merged = false;
                for (int gi = 0; gi < P->nglobal; gi++) {
                    CppGlobal *eg = &P->globals[gi];
                    if (eg->struct_id == msid && !strcmp(eg->name, shortname)) {
                        if (init) eg->init = init;
                        eg->type = type;
                        merged = true;
                        break;
                    }
                }
                if (merged) {
                    if (accept(TOP_COMMA)) {
                        parse_declarator(&d, false);
                        continue;
                    }
                    break;
                }
            }
        }
        CppGlobal *g = global_register();
        snprintf(g->name, sizeof(g->name), "%s", shortname);
        if (qns[0]) snprintf(g->ns, sizeof(g->ns), "%s", qns);
        else snprintf(g->ns, sizeof(g->ns), "%s", cur_ns);
        if (qns[0]) { int r_ = cpp_ns_resolve(P, qns, P->parse_cur_ns); if (r_ >= 0) g->ns_id = r_; }
        g->type = type;
        g->ns_id = P->parse_cur_ns;
        g->init = init;
        g->ctor_args = ctor_args;
        g->nctor_args = has_ctor_args ? nctor_args : -1;
        for (int si = 0; si < CPP_MAX_DIMS; si++) g->size_exprs[si] = d.size_exprs[si];
        g->is_static = flags.is_static;
        g->is_thread_local = flags.is_thread_local;
        if (flags.is_typedef) {
            typedef_add(shortname, type);
            P->nglobal--; /* typedefs are not storage */
        }
        if (accept(TOP_COMMA)) {
            parse_declarator(&d, false);
            continue;
        }
        break;
    }
    expect(TOP_SEMI, "';' after declaration");
}

static void parse_tu_items(bool in_block) {
    while (cur()->kind != TOP_EOF && (!in_block || cur()->kind != TOP_RBRACE)) {
        int line = cur()->line;
        if (accept(TOP_SEMI)) continue;
        if (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK) {
            skip_attribute_spec();
            continue;
        }
        if (is_ident("extern") && tok_at(1)->kind == TOP_IDENT &&
            !strcmp(tok_at(1)->text, "template")) {
            /* explicit instantiation declaration: instantiation happens
             * at use in this single-TU frontend */
            while (cur()->kind != TOP_SEMI && cur()->kind != TOP_EOF) advance();
            expect(TOP_SEMI, "';' after explicit instantiation");
            continue;
        }
        if (is_ident("template")) {
            advance();
            if (cur()->kind != TOP_LT) {
                /* explicit instantiation declaration: template <decl>; */
                while (cur()->kind != TOP_SEMI && cur()->kind != TOP_EOF) advance();
                expect(TOP_SEMI, "';' after explicit instantiation");
                continue;
            }
            expect(TOP_LT, "'<' after 'template'");
            CppTemplate tmpl;
            memset(&tmpl, 0, sizeof(tmpl));
            tmpl.proto_struct = -1;
            tmpl.member_of = -1;
            int saved_tpl_count = tpl_active_count;
            char saved_tpl_names[16][128];
            bool saved_tpl_is_value[16];
            memcpy(saved_tpl_names, tpl_active_names, sizeof(saved_tpl_names));
            memcpy(saved_tpl_is_value, tpl_active_is_value, sizeof(saved_tpl_is_value));
            tpl_active_count = 0;
            int chained_class_params = 0;
            bool chained_prefix = false;
            for (;;) {
            if (!accept_gt()) {
                for (;;) {
                    if (tmpl.nparams >= CPP_MAX_TPL_PARAMS)
                        cpp_die(line, "too many template parameters");
                    int pi = tmpl.nparams;
                    memset(&tmpl.param_defaults[pi], 0, sizeof(CppType));
                    tmpl.param_defaults[pi] = cpp_type_scalar(TY_VOID);
                    if (accept_ident("typename") || accept_ident("class")) {
                        tmpl.param_is_value[pi] = 0;
                    } else if (is_ident("template")) {
                        parse_template_template_head(line);
                        tmpl.param_is_value[pi] = 0;
                        tmpl.param_is_tpl[pi] = 1;
                    } else {
                        SpecFlags pfl;
                        memset(&pfl, 0, sizeof(pfl));
                        bool pdef = false;
                        tmpl.param_defaults[pi] = parse_decl_type(&pfl, &pdef);
                        tmpl.param_is_value[pi] = 1;
                    }
                    bool tpl_name_done9 = false;
                    if (tmpl.param_is_value[pi]) {
                        /* declarator prefixes: int *p, T &t, void (*f)(), int (&a)[3] */
                        CppType *pt9 = &tmpl.param_defaults[pi];
                        if (cur()->kind == TOP_LPAREN &&
                            (tok_at(1)->kind == TOP_STAR || tok_at(1)->kind == TOP_AMP ||
                             tok_at(1)->kind == TOP_LAND)) {
                            advance();
                            int ip9 = 0; bool ir9 = false; int irk9 = 0;
                            while (accept(TOP_STAR)) { ip9++; accept_ident("const"); accept_ident("volatile"); }
                            if (accept(TOP_LAND)) { ir9 = true; irk9 = 2; }
                            else if (accept(TOP_AMP)) { ir9 = true; irk9 = 1; }
                            if (cur()->kind == TOP_IDENT && !is_type_start_word(cur()->text)) {
                                copy_ident(tmpl.param_names[pi], sizeof(tmpl.param_names[0]), cur());
                                advance();
                                tpl_name_done9 = true;
                            }
                            expect(TOP_RPAREN, "')' in template parameter declarator");
                            if (cur()->kind == TOP_LPAREN && tok_can_start_param(tok_at(1))) {
                                CppParam ps9[CPP_MAX_PARAMS];
                                int np9 = 0; bool var9 = false;
                                parse_params(ps9, &np9, &var9);
                                int fs9 = register_fn_sig(ps9, np9, var9);
                                CppType bt9 = *pt9;
                                apply_fn_sig_ret(fs9, bt9, 0, 0);
                                *pt9 = bt9;
                                pt9->fn_sig = fs9;
                                pt9->base = TY_VOID;
                                pt9->struct_id = -1;
                                pt9->template_param = -1;
                                pt9->ptr = ip9;
                                if (ir9) { pt9->is_ref = 1; pt9->ref_kind = irk9; }
                            } else if (cur()->kind == TOP_LBRACK) {
                                pt9->ptr = ip9;
                                if (ir9) { pt9->is_ref = 1; pt9->ref_kind = irk9; }
                                pt9->ptr_to_array = 1;
                                while (cur()->kind == TOP_LBRACK) {
                                    advance();
                                    int64_t d9 = 0;
                                    if (cur()->kind != TOP_RBRACK) {
                                        CppExpr *se9 = parse_assign_expr();
                                        if (!eval_const(se9, &d9)) d9 = -1;
                                    }
                                    expect(TOP_RBRACK, "']' in template parameter array type");
                                    if (pt9->ndims < CPP_MAX_DIMS) pt9->dims[pt9->ndims++] = (int32_t)d9;
                                }
                            } else {
                                pt9->ptr += ip9;
                                if (ir9) { pt9->is_ref = 1; pt9->ref_kind = irk9; }
                            }
                        } else {
                            while (cur()->kind == TOP_STAR) {
                                advance();
                                pt9->ptr++;
                                accept_ident("const");
                                accept_ident("volatile");
                            }
                            if (accept(TOP_LAND)) { pt9->is_ref = 1; pt9->ref_kind = 2; }
                            else if (accept(TOP_AMP)) { pt9->is_ref = 1; pt9->ref_kind = 1; }
                        }
                    }
                    if (cur()->kind == TOP_ELLIPSIS) {
                        advance();
                        tmpl.param_is_pack[pi] = 1;
                    }
                    if (!tpl_name_done9 && cur()->kind == TOP_IDENT && !is_type_start_word(cur()->text)) {
                        cf_str_copy(tmpl.param_names[pi], sizeof(tmpl.param_names[0]), cur()->text);
                        advance();
                    }
                    if (tmpl.param_is_value[pi]) {
                        while (cur()->kind == TOP_LBRACK) {
                            advance();
                            int64_t d9 = 0;
                            if (cur()->kind != TOP_RBRACK) {
                                CppExpr *se9 = parse_assign_expr();
                                if (!eval_const(se9, &d9)) d9 = -1;
                            }
                            expect(TOP_RBRACK, "']' in template parameter array type");
                            if (tmpl.param_defaults[pi].ndims < CPP_MAX_DIMS)
                                tmpl.param_defaults[pi].dims[tmpl.param_defaults[pi].ndims++] = (int32_t)d9;
                        }
                    }
                    snprintf(tpl_active_names[tpl_active_count],
                             sizeof(tpl_active_names[0]), "%s", tmpl.param_names[pi]);
                    tpl_active_is_value[tpl_active_count] = tmpl.param_is_value[pi] != 0;
                    tpl_active_count++;
                    tmpl.nparams++;
                    if (accept(TOP_ASSIGN)) {
                        if (tmpl.param_is_value[pi]) {
                            int saved_floor = tpl_arg_paren_floor;
                            tpl_arg_paren_floor = expr_paren_depth;
                            tpl_arg_depth++;
                            tmpl.param_value_exprs[pi] = parse_assign_expr();
                            tpl_arg_depth--;
                            tpl_arg_paren_floor = saved_floor;
                        } else {
                            bool okd = false;
                            tmpl.param_defaults[pi] = parse_type_name(&okd);
                            if (!okd) cpp_die(line, "expected default template argument type");
                            while (accept(TOP_STAR)) tmpl.param_defaults[pi].ptr++;
                        }
                        tmpl.has_param_default[pi] = true;
                    }
                    if (accept(TOP_COMMA)) continue;
                    if (accept_gt()) break;
                    cpp_die(line, "expected ',' or '>' in template parameter list");
                }
            }
            if (!chained_prefix) chained_class_params = tmpl.nparams;
            /* chained prefixes for out-of-line member definitions:
             * template <class T> template <class U> ... X<T>::member */
            if (!(is_ident("template") && tok_at(1)->kind == TOP_LT)) break;
            chained_prefix = true;
            advance();
            expect(TOP_LT, "'<' after 'template'");
            }
            if (chained_prefix) tmpl.member_param_base = chained_class_params;
            if (try_parse_deduction_guide()) {
                tpl_active_count = saved_tpl_count;
                memcpy(tpl_active_names, saved_tpl_names, sizeof(saved_tpl_names));
                memcpy(tpl_active_is_value, saved_tpl_is_value, sizeof(saved_tpl_is_value));
                continue;
            }
            bool handled_spec = false;
            if (is_ident("class") || is_ident("struct") || is_ident("union")) {
                /* partial/explicit specialization of an existing class template */
                int soff = 1;
                char sqname[256] = "";
                /* skip [[...]] between the class-key and the name */
                while (tok_at(soff)->kind == TOP_LBRACK &&
                       tok_at(soff + 1)->kind == TOP_LBRACK) {
                    soff += 2;
                    int adepth = 1;
                    while (adepth > 0 && tok_at(soff)->kind != TOP_EOF) {
                        if (tok_at(soff)->kind == TOP_LBRACK) adepth++;
                        else if (tok_at(soff)->kind == TOP_RBRACK &&
                                 tok_at(soff + 1)->kind == TOP_RBRACK) {
                            soff += 2;
                            adepth--;
                            continue;
                        }
                        soff++;
                    }
                }
                if (tok_at(soff)->kind == TOP_IDENT) {
                    snprintf(sqname, sizeof(sqname), "%s", tok_at(soff)->text);
                    soff++;
                    while (tok_at(soff)->kind == TOP_COLONCOLON &&
                           tok_at(soff + 1)->kind == TOP_IDENT) {
                        append_name(sqname, sizeof(sqname), tok_at(soff + 1)->text);
                        soff += 2;
                    }
                }
                if (sqname[0] && tok_at(soff)->kind == TOP_LT) {
                    int pidx = cpp_find_class_template(sqname);
                    if (pidx >= 0) {
                        bool is_union2 = is_ident("union");
                        advance(); /* class/struct/union */
                        while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
                            skip_attribute_spec();
                        while (cur()->kind == TOP_IDENT) {
                            advance();
                            if (cur()->kind == TOP_COLONCOLON) advance();
                            else break;
                        }
                        expect(TOP_LT, "'<' in specialization");
                        CppType patterns[4];
                        int npat = 0;
                        tpl_arg_depth++;
                        for (;;) {
                            if (npat >= 4)
                                cpp_die(line, "too many specialization pattern arguments");
                            patterns[npat++] = parse_tpl_component_type(line);
                            if (accept(TOP_COMMA)) continue;
                            break;
                        }
                        tpl_arg_depth--;
                        if (!accept_gt())
                            cpp_die(line, "expected '>' after specialization pattern");
                        if (cur()->kind == TOP_COLON)
                            cpp_die(line, "specialization base classes are not supported yet");
                        expect(TOP_LBRACE, "'{' in specialization body");
                        int prim_proto = P->templates[pidx].proto_struct;
                        CppStruct *sp = struct_new(P->structs[prim_proto].name, is_union2);
                        int sp_id = (int)(sp - P->structs);
                        sp->is_tpl_prototype = true;
                        sp->tpl_template = pidx;
                        sp->is_class = P->structs[prim_proto].is_class;
                        parse_aggregate_members(sp_id);
                        {
                            CppTemplate *prim = &P->templates[pidx];
                            if (prim->nspecs >= 32)
                                cpp_die(line, "too many template specializations");
                            int si = prim->nspecs++;
                            prim->spec_protos[si] = sp_id;
                            prim->spec_npatterns[si] = npat;
                            prim->spec_nparams[si] = tmpl.nparams;
                            for (int pi2 = 0; pi2 < npat; pi2++)
                                prim->spec_patterns[si][pi2] = patterns[pi2];
                            for (int pi2 = 0; pi2 < tmpl.nparams && pi2 < 4; pi2++) {
                                prim->spec_is_value[si][pi2] = tmpl.param_is_value[pi2] != 0;
                                snprintf(prim->spec_param_names[si][pi2],
                                         sizeof(prim->spec_param_names[0][0]), "%s",
                                         tmpl.param_names[pi2]);
                            }
                        }
                        handled_spec = true;
                        goto spec_done;
                    }
                }
            }
            if (tmpl.nparams == 0) {
                /* explicit specialization of a variable template:
                 * `template <> Type name<args> = init;` */
                int save_spec = tok_pos;
                SpecFlags fl2;
                memset(&fl2, 0, sizeof(fl2));
                bool def3 = false;
                CppType sret = parse_decl_type(&fl2, &def3);
                char sq2[256] = "";
                while (cur()->kind == TOP_IDENT) {
                    append_name(sq2, sizeof(sq2), cur()->text);
                    advance();
                    if (cur()->kind == TOP_COLONCOLON) { advance(); continue; }
                    break;
                }
                CppType sargs[8];
                int64_t svals[8] = {0};
                uint8_t sisval[8];
                CppExpr *sexprs[8];
                int nsargs = 0;
                bool base_ok = sq2[0] && cur()->kind == TOP_LT &&
                    parse_tpl_arg_list(sargs, svals, sisval, sexprs, &nsargs);
                if (base_ok && cur()->kind == TOP_LPAREN) {
                    /* explicit specialization of a (member) function template */
                    CppParam sparams[CPP_MAX_PARAMS];
                    int snp = 0;
                    bool svar = false;
                    parse_params(sparams, &snp, &svar);
                    accept_ident("const");
                    accept_ident("volatile");
                    accept_ident("noexcept");
                    if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
                    skip_throw_spec();
                    CppStmt *sbody = NULL;
                    bool sdef = false;
                    if (accept(TOP_ASSIGN)) { advance(); expect(TOP_SEMI, "';' after specialization"); }
                    else if (cur()->kind == TOP_SEMI) advance();
                    else if (cur()->kind == TOP_LBRACE) { sbody = parse_stmt(); sdef = true; }
                    else cpp_die(line, "expected specialization body or ';'");
                    char sqns[128], sshort[128];
                    split_qualified(sq2, sqns, sizeof(sqns), sshort, sizeof(sshort));
                    int owner = sqns[0] ? struct_find_qname(sqns) : -1;
                    int tidx2 = -1;
                    for (int i = 0; i < P->ntemplate; i++)
                        if (!P->templates[i].is_class && !P->templates[i].is_variable &&
                            !strcmp(P->templates[i].name, sshort) &&
                            (owner < 0 || P->templates[i].member_of == owner ||
                             P->templates[i].proto_fn.this_struct == owner)) { tidx2 = i; break; }
                    if (P->nfn == P->fn_cap) {
                        P->fn_cap = P->fn_cap ? P->fn_cap * 2 : 32;
                        P->fns = realloc(P->fns, (size_t)P->fn_cap * sizeof(CppFunction));
                    }
                    int fidx2 = P->nfn++;
                    CppFunction *fn2 = &P->fns[fidx2];
                    memset(fn2, 0, sizeof(*fn2));
                    fn2->core = -1;
                    fn2->extern_id = -1;
                    fn2->tpl_template = tidx2;
                    fn2->is_explicit_spec = true;
                    fn2->ntpl_args = tidx2 >= 0 ? P->templates[tidx2].nparams : nsargs;
                    for (int i = 0; i < nsargs && i < 8; i++) {
                        if (sisval[i]) {
                            int64_t vv = 0;
                            if (sexprs[i]) eval_const(sexprs[i], &vv);
                            fn2->tpl_vals[i] = vv;
                        } else {
                            fn2->tpl_args[i] = sargs[i];
                        }
                    }
                    snprintf(fn2->name, sizeof(fn2->name), "%s", sshort);
                    fn2->is_method = owner >= 0;
                    fn2->this_struct = owner;
                    fn2->ns_id = owner >= 0 ? P->structs[owner].ns_id
                                : cpp_ns_resolve(P, sqns, P->parse_cur_ns);
                    if (fn2->ns_id < 0) fn2->ns_id = P->parse_cur_ns;
                    {
                        cpp_ns_name(P, fn2->ns_id, sshort, fn2->ns, sizeof(fn2->ns));
                    }
                    fn2->ret = sret;
                    fn2->body = sbody;
                    fn2->defined = sdef;
                    fn2->variadic = svar;
                    int poff = 0;
                    if (owner >= 0) {
                        fn2->params[0].type = cpp_type_scalar(TY_VOID);
                        fn2->params[0].type.struct_id = owner;
                        fn2->params[0].type.ptr = 1;
                        snprintf(fn2->params[0].name, sizeof(fn2->params[0].name), "%s", "this");
                        poff = 1;
                    }
                    fn2->nparams = poff + snp;
                    for (int i = 0; i < snp; i++) fn2->params[poff + i] = sparams[i];
                    cpp_mangle_function(fn2, fn2->mangled, sizeof(fn2->mangled));
                    if (owner >= 0 && P->structs[owner].nmethods < 64) {
                        P->structs[owner].method_ids[P->structs[owner].nmethods++] = fidx2;
                        if (sshort[0] == '~') P->structs[owner].dtor_fn = fidx2;
                    }
                    handled_spec = true;
                    goto spec_done;
                }
                if (base_ok && cur()->kind == TOP_COLONCOLON) {
                    /* member variable template full specialization:
                     * Owner<args>::member<args> = init; */
                    advance();
                    if (cur()->kind != TOP_IDENT)
                        cpp_die(line, "expected member name in variable template specialization");
                    char mlast9[128];
                    cf_str_copy(mlast9, sizeof(mlast9), cur()->text);
                    advance();
                    CppType margs9[8];
                    int64_t mvals9[8] = {0};
                    uint8_t misval9[8];
                    CppExpr *mexprs9[8];
                    int nmargs9 = 0;
                    if (cur()->kind == TOP_LT)
                        parse_tpl_arg_list(margs9, mvals9, misval9, mexprs9, &nmargs9);
                    while (accept(TOP_STAR)) sret.ptr++;
                    if (accept(TOP_LAND)) { sret.is_ref = 1; sret.ref_kind = 2; }
                    else if (accept(TOP_AMP)) { sret.is_ref = 1; sret.ref_kind = 1; }
                    CppExpr *sinit9 = NULL;
                    if (accept(TOP_ASSIGN)) sinit9 = parse_assign_expr();
                    else if (cur()->kind == TOP_LBRACE) sinit9 = parse_primary();
                    expect(TOP_SEMI, "';' after variable template specialization");
                    int ownsid9 = resolve_nested_struct(sq2);
                    if (ownsid9 < 0) ownsid9 = struct_find_qname(sq2);
                    int tidx9 = -1;
                    if (ownsid9 >= 0)
                        for (int i = 0; i < P->ntemplate; i++)
                            if (P->templates[i].is_variable &&
                                P->templates[i].var_owner == ownsid9 &&
                                !strcmp(P->templates[i].name, mlast9)) { tidx9 = i; break; }
                    if (tidx9 < 0)
                        cpp_die(line, "specialization of unknown member variable template '%s'", mlast9);
                    CppTemplate *prim9 = &P->templates[tidx9];
                    CppGlobal *g9 = global_register();
                    snprintf(g9->name, sizeof(g9->name), "%s", mlast9);
                    g9->ns_id = prim9->ns_id;
                    cpp_ns_path(P, prim9->ns_id, g9->ns, sizeof(g9->ns), false);
                    g9->type = sret;
                    g9->init = sinit9;
                    g9->is_static = true;
                    g9->struct_id = ownsid9;
                    g9->var_tmpl = tidx9;
                    g9->var_owner = ownsid9;
                    g9->var_nargs = nsargs + nmargs9;
                    for (int ai = 0; ai < nsargs && ai < 8; ai++) {
                        if (sisval[ai]) {
                            int64_t vv9 = 0;
                            if (sexprs[ai]) eval_const(sexprs[ai], &vv9);
                            g9->var_vals[ai] = vv9;
                        } else g9->var_args[ai] = sargs[ai];
                    }
                    for (int ai = 0; ai < nmargs9 && nsargs + ai < 8; ai++) {
                        if (misval9[ai]) {
                            int64_t vv9 = 0;
                            if (mexprs9[ai]) eval_const(mexprs9[ai], &vv9);
                            g9->var_vals[nsargs + ai] = vv9;
                        } else g9->var_args[nsargs + ai] = margs9[ai];
                    }
                    g9->nctor_args = -1;
                    handled_spec = true;
                    goto spec_done;
                }
                if (!base_ok || cur()->kind == TOP_LPAREN) {
                    tok_seek(save_spec);
                    cpp_die(line, "explicit template specializations are not supported yet");
                }
                while (accept(TOP_STAR)) sret.ptr++;
                if (accept(TOP_LAND)) { sret.is_ref = 1; sret.ref_kind = 2; }
                else if (accept(TOP_AMP)) { sret.is_ref = 1; sret.ref_kind = 1; }
                CppExpr *sinit = NULL;
                if (accept(TOP_ASSIGN)) sinit = parse_assign_expr();
                else if (cur()->kind == TOP_LBRACE) sinit = parse_primary();
                expect(TOP_SEMI, "';' after variable template specialization");
                const char *slast = sq2;
                for (const char *q2 = sq2; *q2; q2++)
                    if (q2[0] == ':' && q2[1] == ':') slast = q2 + 2;
                int tidx2 = -1;
                {
                    /* match by owner/namespace, not just leaf name */
                    char ownq[256] = "";
                    if (slast != sq2) {
                        size_t opl = (size_t)(slast - sq2) - 2;
                        if (opl < sizeof(ownq)) { memcpy(ownq, sq2, opl); ownq[opl] = '\0'; }
                    }
                    int ownsid = ownq[0] ? resolve_nested_struct(ownq) : -1;
                    if (ownsid < 0 && ownq[0]) ownsid = struct_find_qname(ownq);
                    for (int i = 0; i < P->ntemplate; i++) {
                        CppTemplate *et2 = &P->templates[i];
                        if (!et2->is_variable || strcmp(et2->name, slast)) continue;
                        if (ownsid >= 0 ? et2->var_owner == ownsid
                                      : et2->var_owner < 0 &&
                                        et2->ns_id == P->parse_cur_ns) { tidx2 = i; break; }
                    }
                    if (tidx2 < 0)
                        for (int i = 0; i < P->ntemplate; i++)
                            if (P->templates[i].is_variable &&
                                !strcmp(P->templates[i].name, slast)) { tidx2 = i; break; }
                }
                if (tidx2 < 0)
                    cpp_die(line, "specialization of unknown variable template '%s'", slast);
                CppTemplate *prim2 = &P->templates[tidx2];
                /* repeated declarations of the same specialization share
                 * one global; a later definition supplies the initializer */
                for (int gi2 = 0; gi2 < P->nglobal; gi2++) {
                    CppGlobal *og = &P->globals[gi2];
                    if (og->var_tmpl != tidx2 || og->var_owner != prim2->var_owner ||
                        og->var_nargs != prim2->nparams) continue;
                    bool same2 = true;
                    for (int j2 = 0; j2 < nsargs && j2 < 8; j2++) {
                        if (sisval[j2]) {
                            int64_t vv2 = 0;
                            if (sexprs[j2]) eval_const(sexprs[j2], &vv2);
                            if (og->var_vals[j2] != vv2) same2 = false;
                        } else {
                            char ka2[256], kb2[256];
                            elem_key(&og->var_args[j2], ka2, sizeof(ka2));
                            elem_key(&sargs[j2], kb2, sizeof(kb2));
                            if (strcmp(ka2, kb2)) same2 = false;
                        }
                    }
                    if (same2) {
                        if (sinit) og->init = sinit;
                        handled_spec = true;
                        goto spec_done;
                    }
                }
                CppGlobal *g = global_register();
                cf_str_copy(g->name, sizeof(g->name), slast);
                g->ns_id = prim2->ns_id;
                cpp_ns_path(P, prim2->ns_id, g->ns, sizeof(g->ns), false);
                g->type = sret;
                g->init = sinit;
                g->is_static = true;
                g->struct_id = prim2->var_owner;
                g->nctor_args = -1;
                g->var_tmpl = tidx2;
                g->var_owner = prim2->var_owner;
                g->var_nargs = prim2->nparams;
                for (int i = 0; i < nsargs && i < 8; i++) {
                    if (sisval[i]) {
                        int64_t vv = 0;
                        if (sexprs[i]) eval_const(sexprs[i], &vv);
                        g->var_vals[i] = vv;
                    } else {
                        g->var_args[i] = sargs[i];
                    }
                }
                handled_spec = true;
                goto spec_done;
            }
            bool class_kw = is_ident("class") || is_ident("struct") || is_ident("union");
            if (class_kw) {
                /* `template<...> struct Ret name(...)` is a function
                 * template with an elaborated return type, not a class */
                int savep = tok_pos;
                advance();
                if (cur()->kind == TOP_IDENT) advance();
                if (cur()->kind == TOP_LT) skip_template_args();
                int nk = cur()->kind;
                tok_seek(savep);
                if (nk != TOP_LBRACE && nk != TOP_COLON && nk != TOP_SEMI)
                    class_kw = false;
            }
            if (class_kw) {
                SpecFlags fl;
                memset(&fl, 0, sizeof(fl));
                bool def2 = false;
                int saved_defp = tpl_defining_proto;
                CppType ct = parse_decl_type(&fl, &def2);
                tpl_defining_proto = saved_defp;
                if (accept(TOP_SEMI)) {
                    /* definition consumed */
                } else {
                    cpp_die(line, "declarators after a template class definition are not supported yet");
                }
                if (ct.struct_id < 0)
                    cpp_die(line, "expected class template definition");
                P->structs[ct.struct_id].is_tpl_prototype = true;
                tmpl.is_class = true;
                tmpl.proto_struct = ct.struct_id;
                cf_str_copy(tmpl.name, sizeof(tmpl.name), P->structs[ct.struct_id].name);
                tmpl.ns_id = P->structs[ct.struct_id].ns_id;
            } else {
                SpecFlags fl;
                memset(&fl, 0, sizeof(fl));
                bool def2 = false;
                CppType ret = parse_decl_type(&fl, &def2);
                /* out-of-line member of a class template:
                 * `Ret Class<Args>::name(params) { ... }` -- register on
                 * the class prototype so instantiation clones it */
                {
                    int off = 0;
                    while (tok_at(off)->kind == TOP_COLONCOLON) off++;
                    if (tok_at(off)->kind == TOP_IDENT &&
                        tok_at(off + 1)->kind == TOP_LT) {
                        int depth = 0, gi = -1;
                        for (int k = off + 1; k < off + 40; k++) {
                            int tk = tok_at(k)->kind;
                            if (tk == TOP_EOF) break;
                            if (tk == TOP_LT) depth++;
                            else if (tk == TOP_GT) { if (--depth == 0) { gi = k; break; } }
                            else if (tk == TOP_RSHIFT) { depth -= 2; if (depth <= 0) { gi = k; break; } }
                        }
                        int mi2 = gi >= 0 ? gi + 1 : -1;
                        bool isdtor2 = false;
                        if (mi2 >= 0 && tok_at(mi2)->kind == TOP_COLONCOLON) {
                            mi2++;
                            if (tok_at(mi2)->kind == TOP_TILDE) { isdtor2 = true; mi2++; }
                        } else mi2 = -1;
                        if (mi2 >= 0 && tok_at(mi2)->kind == TOP_IDENT &&
                            tok_at(mi2 + 1)->kind == TOP_LPAREN) {
                            char cname[128], mname2[256];
                            cf_str_copy(cname, sizeof(cname), tok_at(off)->text);
                            snprintf(mname2, sizeof(mname2), "%s", tok_at(mi2)->text);
                            if (!strcmp(mname2, "operator"))
                                append_operator_name(mname2, sizeof(mname2));
                            while (accept(TOP_STAR)) ret.ptr++;
                            if (accept(TOP_LAND)) { ret.is_ref = 1; ret.ref_kind = 2; }
                            else if (accept(TOP_AMP)) { ret.is_ref = 1; ret.ref_kind = 1; }
                            /* consume Class<...> :: [~]name */
                            for (int k = 0; k <= gi; k++) advance();
                            expect(TOP_COLONCOLON, "'::' in member declarator");
                            if (isdtor2) expect(TOP_TILDE, "'~' in destructor declarator");
                            advance(); /* member name */
                            int ctidx = cpp_find_class_template(cname);
                            if (ctidx < 0)
                                cpp_die(line, "out-of-line member of unknown class template '%s'", cname);
                            int proto_idx = P->templates[ctidx].proto_struct;
                            CppParam params2[CPP_MAX_PARAMS];
                            int np2 = 0;
                            bool var2 = false;
                            parse_params(params2, &np2, &var2);
                            accept_ident("const");
                            accept_ident("volatile");
                            accept_ident("noexcept");
                            if (cur()->kind == TOP_LPAREN) skip_balanced(TOP_LPAREN, TOP_RPAREN);
                            skip_throw_spec();
                            CppStmt *body2 = NULL;
                            bool defd2 = false, deflt2 = false;
                            if (accept(TOP_ASSIGN)) {
                                const char *w2 = cur()->text;
                                deflt2 = is_ident("default");
                                (void)w2;
                                advance();
                                expect(TOP_SEMI, "';' after member declaration");
                                defd2 = deflt2;
                            } else if (cur()->kind == TOP_SEMI) {
                                advance();
                            } else if (cur()->kind == TOP_LBRACE) {
                                body2 = parse_stmt();
                                defd2 = true;
                            } else cpp_die(line, "expected member function body or ';'");
                            {
                                CppStruct *proto = &P->structs[proto_idx];
                                bool is_ctor2 = !isdtor2 && !strcmp(mname2, proto->name);
                                /* merge into an in-class declaration if present */
                                CppFunction *existing = NULL;
                                for (int mi3 = 0; mi3 < proto->nmethods; mi3++) {
                                    CppFunction *efn = &P->fns[proto->method_ids[mi3]];
                                    const char *want = isdtor2 ? "~" : mname2;
                                    bool nmatch = isdtor2
                                        ? (efn->name[0] == '~')
                                        : !strcmp(efn->name, want);
                                    if (nmatch && efn->nparams - 1 == np2 && !efn->defined) {
                                        existing = efn;
                                        break;
                                    }
                                }
                                if (existing) {
                                    existing->body = body2;
                                    existing->defined = defd2;
                                    existing->defaulted = deflt2;
                                    existing->variadic = var2;
                                    if (!isdtor2 && !is_ctor2) existing->ret = ret;
                                    for (int pi3 = 0; pi3 < np2; pi3++)
                                        existing->params[pi3 + 1] = params2[pi3];
                                    cpp_mangle_function(existing, existing->mangled,
                                                        sizeof(existing->mangled));
                                    goto member_done;
                                }
                                if (isdtor2) {
                                    char dn[256];
                                    cf_str_concat(dn, sizeof(dn), "~", proto->name);
                                    register_member_function(proto, cpp_type_scalar(TY_VOID), dn, false,
                                                             params2, np2, var2, body2, defd2, deflt2,
                                                             NULL, 0, CPP_ACC_PUBLIC, fl.is_virtual,
                                                             fl.is_static, line);
                                } else {
                                    register_member_function(proto, ret, is_ctor2 ? proto->name : mname2,
                                                             is_ctor2, params2, np2, var2, body2, defd2,
                                                             deflt2, NULL, 0, CPP_ACC_PUBLIC,
                                                             fl.is_virtual, fl.is_static, line);
                                }
                            }
                        member_done:
                            tpl_active_count = saved_tpl_count;
                            memcpy(tpl_active_names, saved_tpl_names, sizeof(saved_tpl_names));
                            memcpy(tpl_active_is_value, saved_tpl_is_value, sizeof(saved_tpl_is_value));
                            continue;
                        }
                    }
                }
                Declarator d;
                parse_declarator(&d, true);
                if (!d.is_function) {
                    /* variable template: Type name (= expr | {expr} | ; */
                    char qns2[128], shortname2[128];
                    split_qualified(d.name, qns2, sizeof(qns2), shortname2, sizeof(shortname2));
                    CppExpr *vinit = NULL;
                    if (accept(TOP_ASSIGN)) vinit = parse_assign_expr();
                    else if (cur()->kind == TOP_LBRACE) vinit = parse_primary();
                    expect(TOP_SEMI, "';' after variable template");
                    int owner = -1;
                    if (qns2[0]) {
                        int osid = resolve_nested_struct(qns2);
                        if (osid < 0) osid = struct_find_qname(qns2);
                        if (osid >= 0) owner = osid;
                    }
                    if (d.tpl_pat_n > 0) {
                        /* partial specialization: Type name<patterns> = init */
                        int pti = -1;
                        for (int ti2 = 0; ti2 < P->ntemplate; ti2++) {
                            CppTemplate *et = &P->templates[ti2];
                            if (!et->is_variable || strcmp(et->name, shortname2)) continue;
                            if (owner >= 0 ? et->var_owner == owner
                                         : et->var_owner < 0 &&
                                           et->ns_id == P->parse_cur_ns) { pti = ti2; break; }
                        }
                        if (pti < 0)
                            cpp_die(line, "partial specialization of unknown variable template '%s'", shortname2);
                        CppTemplate *prim = &P->templates[pti];
                        if (prim->var_nspecs >= 32)
                            cpp_die(line, "too many variable template partial specializations");
                        int si9 = prim->var_nspecs++;
                        prim->spec_npatterns[si9] = d.tpl_pat_n;
                        prim->spec_nparams[si9] = tmpl.nparams;
                        for (int ai = 0; ai < d.tpl_pat_n && ai < 4; ai++) {
                            prim->spec_patterns[si9][ai] = d.tpl_pat_args[ai];
                            prim->var_spec_pat_isval[si9][ai] = d.tpl_pat_isval[ai];
                            prim->var_spec_pat_exprs[si9][ai] = d.tpl_pat_exprs[ai];
                        }
                        for (int pi9 = 0; pi9 < tmpl.nparams && pi9 < 4; pi9++) {
                            prim->spec_is_value[si9][pi9] = tmpl.param_is_value[pi9] != 0;
                            prim->var_spec_defaults[si9][pi9] = tmpl.param_defaults[pi9];
                            prim->var_spec_hasdef[si9][pi9] = tmpl.has_param_default[pi9];
                            snprintf(prim->spec_param_names[si9][pi9],
                                     sizeof(prim->spec_param_names[0][0]), "%s",
                                     tmpl.param_names[pi9]);
                        }
                        CppGlobal *sg2 = global_register();
                        int sgi2 = (int)(sg2 - P->globals);
                        snprintf(sg2->name, sizeof(sg2->name), "%s", shortname2);
                        int sgns = owner >= 0 ? P->structs[owner].ns_id : P->parse_cur_ns;
                        sg2->ns_id = sgns;
                        cpp_ns_path(P, sgns, sg2->ns, sizeof(sg2->ns), false);
                        sg2->type = ret;
                        if (!d.fn_sig) sg2->type.ptr += d.type.ptr;
                        else {
                            sg2->type.fn_sig = d.fn_sig;
                            sg2->type.base = TY_VOID;
                            sg2->type.struct_id = -1;
                            sg2->type.ptr = d.type.ptr;
                            apply_fn_sig_ret(d.fn_sig, ret, d.fn_ret_ptr, d.fn_ret_ref);
                        }
                        sg2->type.is_ref = d.type.is_ref;
                        sg2->type.ref_kind = d.type.ref_kind;
                        sg2->init = vinit;
                        sg2->is_static = true;
                        sg2->struct_id = owner;
                        sg2->var_tmpl = pti;
                        sg2->var_owner = owner;
                        sg2->var_nargs = -1;
                        prim->spec_protos[si9] = sgi2;
                        handled_spec = true;
                        goto spec_done;
                    }
                    if (chained_prefix && chained_class_params == 0 &&
                        d.own_n > 0 && d.tpl_pat_n == 0 && owner >= 0) {
                        /* class-spec partial specialization of a member
                         * variable template: template <> template <T>
                         * R X<double>::data = init; */
                        int pti = -1;
                        for (int ti2 = 0; ti2 < P->ntemplate; ti2++) {
                            CppTemplate *et = &P->templates[ti2];
                            if (et->is_variable && et->var_owner == owner &&
                                !strcmp(et->name, shortname2)) { pti = ti2; break; }
                        }
                        if (pti >= 0) {
                            CppTemplate *prim = &P->templates[pti];
                            if (prim->var_nspecs >= 32)
                                cpp_die(line, "too many variable template partial specializations");
                            int si9 = prim->var_nspecs++;
                            prim->spec_npatterns[si9] = 0;
                            prim->spec_nparams[si9] = tmpl.nparams;
                            prim->var_spec_class_nargs[si9] = d.own_n;
                            for (int ai = 0; ai < d.own_n && ai < 4; ai++) {
                                prim->var_spec_class_args[si9][ai] = d.own_args[ai];
                                prim->var_spec_class_vals[si9][ai] = d.own_vals[ai];
                                prim->var_spec_class_isval[si9][ai] = d.own_isval[ai];
                            }
                            for (int pi9 = 0; pi9 < tmpl.nparams && pi9 < 4; pi9++) {
                                prim->spec_is_value[si9][pi9] = tmpl.param_is_value[pi9] != 0;
                                prim->var_spec_defaults[si9][pi9] = tmpl.param_defaults[pi9];
                                prim->var_spec_hasdef[si9][pi9] = tmpl.has_param_default[pi9];
                                snprintf(prim->spec_param_names[si9][pi9],
                                         sizeof(prim->spec_param_names[0][0]), "%s",
                                         tmpl.param_names[pi9]);
                            }
                            CppGlobal *sg2 = global_register();
                            int sgi2 = (int)(sg2 - P->globals);
                            snprintf(sg2->name, sizeof(sg2->name), "%s", shortname2);
                            sg2->ns_id = P->structs[owner].ns_id;
                            cpp_ns_path(P, sg2->ns_id, sg2->ns, sizeof(sg2->ns), false);
                            sg2->type = ret;
                            /* member params are chained-local here; the
                             * primary template numbers them after the
                             * class parameters */
                            if (sg2->type.template_param >= 0)
                                sg2->type.template_param += prim->member_param_base;
                            if (!d.fn_sig) sg2->type.ptr += d.type.ptr;
                            sg2->type.is_ref = d.type.is_ref;
                            sg2->type.ref_kind = d.type.ref_kind;
                            sg2->init = vinit;
                            sg2->is_static = true;
                            sg2->struct_id = owner;
                            sg2->var_tmpl = pti;
                            sg2->var_owner = owner;
                            sg2->var_nargs = -1;
                            prim->spec_protos[si9] = sgi2;
                            handled_spec = true;
                            goto spec_done;
                        }
                    }
                    if (owner >= 0) {
                        /* out-of-line definition of an in-class member
                         * variable template: merge into its prototype */
                        for (int ti2 = 0; ti2 < P->ntemplate; ti2++) {
                            CppTemplate *et = &P->templates[ti2];
                            if (et->is_variable && et->var_owner == owner &&
                                !strcmp(et->name, shortname2)) {
                                CppGlobal *eg = &P->globals[et->proto_global];
                                if (vinit) eg->init = vinit;
                                eg->type = ret;
                                if (!d.fn_sig) eg->type.ptr += d.type.ptr;
                                else {
                                    eg->type.fn_sig = d.fn_sig;
                                    eg->type.base = TY_VOID;
                                    eg->type.struct_id = -1;
                                    eg->type.ptr = d.type.ptr;
                                    apply_fn_sig_ret(d.fn_sig, ret, d.fn_ret_ptr, d.fn_ret_ref);
                                }
                                eg->type.is_ref = d.type.is_ref;
                                eg->type.ref_kind = d.type.ref_kind;
                                handled_spec = true;
                                goto spec_done;
                            }
                        }
                    }
                    CppGlobal *g = global_register();
                    int gi = (int)(g - P->globals);
                    snprintf(g->name, sizeof(g->name), "%s", shortname2);
                    int gns = owner >= 0 ? P->structs[owner].ns_id
                                : qns2[0] ? cpp_ns_resolve(P, qns2, P->parse_cur_ns)
                                          : P->parse_cur_ns;
                    if (gns < 0) gns = P->parse_cur_ns;
                    g->ns_id = gns;
                    cpp_ns_path(P, gns, g->ns, sizeof(g->ns), false);
                    g->type = ret;
                    if (!d.fn_sig) g->type.ptr += d.type.ptr;
                    else {
                        g->type.fn_sig = d.fn_sig;
                        g->type.base = TY_VOID;
                        g->type.struct_id = -1;
                        g->type.ptr = d.type.ptr;
                        apply_fn_sig_ret(d.fn_sig, ret, d.fn_ret_ptr, d.fn_ret_ref);
                    }
                    g->type.is_ref = d.type.is_ref;
                    g->type.ref_kind = d.type.ref_kind;
                    g->init = vinit;
                    g->is_static = true;
                    g->struct_id = owner;
                    g->var_tmpl = P->ntemplate;
                    g->var_owner = owner;
                    g->var_nargs = -1; /* prototype: clones get the real count */
                    tmpl.is_class = false;
                    tmpl.is_variable = true;
                    tmpl.proto_global = gi;
                    tmpl.var_owner = owner;
                    snprintf(tmpl.name, sizeof(tmpl.name), "%s", shortname2);
                    tmpl.ns_id = gns;
                    goto spec_done;
                }
                if (strchr(d.name, '<') && strncmp(d.name, "operator", 8))
                    cpp_die(line, "explicit template specializations are not supported yet");
                char qns[128], shortname[128];
                split_qualified(d.name, qns, sizeof(qns), shortname, sizeof(shortname));
                int mem_sid = qns[0] ? struct_find_qname(qns) : -1;
                CppStmt *body = NULL;
                bool has_body = false;
                if (accept(TOP_ASSIGN)) {
                    advance();
                    expect(TOP_SEMI, "';' after template function declaration");
                } else if (cur()->kind == TOP_SEMI) {
                    advance();
                } else if (cur()->kind == TOP_LBRACE) {
                    body = parse_stmt();
                    has_body = true;
                } else {
                    cpp_die(line, "expected template function body or ';'");
                }
                CppFunction *pf = &tmpl.proto_fn;
                memset(pf, 0, sizeof(*pf));
                pf->core = -1;
                pf->extern_id = -1;
                pf->this_struct = -1;
                pf->is_tpl_prototype = true;
                snprintf(pf->name, sizeof(pf->name), "%s", shortname);
                if (qns[0]) snprintf(pf->ns, sizeof(pf->ns), "%s", qns);
                else snprintf(pf->ns, sizeof(pf->ns), "%s", cur_ns);
                pf->ns_id = qns[0] ? cpp_ns_resolve(P, qns, P->parse_cur_ns) : P->parse_cur_ns;
                if (pf->ns_id < 0) pf->ns_id = P->parse_cur_ns;
                pf->ret = ret;
                pf->is_noexcept = d.is_noexcept;
                pf->ret.ptr += d.type.ptr;
                pf->ret.is_ref = d.type.is_ref;
                pf->ret.ref_kind = d.type.ref_kind;
                pf->nparams = d.nparams;
                pf->variadic = d.variadic;
                for (int i = 0; i < d.nparams; i++) pf->params[i] = d.params[i];
                pf->body = body;
                pf->defined = has_body;
                tmpl.is_class = false;
                snprintf(tmpl.name, sizeof(tmpl.name), "%s", shortname);
                tmpl.ns_id = pf->ns_id;
                if (mem_sid >= 0) {
                    /* out-of-line member function template definition */
                    pf->is_method = true;
                    pf->this_struct = mem_sid;
                    pf->ns_id = P->structs[mem_sid].ns_id;
                    /* insert implicit this at params[0] */
                    for (int i = pf->nparams; i > 0; i--) pf->params[i] = pf->params[i - 1];
                    pf->params[0].type = cpp_type_scalar(TY_VOID);
                    pf->params[0].type.struct_id = mem_sid;
                    pf->params[0].type.ptr = 1;
                    snprintf(pf->params[0].name, sizeof(pf->params[0].name), "%s", "this");
                    pf->nparams++;
                    bool merged = false;
                    for (int ti3 = 0; ti3 < P->ntemplate; ti3++) {
                        CppTemplate *et = &P->templates[ti3];
                        if (et->member_of == mem_sid && !et->is_class &&
                            !strcmp(et->name, shortname)) {
                            et->proto_fn = *pf;
                            merged = true;
                            break;
                        }
                    }
                    if (merged) {
                        handled_spec = true;
                    } else {
                        tmpl.member_of = mem_sid;
                        tmpl.member_param_base = 0;
                    }
                }
            }
        spec_done:
            tpl_active_count = saved_tpl_count;
            memcpy(tpl_active_names, saved_tpl_names, sizeof(saved_tpl_names));
            memcpy(tpl_active_is_value, saved_tpl_is_value, sizeof(saved_tpl_is_value));
            if (!handled_spec) {
                /* a definition after a forward declaration of the same
                 * class template merges into the existing entry (same
                 * prototype struct) instead of shadowing it */
                int merged9 = 0;
                if (tmpl.is_class && tmpl.proto_struct >= 0) {
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++) {
                        CppTemplate *et9 = &P->templates[ti9];
                        if (!et9->is_class || et9->proto_struct != tmpl.proto_struct ||
                            strcmp(et9->name, tmpl.name) || et9->ns_id != tmpl.ns_id)
                            continue;
                        if (et9->nspecs > 0 && tmpl.nspecs == 0) {
                            CppTemplate saved9 = *et9;
                            *et9 = tmpl;
                            et9->nspecs = saved9.nspecs;
                            memcpy(et9->spec_protos, saved9.spec_protos, sizeof(et9->spec_protos));
                            memcpy(et9->spec_patterns, saved9.spec_patterns, sizeof(et9->spec_patterns));
                            memcpy(et9->spec_npatterns, saved9.spec_npatterns, sizeof(et9->spec_npatterns));
                            memcpy(et9->spec_nparams, saved9.spec_nparams, sizeof(et9->spec_nparams));
                            memcpy(et9->spec_is_value, saved9.spec_is_value, sizeof(et9->spec_is_value));
                            memcpy(et9->spec_param_names, saved9.spec_param_names, sizeof(et9->spec_param_names));
                        } else {
                            *et9 = tmpl;
                        }
                        merged9 = 1;
                        break;
                    }
                }
                if (!merged9 && !tmpl.is_class) {
                    /* forward declaration followed by definition (or a
                     * repeat declaration): merge into the existing entry
                     * so instantiation sees the body */
                    for (int ti9 = 0; ti9 < P->ntemplate; ti9++) {
                        CppTemplate *et9 = &P->templates[ti9];
                        if (et9->is_class || strcmp(et9->name, tmpl.name) ||
                            et9->ns_id != tmpl.ns_id ||
                            et9->member_of != tmpl.member_of ||
                            et9->nparams != tmpl.nparams)
                            continue;
                        bool same9 = true;
                        for (int pi9 = 0; pi9 < tmpl.nparams; pi9++) {
                            if (et9->param_is_value[pi9] != tmpl.param_is_value[pi9] ||
                                et9->param_is_pack[pi9] != tmpl.param_is_pack[pi9] ||
                                et9->param_is_tpl[pi9] != tmpl.param_is_tpl[pi9]) { same9 = false; break; }
                        }
                        if (et9->proto_fn.nparams != tmpl.proto_fn.nparams) same9 = false;
                        if (same9 && et9->proto_fn.nparams == tmpl.proto_fn.nparams) {
                            for (int pi9 = 0; pi9 < tmpl.proto_fn.nparams; pi9++) {
                                CppType *aa9 = &et9->proto_fn.params[pi9].type;
                                CppType *bb9 = &tmpl.proto_fn.params[pi9].type;
                                if (aa9->base != bb9->base || aa9->ptr != bb9->ptr ||
                                    aa9->struct_id != bb9->struct_id ||
                                    aa9->template_param != bb9->template_param ||
                                    aa9->ndims != bb9->ndims ||
                                    aa9->is_ref != bb9->is_ref ||
                                    aa9->fn_sig != bb9->fn_sig) { same9 = false; break; }
                            }
                        }
                        if (!same9) continue;
                        if (tmpl.proto_fn.body) *et9 = tmpl;
                        merged9 = 1;
                        break;
                    }
                }
                if (!merged9) {
                    if (P->ntemplate == P->template_cap) {
                        P->template_cap = P->template_cap ? P->template_cap * 2 : 16;
                        P->templates = realloc(P->templates, (size_t)P->template_cap * sizeof(CppTemplate));
                    }
                    P->templates[P->ntemplate++] = tmpl;
                }
            }
            continue;
        }
        if (is_ident("namespace") || (is_ident("inline") && peek_is_namespace())) {
            bool is_inline = accept_ident("inline");
            advance(); /* namespace */
            while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
                skip_attribute_spec();
            int saved_ns = P->parse_cur_ns;
            if (cur()->kind == TOP_LBRACE) {
                /* anonymous namespace */
                char aname[64];
                snprintf(aname, sizeof(aname), "_GLOBAL__N_%d", ++P->anon_counter);
                int anon = cpp_ns_create(P, saved_ns, aname, false, true);
                set_cur_ns(anon);
                advance();
                parse_tu_items(true);
                expect(TOP_RBRACE, "'}' after anonymous namespace");
                set_cur_ns(saved_ns);
                continue;
            }
            if (cur()->kind != TOP_IDENT) cpp_die(line, "expected namespace name");
            char segs[16][128];
            int nseg = 0;
            while (cur()->kind == TOP_IDENT && nseg < 16) {
                cf_str_copy(segs[nseg++], sizeof(segs[0]), cur()->text);
                advance();
                if (cur()->kind == TOP_COLONCOLON) { advance(); continue; }
                break;
            }
            if (accept(TOP_ASSIGN)) {
                /* namespace alias: namespace X = a::b; */
                if (nseg != 1) cpp_die(line, "namespace alias must have a single name");
                char target[256] = "";
                bool abs_target = accept(TOP_COLONCOLON);
                if (abs_target) strncat(target, "::", sizeof(target) - strlen(target) - 1);
                while (cur()->kind == TOP_IDENT) {
                    append_name(target, sizeof(target), cur()->text);
                    advance();
                    if (!accept(TOP_COLONCOLON)) break;
                }
                int node = ns_find_or_create(P, saved_ns, segs[0]);
                P->namespaces[node].alias_target = ns_ensure_path(P, target, saved_ns);
                expect(TOP_SEMI, "';' after namespace alias");
                continue;
            }
            while (cur()->kind == TOP_LBRACK && tok_at(1)->kind == TOP_LBRACK)
                skip_attribute_spec();
            expect(TOP_LBRACE, "'{' after namespace name");
            int inner = saved_ns;
            for (int i = 0; i < nseg; i++) {
                inner = ns_find_or_create(P, inner, segs[i]);
                if (i == nseg - 1 && is_inline) P->namespaces[inner].is_inline = true;
                if (P->namespaces[inner].alias_target >= 0)
                    cpp_die(line, "namespace alias '%s' cannot be reopened", segs[i]);
            }
            set_cur_ns(inner);
            parse_tu_items(true);
            expect(TOP_RBRACE, "'}' after namespace");
            set_cur_ns(saved_ns);
            continue;
        }
        if (is_ident("using")) {
            advance();
            if (accept_ident("namespace")) {
                char qname[256] = "";
                if (accept(TOP_COLONCOLON)) strncat(qname, "::", sizeof(qname) - strlen(qname) - 1);
                while (cur()->kind == TOP_IDENT) {
                    append_name(qname, sizeof(qname), cur()->text);
                    advance();
                    if (!accept(TOP_COLONCOLON)) break;
                }
                using_record(P->parse_cur_ns, qname, true);
                expect(TOP_SEMI, "';' after using directive");
                continue;
            }
            /* using X = Type;  or  using ns::name; */
            if (cur()->kind == TOP_IDENT && tok_at(1)->kind == TOP_ASSIGN) {
                char tname[128];
                cf_str_copy(tname, sizeof(tname), cur()->text);
                advance();
                advance(); /* '=' */
                bool ok = false;
                CppType t = parse_type_name(&ok);
                /* abstract declarator stars in using-alias */
                while (accept(TOP_STAR)) t.ptr++;
                if (!ok) cpp_die(line, "expected type in using alias");
                typedef_add(tname, t);
                expect(TOP_SEMI, "';' after using alias");
                continue;
            }
            for (;;) {
                char qname[256] = "";
                if (accept(TOP_COLONCOLON)) strncat(qname, "::", sizeof(qname) - strlen(qname) - 1);
                while (cur()->kind == TOP_IDENT) {
                    append_name(qname, sizeof(qname), cur()->text);
                    advance();
                    if (!accept(TOP_COLONCOLON)) break;
                }
                const char *qq = qname;
                if (qq[0] == ':' && qq[1] == ':') qq += 2;
                const char *last = qq;
                for (const char *q = qq; *q; q++)
                    if (q[0] == ':' && q[1] == ':') last = q + 2;
                CppTypedef *td = typedef_find_qname(qq);
                if (td) {
                    typedef_add(last, td->type);
                } else {
                    int sid = struct_find_qname(qq);
                    if (sid >= 0) {
                        CppType tt = cpp_type_scalar(TY_VOID);
                        tt.struct_id = sid;
                        typedef_add(last, tt);
                    } else {
                        using_record(P->parse_cur_ns, qname, false);
                    }
                }
                if (!accept(TOP_COMMA)) break;
            }
            expect(TOP_SEMI, "';' after using declaration");
            continue;
        }
        if (is_ident("static_assert") || is_ident("_Static_assert")) {
            advance();
            char smsg[128];
            CppExpr *scond = parse_static_assert_tail(line, smsg, sizeof(smsg));
            check_static_assert_now(scond, smsg, line);
            continue;
        }
        if (is_ident("extern") && tok_at(1)->kind == TOP_STR) {
            advance();
            advance(); /* string literal */
            bool saved_c = cur_extern_c;
            cur_extern_c = true;
            if (accept(TOP_LBRACE)) {
                parse_tu_items(true);
                expect(TOP_RBRACE, "'}' after extern block");
            } else {
                parse_general_decl();
            }
            cur_extern_c = saved_c;
            continue;
        }
        if (is_ident("export")) { advance(); continue; }
        if (is_ident("friend")) cpp_die(line, "'friend' is not supported yet");
        parse_general_decl();
    }
}

void cpp_parse_tu(const char *path, CppTU *tu) {
    (void)path;
    memset(tu, 0, sizeof(*tu));
    P = tu;
    /* Preallocate generous TU array capacities: parser/lowerer code
     * holds pointers into these arrays across calls that may append
     * (realloc would dangle them). One upfront allocation per array
     * keeps every pointer stable for any realistic TU. */
    tu->struct_cap = 16384;
    tu->structs = calloc((size_t)tu->struct_cap, sizeof(CppStruct));
    tu->fn_cap = 8192;
    tu->fns = calloc((size_t)tu->fn_cap, sizeof(CppFunction));
    tu->template_cap = 2048;
    tu->templates = calloc((size_t)tu->template_cap, sizeof(CppTemplate));
    tu->global_cap = 4096;
    tu->globals = calloc((size_t)tu->global_cap, sizeof(CppGlobal));
    tok_pos = 0;
    tok_count = 0;
    cur_ns[0] = '\0';
    cur_extern_c = false;
    tu->nnamespace = 0;
    cpp_ns_create(tu, -1, "", false, false); /* node 0 = global */
    tu->parse_cur_ns = 0;
    /* common typedefs */
    typedef_add("size_t", cpp_type_scalar(TY_U64));
    const_add(P, "ios_base::goodbit", 0);
    const_add(P, "ios_base::badbit", 1);
    const_add(P, "ios_base::eofbit", 2);
    const_add(P, "ios_base::failbit", 4);
    const_add(P, "std::ios_base::goodbit", 0);
    const_add(P, "std::ios_base::badbit", 1);
    const_add(P, "std::ios_base::eofbit", 2);
    const_add(P, "std::ios_base::failbit", 4);
    const_add(P, "ios_base::in", 1);
    const_add(P, "ios_base::out", 2);
    const_add(P, "ios_base::ate", 4);
    const_add(P, "ios_base::app", 8);
    const_add(P, "ios_base::trunc", 16);
    const_add(P, "ios_base::beg", 0);
    const_add(P, "ios_base::cur", 1);
    const_add(P, "ios_base::end", 2);
    const_add(P, "std::ios_base::in", 1);
    const_add(P, "std::ios_base::out", 2);
    const_add(P, "std::ios_base::ate", 4);
    const_add(P, "std::ios_base::app", 8);
    const_add(P, "std::ios_base::trunc", 16);
    const_add(P, "std::ios_base::beg", 0);
    const_add(P, "std::ios_base::cur", 1);
    const_add(P, "std::ios_base::end", 2);
    const_add(P, "ios::goodbit", 0);
    const_add(P, "ios::badbit", 1);
    const_add(P, "ios::eofbit", 2);
    const_add(P, "ios::failbit", 4);
    const_add(P, "std::ios::goodbit", 0);
    const_add(P, "std::ios::badbit", 1);
    const_add(P, "std::ios::eofbit", 2);
    const_add(P, "std::ios::failbit", 4);
    const_add(P, "ios::in", 1);
    const_add(P, "ios::out", 2);
    const_add(P, "ios::ate", 4);
    const_add(P, "ios::app", 8);
    const_add(P, "ios::trunc", 16);
    const_add(P, "ios::beg", 0);
    const_add(P, "ios::cur", 1);
    const_add(P, "ios::end", 2);
    const_add(P, "std::ios::in", 1);
    const_add(P, "std::ios::out", 2);
    const_add(P, "std::ios::ate", 4);
    const_add(P, "std::ios::app", 8);
    const_add(P, "std::ios::trunc", 16);
    const_add(P, "std::ios::beg", 0);
    const_add(P, "std::ios::cur", 1);
    const_add(P, "std::ios::end", 2);
    typedef_add("ssize_t", cpp_type_scalar(TY_I64));
    typedef_add("ptrdiff_t", cpp_type_scalar(TY_I64));
    typedef_add("int8_t", cpp_type_scalar(TY_I8));
    typedef_add("uint8_t", cpp_type_scalar(TY_U8));
    typedef_add("int16_t", cpp_type_scalar(TY_I16));
    typedef_add("uint16_t", cpp_type_scalar(TY_U16));
    typedef_add("int32_t", cpp_type_scalar(TY_I32));
    typedef_add("uint32_t", cpp_type_scalar(TY_U32));
    typedef_add("int64_t", cpp_type_scalar(TY_I64));
    typedef_add("uint64_t", cpp_type_scalar(TY_U64));
    typedef_add("intptr_t", cpp_type_scalar(TY_I64));
    typedef_add("uintptr_t", cpp_type_scalar(TY_U64));
    typedef_add("uint_fast8_t", cpp_type_scalar(TY_U8));
    typedef_add("uint_fast16_t", cpp_type_scalar(TY_U64));
    typedef_add("uint_fast32_t", cpp_type_scalar(TY_U64));
    typedef_add("uint_fast64_t", cpp_type_scalar(TY_U64));
    typedef_add("int_fast8_t", cpp_type_scalar(TY_I8));
    typedef_add("int_fast16_t", cpp_type_scalar(TY_I64));
    typedef_add("int_fast32_t", cpp_type_scalar(TY_I64));
    typedef_add("int_fast64_t", cpp_type_scalar(TY_I64));
    typedef_add("uint_least8_t", cpp_type_scalar(TY_U8));
    typedef_add("uint_least16_t", cpp_type_scalar(TY_U16));
    typedef_add("uint_least32_t", cpp_type_scalar(TY_U32));
    typedef_add("uint_least64_t", cpp_type_scalar(TY_U64));
    typedef_add("int_least8_t", cpp_type_scalar(TY_I8));
    typedef_add("int_least16_t", cpp_type_scalar(TY_I16));
    typedef_add("int_least32_t", cpp_type_scalar(TY_I32));
    typedef_add("int_least64_t", cpp_type_scalar(TY_I64));
    typedef_add("wchar_t", cpp_type_scalar(TY_I32));
    parse_tu_items(false);
    if (cur()->kind != TOP_EOF) cpp_die(cur()->line, "unexpected trailing tokens");
}


