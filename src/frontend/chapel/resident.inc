/* Only pointwise accesses are accepted. Adjacent loops can therefore
 * share a thread and its scalar values unless their block sizes conflict.
 * Validate the entire program before CUDA init. */
#if defined(__linux__)
#include "gpu/cuda_driver.h"

enum { RESIDENT_ARRAYS = 16, RESIDENT_LOOPS = 64 };
typedef struct {
    char name[32];
    char *ptx;
    unsigned threads, loads, stores;
    Stmt *first, *last;
    void *module, *function;
} ResidentKernel;

typedef struct {
    Symbol *arrays[RESIDENT_ARRAYS], *values[RESIDENT_ARRAYS];
    unsigned count, length, stages, buffers, zero;
    ResidentKernel kernels[RESIDENT_LOOPS];
    Stmt *outputs;
} Resident;

static unsigned resident_array(Parser *p, Resident *r, Expr *e) {
    if (e && e->kind == INDEX)
        for (unsigned i = 0; i < r->count; i++)
            if (r->arrays[i] == e->symbol) return i;
    ch_error(p, e ? e->token : p->token, "expected an indexed GPU-local array");
}

/* Return the set of inputs and give each element a thread-local scalar.
 * Readback expressions keep their original array symbols. */
static unsigned resident_expr(Parser *p, Resident *r, Symbol *iv, Expr *e) {
    switch (e->kind) {
    case LITERAL: return 0;
    case VARIABLE:
        if (e->symbol == iv) return 0;
        break;
    case INDEX: {
        unsigned i = resident_array(p, r, e);
        if (e->left->kind != VARIABLE || e->left->symbol != iv) break;
        e->kind = VARIABLE;
        e->symbol = r->values[i];
        e->left = NULL;
        return 1u << i;
    }
    case BINARY: {
        unsigned left = resident_expr(p, r, iv, e->left);
        return left | resident_expr(p, r, iv, e->right);
    }
    case CAST: case UNARY:
        return resident_expr(p, r, iv, e->left);
    default: break;
    }
    ch_error(p, e->token, "GPU locale loops require pointwise expressions indexed by the loop variable");
}

static void resident_kernel(Parser *p, Resident *r, ResidentKernel *kernel) {
    if (!kernel->threads) kernel->threads = 128;
    int index = kernel->first->indices[0]->id;
    emit(p, "void %s(", kernel->name);
    for (unsigned i = 0; i < r->count; i++)
        emit(p, "%s%s *a%u", i ? ", " : "", ctype(p, r->arrays[i]->type), i);
    emit(p, ") { long long lo%d_0 = 0; for (long long v%d = __cf_tid(); "
            "v%d < %u; v%d += __cf_grid_threads()) {\n",
         kernel->first->domain->id, index, index, r->length, index);
    for (unsigned i = 0; i < r->count; i++) {
        emit(p, "%s v%d = ", ctype(p, r->arrays[i]->type), r->values[i]->id);
        if (kernel->loads & (1u << i)) emit(p, "a%u[v%d];\n", i, index);
        else emit(p, "0;\n");
    }
    for (Stmt *s = kernel->first; ; s = s->next) {
        if (s != kernel->first) emit(p, "long long v%d = v%d;\n", s->indices[0]->id, index);
        statements(p, s->body);
        if (s == kernel->last) break;
    }
    for (unsigned i = 0; i < r->count; i++)
        if (kernel->stores & (1u << i)) emit(p, "a%u[v%d] = v%d;\n", i, index, r->values[i]->id);
    emit(p, "} }\n");
}

static void resident_program(Parser *p, Resident *r, Stmt *on) {
    Stmt *s = on->body;
    Domain *d = s && s->kind == DECL && !s->symbol->type ? s->domain : NULL;
    if (!d || d->rank != 1 || d->inclusive[0] || strcmp(ch_eval(p, d->lo[0], I64)->token.text, "0"))
        ch_error(p, on->token, "expected a local GPU domain {0..<n}");
    long long n = strtoll(ch_eval(p, d->hi[0], I64)->token.text, NULL, 10);
    if (n < 0 || n > INT32_MAX) ch_error(p, s->token, "invalid GPU domain size");
    r->length = n;
    for (s = s->next; s && s->kind == DECL; s = s->next) {
        for (Symbol *a = s->symbol; a; a = a->next_array) {
            if (a->domain != d || a->type < I32 || r->count == RESIDENT_ARRAYS)
                ch_error(p, a->name, "expected up to 16 numeric arrays over the GPU domain");
            Symbol *value = ch_alloc(p, sizeof(*value));
            *value = (Symbol){.id=++p->next_id, .type=a->type};
            r->values[r->count] = value;
            r->arrays[r->count++] = a;
        }
    }
    unsigned loops = 0;
    ResidentKernel *kernel = NULL;
    for (; s && s->kind == FOR_STMT; s = s->next) {
        if (s->domain != d || !s->indices[0] || !strcmp(s->token.text, "for") ||
            s->iterations || !s->body || ++loops > RESIDENT_LOOPS)
            ch_error(p, s->token, "expected up to 64 forall or foreach loops over the GPU domain");
        if (!kernel || (s->block_size && kernel->threads && kernel->threads != s->block_size)) {
            kernel = &r->kernels[r->stages];
            snprintf(kernel->name, sizeof(kernel->name), "ch_stage%u", r->stages++);
            kernel->first = s;
        }
        kernel->last = s;
        if (s->block_size) kernel->threads = s->block_size;
        Symbol *iv = s->indices[0];
        for (Stmt *store = s->body; store; store = store->next) {
            if (store->kind != ASSIGN || !store->target || store->target->kind != INDEX)
                ch_error(p, store->token, "expected GPU-local element assignment");
            unsigned dst = resident_expr(p, r, iv, store->target);
            unsigned src = resident_expr(p, r, iv, store->value);
            if (strcmp(store->token.text, "=")) src |= dst;
            kernel->loads |= src & ~kernel->stores;
            kernel->stores |= dst;
        }
    }
    if (!r->stages) ch_error(p, on->token, "expected GPU locale forall or foreach");
    r->outputs = s;
    for (; s; s = s->next) {
        if (s->kind != OUTPUT) ch_error(p, s->token, "expected writeln after GPU locale loops");
        r->buffers |= 1u << resident_array(p, r, s->value);
        s->value->left = ch_eval(p, s->value->left, I64);
        long long index = strtoll(s->value->left->token.text, NULL, 10);
        if (index < 0 || index >= n) ch_error(p, s->token, "GPU readback outside array bounds");
    }
    /* Keep a device buffer only for a value read across a launch boundary
     * or by the host. A read before the first assignment sees Chapel zero. */
    unsigned live = r->buffers;
    for (unsigned k = r->stages; k-- > 0;) {
        ResidentKernel *stage = &r->kernels[k];
        stage->stores &= live;
        live = (live & ~stage->stores) | stage->loads;
        r->buffers |= stage->stores;
    }
    emit(p, "extern unsigned long long __cf_tid(void); extern unsigned long long __cf_grid_threads(void);\n");
    unsigned written = 0;
    for (unsigned k = 0; k < r->stages; k++) {
        ResidentKernel *stage = &r->kernels[k];
        stage->loads &= written;
        written |= stage->stores;
        resident_kernel(p, r, stage);
    }
    r->zero = r->buffers & ~written;
    cf_gpu_set_kernel_filter(r->kernels[0].name);
    cf_compile_pipeline(p->code);
    for (unsigned k = 0; k < r->stages; k++) {
        cf_gpu_set_kernel_filter(r->kernels[k].name);
        g_cf.gpu_required_threads = r->kernels[k].threads;
        cf_gpu_emit_source();
        r->kernels[k].ptx = ch_alloc(p, cf_gpu_source_len() + 1);
        memcpy(r->kernels[k].ptx, cf_gpu_source(), cf_gpu_source_len() + 1);
    }
    g_cf.gpu_required_threads = 0;
}

#define RES_CUDA(call) do { int rc = (call); if (rc) \
    cf_die(0, "Chapel GPU locale: %s failed (CUDA error %d)", #call, rc); } while (0)

static void resident_launch(Parser *p, Resident *r, int ordinal) {
    CfCudaDriver cu;
    void *lib, *context;
    const char *error = cf_cuda_driver_open(&cu, &lib);
    if (error) cf_die(0, "%s", error);
    int (*zero)(CfCudaPtr, unsigned char, size_t) = dlsym(lib, "cuMemsetD8_v2");
    if (!zero) cf_die(0, "missing CUDA driver function cuMemsetD8_v2");
    int device;
    RES_CUDA(cu.init(0));
    RES_CUDA(cu.device(&device, ordinal));
    RES_CUDA(cu.retain(&context, device));
    RES_CUDA(cu.push(context));
    unsigned buffers = 0;
    CfCudaPtr slots[256] = {0}, args, globals = 0;
    for (unsigned i = 0; i < r->count; i++) {
        if (!(r->buffers & (1u << i))) continue;
        buffers++;
        Type t = r->arrays[i]->type;
        size_t bytes = (size_t)r->length * (t == I32 || t == F32 ? 4 : 8);
        RES_CUDA(cu.alloc(&slots[i], bytes));
        if (r->zero & (1u << i)) RES_CUDA(zero(slots[i], 0, bytes));
    }
    RES_CUDA(cu.alloc(&args, sizeof(slots)));
    RES_CUDA(cu.upload(args, slots, sizeof(slots)));
    void *params[] = {&args, &globals};
    for (unsigned k = 0; k < r->stages; k++) {
        RES_CUDA(cu.load(&r->kernels[k].module, r->kernels[k].ptx));
        RES_CUDA(cu.function(&r->kernels[k].function, r->kernels[k].module, "cf_k_0"));
    }
    for (unsigned k = 0; k < r->stages; k++) {
        unsigned threads = r->kernels[k].threads, blocks = (r->length + threads - 1) / threads;
        RES_CUDA(cu.launch(r->kernels[k].function, blocks, 1, 1, threads, 1, 1, 0, NULL, params, NULL));
    }
    RES_CUDA(cu.sync(NULL));
    size_t readback = 0;
    for (Stmt *s = r->outputs; s; s = s->next) {
        Expr *e = s->value;
        unsigned i = resident_array(p, r, e);
        size_t index = strtoull(e->left->token.text, NULL, 10);
        size_t bytes = e->type == I32 || e->type == F32 ? 4 : 8;
        union { int32_t i; long long l; float f; double d; } v;
        RES_CUDA(cu.download(&v, slots[i] + index * bytes, bytes));
        if (e->type >= F32) printf("%g\n", e->type == F32 ? v.f : v.d);
        else printf("%lld\n", e->type == I32 ? (long long)v.i : v.l);
        readback += bytes;
    }
    for (unsigned k = 0; k < r->stages; k++) RES_CUDA(cu.unload(r->kernels[k].module));
    for (unsigned i = 0; i < r->count; i++) if (slots[i]) RES_CUDA(cu.free(slots[i]));
    RES_CUDA(cu.free(args));
    RES_CUDA(cu.pop(&context));
    RES_CUDA(cu.release(device));
    dlclose(lib);
    fprintf(stderr, "Chapel GPU %d: %u resident array%s, %u launch%s, %zu bytes read back\n",
            ordinal, buffers, buffers == 1 ? "" : "s", r->stages, r->stages == 1 ? "" : "es", readback);
}
#undef RES_CUDA
#endif

int chapel_run_resident(const char *source, const char *path, const ChapelOptions *options) {
    Parser p = {.options = options, .path = path, .cursor = source, .line_start = source, .line = 1};
    ch_parse(&p);
    Stmt *on = p.main;
    for (Stmt *f = p.functions; f; f = f->next) {
        if (on || strcmp(f->symbol->name.text, "main") || f->symbol->exported || f->symbol->params)
            ch_error(&p, f->token, "Chapel GPU forall requires a regular launch with device buffers or one on here.gpus block");
        on = f->body;
    }
    if (!on || on->next || on->kind != ON_GPU)
        ch_error(&p, p.token, "expected one on here.gpus block");
#if defined(__linux__)
    int device = atoi(on->value->token.text);
    if (device < 0) ch_error(&p, on->token, "expected a nonnegative GPU ordinal");
    Resident r = {0};
    resident_program(&p, &r, on);
    if (r.length) resident_launch(&p, &r, device);
    ch_destroy(&p);
    return 0;
#else
    ch_error(&p, on->token, "Chapel GPU locale execution requires Linux and CUDA");
#endif
}
