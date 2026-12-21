#include "exc_core.h"

void *cfrt_exc_create(void) {
    CfExcStack *s = (CfExcStack *)calloc(1, sizeof(CfExcStack));
    if (!s) abort();
    return s;
}

void cfrt_exc_free(void *stack) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s) return;
    free(s->frames);
    free(s);
}

void cfrt_exc_set_hooks(void *stack, void *unwind_fn, void *root_restore_fn, void *root_ctx) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s) return;
    s->unwind = (CfExcUnwindFn)unwind_fn;
    s->root_restore = (CfExcRootRestoreFn)root_restore_fn;
    s->root_ctx = root_ctx;
}

void cfrt_exc_push(void *stack, void *env, uint64_t root_depth) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s) abort();
    if (s->depth == s->cap) {
        uint64_t ncap = s->cap ? s->cap * 2u : 16u;
        CfExcFrame *grown = (CfExcFrame *)realloc(s->frames, (size_t)ncap * sizeof(CfExcFrame));
        if (!grown) abort();
        s->frames = grown;
        s->cap = ncap;
    }
    s->frames[s->depth].env = env;
    s->frames[s->depth].root_depth = root_depth;
    s->depth++;
}

void cfrt_exc_pop(void *stack) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s || s->depth == 0) return;
    s->depth--;
}

void cfrt_exc_throw(void *stack, uint64_t tag, void *payload) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s || s->depth == 0) abort();
    s->cur_tag = tag;
    s->cur_payload = payload;
    CfExcFrame f = s->frames[--s->depth];
    if (s->root_restore) s->root_restore(s->root_ctx, f.root_depth);
    if (s->unwind && f.env) s->unwind(f.env);
    abort();
}

uint64_t cfrt_exc_current_tag(void *stack) {
    CfExcStack *s = (CfExcStack *)stack;
    return s ? s->cur_tag : 0u;
}

void *cfrt_exc_current_payload(void *stack) {
    CfExcStack *s = (CfExcStack *)stack;
    return s ? s->cur_payload : (void *)0;
}

void cfrt_exc_clear(void *stack) {
    CfExcStack *s = (CfExcStack *)stack;
    if (!s) return;
    s->cur_tag = 0u;
    s->cur_payload = (void *)0;
}
