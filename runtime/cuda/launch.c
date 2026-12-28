/* Run the packaged Chapel kernels with just the CUDA driver API. */
#include "package_internal.h"
#include "cf_cuda_graph.h"
#include <stdarg.h>
#include <stdlib.h>

typedef uint64_t DevicePtr;
typedef struct {
    int (*init)(unsigned);
    int (*device)(int *, int);
    int (*name)(char *, int, int);
    int (*uuid)(void *, int);
    int (*capability)(int *, int *, int);
    int (*version)(int *);
    int (*retain)(void **, int);
    int (*release)(int);
    int (*push)(void *);
    int (*pop)(void **);
    int (*alloc)(DevicePtr *, size_t);
    int (*free)(DevicePtr);
    int (*upload)(DevicePtr, const void *, size_t);
    int (*download)(void *, DevicePtr, size_t);
    int (*load)(void **, const void *);
    int (*function)(void **, void *, const char *);
    int (*unload)(void *);
    int (*launch)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                  unsigned, void *, void **, void **);
    int (*sync)(void *);
} Driver;

typedef struct {
    void *function;
    unsigned blocks, threads;
    DevicePtr args;
} Step;

typedef struct {
    DevicePtr ptr;
    size_t bytes;
} Buffer;

struct CfCudaRun {
    void *library, *context;
    int device;
    Driver cu;
    CfCudaGraphApi graph;
    void *exec;
    uint64_t passes;
    size_t nmodules, nsteps, nbuf, nskip;
    void **modules;
    Step *steps;
    Buffer *buffers;
    unsigned *skips, output;
};

typedef struct {
    char *message;
    size_t capacity;
} Error;

static int fail(Error err, const char *fmt, ...) {
    if (err.message && err.capacity) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(err.message, err.capacity, fmt, args);
        va_end(args);
    }
    return -1;
}

static int open_driver(CfCudaRun *r, Error err) {
    r->library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!r->library) r->library = dlopen("libcuda.so", RTLD_NOW | RTLD_LOCAL);
    if (!r->library) return fail(err, "cannot load CUDA driver");
#define LOAD(member, symbol) do { \
    r->cu.member = dlsym(r->library, symbol); \
    if (!r->cu.member) return fail(err, "missing CUDA driver function %s", symbol); \
} while (0)
    LOAD(init, "cuInit");
    LOAD(device, "cuDeviceGet");
    LOAD(name, "cuDeviceGetName");
    r->cu.uuid = dlsym(r->library, "cuDeviceGetUuid_v2");
    if (!r->cu.uuid) LOAD(uuid, "cuDeviceGetUuid");
    LOAD(capability, "cuDeviceComputeCapability");
    LOAD(version, "cuDriverGetVersion");
    LOAD(retain, "cuDevicePrimaryCtxRetain");
    r->cu.release = dlsym(r->library, "cuDevicePrimaryCtxRelease_v2");
    if (!r->cu.release) LOAD(release, "cuDevicePrimaryCtxRelease");
    LOAD(push, "cuCtxPushCurrent_v2");
    LOAD(pop, "cuCtxPopCurrent_v2");
    LOAD(alloc, "cuMemAlloc_v2");
    LOAD(free, "cuMemFree_v2");
    LOAD(upload, "cuMemcpyHtoD_v2");
    LOAD(download, "cuMemcpyDtoH_v2");
    LOAD(load, "cuModuleLoadData");
    LOAD(function, "cuModuleGetFunction");
    LOAD(unload, "cuModuleUnload");
    LOAD(launch, "cuLaunchKernel");
    LOAD(sync, "cuStreamSynchronize");
#undef LOAD
    return 0;
}

static int retain_device(CfCudaRun *r, const CfCudaPackage *p, unsigned ordinal, Error err) {
    Driver *cu = &r->cu;
    char name[256] = {0}, uuid[33];
    unsigned char id[16];
    int major, minor, version, rc;
    if ((rc = cu->init(0)) || (rc = cu->device(&r->device, ordinal)) ||
        (rc = cu->name(name, sizeof(name), r->device)) || (rc = cu->uuid(id, r->device)) ||
        (rc = cu->capability(&major, &minor, r->device)) || (rc = cu->version(&version)))
        return fail(err, "cannot query CUDA device %u (error %d)", ordinal, rc);
    for (int i = 0; i < 16; i++) snprintf(uuid + 2*i, 3, "%02x", id[i]);
    if (strcmp(uuid, p->uuid) || strcmp(name, p->name) ||
        (unsigned)(major*10 + minor) != p->sm || (unsigned)version != p->driver)
        return fail(err, "package GPU or CUDA driver does not match device %u", ordinal);
    rc = cu->retain(&r->context, r->device);
    if (rc) return fail(err, "cannot retain CUDA primary context (error %d)", rc);
    return 0;
}

static size_t width(CfCudaFormat format) {
    return format == CF_CUDA_FP32 ? sizeof(float) : sizeof(uint16_t);
}

static bool matches(CfCudaInput input, size_t bytes) {
    return input.data && input.bytes == bytes;
}

typedef struct {
    unsigned x, weights, bias, skip, y;
    size_t last_read;
} Layer;

static unsigned buffer(CfCudaRun *r, size_t bytes) {
    unsigned id = (unsigned)r->nbuf++;
    r->buffers[id].bytes = bytes;
    return id;
}

/* Reproduce resident_chain's first-use IDs and last-read buffer pool. Check
 * all host sizes and graph connections before retaining a CUDA context. */
static int layout(CfCudaRun *r, const CfCudaPackage *p, const CfCudaBinding *bindings,
                  Layer *layers, Error err) {
    const CfCudaPlan *first = &p->plans[0].info;
    buffer(r, (size_t)first->batch * first->cols * width(first->features));
    for (size_t i = 0; i < p->count; i++) {
        const CfCudaPlan *m = &p->plans[i].info;
        const CfCudaBinding *b = &bindings[i];
        if (i && (m->batch != first->batch || m->cols != p->plans[i-1].info.rows ||
                  m->features != CF_CUDA_FP32))
            return fail(err, "incompatible input at layer %zu", i);
        if (!matches(b->weights, (size_t)m->rows * m->cols * width(m->weights)))
            return fail(err, "incorrect weights at layer %zu", i);
        if (m->bias ? !matches(b->bias, sizeof(float) * m->rows) : b->bias.data || b->bias.bytes)
            return fail(err, "incorrect bias at layer %zu", i);
        layers[i].last_read = i + 1;
        if (!m->residual || b->skip_from == CF_CUDA_SKIP_EXTERNAL) continue;
        int source = b->skip_from;
        if (source == CF_CUDA_SKIP_INPUT) {
            if (first->features != CF_CUDA_FP32 || first->cols != m->rows)
                return fail(err, "incompatible input residual at layer %zu", i);
        } else {
            if (source < 0 || (size_t)source >= i || p->plans[source].info.rows != m->rows)
                return fail(err, "invalid residual source at layer %zu", i);
            layers[source].last_read = i;
        }
    }
    for (size_t i = 0; i < p->count; i++) {
        const CfCudaPlan *m = &p->plans[i].info;
        Layer *l = &layers[i];
        l->x = i ? layers[i-1].y : 0;
        size_t rows = m->rows, cols = m->cols, bytes = rows * m->batch * sizeof(float);
        if (m->packed) {
            rows = (rows + 15) / 16 * 16;
            cols = (cols + 15) / 16 * 16;
        }
        l->weights = buffer(r, rows * cols * width(m->weights));
        if (m->bias) l->bias = buffer(r, m->rows * sizeof(float));
        if (m->residual) {
            int source = bindings[i].skip_from;
            if (source == CF_CUDA_SKIP_EXTERNAL) {
                l->skip = buffer(r, bytes);
                r->skips[r->nskip++] = l->skip;
            } else l->skip = source == CF_CUDA_SKIP_INPUT ? 0 : layers[source].y;
        }
        /* Release after the last reader, newest release first, then highest
         * layer index for buffers released together. */
        Layer *reuse = NULL;
        for (size_t j = 0; j < i; j++) {
            if (layers[j].last_read < i && p->plans[j].info.rows == m->rows &&
                (!reuse || layers[j].last_read >= reuse->last_read)) reuse = &layers[j];
        }
        l->y = reuse ? reuse->y : buffer(r, bytes);
        if (reuse) reuse->last_read = SIZE_MAX;
        if (p->passes) {
            unsigned ids[] = {l->x, l->weights, m->batched ? l->bias : l->y, l->skip, l->y};
            if (memcmp(ids, p->plans[i].buffers, (m->batched ? 5 : 3) * sizeof(unsigned)))
                return fail(err, "graph connections do not match layer %zu", i);
        }
        r->output = l->y;
    }
    return 0;
}

static int prepare(CfCudaRun *r, const CfCudaPackage *p, const CfPackageCode *code,
                   Step *step, unsigned blocks, unsigned threads, const uint64_t *slots) {
    Driver *cu = &r->cu;
    void **module = &r->modules[code - p->code];
    int rc;
    if (!*module && (rc = cu->load(module, code->ptx))) return rc;
    step->blocks = blocks;
    step->threads = threads;
    if ((rc = cu->function(&step->function, *module, "cf_k_0")) ||
        (rc = cu->alloc(&step->args, 256 * sizeof(*slots)))) return rc;
    return cu->upload(step->args, slots, 256 * sizeof(*slots));
}

static int launch(Driver *cu, Step *step, void *stream) {
    uint64_t zero = 0;
    void *args[] = {&step->args, &zero};
    return cu->launch(step->function, step->blocks, 1, 1, step->threads, 1, 1, 0, stream, args, NULL);
}

static int enqueue(void *stream, void *data) {
    CfCudaRun *r = data;
    for (size_t i = 0; i < r->nsteps; i++) {
        int rc = launch(&r->cu, &r->steps[i], stream);
        if (rc) return rc;
    }
    return 0;
}

static int weights(CfCudaRun *r, const CfCudaPackage *p, const CfPackagePlan *plan,
                   CfCudaInput input, Buffer dest) {
    Driver *cu = &r->cu;
    if (!plan->pack) return cu->upload(dest.ptr, input.data, input.bytes);
    /* Only the packed matrix is needed after setup. */
    DevicePtr raw = 0;
    Step pack = {0};
    int rc = cu->alloc(&raw, input.bytes);
    if (rc) return rc;
    uint64_t slots[256] = {raw, dest.ptr, plan->info.rows, plan->info.cols};
    unsigned blocks = cf_package_blocks(dest.bytes / sizeof(uint16_t) / 8, 128);
    rc = cu->upload(raw, input.data, input.bytes);
    if (!rc) rc = prepare(r, p, plan->pack, &pack, blocks, 128, slots);
    if (!rc) rc = launch(cu, &pack, NULL);
    if (!rc) rc = cu->sync(NULL);
    if (pack.args) cu->free(pack.args);
    cu->free(raw);
    return rc;
}

static int setup(CfCudaRun *r, const CfCudaPackage *p, const CfCudaBinding *bindings,
                 const Layer *layers, Error err) {
    Buffer *buf = r->buffers;
    int rc;
    for (size_t i = 0; i < r->nbuf; i++) {
        rc = r->cu.alloc(&buf[i].ptr, buf[i].bytes);
        if (rc) return fail(err, "CUDA buffer allocation failed (error %d)", rc);
    }
    for (size_t i = 0; i < p->count; i++) {
        const CfPackagePlan *plan = &p->plans[i];
        const CfCudaPlan *m = &plan->info;
        const Layer *l = &layers[i];
        rc = weights(r, p, plan, bindings[i].weights, buf[l->weights]);
        if (!rc && m->bias)
            rc = r->cu.upload(buf[l->bias].ptr, bindings[i].bias.data, bindings[i].bias.bytes);
        if (rc) return fail(err, "CUDA parameter setup failed at layer %zu (error %d)", i, rc);
        uint64_t slots[256] = {buf[l->x].ptr, buf[l->weights].ptr};
        size_t k = 2;
        if (m->batched) {
            slots[k++] = m->bias ? buf[l->bias].ptr : 0;
            slots[k++] = m->residual ? buf[l->skip].ptr : 0;
        }
        slots[k++] = buf[l->y].ptr;
        slots[k++] = m->rows;
        slots[k++] = m->cols;
        if (m->batched) slots[k] = m->batch;
        rc = prepare(r, p, plan->project, &r->steps[r->nsteps++], m->blocks, m->threads, slots);
        if (!rc && plan->apply) {
            uint64_t n = (uint64_t)m->batch * m->rows;
            uint64_t apply[256] = {buf[l->y].ptr, n};
            rc = prepare(r, p, plan->apply, &r->steps[r->nsteps++], cf_package_blocks(n, 128), 128, apply);
        }
        if (rc) return fail(err, "CUDA kernel setup failed at layer %zu (error %d)", i, rc);
    }
    return 0;
}

static void capture(CfCudaRun *r) {
    int (*create)(void **, unsigned) = dlsym(r->library, "cuStreamCreate");
    int (*destroy)(void *) = dlsym(r->library, "cuStreamDestroy_v2");
    void *stream = NULL;
    if (!create || !destroy || cf_cuda_graph_init(&r->graph, r->library) || create(&stream, 1)) return;
    cf_cuda_graph_capture(&r->graph, &r->exec, stream, enqueue, r);
    destroy(stream);
}

void cf_cuda_run_free(CfCudaRun *r) {
    if (!r) return;
    Driver *cu = &r->cu;
    if (r->context) {
        if (!cu->push(r->context)) {
            if (r->exec) r->graph.release(r->exec);
            for (size_t i = 0; i < r->nsteps; i++)
                if (r->steps[i].args) cu->free(r->steps[i].args);
            for (size_t i = 0; i < r->nbuf; i++)
                if (r->buffers[i].ptr) cu->free(r->buffers[i].ptr);
            for (size_t i = 0; i < r->nmodules; i++)
                if (r->modules[i]) cu->unload(r->modules[i]);
            void *ctx;
            cu->pop(&ctx);
        }
        cu->release(r->device);
    }
    if (r->library) dlclose(r->library);
    free(r->steps);
    free(r->buffers);
    free(r->skips);
    free(r->modules);
    free(r);
}

CfCudaRun *cf_cuda_package_bind(const CfCudaPackage *p, unsigned device,
        const CfCudaBinding *bindings, size_t count, uint64_t uses, char *error, size_t capacity) {
    Error err = {error, capacity};
    if (!p || !bindings || count != p->count || device > INT32_MAX || sizeof(size_t) < 8) {
        fail(err, "expected a valid CUDA device and one binding per plan on a 64-bit host");
        return NULL;
    }
    CfCudaRun *r = calloc(1, sizeof(*r));
    Layer *layers = calloc(count, sizeof(*layers));
    if (!r || !layers || !(r->modules = calloc(p->ncode, sizeof(*r->modules))) ||
        !(r->steps = calloc(2 * count, sizeof(*r->steps))) ||
        !(r->buffers = calloc(1 + 4 * count, sizeof(*r->buffers))) ||
        !(r->skips = calloc(count, sizeof(*r->skips)))) {
        fail(err, "cannot allocate CUDA run");
        goto failure;
    }
    r->nmodules = p->ncode;
    r->passes = p->passes;
    if (layout(r, p, bindings, layers, err) || open_driver(r, err) || retain_device(r, p, device, err))
        goto failure;
    int rc = r->cu.push(r->context);
    if (rc) {
        fail(err, "cannot push CUDA context (error %d)", rc);
        goto failure;
    }
    rc = setup(r, p, bindings, layers, err);
    if (!rc && p->min_uses && uses >= p->min_uses) capture(r);
    void *ctx;
    int pop = r->cu.pop(&ctx);
    if (rc) goto failure;
    if (pop) {
        fail(err, "cannot restore CUDA context (error %d)", pop);
        goto failure;
    }
    free(layers);
    return r;
failure:
    free(layers);
    cf_cuda_run_free(r);
    return NULL;
}

bool cf_cuda_run_graph(const CfCudaRun *r) { return r && r->exec; }

int cf_cuda_run(CfCudaRun *r, CfCudaInput input, const CfCudaInput *skips, size_t skip_count,
        uint64_t passes, float *output, size_t output_count, char *error, size_t capacity) {
    Error err = {error, capacity};
    if (!r || !matches(input, r->buffers[0].bytes)) return fail(err, "invalid CUDA run or input");
    if (!passes || (r->passes && r->passes != passes)) return fail(err, "incorrect pass count");
    Buffer y = r->buffers[r->output];
    if (!output || output_count != y.bytes / sizeof(float)) return fail(err, "incorrect output size");
    if (skip_count != r->nskip || (skip_count && !skips)) return fail(err, "incorrect residual count");
    for (size_t i = 0; i < skip_count; i++)
        if (!matches(skips[i], r->buffers[r->skips[i]].bytes))
            return fail(err, "incorrect external residual %zu", i);
    Driver *cu = &r->cu;
    int rc = cu->push(r->context);
    if (rc) return fail(err, "cannot push CUDA context (error %d)", rc);
    rc = cu->upload(r->buffers[0].ptr, input.data, input.bytes);
    for (size_t i = 0; !rc && i < skip_count; i++)
        rc = cu->upload(r->buffers[r->skips[i]].ptr, skips[i].data, skips[i].bytes);
    for (uint64_t i = 0; !rc && i < passes; i++)
        rc = r->exec ? r->graph.launch(r->exec, NULL) : enqueue(NULL, r);
    if (!rc) rc = cu->sync(NULL);
    if (!rc) rc = cu->download(output, y.ptr, y.bytes);
    void *ctx;
    int pop = cu->pop(&ctx);
    if (rc) return fail(err, "CUDA execution failed (error %d)", rc);
    if (pop) return fail(err, "cannot restore CUDA context (error %d)", pop);
    return 0;
}
