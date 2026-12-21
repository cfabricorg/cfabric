/* Shared CFabric cooperative async/await scheduler CORE runtime.
 *
 * Language-agnostic task/event-loop layer built directly on cfrt_fiber_*
 * for Python asyncio, TypeScript Promises, Wren/Lua coroutines, and Rust async.
 *
 * Entry points:
 *   cfrt_async_spawn(entry, arg)      -> allocate a suspended async task
 *   cfrt_async_run(task)              -> drive scheduler until task completes
 *   cfrt_async_await(task)            -> yield until task finishes, return result
 *   cfrt_async_yield_now()            -> yield one scheduler turn
 *   cfrt_async_done(task)             -> 1 if completed, else 0
 *   cfrt_async_result(task)           -> completed task return value */

#include "async_core.h"

typedef struct CfAsyncQueue {
    CfAsyncTask **items;
    uint64_t count;
    uint64_t cap;
    CfAsyncTask *current;
} CfAsyncQueue;

static CfAsyncQueue g_cf_async_q = { (CfAsyncTask **)0, 0u, 0u, (CfAsyncTask *)0 };

static void cf_async_enqueue(CfAsyncTask *t) {
    if (!t || t->done) return;
    if (g_cf_async_q.count == g_cf_async_q.cap) {
        uint64_t ncap = g_cf_async_q.cap ? g_cf_async_q.cap * 2u : 16u;
        CfAsyncTask **ni = (CfAsyncTask **)realloc(g_cf_async_q.items,
                                                   (size_t)ncap * sizeof(CfAsyncTask *));
        if (!ni) abort();
        g_cf_async_q.items = ni;
        g_cf_async_q.cap = ncap;
    }
    g_cf_async_q.items[g_cf_async_q.count++] = t;
}

static CfAsyncTask *cf_async_dequeue(void) {
    if (!g_cf_async_q.count) return (CfAsyncTask *)0;
    CfAsyncTask *t = g_cf_async_q.items[0];
    for (uint64_t i = 1u; i < g_cf_async_q.count; i++)
        g_cf_async_q.items[i - 1u] = g_cf_async_q.items[i];
    g_cf_async_q.count--;
    return t;
}

void *cfrt_async_spawn(void *entry, void *arg) {
    CfAsyncTask *t = (CfAsyncTask *)calloc(1, sizeof(CfAsyncTask));
    if (!t) abort();
    t->entry = entry;
    t->arg = arg;
    t->wait_fd = -1;
    t->fiber = cfrt_fiber_create(entry, t, 65536u);
    cf_async_enqueue(t);
    return t;
}

uint64_t cfrt_async_done(void *task_ptr) {
    CfAsyncTask *t = (CfAsyncTask *)task_ptr;
    return (t && t->done) ? 1u : 0u;
}

uint64_t cfrt_async_result(void *task_ptr) {
    CfAsyncTask *t = (CfAsyncTask *)task_ptr;
    return t ? t->result : 0u;
}

void cfrt_async_yield_now(void) {
    if (g_cf_async_q.current) {
        (void)cfrt_fiber_yield((void *)0);
    }
}

uint64_t cfrt_async_await(void *task_ptr) {
    CfAsyncTask *target = (CfAsyncTask *)task_ptr;
    if (!target) return 0u;
    while (!target->done) {
        if (g_cf_async_q.current) {
            (void)cfrt_fiber_yield((void *)0);
        } else {
            CfAsyncTask *next = cf_async_dequeue();
            if (!next) break;
            if (next->done) continue;
            g_cf_async_q.current = next;
            void *res = cfrt_fiber_resume(next->fiber, next->arg);
            g_cf_async_q.current = (CfAsyncTask *)0;
            if (cfrt_fiber_done(next->fiber)) {
                next->done = 1u;
                next->result = (uint64_t)(uintptr_t)res;
            } else {
                cf_async_enqueue(next);
            }
        }
    }
    return target->result;
}

uint64_t cfrt_async_run(void *root_ptr) {
    CfAsyncTask *root = (CfAsyncTask *)root_ptr;
    if (!root) return 0u;
    return cfrt_async_await(root);
}
