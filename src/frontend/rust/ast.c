#include "internal.h"
#include <stdint.h>
#include "cf_str.h"
#include <stdlib.h>
#include <string.h>

#define RS_ARENA_CHUNK_SIZE 16384

void *rs_alloc(RsArena *arena, size_t size) {
    size = (size + 7u) & ~(size_t)7u;
    RsArenaChunk *chunk = arena->head;
    if (!chunk || chunk->used + size > chunk->cap) {
        size_t cap = size > RS_ARENA_CHUNK_SIZE ? size : RS_ARENA_CHUNK_SIZE;
        chunk = (RsArenaChunk *)malloc(sizeof(RsArenaChunk) + cap);
        chunk->next = arena->head;
        chunk->used = 0;
        chunk->cap = cap;
        arena->head = chunk;
    }
    void *ptr = chunk->data + chunk->used;
    chunk->used += size;
    memset(ptr, 0, size);
    return ptr;
}

void rs_arena_track_expr(RsArena *arena, RsExpr *e) {
    if (!arena || !e) return;
    if (arena->expr_count == arena->expr_cap) {
        size_t ncap = arena->expr_cap ? arena->expr_cap * 2 : 1024;
        void **grown = (void **)realloc(arena->expr_list,
                                        ncap * sizeof(void *));
        if (!grown) return;
        arena->expr_list = grown;
        arena->expr_cap = ncap;
    }
    arena->expr_list[arena->expr_count++] = e;
}
RsFn *rs_module_realloc_fns(RsModule *mod, size_t ncap) {
    RsFn *old_fns = mod->fns;
    size_t old_cap = mod->fn_cap;
    RsFn *grown = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));
    if (!grown) return mod->fns;
    if (grown != old_fns) {
        uintptr_t old_base = (uintptr_t)old_fns;
        uintptr_t old_end = old_base + old_cap * sizeof(RsFn);
        for (size_t xi = 0; xi < mod->arena.expr_count; xi++) {
            RsExpr *xe = (RsExpr *)mod->arena.expr_list[xi];
            if (!xe) continue;
            uintptr_t cp = (uintptr_t)xe->callee;
            if (cp >= old_base && cp < old_end)
                xe->callee = grown + ((cp - old_base) / sizeof(RsFn));
        }
    }
    mod->fns = grown;
    mod->fn_cap = ncap;
    return grown;
}
RsExpr *rs_new_expr(RsArena *arena, RsExprKind kind, RsSpan span) {
    RsExpr *e = (RsExpr *)rs_alloc(arena, sizeof(RsExpr));
    rs_arena_track_expr(arena, e);
    e->kind = kind;
    e->span = span;
    return e;
}

RsStmt *rs_new_stmt(RsArena *arena, RsStmtKind kind, RsSpan span) {
    RsStmt *s = (RsStmt *)rs_alloc(arena, sizeof(RsStmt));
    s->kind = kind;
    s->span = span;
    return s;
}

void rs_expr_list_push(RsArena *arena, RsExprList *list, RsExpr *expr) {
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 4;
        RsExpr **nitems = (RsExpr **)rs_alloc(arena, ncap * sizeof(RsExpr *));
        if (list->items) memcpy(nitems, list->items, list->count * sizeof(RsExpr *));
        list->items = nitems;
        list->cap = ncap;
    }
    list->items[list->count++] = expr;
}

void rs_block_push(RsArena *arena, RsBlock *blk, RsStmt *stmt) {
    if (blk->count == blk->cap) {
        size_t ncap = blk->cap ? blk->cap * 2 : 8;
        RsStmt **nitems = (RsStmt **)rs_alloc(arena, ncap * sizeof(RsStmt *));
        if (blk->items) memcpy(nitems, blk->items, blk->count * sizeof(RsStmt *));
        blk->items = nitems;
        blk->cap = ncap;
    }
    blk->items[blk->count++] = stmt;
}

typedef struct {
    unsigned long long hash;
    int next;
} RsFnLookupEntry;

typedef struct {
    size_t bucket_count;
    size_t entry_cap;
    size_t indexed_count;
    int *buckets;
    int *tails;
    RsFnLookupEntry *entries;
} RsFnLookup;

typedef struct {
    RsFnLookup structs;
    RsFnLookup enums;
    RsFnLookup traits;
    RsFnLookup consts;
} RsSymLookups;

static void rs_lookup_free(RsFnLookup *idx) {
    if (!idx) return;
    free(idx->buckets);
    free(idx->tails);
    free(idx->entries);
    memset(idx, 0, sizeof(*idx));
}

void rs_module_init(RsModule *mod) {
    memset(mod, 0, sizeof(*mod));
}

void rs_module_free(RsModule *mod) {
    RsArenaChunk *c = mod->arena.head;
    while (c) {
        RsArenaChunk *next = c->next;
        free(c);
        c = next;
    }
    free(mod->arena.expr_list);
    mod->arena.expr_list = NULL;
    mod->arena.expr_count = 0;
    mod->arena.expr_cap = 0;
    free(mod->consts);
    free(mod->structs);
    free(mod->enums);
    free(mod->tuples);
    free(mod->slices);
    free(mod->ptrs);
    free(mod->dyns);
    free(mod->traits);
    free(mod->trait_impls);
    free(mod->local_imports);
    free(mod->generic_methods);
    free(mod->iters);
    free(mod->fns);
    if (mod->fn_lookup) {
        RsFnLookup *idx = (RsFnLookup *)mod->fn_lookup;
        rs_lookup_free(idx);
        free(idx);
    }
    if (mod->sym_lookups) {
        RsSymLookups *sl = (RsSymLookups *)mod->sym_lookups;
        rs_lookup_free(&sl->structs);
        rs_lookup_free(&sl->enums);
        rs_lookup_free(&sl->traits);
        rs_lookup_free(&sl->consts);
        free(sl);
    }
    free(mod->unknowns);
    memset(mod, 0, sizeof(*mod));
}

static unsigned long long rs_fn_hash_name(const char *name, size_t len) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)name[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool rs_lookup_ensure_cap(RsFnLookup *idx, size_t count, bool *need_rebuild) {
    if (count > idx->entry_cap) {
        size_t ncap = idx->entry_cap ? idx->entry_cap : 32;
        while (ncap < count) ncap <<= 1;
        RsFnLookupEntry *ne = (RsFnLookupEntry *)realloc(
            idx->entries, ncap * sizeof(*ne));
        if (!ne) return false;
        idx->entries = ne;
        idx->entry_cap = ncap;
    }
    size_t min_buckets = 16;
    while (min_buckets < count * 2 + 8) min_buckets <<= 1;
    if (idx->bucket_count < min_buckets) {
        int *nb = (int *)realloc(idx->buckets, min_buckets * sizeof(*nb));
        if (!nb) return false;
        idx->buckets = nb;
        int *nt = (int *)realloc(idx->tails, min_buckets * sizeof(*nt));
        if (!nt) return false;
        idx->tails = nt;
        idx->bucket_count = min_buckets;
        *need_rebuild = true;
    }
    return true;
}

static inline void rs_lookup_append_entry(RsFnLookup *idx, size_t i,
                                          unsigned long long h) {
    size_t b = (size_t)h & (idx->bucket_count - 1);
    idx->entries[i].hash = h;
    idx->entries[i].next = -1;
    if (idx->tails[b] >= 0) idx->entries[idx->tails[b]].next = (int)i;
    else idx->buckets[b] = (int)i;
    idx->tails[b] = (int)i;
}

static RsSymLookups *rs_get_sym_lookups(const RsModule *mod) {
    RsModule *m = (RsModule *)mod;
    if (!m->sym_lookups)
        m->sym_lookups = calloc(1, sizeof(RsSymLookups));
    return (RsSymLookups *)m->sym_lookups;
}

static void rs_fn_lookup_sync(const RsModule *mod) {
    RsModule *m = (RsModule *)mod;
    RsFnLookup *idx = (RsFnLookup *)m->fn_lookup;
    size_t count = mod->fn_count;
    if (!idx) {
        idx = (RsFnLookup *)calloc(1, sizeof(*idx));
        if (!idx) return;
        m->fn_lookup = idx;
    }
    bool need_rebuild = (m->fn_lookup_count == (size_t)-1) ||
                        (m->fn_lookup_count > count) ||
                        (idx->bucket_count == 0);
    if (!rs_lookup_ensure_cap(idx, count, &need_rebuild)) return;
    size_t start = 0;
    if (need_rebuild) {
        for (size_t b = 0; b < idx->bucket_count; b++) {
            idx->buckets[b] = -1;
            idx->tails[b] = -1;
        }
    } else {
        start = m->fn_lookup_count;
    }
    for (size_t i = start; i < count; i++) {
        const RsFn *fn = &mod->fns[i];
        unsigned long long h = rs_fn_hash_name(fn->name, fn->name_len);
        rs_lookup_append_entry(idx, i, h);
    }
    m->fn_lookup_count = count;
    idx->indexed_count = count;
}

void rs_fn_lookup_reset(RsModule *mod) {
    if (!mod) return;
    mod->fn_lookup_count = (size_t)-1;
}

int rs_find_fn_index_ex(const RsModule *mod, const char *name, size_t len,
                        bool include_generic, bool ignore_test) {
    if (!mod || !name) return -1;
    if (!mod->fn_count) return -1;
    RsModule *m = (RsModule *)mod;
    RsFnLookup *idx = (RsFnLookup *)m->fn_lookup;
    if (!idx || m->fn_lookup_count != mod->fn_count)
        rs_fn_lookup_sync(mod);
    idx = (RsFnLookup *)m->fn_lookup;
    if (!idx || !idx->buckets || !idx->bucket_count) return -1;
    unsigned long long h = rs_fn_hash_name(name, len);
    size_t b = (size_t)h & (idx->bucket_count - 1);
    for (int i = idx->buckets[b]; i >= 0; i = idx->entries[i].next) {
        if ((size_t)i >= mod->fn_count) continue;
        if (idx->entries[i].hash != h) continue;
        const RsFn *fn = &mod->fns[i];
        if (!rs_slice_eq(fn->name, fn->name_len, name, len)) continue;
        if (!ignore_test && fn->is_test && !mod->test_mode) continue;
        if (!include_generic && fn->type_param_count > 0) continue;
        return i;
    }
    return -1;
}

static RsFnLookup *rs_trait_lookup_sync(const RsModule *mod) {
    RsSymLookups *sl = rs_get_sym_lookups(mod);
    if (!sl) return NULL;
    RsFnLookup *idx = &sl->traits;
    size_t count = mod->trait_count;
    if (idx->indexed_count == count && idx->bucket_count > 0) return idx;
    bool need_rebuild = (idx->indexed_count > count) || (idx->bucket_count == 0);
    if (!rs_lookup_ensure_cap(idx, count, &need_rebuild)) return NULL;
    size_t start = 0;
    if (need_rebuild) {
        for (size_t b = 0; b < idx->bucket_count; b++) {
            idx->buckets[b] = -1;
            idx->tails[b] = -1;
        }
    } else {
        start = idx->indexed_count;
    }
    for (size_t i = start; i < count; i++) {
        const RsTraitDef *td = &mod->traits[i];
        rs_lookup_append_entry(idx, i, rs_fn_hash_name(td->name, td->name_len));
    }
    idx->indexed_count = count;
    return idx;
}

int rs_find_trait(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name || !mod->trait_count) return -1;
    RsFnLookup *idx = rs_trait_lookup_sync(mod);
    if (idx && idx->buckets && idx->bucket_count) {
        unsigned long long h = rs_fn_hash_name(name, len);
        size_t b = (size_t)h & (idx->bucket_count - 1);
        for (int i = idx->buckets[b]; i >= 0; i = idx->entries[i].next) {
            if ((size_t)i >= mod->trait_count) continue;
            if (idx->entries[i].hash != h) continue;
            const RsTraitDef *td = &mod->traits[i];
            if (rs_slice_eq(td->name, td->name_len, name, len)) return i;
        }
        return -1;
    }
    for (size_t i = 0; i < mod->trait_count; i++) {
        const RsTraitDef *td = &mod->traits[i];
        if (rs_slice_eq(td->name, td->name_len, name, len)) return (int)i;
    }
    return -1;
}

static int rs_intern_slice_ex2(RsModule *mod, RsTypeKind elem_type,
                               int elem_struct_id, bool is_mut, bool is_str,
                               RsTypeKind arr_elem_type, int arr_elem_sid,
                               size_t arr_len, size_t arr_inner_len) {
    if (elem_type < RS_TY_STRUCT && elem_struct_id >= 0) elem_struct_id = -1;
    if (elem_type != RS_TY_ARRAY) {
        arr_elem_type = RS_TY_INFER;
        arr_elem_sid = -1;
        arr_len = 0;
        arr_inner_len = 0;
    }
    for (size_t i = 0; i < mod->slice_count; i++) {
        if (mod->slices[i].elem_type == elem_type &&
            mod->slices[i].elem_struct_id == elem_struct_id &&
            mod->slices[i].is_mut == is_mut &&
            mod->slices[i].is_str == is_str &&
            mod->slices[i].arr_elem_type == arr_elem_type &&
            mod->slices[i].arr_elem_sid == arr_elem_sid &&
            mod->slices[i].arr_len == arr_len &&
            mod->slices[i].arr_inner_len == arr_inner_len) {
            return (int)i;
        }
    }
    if (mod->slice_count == mod->slice_cap) {
        size_t ncap = mod->slice_cap ? mod->slice_cap * 2 : 8;
        mod->slices = (RsSliceDef *)realloc(mod->slices, ncap * sizeof(RsSliceDef));
        mod->slice_cap = ncap;
    }
    int id = (int)mod->slice_count;
    mod->slices[mod->slice_count++] = (RsSliceDef){
        elem_type, elem_struct_id, is_mut, is_str,
        arr_elem_type, arr_elem_sid, arr_len, arr_inner_len
    };
    return id;
}
int rs_intern_slice_full(RsModule *mod, RsTypeKind elem_type, int elem_struct_id,
                         bool is_mut, RsTypeKind arr_elem_type, int arr_elem_sid,
                         size_t arr_len, size_t arr_inner_len) {
    return rs_intern_slice_ex2(mod, elem_type, elem_struct_id, is_mut, false,
                               arr_elem_type, arr_elem_sid, arr_len,
                               arr_inner_len);
}
int rs_intern_slice(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut) {
    return rs_intern_slice_ex2(mod, elem_type, elem_struct_id, is_mut, false,
                               RS_TY_INFER, -1, 0, 0);
}
int rs_intern_str_slice(RsModule *mod, int is_mut) {
    return rs_intern_slice_ex2(mod, RS_TY_U8, -1, is_mut, true,
                               RS_TY_INFER, -1, 0, 0);
}

static int rs_intern_ptr_impl(RsModule *mod, RsTypeKind elem_type,
                              int elem_struct_id, bool is_mut, bool is_atomic,
                              bool is_raw, bool is_nonnull) {
    for (size_t i = 0; i < mod->ptr_count; i++) {
        if (mod->ptrs[i].is_fn) continue;
        if (elem_type == RS_TY_ARRAY && mod->ptrs[i].arr_len) continue;
        if (mod->ptrs[i].elem_type == elem_type &&
            mod->ptrs[i].elem_struct_id == elem_struct_id &&
            mod->ptrs[i].is_mut == is_mut &&
            mod->ptrs[i].is_atomic == is_atomic &&
            mod->ptrs[i].is_raw == is_raw &&
            mod->ptrs[i].is_nonnull == is_nonnull) {
            return (int)i;
        }
    }
    if (mod->ptr_count == mod->ptr_cap) {
        size_t ncap = mod->ptr_cap ? mod->ptr_cap * 2 : 8;
        mod->ptrs = (RsPtrDef *)realloc(mod->ptrs, ncap * sizeof(RsPtrDef));
        mod->ptr_cap = ncap;
    }
    int id = (int)mod->ptr_count;
    memset(&mod->ptrs[mod->ptr_count], 0, sizeof(RsPtrDef));
    mod->ptrs[mod->ptr_count].elem_type = elem_type;
    mod->ptrs[mod->ptr_count].elem_struct_id = elem_struct_id;
    mod->ptrs[mod->ptr_count].is_mut = is_mut;
    mod->ptrs[mod->ptr_count].is_atomic = is_atomic;
    mod->ptrs[mod->ptr_count].is_raw = is_raw;
    mod->ptrs[mod->ptr_count].is_nonnull = is_nonnull;
    mod->ptr_count++;
    return id;
}

int rs_intern_ptr_ex(RsModule *mod, RsTypeKind elem_type, int elem_struct_id,
                     bool is_mut, bool is_atomic, bool is_raw) {
    return rs_intern_ptr_impl(mod, elem_type, elem_struct_id, is_mut, is_atomic,
                              is_raw, false);
}

int rs_intern_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut) {
    return rs_intern_ptr_impl(mod, elem_type, elem_struct_id, is_mut, false, false,
                              false);
}

int rs_intern_raw_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id, bool is_mut) {
    return rs_intern_ptr_impl(mod, elem_type, elem_struct_id, is_mut, false, true,
                              false);
}

int rs_intern_nonnull_ptr(RsModule *mod, RsTypeKind elem_type, int elem_struct_id,
                          bool is_mut) {
    return rs_intern_ptr_impl(mod, elem_type, elem_struct_id, is_mut, false, false,
                              true);
}

int rs_intern_ptr_array_full(RsModule *mod, RsTypeKind elem_type, int elem_sid,
                             size_t arr_len, size_t arr_inner_len, bool is_mut) {
    for (size_t i = 0; i < mod->ptr_count; i++) {
        RsPtrDef *pd = &mod->ptrs[i];
        if (pd->is_fn) continue;
        if (pd->elem_type == RS_TY_ARRAY && pd->arr_elem_type == elem_type &&
            pd->arr_elem_sid == elem_sid && pd->arr_len == arr_len &&
            pd->arr_inner_len == arr_inner_len &&
            pd->is_mut == is_mut && !pd->is_atomic)
            return (int)i;
    }
    if (mod->ptr_count == mod->ptr_cap) {
        size_t ncap = mod->ptr_cap ? mod->ptr_cap * 2 : 8;
        mod->ptrs = (RsPtrDef *)realloc(mod->ptrs, ncap * sizeof(RsPtrDef));
        mod->ptr_cap = ncap;
    }
    int id = (int)mod->ptr_count;
    memset(&mod->ptrs[mod->ptr_count], 0, sizeof(RsPtrDef));
    RsPtrDef *pd = &mod->ptrs[mod->ptr_count];
    pd->elem_type = RS_TY_ARRAY;
    pd->elem_struct_id = elem_sid;
    pd->arr_elem_type = elem_type;
    pd->arr_elem_sid = elem_sid;
    pd->arr_len = arr_len;
    pd->arr_inner_len = arr_inner_len;
    pd->is_mut = is_mut;
    mod->ptr_count++;
    return id;
}
int rs_intern_ptr_array(RsModule *mod, RsTypeKind elem_type, int elem_sid,
                        size_t arr_len, bool is_mut) {
    return rs_intern_ptr_array_full(mod, elem_type, elem_sid, arr_len, 0, is_mut);
}

int rs_intern_fn_ptr(RsModule *mod, const RsTypeKind *arg_types, const int *arg_sids,
                     size_t arg_count, RsTypeKind ret_type, int ret_sid) {
    if (arg_count > 8) arg_count = 8;
    for (size_t i = 0; i < mod->ptr_count; i++) {
        RsPtrDef *pd = &mod->ptrs[i];
        if (!pd->is_fn || pd->fn_arg_count != arg_count ||
            pd->fn_ret_type != ret_type || pd->fn_ret_sid != ret_sid)
            continue;
        bool same = true;
        for (size_t k = 0; k < arg_count; k++) {
            if (pd->fn_arg_types[k] != arg_types[k] ||
                pd->fn_arg_sids[k] != arg_sids[k]) {
                same = false;
                break;
            }
        }
        if (same) return (int)i;
    }
    if (mod->ptr_count == mod->ptr_cap) {
        size_t ncap = mod->ptr_cap ? mod->ptr_cap * 2 : 8;
        mod->ptrs = (RsPtrDef *)realloc(mod->ptrs, ncap * sizeof(RsPtrDef));
        mod->ptr_cap = ncap;
    }
    int id = (int)mod->ptr_count;
    RsPtrDef *pd = &mod->ptrs[mod->ptr_count++];
    memset(pd, 0, sizeof(*pd));
    pd->elem_type = RS_TY_VOID;
    pd->elem_struct_id = -1;
    pd->is_fn = true;
    pd->fn_arg_count = arg_count;
    for (size_t k = 0; k < arg_count; k++) {
        pd->fn_arg_types[k] = arg_types[k];
        pd->fn_arg_sids[k] = arg_sids[k];
    }
    pd->fn_ret_type = ret_type;
    pd->fn_ret_sid = ret_sid;
    return id;
}

int rs_intern_dyn_assoc_args(RsModule *mod, const char *trait_name, size_t trait_len,
                        bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,
                        const int *fn_arg_sids, size_t fn_arg_count,
                        RsTypeKind fn_ret_type, int fn_ret_sid,
                        const char **assoc_names, const size_t *assoc_lens,
                        const RsTypeKind *assoc_types, const int *assoc_sids,
                        const RsTypeKind *assoc_elem_types,
                        const int *assoc_elem_sids,
                        const size_t *assoc_array_lens,
                        const size_t *assoc_array_inner_lens,
                        size_t assoc_count,
                        const RsTypeKind *trait_arg_types,
                        const int *trait_arg_sids,
                        const RsTypeKind *trait_arg_elem_types,
                        const int *trait_arg_elem_sids,
                        const size_t *trait_arg_array_lens,
                        size_t trait_arg_count) {
    if (fn_arg_count > 8) fn_arg_count = 8;
    if (assoc_count > 4) assoc_count = 4;
    if (trait_arg_count > 4) trait_arg_count = 4;
    for (size_t i = 0; i < mod->dyn_count; i++) {
        const RsDynDef *d = &mod->dyns[i];
        if (rs_slice_eq(d->trait_name, d->trait_len, trait_name, trait_len) &&
            d->is_mut == is_mut && d->is_fn == is_fn) {
            bool same = d->fn_arg_count == fn_arg_count &&
                        d->fn_ret_type == fn_ret_type &&
                        d->fn_ret_sid == fn_ret_sid &&
                        d->assoc_count == assoc_count &&
                        d->trait_arg_count == trait_arg_count;
            for (size_t k = 0; same && k < fn_arg_count; k++) {
                if (d->fn_arg_types[k] != fn_arg_types[k] ||
                    d->fn_arg_sids[k] != fn_arg_sids[k])
                    same = false;
            }
            for (size_t k = 0; same && k < assoc_count; k++) {
                if (!rs_slice_eq(d->assoc_names[k], d->assoc_lens[k], assoc_names[k], assoc_lens[k]) ||
                    d->assoc_types[k] != assoc_types[k] ||
                    d->assoc_sids[k] != assoc_sids[k] ||
                    d->assoc_elem_types[k] != assoc_elem_types[k] ||
                    d->assoc_elem_sids[k] != assoc_elem_sids[k] ||
                    d->assoc_array_lens[k] != assoc_array_lens[k] ||
                    d->assoc_array_inner_lens[k] != assoc_array_inner_lens[k])
                    same = false;
            }
            for (size_t k = 0; same && k < trait_arg_count; k++) {

                if (d->trait_arg_types[k] != trait_arg_types[k] ||

                    d->trait_arg_sids[k] != trait_arg_sids[k] ||

                    d->trait_arg_elem_types[k] != trait_arg_elem_types[k] ||

                    d->trait_arg_elem_sids[k] != trait_arg_elem_sids[k] ||

                    d->trait_arg_array_lens[k] != trait_arg_array_lens[k])

                    same = false;

            }


            if (same) return (int)i;
        }
    }
    if (mod->dyn_count == mod->dyn_cap) {
        size_t ncap = mod->dyn_cap ? mod->dyn_cap * 2 : 8;
        mod->dyns = (RsDynDef *)realloc(mod->dyns, ncap * sizeof(RsDynDef));
        mod->dyn_cap = ncap;
    }
    int id = (int)mod->dyn_count;
    RsDynDef dd;
    memset(&dd, 0, sizeof(dd));
    dd.trait_name = trait_name;
    dd.trait_len = trait_len;
    dd.is_mut = is_mut;
    dd.is_fn = is_fn;
    dd.fn_arg_count = fn_arg_count;
    for (size_t k = 0; k < fn_arg_count; k++) {
        dd.fn_arg_types[k] = fn_arg_types ? fn_arg_types[k] : RS_TY_INFER;
        dd.fn_arg_sids[k] = fn_arg_sids ? fn_arg_sids[k] : -1;
    }
    dd.fn_ret_type = fn_ret_type;
    dd.fn_ret_sid = fn_ret_sid;
    dd.assoc_count = assoc_count;
    for (size_t k = 0; k < assoc_count; k++) {
        dd.assoc_names[k] = assoc_names[k];
        dd.assoc_lens[k] = assoc_lens[k];
        dd.assoc_types[k] = assoc_types[k];
        dd.assoc_sids[k] = assoc_sids[k];
        dd.assoc_elem_types[k] = assoc_elem_types[k];
        dd.assoc_elem_sids[k] = assoc_elem_sids[k];
        dd.assoc_array_lens[k] = assoc_array_lens[k];
        dd.assoc_array_inner_lens[k] = assoc_array_inner_lens[k];
    }
    dd.trait_arg_count = trait_arg_count;

    for (size_t k = 0; k < trait_arg_count; k++) {

        dd.trait_arg_types[k] = trait_arg_types ? trait_arg_types[k] : RS_TY_INFER;

        dd.trait_arg_sids[k] = trait_arg_sids ? trait_arg_sids[k] : -1;

        dd.trait_arg_elem_types[k] = trait_arg_elem_types ? trait_arg_elem_types[k] : RS_TY_INFER;

        dd.trait_arg_elem_sids[k] = trait_arg_elem_sids ? trait_arg_elem_sids[k] : -1;

        dd.trait_arg_array_lens[k] = trait_arg_array_lens ? trait_arg_array_lens[k] : 0;

    }


    mod->dyns[mod->dyn_count++] = dd;
    return id;
}

int rs_intern_dyn_assoc(RsModule *mod, const char *trait_name, size_t trait_len,

                        bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,

                        const int *fn_arg_sids, size_t fn_arg_count,

                        RsTypeKind fn_ret_type, int fn_ret_sid,

                        const char **assoc_names, const size_t *assoc_lens,

                        const RsTypeKind *assoc_types, const int *assoc_sids,

                        const RsTypeKind *assoc_elem_types,

                        const int *assoc_elem_sids,

                        const size_t *assoc_array_lens,

                        const size_t *assoc_array_inner_lens,

                        size_t assoc_count) {

    return rs_intern_dyn_assoc_args(mod, trait_name, trait_len, is_mut, is_fn,

                                    fn_arg_types, fn_arg_sids, fn_arg_count,

                                    fn_ret_type, fn_ret_sid,

                                    assoc_names, assoc_lens, assoc_types,

                                    assoc_sids, assoc_elem_types,

                                    assoc_elem_sids, assoc_array_lens,

                                    assoc_array_inner_lens, assoc_count,

                                    NULL, NULL, NULL, NULL, NULL, 0);

}


int rs_intern_dyn_ex(RsModule *mod, const char *trait_name, size_t trait_len,
                     bool is_mut, bool is_fn, const RsTypeKind *fn_arg_types,
                     const int *fn_arg_sids, size_t fn_arg_count,
                     RsTypeKind fn_ret_type, int fn_ret_sid) {
    return rs_intern_dyn_assoc(mod, trait_name, trait_len, is_mut, is_fn,
                               fn_arg_types, fn_arg_sids, fn_arg_count,
                               fn_ret_type, fn_ret_sid,
                               NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0);
}

int rs_intern_dyn(RsModule *mod, const char *trait_name, size_t trait_len, bool is_mut) {
    return rs_intern_dyn_ex(mod, trait_name, trait_len, is_mut, false,
                            NULL, NULL, 0, RS_TY_VOID, -1);
}
int rs_intern_tuple_ex(RsModule *mod, const RsTypeKind *types, const int *struct_ids,
                       const RsTypeKind *elem_types, const int *elem_sids,
                       const size_t *array_lens, const size_t *array_inner_lens,
                       size_t count) {
    if (count > RS_MAX_TUPLE) count = RS_MAX_TUPLE;
    RsTypeKind ntypes[RS_MAX_TUPLE];
    int nsids[RS_MAX_TUPLE];
    RsTypeKind netypes[RS_MAX_TUPLE];
    int nesids[RS_MAX_TUPLE];
    size_t nlens[RS_MAX_TUPLE];
    size_t ninners[RS_MAX_TUPLE];
    for (size_t j = 0; j < count; j++) {
        ntypes[j] = types[j];
        nsids[j] = struct_ids[j];
        /* Scalars carry no identity; canonicalize stray ids so equal tuple
         * types intern to one definition. */
        if (ntypes[j] != RS_TY_INFER && ntypes[j] != RS_TY_UNKNOWN &&
            ntypes[j] != RS_TY_STRUCT && ntypes[j] != RS_TY_ENUM &&
            ntypes[j] != RS_TY_ARRAY && ntypes[j] != RS_TY_TUPLE &&
            ntypes[j] != RS_TY_SLICE && ntypes[j] != RS_TY_PTR &&
            ntypes[j] != RS_TY_DYN)
            nsids[j] = -1;
        netypes[j] = elem_types ? elem_types[j] : RS_TY_INFER;
        nesids[j] = elem_sids ? elem_sids[j] : -1;
        nlens[j] = array_lens ? array_lens[j] : 0;
        ninners[j] = array_inner_lens ? array_inner_lens[j] : 0;
        if (types[j] == RS_TY_ARRAY) {
            /* keep explicit array element metadata */
        } else if (types[j] == RS_TY_SLICE && struct_ids[j] >= 0 &&
                   (size_t)struct_ids[j] < mod->slice_count) {
            const RsSliceDef *sl = &mod->slices[struct_ids[j]];
            netypes[j] = sl->elem_type;
            nesids[j] = sl->elem_struct_id;
            nlens[j] = 0;
            ninners[j] = 0;
        } else if (types[j] == RS_TY_PTR && struct_ids[j] >= 0 &&
                   (size_t)struct_ids[j] < mod->ptr_count &&
                   !mod->ptrs[struct_ids[j]].is_fn) {
            const RsPtrDef *pd = &mod->ptrs[struct_ids[j]];
            netypes[j] = pd->elem_type;
            nesids[j] = pd->elem_struct_id;
            nlens[j] = 0;
            ninners[j] = 0;
        } else {
            netypes[j] = RS_TY_INFER;
            nesids[j] = -1;
            nlens[j] = 0;
            ninners[j] = 0;
        }
    }
    for (size_t i = 0; i < mod->tuple_count; i++) {
        const RsTupleDef *td = &mod->tuples[i];
        if (td->count != count) continue;
        bool same = true;
        for (size_t j = 0; j < count; j++) {
            if (td->types[j] != ntypes[j] || td->struct_ids[j] != nsids[j] ||
                td->elem_types[j] != netypes[j] ||
                td->elem_struct_ids[j] != nesids[j] ||
                td->array_lens[j] != nlens[j] ||
                td->array_inner_lens[j] != ninners[j]) {
                same = false;
                break;
            }
        }
        if (same) return (int)i;
    }
    if (mod->tuple_count == mod->tuple_cap) {
        size_t ncap = mod->tuple_cap ? mod->tuple_cap * 2 : 8;
        mod->tuples = (RsTupleDef *)realloc(mod->tuples, ncap * sizeof(RsTupleDef));
        mod->tuple_cap = ncap;
    }
    RsTupleDef td;
    memset(&td, 0, sizeof(td));
    td.count = count;
    for (size_t j = 0; j < count; j++) {
        td.types[j] = ntypes[j];
        td.struct_ids[j] = nsids[j];
        td.elem_types[j] = netypes[j];
        td.elem_struct_ids[j] = nesids[j];
        td.array_lens[j] = nlens[j];
        td.array_inner_lens[j] = ninners[j];
    }
    int id = (int)mod->tuple_count;
    mod->tuples[mod->tuple_count++] = td;
    return id;
}

int rs_intern_tuple(RsModule *mod, const RsTypeKind *types, const int *struct_ids, size_t count) {
    return rs_intern_tuple_ex(mod, types, struct_ids, NULL, NULL, NULL, NULL, count);
}

static RsFnLookup *rs_const_lookup_sync(const RsModule *mod) {
    RsSymLookups *sl = rs_get_sym_lookups(mod);
    if (!sl) return NULL;
    RsFnLookup *idx = &sl->consts;
    size_t count = mod->const_count;
    if (idx->indexed_count == count && idx->bucket_count > 0) return idx;
    bool need_rebuild = (idx->indexed_count > count) || (idx->bucket_count == 0);
    if (!rs_lookup_ensure_cap(idx, count, &need_rebuild)) return NULL;
    size_t start = 0;
    if (need_rebuild) {
        for (size_t b = 0; b < idx->bucket_count; b++) {
            idx->buckets[b] = -1;
            idx->tails[b] = -1;
        }
    } else {
        start = idx->indexed_count;
    }
    for (size_t i = start; i < count; i++) {
        const RsConstDef *cd = &mod->consts[i];
        rs_lookup_append_entry(idx, i, rs_fn_hash_name(cd->name, cd->name_len));
    }
    idx->indexed_count = count;
    return idx;
}

int rs_find_const(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name || !mod->const_count) return -1;
    RsFnLookup *idx = rs_const_lookup_sync(mod);
    if (idx && idx->buckets && idx->bucket_count) {
        unsigned long long h = rs_fn_hash_name(name, len);
        size_t b = (size_t)h & (idx->bucket_count - 1);
        for (int i = idx->buckets[b]; i >= 0; i = idx->entries[i].next) {
            if ((size_t)i >= mod->const_count) continue;
            if (idx->entries[i].hash != h) continue;
            const RsConstDef *cd = &mod->consts[i];
            if (!cd->local && rs_slice_eq(cd->name, cd->name_len, name, len))
                return i;
        }
        return -1;
    }
    for (size_t i = 0; i < mod->const_count; i++) {
        const RsConstDef *cd = &mod->consts[i];
        if (!cd->local && rs_slice_eq(cd->name, cd->name_len, name, len)) {
            return (int)i;
        }
    }
    return -1;
}

static RsFnLookup *rs_enum_lookup_sync(const RsModule *mod) {
    RsSymLookups *sl = rs_get_sym_lookups(mod);
    if (!sl) return NULL;
    RsFnLookup *idx = &sl->enums;
    size_t count = mod->enum_count;
    if (idx->indexed_count == count && idx->bucket_count > 0) return idx;
    bool need_rebuild = (idx->indexed_count > count) || (idx->bucket_count == 0);
    if (!rs_lookup_ensure_cap(idx, count, &need_rebuild)) return NULL;
    size_t start = 0;
    if (need_rebuild) {
        for (size_t b = 0; b < idx->bucket_count; b++) {
            idx->buckets[b] = -1;
            idx->tails[b] = -1;
        }
    } else {
        start = idx->indexed_count;
    }
    for (size_t i = start; i < count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        rs_lookup_append_entry(idx, i, rs_fn_hash_name(ed->name, ed->name_len));
    }
    idx->indexed_count = count;
    return idx;
}

int rs_lookup_line = 0;
int rs_find_enum(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name || !mod->enum_count) return -1;
    int found = -1;
    int best = -1, best_line = -1;
    int first_after = -1, first_after_line = 0;
    RsFnLookup *idx = rs_enum_lookup_sync(mod);
    if (idx && idx->buckets && idx->bucket_count) {
        unsigned long long h = rs_fn_hash_name(name, len);
        size_t b = (size_t)h & (idx->bucket_count - 1);
        for (int i = idx->buckets[b]; i >= 0; i = idx->entries[i].next) {
            if ((size_t)i >= mod->enum_count) continue;
            if (idx->entries[i].hash != h) continue;
            const RsEnumDef *ed = &mod->enums[i];
            if (!rs_slice_eq(ed->name, ed->name_len, name, len)) continue;
            if (ed->is_prelude) {
                if (found < 0) found = i;
                continue;
            }
            if (ed->placeholder) {
                if (found < 0) found = i;
                continue;
            }
            if (ed->span.line > 0 && rs_lookup_line > 0) {
                if (ed->span.line <= rs_lookup_line) {
                    if (ed->span.line >= best_line) {
                        best = i;
                        best_line = ed->span.line;
                    }
                } else if (first_after < 0 ||
                           ed->span.line < first_after_line) {
                    first_after = i;
                    first_after_line = ed->span.line;
                }
            } else {
                if (found < 0 || mod->enums[found].is_prelude) found = i;
            }
        }
        if (best >= 0) return best;
        if (first_after >= 0) return first_after;
        return found;
    }
    for (size_t i = 0; i < mod->enum_count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        if (!rs_slice_eq(ed->name, ed->name_len, name, len)) continue;
        if (ed->is_prelude) {
            if (found < 0) found = (int)i;
            continue;
        }
        if (ed->placeholder) {
            if (found < 0) found = (int)i;
            continue;
        }
        if (ed->span.line > 0 && rs_lookup_line > 0) {
            if (ed->span.line <= rs_lookup_line) {
                if (ed->span.line >= best_line) {
                    best = (int)i;
                    best_line = ed->span.line;
                }
            } else if (first_after < 0 ||
                       ed->span.line < first_after_line) {
                first_after = (int)i;
                first_after_line = ed->span.line;
            }
        } else {
            if (found < 0 || mod->enums[found].is_prelude) found = (int)i;
        }
    }
    if (best >= 0) return best;
    if (first_after >= 0) return first_after;
    return found;
}

/* Look up a prelude definition by name.  Explicitly std/core/alloc-qualified
 * paths must resolve to the synthetic prelude type even when a user crate
 * defines an item with the same short name (e.g. a user `enum ErrorKind`). */
int rs_find_prelude_enum(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name) return -1;
    for (size_t i = 0; i < mod->enum_count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        if (ed->is_prelude && rs_slice_eq(ed->name, ed->name_len, name, len))
            return (int)i;
    }
    return -1;
}

int rs_find_prelude_struct(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name) return -1;
    for (size_t i = 0; i < mod->struct_count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        if (sd->is_prelude && rs_slice_eq(sd->name, sd->name_len, name, len))
            return (int)i;
    }
    return -1;
}

int rs_find_enum_variant(const RsEnumDef *ed, const char *name, size_t len) {
    if (!ed || !ed->variants) return -1;
    for (size_t i = 0; i < ed->variant_count; i++) {
        if (rs_slice_eq(ed->variants[i].name, ed->variants[i].name_len, name, len)) {
            return (int)i;
        }
    }
    return -1;
}

static RsFnLookup *rs_struct_lookup_sync(const RsModule *mod) {
    RsSymLookups *sl = rs_get_sym_lookups(mod);
    if (!sl) return NULL;
    RsFnLookup *idx = &sl->structs;
    size_t count = mod->struct_count;
    if (idx->indexed_count == count && idx->bucket_count > 0) return idx;
    bool need_rebuild = (idx->indexed_count > count) || (idx->bucket_count == 0);
    if (!rs_lookup_ensure_cap(idx, count, &need_rebuild)) return NULL;
    size_t start = 0;
    if (need_rebuild) {
        for (size_t b = 0; b < idx->bucket_count; b++) {
            idx->buckets[b] = -1;
            idx->tails[b] = -1;
        }
    } else {
        start = idx->indexed_count;
    }
    for (size_t i = start; i < count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        rs_lookup_append_entry(idx, i, rs_fn_hash_name(sd->name, sd->name_len));
    }
    idx->indexed_count = count;
    return idx;
}

int rs_find_struct(const RsModule *mod, const char *name, size_t len) {
    if (!mod || !name || !mod->struct_count) return -1;
    int found = -1;
    int best = -1, best_line = -1;
    int first_after = -1, first_after_line = 0;
    RsFnLookup *idx = rs_struct_lookup_sync(mod);
    if (idx && idx->buckets && idx->bucket_count) {
        unsigned long long h = rs_fn_hash_name(name, len);
        size_t b = (size_t)h & (idx->bucket_count - 1);
        for (int i = idx->buckets[b]; i >= 0; i = idx->entries[i].next) {
            if ((size_t)i >= mod->struct_count) continue;
            if (idx->entries[i].hash != h) continue;
            const RsStructDef *sd = &mod->structs[i];
            if (!rs_slice_eq(sd->name, sd->name_len, name, len)) continue;
            if (sd->is_prelude) {
                if (found < 0) found = i;
                continue;
            }
            if (sd->placeholder) {
                if (found < 0) found = i;
                continue;
            }
            if (sd->span.line > 0 && rs_lookup_line > 0) {
                if (sd->span.line <= rs_lookup_line) {
                    if (sd->span.line >= best_line) {
                        best = i;
                        best_line = sd->span.line;
                    }
                } else if (first_after < 0 ||
                           sd->span.line < first_after_line) {
                    first_after = i;
                    first_after_line = sd->span.line;
                }
            } else if (found < 0 || mod->structs[found].is_prelude) {
                found = i;
            }
        }
        if (best >= 0) return best;
        if (first_after >= 0) return first_after;
        return found;
    }
    for (size_t i = 0; i < mod->struct_count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        if (!rs_slice_eq(sd->name, sd->name_len, name, len)) continue;
        if (sd->is_prelude) {
            if (found < 0) found = (int)i;
            continue;
        }
        if (sd->placeholder) {
            if (found < 0) found = (int)i;
            continue;
        }
        if (sd->span.line > 0 && rs_lookup_line > 0) {
            if (sd->span.line <= rs_lookup_line) {
                if (sd->span.line >= best_line) {
                    best = (int)i;
                    best_line = sd->span.line;
                }
            } else if (first_after < 0 ||
                       sd->span.line < first_after_line) {
                first_after = (int)i;
                first_after_line = sd->span.line;
            }
        } else if (found < 0 || mod->structs[found].is_prelude) {
            found = (int)i;
        }
    }
    if (best >= 0) return best;
    if (first_after >= 0) return first_after;
    return found;
}

typedef struct {
    CfStr name;
    RsTypeKind kind;
} RsTypeNameEntry;

#define RS_TY_ENTRY(lit, kind) { CF_STR_INIT(lit), (kind) }

static const RsTypeNameEntry k_prim_type_names[] = {
    RS_TY_ENTRY("()",    RS_TY_VOID),
    RS_TY_ENTRY("i8",    RS_TY_I8),
    RS_TY_ENTRY("u8",    RS_TY_U8),
    RS_TY_ENTRY("i16",   RS_TY_I16),
    RS_TY_ENTRY("u16",   RS_TY_U16),
    RS_TY_ENTRY("i32",   RS_TY_I32),
    RS_TY_ENTRY("u32",   RS_TY_U32),
    RS_TY_ENTRY("i64",   RS_TY_I64),
    RS_TY_ENTRY("u64",   RS_TY_U64),
    RS_TY_ENTRY("f32",   RS_TY_F32),
    RS_TY_ENTRY("f64",   RS_TY_F64),
    RS_TY_ENTRY("f16",   RS_TY_F16),
    RS_TY_ENTRY("f128",  RS_TY_F128),
    RS_TY_ENTRY("i128",  RS_TY_I128),
    RS_TY_ENTRY("u128",  RS_TY_U128),
    RS_TY_ENTRY("bool",  RS_TY_BOOL),
    RS_TY_ENTRY("char",  RS_TY_CHAR),
    RS_TY_ENTRY("isize", RS_TY_ISIZE),
    RS_TY_ENTRY("usize", RS_TY_USIZE),
};

/* C ABI aliases (core::ffi / libc prelude). */
static const RsTypeNameEntry k_c_abi_type_names[] = {
    RS_TY_ENTRY("c_char",      RS_TY_I8),
    RS_TY_ENTRY("c_schar",     RS_TY_I8),
    RS_TY_ENTRY("c_uchar",     RS_TY_U8),
    RS_TY_ENTRY("c_short",     RS_TY_I16),
    RS_TY_ENTRY("c_ushort",    RS_TY_U16),
    RS_TY_ENTRY("c_int",       RS_TY_I32),
    RS_TY_ENTRY("c_uint",      RS_TY_U32),
    RS_TY_ENTRY("c_long",      RS_TY_I64),
    RS_TY_ENTRY("c_ulong",     RS_TY_U64),
    RS_TY_ENTRY("c_longlong",  RS_TY_I64),
    RS_TY_ENTRY("c_ulonglong", RS_TY_U64),
    RS_TY_ENTRY("c_float",     RS_TY_F32),
    RS_TY_ENTRY("c_double",    RS_TY_F64),
    RS_TY_ENTRY("c_void",      RS_TY_U8),
    RS_TY_ENTRY("size_t",      RS_TY_USIZE),
    RS_TY_ENTRY("ssize_t",     RS_TY_ISIZE),
    RS_TY_ENTRY("ptrdiff_t",   RS_TY_ISIZE),
    RS_TY_ENTRY("intptr_t",    RS_TY_ISIZE),
    RS_TY_ENTRY("uintptr_t",   RS_TY_USIZE),
    RS_TY_ENTRY("int8_t",      RS_TY_I8),
    RS_TY_ENTRY("int16_t",     RS_TY_I16),
    RS_TY_ENTRY("int32_t",     RS_TY_I32),
    RS_TY_ENTRY("int64_t",     RS_TY_I64),
    RS_TY_ENTRY("uint8_t",     RS_TY_U8),
    RS_TY_ENTRY("uint16_t",    RS_TY_U16),
    RS_TY_ENTRY("uint32_t",    RS_TY_U32),
    RS_TY_ENTRY("uint64_t",    RS_TY_U64),
};

RsTypeKind rs_parse_c_abi_type_name(const char *s, size_t len) {
    if (len < 5 || len > 11) return RS_TY_INFER;
    static uint8_t s_slots[64];
    static bool s_ready = false;
    if (!s_ready) {
        cf_str_index_build(s_slots, sizeof(s_slots) - 1, k_c_abi_type_names,
                           sizeof(k_c_abi_type_names[0]),
                           sizeof(k_c_abi_type_names) / sizeof(k_c_abi_type_names[0]));
        s_ready = true;
    }
    int idx = cf_str_index_find(s_slots, sizeof(s_slots) - 1, k_c_abi_type_names,
                                sizeof(k_c_abi_type_names[0]), cf_str(s, len));
    return idx >= 0 ? k_c_abi_type_names[idx].kind : RS_TY_INFER;
}

RsTypeKind rs_parse_type_name(const char *s, size_t len) {
    if (len < 2 || len > 11) return RS_TY_INFER;
    if (len <= 5) {
        static uint8_t s_prim_slots[64];
        static bool s_prim_ready = false;
        if (!s_prim_ready) {
            cf_str_index_build(s_prim_slots, sizeof(s_prim_slots) - 1,
                               k_prim_type_names, sizeof(k_prim_type_names[0]),
                               sizeof(k_prim_type_names) / sizeof(k_prim_type_names[0]));
            s_prim_ready = true;
        }
        int idx = cf_str_index_find(s_prim_slots, sizeof(s_prim_slots) - 1,
                                    k_prim_type_names, sizeof(k_prim_type_names[0]),
                                    cf_str(s, len));
        if (idx >= 0) return k_prim_type_names[idx].kind;
    }
    return rs_parse_c_abi_type_name(s, len);
}

bool rs_type_is_unresolved(RsTypeKind kind) {
    return kind == RS_TY_INFER || kind == RS_TY_UNKNOWN;
}

RsTypeKind rs_type_unknown(RsModule *mod, RsSpan span, RsShimId shim,
                           const char *reason) {
    if (mod) {
        if (mod->unknown_count == mod->unknown_cap) {
            size_t ncap = mod->unknown_cap ? mod->unknown_cap * 2 : 8;
            RsUnknownNote *notes = (RsUnknownNote *)realloc(
                mod->unknowns, ncap * sizeof(RsUnknownNote));
            if (notes) {
                mod->unknowns = notes;
                mod->unknown_cap = ncap;
            }
        }
        if (mod->unknown_count < mod->unknown_cap) {
            mod->unknowns[mod->unknown_count++] = (RsUnknownNote){
                span, shim, reason
            };
        }
    }
    rs_shim_use(shim, span.line, span.col);
    return RS_TY_UNKNOWN;
}

const char *rs_type_name(RsTypeKind kind) {
    switch (kind) {
    case RS_TY_VOID:  return "()";
    case RS_TY_BOOL:  return "bool";
    case RS_TY_I8:    return "i8";
    case RS_TY_I16:   return "i16";
    case RS_TY_I32:   return "i32";
    case RS_TY_I64:   return "i64";
    case RS_TY_ISIZE: return "isize";
    case RS_TY_U8:    return "u8";
    case RS_TY_U16:   return "u16";
    case RS_TY_U32:   return "u32";
    case RS_TY_CHAR:  return "char";
    case RS_TY_U64:   return "u64";
    case RS_TY_USIZE: return "usize";
    case RS_TY_I128:  return "i128";
    case RS_TY_U128:  return "u128";
    case RS_TY_F32:   return "f32";
    case RS_TY_F64:   return "f64";
    case RS_TY_F16:   return "f16";
    case RS_TY_F128:  return "f128";
    case RS_TY_STRUCT:return "struct";
    case RS_TY_ENUM:  return "enum";
    case RS_TY_ARRAY: return "array";
    case RS_TY_TUPLE: return "tuple";
    case RS_TY_SLICE: return "slice";
    case RS_TY_DYN:   return "dyn";
    case RS_TY_UNKNOWN: return "unknown";
    case RS_TY_INFER:
    default:          return "_";
    }
}

static size_t fmt_append(char *buf, size_t cap, size_t used, const char *text) {
    if (!text) return used;
    size_t n = strlen(text);
    if (buf && cap > 0) {
        if (used < cap - 1) {
            size_t take = n < cap - 1 - used ? n : cap - 1 - used;
            memcpy(buf + used, text, take);
            used += take;
            buf[used] = '\0';
        }
    } else {
        used += n;
    }
    return used;
}
static size_t fmt_append_n(char *buf, size_t cap, size_t used,
                           const char *text, size_t n) {
    if (!text) return used;
    if (buf && cap > 0) {
        if (used < cap - 1) {
            size_t take = n < cap - 1 - used ? n : cap - 1 - used;
            memcpy(buf + used, text, take);
            used += take;
            buf[used] = '\0';
        }
    } else used += n;
    return used;
}
static const char *fmt_short_decl(const char *name, size_t len, size_t *out_len) {
    if (!name) { *out_len = 0; return ""; }
    /* Strip a leading module-mangle prefix `_rs_m<digits>__`. */
    if (len > 5 && memcmp(name, "_rs_m", 5) == 0) {
        size_t p = 5;
        while (p < len && name[p] >= '0' && name[p] <= '9') p++;
        if (p > 5 && p + 2 <= len && name[p] == '_' && name[p + 1] == '_') {
            name += p + 2;
            len -= p + 2;
        }
    }
    *out_len = len;
    return name;
}
int rs_format_type_buf(const RsModule *mod, RsTypeKind ty, int sid,
                       RsTypeKind elem_ty, int elem_sid, size_t array_len,
                       char *buf, size_t cap, int depth) {
    if (buf && cap > 0) buf[0] = '\0';
    if (depth > 10) return snprintf(buf, cap, "...");
    size_t used = 0;
    char tmp[64];
    switch (ty) {
    case RS_TY_INFER: {
        int pi = rs_type_param_sid_index(sid);
        if (pi >= 0) {
            snprintf(tmp, sizeof(tmp), "T#%d", pi);
            return (int)fmt_append(buf, cap, used, tmp);
        }
        return (int)fmt_append(buf, cap, used, "_");
    }
    case RS_TY_VOID: return (int)fmt_append(buf, cap, used, "()");
    case RS_TY_UNKNOWN: return (int)fmt_append(buf, cap, used, "<unknown>");
    case RS_TY_STRUCT:
        if (sid >= 0 && (size_t)sid < mod->struct_count) {
            const RsStructDef *sd = &mod->structs[sid];
            size_t nl = 0;
            const char *nm = fmt_short_decl(sd->name, sd->name_len, &nl);
            used = fmt_append_n(buf, cap, used, nm, nl);
            if (sd->is_instance && sd->template_arg_count > 0 && depth < 10) {
                used = fmt_append(buf, cap, used, "<");
                size_t ac = sd->template_arg_count < 8 ? sd->template_arg_count : 8;
                for (size_t k = 0; k < ac; k++) {
                    if (k) used = fmt_append(buf, cap, used, ", ");
                    char ab[128];
                    rs_format_type_buf(mod, sd->template_args[k],
                                       sd->template_arg_sids[k],
                                       sd->template_arg_elem_types[k],
                                       sd->template_arg_elem_sids[k],
                                       sd->template_arg_array_lens[k], ab,
                                       sizeof(ab), depth + 1);
                    used = fmt_append(buf, cap, used, ab);
                }
                used = fmt_append(buf, cap, used, ">");
            }
            return (int)used;
        }
        return (int)fmt_append(buf, cap, used, "struct");
    case RS_TY_ENUM:
        if (sid >= 0 && (size_t)sid < mod->enum_count) {
            const RsEnumDef *ed = &mod->enums[sid];
            size_t nl = 0;
            const char *nm = fmt_short_decl(ed->name, ed->name_len, &nl);
            used = fmt_append_n(buf, cap, used, nm, nl);
            if (ed->is_instance && ed->template_arg_count > 0 && depth < 10) {
                used = fmt_append(buf, cap, used, "<");
                size_t ac = ed->template_arg_count < 8 ? ed->template_arg_count : 8;
                for (size_t k = 0; k < ac; k++) {
                    if (k) used = fmt_append(buf, cap, used, ", ");
                    char ab[128];
                    rs_format_type_buf(mod, ed->template_args[k],
                                       ed->template_arg_sids[k],
                                       ed->template_arg_elem_types[k],
                                       ed->template_arg_elem_sids[k],
                                       ed->template_arg_array_lens[k], ab,
                                       sizeof(ab), depth + 1);
                    used = fmt_append(buf, cap, used, ab);
                }
                used = fmt_append(buf, cap, used, ">");
            }
            return (int)used;
        }
        return (int)fmt_append(buf, cap, used, "enum");
    case RS_TY_PTR:
        if (sid >= 0 && (size_t)sid < mod->ptr_count) {
            const RsPtrDef *pd = &mod->ptrs[sid];
            if (pd->is_fn) {
                used = fmt_append(buf, cap, used, "fn(");
                for (size_t k = 0; k < pd->fn_arg_count && k < 8; k++) {
                    if (k) used = fmt_append(buf, cap, used, ", ");
                    char ab[128];
                    rs_format_type_buf(mod, pd->fn_arg_types[k],
                                       pd->fn_arg_sids[k], RS_TY_INFER, -1, 0,
                                       ab, sizeof(ab), depth + 1);
                    used = fmt_append(buf, cap, used, ab);
                }
                used = fmt_append(buf, cap, used, ")");
                if (pd->fn_ret_type != RS_TY_VOID) {
                    used = fmt_append(buf, cap, used, " -> ");
                    char rb[128];
                    rs_format_type_buf(mod, pd->fn_ret_type, pd->fn_ret_sid,
                                       RS_TY_INFER, -1, 0, rb, sizeof(rb),
                                       depth + 1);
                    used = fmt_append(buf, cap, used, rb);
                }
                return (int)used;
            }
            if (pd->is_raw)
                used = fmt_append(buf, cap, used, pd->is_mut ? "*mut " : "*const ");
            else if (pd->is_nonnull)
                used = fmt_append(buf, cap, used, "NonNull<");
            else
                used = fmt_append(buf, cap, used, pd->is_mut ? "&mut " : "&");
            char eb[160];
            if (pd->elem_type == RS_TY_ARRAY && pd->arr_elem_type != RS_TY_INFER)
                rs_format_type_buf(mod, RS_TY_ARRAY, -1, pd->arr_elem_type,
                                   pd->arr_elem_sid, pd->arr_len, eb,
                                   sizeof(eb), depth + 1);
            else
                rs_format_type_buf(mod, pd->elem_type, pd->elem_struct_id,
                                   RS_TY_INFER, -1, 0, eb, sizeof(eb),
                                   depth + 1);
            used = fmt_append(buf, cap, used, eb);
            if (pd->is_nonnull) used = fmt_append(buf, cap, used, ">");
            return (int)used;
        }
        return (int)fmt_append(buf, cap, used, "&?");
    case RS_TY_SLICE:
        used = fmt_append(buf, cap, used, "[");
        if (sid >= 0 && (size_t)sid < mod->slice_count) {
            const RsSliceDef *sd = &mod->slices[sid];
            char eb[160];
            rs_format_type_buf(mod, sd->elem_type, sd->elem_struct_id,
                               RS_TY_INFER, -1, 0, eb, sizeof(eb), depth + 1);
            used = fmt_append(buf, cap, used, eb);
        } else {
            used = fmt_append(buf, cap, used, "?");
        }
        used = fmt_append(buf, cap, used, "]");
        return (int)used;
    case RS_TY_ARRAY:
        used = fmt_append(buf, cap, used, "[");
        {
            char eb[160];
            rs_format_type_buf(mod, elem_ty, elem_sid, RS_TY_INFER, -1, 0,
                               eb, sizeof(eb), depth + 1);
            used = fmt_append(buf, cap, used, eb);
        }
        snprintf(tmp, sizeof(tmp), "; %zu]", array_len);
        used = fmt_append(buf, cap, used, tmp);
        return (int)used;
    case RS_TY_TUPLE:
        used = fmt_append(buf, cap, used, "(");
        if (sid >= 0 && (size_t)sid < mod->tuple_count) {
            const RsTupleDef *td = &mod->tuples[sid];
            for (size_t k = 0; k < td->count && k < RS_MAX_TUPLE; k++) {
                if (k) used = fmt_append(buf, cap, used, ", ");
                char eb[160];
                rs_format_type_buf(mod, td->types[k], td->struct_ids[k],
                                   td->elem_types[k], td->elem_struct_ids[k],
                                   td->array_lens[k], eb, sizeof(eb), depth + 1);
                used = fmt_append(buf, cap, used, eb);
            }
            if (td->count == 1) used = fmt_append(buf, cap, used, ",");
        }
        used = fmt_append(buf, cap, used, ")");
        return (int)used;
    case RS_TY_DYN:
        used = fmt_append(buf, cap, used, "dyn ");
        if (sid >= 0 && (size_t)sid < mod->dyn_count) {
            const RsDynDef *dd = &mod->dyns[sid];
            size_t nl = 0;
            const char *nm = fmt_short_decl(dd->trait_name, dd->trait_len, &nl);
            used = fmt_append_n(buf, cap, used, nm, nl);
            if (dd->is_mut) used = fmt_append(buf, cap, used, " /*mut*/");
        }
        return (int)used;
    default:
        return (int)fmt_append(buf, cap, used, rs_type_name(ty));
    }
}

static void stable_hash_bytes(uint64_t *h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) {
        *h ^= (uint64_t)b[i];
        *h *= 1099511628211ULL;
    }
}

static void stable_hash_u64(uint64_t *h, uint64_t v) {
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)(v >> (i * 8));
    stable_hash_bytes(h, b, 8);
}

static void stable_hash_type(const RsModule *mod, uint64_t *h,
                             RsTypeKind ty, int sid,
                             RsTypeKind elem_ty, int elem_sid,
                             size_t arr_len, size_t arr_inner_len,
                             int depth) {
    if (depth > 12) { stable_hash_u64(h, 0xdeadbeefULL); return; }
    unsigned char tag = (unsigned char)ty;
    stable_hash_bytes(h, &tag, 1);
    if ((ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count)) {
        const RsStructDef *sd = &mod->structs[sid];
        stable_hash_u64(h, (uint64_t)sd->name_len);
        stable_hash_bytes(h, sd->name, sd->name_len);
        return;
    }
    if ((ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count)) {
        const RsEnumDef *ed = &mod->enums[sid];
        stable_hash_u64(h, (uint64_t)ed->name_len);
        stable_hash_bytes(h, ed->name, ed->name_len);
        return;
    }
    if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count) {
        const RsPtrDef *pd = &mod->ptrs[sid];
        unsigned char flags = (unsigned char)((pd->is_mut ? 1 : 0) |
                                              (pd->is_fn ? 2 : 0) |
                                              (pd->is_atomic ? 4 : 0));
        stable_hash_bytes(h, &flags, 1);
        if (pd->is_fn) {
            stable_hash_u64(h, (uint64_t)pd->fn_arg_count);
            for (size_t i = 0; i < pd->fn_arg_count && i < 8; i++)
                stable_hash_type(mod, h, pd->fn_arg_types[i],
                                 pd->fn_arg_sids[i], RS_TY_INFER, -1, 0, 0,
                                 depth + 1);
            stable_hash_type(mod, h, pd->fn_ret_type, pd->fn_ret_sid,
                             RS_TY_INFER, -1, 0, 0, depth + 1);
        } else {
            stable_hash_type(mod, h, pd->elem_type, pd->elem_struct_id,
                             RS_TY_INFER, -1, 0, 0, depth + 1);
        }
        return;
    }
    if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count) {
        const RsSliceDef *sl = &mod->slices[sid];
        unsigned char m = (unsigned char)((sl->is_mut ? 1 : 0) |
                                          (sl->is_str ? 2 : 0));
        stable_hash_bytes(h, &m, 1);
        stable_hash_type(mod, h, sl->elem_type, sl->elem_struct_id,
                         RS_TY_INFER, -1, 0, 0, depth + 1);
        return;
    }
    if (ty == RS_TY_TUPLE && sid >= 0 && (size_t)sid < mod->tuple_count) {
        const RsTupleDef *td = &mod->tuples[sid];
        stable_hash_u64(h, (uint64_t)td->count);
        for (size_t i = 0; i < td->count && i < RS_MAX_TUPLE; i++)
            stable_hash_type(mod, h, td->types[i], td->struct_ids[i],
                             td->elem_types[i], td->elem_struct_ids[i],
                             td->array_lens[i], td->array_inner_lens[i],
                             depth + 1);
        return;
    }
    if (ty == RS_TY_DYN && sid >= 0 && (size_t)sid < mod->dyn_count) {
        const RsDynDef *dd = &mod->dyns[sid];
        stable_hash_u64(h, (uint64_t)dd->trait_len);
        stable_hash_bytes(h, dd->trait_name, dd->trait_len);
        unsigned char flags = (unsigned char)((dd->is_mut ? 1 : 0) |
                                              (dd->is_fn ? 2 : 0));
        stable_hash_bytes(h, &flags, 1);
        if (dd->is_fn) {
            stable_hash_u64(h, (uint64_t)dd->fn_arg_count);
            for (size_t i = 0; i < dd->fn_arg_count && i < 8; i++)
                stable_hash_type(mod, h, dd->fn_arg_types[i],
                                 dd->fn_arg_sids[i], RS_TY_INFER, -1, 0, 0,
                                 depth + 1);
            stable_hash_type(mod, h, dd->fn_ret_type, dd->fn_ret_sid,
                             RS_TY_INFER, -1, 0, 0, depth + 1);
        }
        stable_hash_u64(h, (uint64_t)dd->assoc_count);
        for (size_t i = 0; i < dd->assoc_count && i < 4; i++) {
            stable_hash_u64(h, (uint64_t)dd->assoc_lens[i]);
            stable_hash_bytes(h, dd->assoc_names[i], dd->assoc_lens[i]);
            stable_hash_type(mod, h, dd->assoc_types[i], dd->assoc_sids[i],
                             dd->assoc_elem_types[i], dd->assoc_elem_sids[i],
                             dd->assoc_array_lens[i],
                             dd->assoc_array_inner_lens[i], depth + 1);
        }
        return;
    }
    if (ty == RS_TY_ARRAY) {
        stable_hash_u64(h, (uint64_t)arr_len);
        stable_hash_u64(h, (uint64_t)arr_inner_len);
        stable_hash_type(mod, h, elem_ty, elem_sid,
                         RS_TY_INFER, -1, 0, 0, depth + 1);
        return;
    }
    if (ty == RS_TY_INFER) {
        int pi = rs_type_param_sid_index(sid);
        if (pi >= 0) {
            stable_hash_u64(h, (uint64_t)pi + 1);
            return;
        }
    }
    stable_hash_u64(h, (uint64_t)(uint32_t)sid);
}

int rs_stable_type_suffix(const RsModule *mod, char *buf, size_t cap,
                          RsTypeKind ty, int sid,
                          RsTypeKind elem_ty, int elem_sid,
                          size_t arr_len, size_t arr_inner_len) {
    if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0) {
        const char *n = ty == RS_TY_STRUCT ? mod->structs[sid].name
                                           : mod->enums[sid].name;
        size_t l = ty == RS_TY_STRUCT ? mod->structs[sid].name_len
                                      : mod->enums[sid].name_len;
        return snprintf(buf, cap, "%.*s", (int)l, n);
    }
    if (ty == RS_TY_PTR || ty == RS_TY_SLICE || ty == RS_TY_TUPLE ||
        ty == RS_TY_DYN || ty == RS_TY_ARRAY) {
        uint64_t h = 1469598103934665603ULL;
        stable_hash_type(mod, &h, ty, sid, elem_ty, elem_sid,
                         arr_len, arr_inner_len, 0);
        const char *pfx = ty == RS_TY_PTR ? "ptr" :
                          ty == RS_TY_SLICE ? "slice" :
                          ty == RS_TY_TUPLE ? "tuple" :
                          ty == RS_TY_DYN ? "dyn" : "array";
        return snprintf(buf, cap, "%s_%016llx", pfx,
                        (unsigned long long)h);
    }
    return snprintf(buf, cap, "%s", rs_type_name(ty));
}

static void dump_indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) fputs("    ", out);
}

static const char *bin_op_str(RsBinaryOp op) {
    switch (op) {
    case RS_BIN_ADD: return "+"; case RS_BIN_SUB: return "-";
    case RS_BIN_MUL: return "*"; case RS_BIN_DIV: return "/";
    case RS_BIN_MOD: return "%"; case RS_BIN_BITAND: return "&";
    case RS_BIN_BITOR: return "|"; case RS_BIN_BITXOR: return "^";
    case RS_BIN_SHL: return "<<"; case RS_BIN_SHR: return ">>";
    case RS_BIN_EQ: return "=="; case RS_BIN_NEQ: return "!=";
    case RS_BIN_LT: return "<"; case RS_BIN_LE: return "<=";
    case RS_BIN_GT: return ">"; case RS_BIN_GE: return ">=";
    case RS_BIN_AND: return "&&"; case RS_BIN_OR: return "||";
    }
    return "?";
}

static void dump_block(const RsBlock *blk, FILE *out, int depth);

static void dump_expr(const RsExpr *e, FILE *out, int depth) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
        fprintf(out, "%llu", (unsigned long long)e->u.int_lit.val);
        break;
    case RS_EXPR_FLOAT:
        if (e->u.float_lit.exact) fputs(e->u.float_lit.exact, out);
        else fprintf(out, "%g", e->u.float_lit.val);
        break;
    case RS_EXPR_BOOL:
        fputs(e->u.bool_val ? "true" : "false", out);
        break;
    case RS_EXPR_STR:
        fprintf(out, "\"%.*s\"", (int)e->u.str_lit.len, e->u.str_lit.ptr);
        break;
    case RS_EXPR_VAR:
        fwrite(e->u.var.name, 1, e->u.var.len, out);
        break;
    case RS_EXPR_AT_PATTERN:
        fprintf(out, "(@%.*s ", (int)e->u.at_pattern.name_len, e->u.at_pattern.name);
        dump_expr(e->u.at_pattern.subpat, out, depth + 1);
        fputc(')', out);
        break;
    case RS_EXPR_UNARY:
        fputs(e->u.unary.op == RS_UN_NEG ? "-" :
                     e->u.unary.op == RS_UN_NOT ? "!" : "~", out);
        dump_expr(e->u.unary.operand, out, depth);
        break;
    case RS_EXPR_BINARY:
        fputc('(', out);
        dump_expr(e->u.binary.lhs, out, depth);
        fprintf(out, " %s ", bin_op_str(e->u.binary.op));
        dump_expr(e->u.binary.rhs, out, depth);
        fputc(')', out);
        break;
    case RS_EXPR_CAST:
        fputc('(', out);
        dump_expr(e->u.cast.expr, out, depth);
        fprintf(out, " as %s)", rs_type_name(e->u.cast.target));
        break;
    case RS_EXPR_CALL:
        fwrite(e->u.call.name, 1, e->u.call.name_len, out);
        fputc('(', out);
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.call.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_PRINTLN:
        fprintf(out, "println!(\"%.*s\"", (int)e->u.println.fmt_len, e->u.println.fmt);
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            fputs(", ", out);
            dump_expr(e->u.println.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_IF:
        fputs("if ", out);
        dump_expr(e->u.if_expr.cond, out, depth);
        fputs(" ", out);
        dump_block(&e->u.if_expr.then_blk, out, depth);
        if (e->u.if_expr.has_else) {
            fputs(" else ", out);
            dump_block(&e->u.if_expr.else_blk, out, depth);
        }
        break;
    case RS_EXPR_SIZEOF:
        fputs("size_of::<", out);
        fputs(rs_type_name(e->elem_type), out);
        fputs(">()", out);
        break;
    case RS_EXPR_ALIGNOF:
        fputs("align_of::<", out);
        fputs(rs_type_name(e->elem_type), out);
        fputs(">()", out);
        break;
    case RS_EXPR_OFFSETOF:
        fputs("offset_of!(", out);
        fputs(rs_type_name(e->elem_type), out);
        for (size_t i = 0; i < e->u.offset_of.count; i++) {
            const RsFieldSel *sel = &e->u.offset_of.sels[i];
            if (sel->is_index) fprintf(out, ".%zu", sel->index);
            else fprintf(out, ".%.*s", (int)sel->name_len, sel->name);
        }
        fputs(")", out);
        break;
    case RS_EXPR_SIZEOF_VAL:
        fputs("size_of_val(", out);
        dump_expr(e->u.sizeof_val.expr, out, depth);
        fputc(')', out);
        break;
    case RS_EXPR_ALIGN_VAL:
        fputs("align_of_val(", out);
        dump_expr(e->u.sizeof_val.expr, out, depth);
        fputc(')', out);
        break;
    case RS_EXPR_STRUCT_LIT:
        fwrite(e->u.struct_lit.name, 1, e->u.struct_lit.name_len, out);
        fputs(" { ", out);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            if (i) fputs(", ", out);
            fwrite(e->u.struct_lit.fields[i].name, 1, e->u.struct_lit.fields[i].name_len, out);
            fputs(": ", out);
            dump_expr(e->u.struct_lit.fields[i].value, out, depth);
        }
        fputs(" }", out);
        break;
    case RS_EXPR_FIELD:
        dump_expr(e->u.field.base, out, depth);
        fputc('.', out);
        fwrite(e->u.field.name, 1, e->u.field.name_len, out);
        break;
    case RS_EXPR_ARRAY_LIT:
        fputc('[', out);
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.array_lit.elems.items[i], out, depth);
        }
        fputc(']', out);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        fputc('[', out);
        dump_expr(e->u.array_repeat.val, out, depth);
        fprintf(out, "; %zu]", e->u.array_repeat.count);
        break;
    case RS_EXPR_VEC_LIT:
        fputs("vec![", out);
        if (e->u.vec_lit.is_repeat) {
            dump_expr(e->u.vec_lit.repeat_val, out, depth);
            fputs("; ", out);
            dump_expr(e->u.vec_lit.repeat_count, out, depth);
        } else {
            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++) {
                if (i) fputs(", ", out);
                dump_expr(e->u.vec_lit.elems.items[i], out, depth);
            }
        }
        fputc(']', out);
        break;
    case RS_EXPR_INDEX:
        dump_expr(e->u.index.base, out, depth);
        fputc('[', out);
        dump_expr(e->u.index.index, out, depth);
        fputc(']', out);
        break;
    case RS_EXPR_PATH:
        fwrite(e->u.path.type_name, 1, e->u.path.type_len, out);
        fputs("::", out);
        fwrite(e->u.path.member, 1, e->u.path.member_len, out);
        if (e->u.path.is_call) {
            fputc('(', out);
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                if (i) fputs(", ", out);
                dump_expr(e->u.path.args.items[i], out, depth);
            }
            fputc(')', out);
        }
        if (e->u.path.is_struct_lit) {
            fputs(" { ", out);
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                if (i) fputs(", ", out);
                fwrite(e->u.path.fields[i].name, 1, e->u.path.fields[i].name_len, out);
                fputs(": ", out);
                dump_expr(e->u.path.fields[i].value, out, depth);
            }
            fputc('}', out);
        }
        break;
    case RS_EXPR_MATCH:
        fputs("match ", out);
        dump_expr(e->u.match_expr.subject, out, depth);
        fputs(" { ... }", out);
        break;
    case RS_EXPR_METHOD_CALL:
        dump_expr(e->u.method_call.receiver, out, depth);
        fputc('.', out);
        fwrite(e->u.method_call.name, 1, e->u.method_call.name_len, out);
        fputc('(', out);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.method_call.args.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_TUPLE_LIT:
        fputc('(', out);
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++) {
            if (i) fputs(", ", out);
            dump_expr(e->u.tuple_lit.elems.items[i], out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_TUPLE_INDEX:
        dump_expr(e->u.tuple_index.base, out, depth);
        fprintf(out, ".%zu", e->u.tuple_index.index);
        break;
    case RS_EXPR_BORROW:
        fputc('&', out);
        dump_expr(e->u.borrow.expr, out, depth);
        break;
    case RS_EXPR_BSTR:
        fprintf(out, "b\"%.*s\"", (int)e->u.bstr_lit.len, e->u.bstr_lit.ptr);
        break;
    case RS_EXPR_AWAIT:
        fprintf(out, "await ");
        dump_expr(e->u.await_expr.expr, out, depth);
        break;
    case RS_EXPR_TRY:
        dump_expr(e->u.try_expr.expr, out, depth);
        fputc('?', out);
        break;
    case RS_EXPR_ASSERT:
        fputs("assert!(", out);
        dump_expr(e->u.assert_expr.cond, out, depth);
        if (e->u.assert_expr.msg) {
            fputs(", ", out);
            dump_expr(e->u.assert_expr.msg, out, depth);
        }
        fputc(')', out);
        break;
    case RS_EXPR_DEFAULT:
        fputs("default()", out);
        break;
    case RS_EXPR_RANGE:
        if (e->u.range_expr.lo) dump_expr(e->u.range_expr.lo, out, depth);
        fputs("..", out);
        if (e->u.range_expr.hi) dump_expr(e->u.range_expr.hi, out, depth);
        break;
    }
}

static void dump_stmt(const RsStmt *s, FILE *out, int depth) {
    dump_indent(out, depth);
    switch (s->kind) {
    case RS_STMT_LET:
        fputs(s->u.let_s.is_mut ? "let mut " : "let ", out);
        fwrite(s->u.let_s.name, 1, s->u.let_s.name_len, out);
        if (s->u.let_s.type != RS_TY_INFER)
            fprintf(out, ": %s", rs_type_name(s->u.let_s.type));
        if (s->u.let_s.init) {
            fputs(" = ", out);
            dump_expr(s->u.let_s.init, out, depth);
        }
        fputs(";\n", out);
        break;
    case RS_STMT_ASSIGN:
        fwrite(s->u.assign_s.name, 1, s->u.assign_s.name_len, out);
        if (s->u.assign_s.field) {
            fputc('.', out);
            fwrite(s->u.assign_s.field, 1, s->u.assign_s.field_len, out);
        }
        fputs(" = ", out);
        dump_expr(s->u.assign_s.value, out, depth);
        fputs(";\n", out);
        break;
    case RS_STMT_EXPR:
        dump_expr(s->u.expr, out, depth);
        fputs(";\n", out);
        break;
    case RS_STMT_RETURN:
        fputs("return", out);
        if (s->u.ret_expr) { fputc(' ', out); dump_expr(s->u.ret_expr, out, depth); }
        fputs(";\n", out);
        break;
    case RS_STMT_IF:
        fputs("if ", out);
        dump_expr(s->u.if_s.cond, out, depth);
        fputc(' ', out);
        dump_block(&s->u.if_s.then_blk, out, depth);
        if (s->u.if_s.has_else) {
            fputs(" else ", out);
            dump_block(&s->u.if_s.else_blk, out, depth);
        }
        fputc('\n', out);
        break;
    case RS_STMT_WHILE:
        fputs("while ", out);
        dump_expr(s->u.while_s.cond, out, depth);
        fputc(' ', out);
        dump_block(&s->u.while_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_FOR:
        fputs("for ", out);
        fwrite(s->u.for_s.var, 1, s->u.for_s.var_len, out);
        fputs(" in ", out);
        dump_expr(s->u.for_s.start, out, depth);
        fputs(s->u.for_s.inclusive ? "..=" : "..", out);
        dump_expr(s->u.for_s.end, out, depth);
        fputc(' ', out);
        dump_block(&s->u.for_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_LOOP:
        fputs("loop ", out);
        dump_block(&s->u.loop_s.body, out, depth);
        fputc('\n', out);
        break;
    case RS_STMT_BREAK: fputs("break;\n", out); break;
    case RS_STMT_CONTINUE: fputs("continue;\n", out); break;
    case RS_STMT_BLOCK:
        dump_block(&s->u.block_s, out, depth);
        fputc('\n', out);
        break;
    }
}

static void dump_block(const RsBlock *blk, FILE *out, int depth) {
    fputs("{\n", out);
    for (size_t i = 0; i < blk->count; i++) dump_stmt(blk->items[i], out, depth + 1);
    if (blk->tail) {
        dump_indent(out, depth + 1);
        dump_expr(blk->tail, out, depth + 1);
        fputc('\n', out);
    }
    dump_indent(out, depth);
    fputc('}', out);
}

void rs_ast_dump(const RsModule *mod, FILE *out) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        fputs("fn ", out);
        fwrite(fn->name, 1, fn->name_len, out);
        fputc('(', out);
        for (size_t j = 0; j < fn->param_count; j++) {
            if (j) fputs(", ", out);
            fwrite(fn->params[j].name, 1, fn->params[j].name_len, out);
            fprintf(out, ": %s", rs_type_name(fn->params[j].type));
        }
        fputc(')', out);
        if (fn->ret_type != RS_TY_VOID)
            fprintf(out, " -> %s", rs_type_name(fn->ret_type));
        fputc(' ', out);
        dump_block(&fn->body, out, 0);
        fputc('\n', out);
    }
}
