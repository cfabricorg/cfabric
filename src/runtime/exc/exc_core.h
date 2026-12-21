/* Shared CFabric exception frame stack core.
 *
 * Language-agnostic: stores a dynamic stack of try/catch/finally handler
 * frames (tag, payload, saved GC shadow-root depth, and opaque jmp_buf/env
 * pointer). A frontend installs its own unwind callback (typically a wrapper
 * around longjmp or platform _longjmp) via cfrt_exc_set_unwind(). */
#ifndef CF_RT_EXC_CORE_H
#define CF_RT_EXC_CORE_H

typedef void (*CfExcUnwindFn)(void *env);
typedef void (*CfExcRootRestoreFn)(void *ctx, uint64_t depth);

typedef struct CfExcFrame {
    void *env;
    uint64_t root_depth;
} CfExcFrame;

typedef struct CfExcStack {
    CfExcFrame *frames;
    uint64_t depth;
    uint64_t cap;
    uint64_t cur_tag;
    void *cur_payload;
    CfExcUnwindFn unwind;
    CfExcRootRestoreFn root_restore;
    void *root_ctx;
} CfExcStack;

#endif
