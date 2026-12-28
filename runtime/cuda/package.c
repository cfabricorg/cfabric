/* Parsing and schedule selection do not load a driver or execute package code. */
#define _POSIX_C_SOURCE 200809L
#include "package_internal.h"
#include "lsp/json.h"
#include "sha256.h"
#include <errno.h>
#include <stdlib.h>

static void digest(const char *data, size_t length, char hex[65]) {
    CfPkgSha256 hash;
    unsigned char bytes[32];
    cfpkg_sha256_init(&hash);
    cfpkg_sha256_update(&hash, data, length);
    cfpkg_sha256_final(&hash, bytes);
    cfpkg_sha256_hex(bytes, hex);
}

static bool text(const Json *j, size_t i, char *out, size_t capacity) {
    char *s = json_string(j, i);
    bool ok = s && strlen(s) < capacity;
    if (ok) strcpy(out, s);
    free(s);
    return ok;
}

static bool equals(const Json *j, size_t i, const char *expected) {
    char *s = json_string(j, i);
    bool ok = s && !strcmp(s, expected);
    free(s);
    return ok;
}

static bool hex_id(const Json *j, size_t i, char *out, size_t length) {
    return text(j, i, out, length + 1) && strspn(out, "0123456789abcdef") == length;
}

static bool zero(const Json *j, size_t i) {
    return json_is(j, i, '0') && j->tokens[i].end == j->tokens[i].start + 1;
}

/* Counts are strictly positive. Zero signals an error. */
static uint64_t number(const Json *j, size_t i) {
    if (!i) return 0;
    const char *s = j->text + j->tokens[i].start;
    char *end;
    errno = 0;
    unsigned long long value = strtoull(s, &end, 10);
    if (*s < '1' || *s > '9' || errno || end != j->text + j->tokens[i].end)
        return 0;
    return value;
}

static unsigned dimension(const Json *j, size_t i) {
    uint64_t n = number(j, i);
    return n <= INT32_MAX ? (unsigned)n : 0;
}

static bool flag(const Json *j, size_t i, bool *out) {
    *out = json_is(j, i, 't');
    return *out || json_is(j, i, 'f');
}

static size_t fields(const Json *j, size_t obj) {
    if (!json_is(j, obj, '{')) return 0;
    size_t n = 0;
    for (size_t i = obj + 1; i < j->tokens[obj].next; i = j->tokens[i+1].next) n++;
    return n;
}

static bool array(const Json *j, size_t i, size_t *items, size_t count) {
    size_t v = json_first(j, i);
    for (size_t k = 0; k < count; k++) {
        if (!v) return false;
        items[k] = v;
        v = json_next(j, i, v);
    }
    return !v;
}

static bool checksum(const Json *j, size_t package) {
    char *data = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&data, &length);
    if (!out) return false;
    bool ok = json_sorted(out, j, package);
    if (fclose(out)) ok = false;
    char hex[65];
    if (ok) digest(data, length, hex);
    free(data);
    return ok && equals(j, json_get(j, 1, "checksum"), hex);
}

static bool read_samples(const Json *j, size_t samples, const char *name, uint64_t *ns) {
    size_t items[CF_CUDA_GRAPH_TRIALS];
    if (!array(j, json_get(j, samples, name), items, CF_CUDA_GRAPH_TRIALS)) return false;
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) {
        ns[i] = number(j, items[i]);
        if (!ns[i] || ns[i] > INT64_MAX) return false;
    }
    return true;
}

static uint64_t median(const Json *j, size_t samples, const char *name) {
    uint64_t ns[CF_CUDA_GRAPH_TRIALS];
    return read_samples(j, samples, name, ns) ? cf_package_median(ns) : 0;
}

static bool device_key(const Json *j, size_t key, CfCudaPackage *p) {
    size_t gpu = json_get(j, key, "gpu");
    char name[256], uuid[33];
    unsigned sm = dimension(j, json_get(j, gpu, "sm"));
    unsigned driver = dimension(j, json_get(j, gpu, "driver"));
    if (!driver || !sm || fields(j, gpu) != 4 || number(j, json_get(j, key, "trials")) != 7 ||
        !text(j, json_get(j, gpu, "name"), name, sizeof(name)) ||
        !hex_id(j, json_get(j, gpu, "uuid"), uuid, 32)) return false;
    if (!p->sm) {
        strcpy(p->name, name);
        strcpy(p->uuid, uuid);
        p->sm = sm;
        p->driver = driver;
    }
    return sm == p->sm && driver == p->driver && !strcmp(name, p->name) && !strcmp(uuid, p->uuid);
}

static bool read_code(const Json *j, size_t map, CfCudaPackage *p) {
    p->ncode = fields(j, map);
    if (!p->ncode || !(p->code = calloc(p->ncode, sizeof(*p->code)))) return false;
    size_t n = 0;
    for (size_t i = map + 1; i < j->tokens[map].next; i = j->tokens[i+1].next) {
        CfPackageCode *code = &p->code[n++];
        code->ptx = json_string(j, i+1);
        if (!code->ptx || !*code->ptx) return false;
        digest(code->ptx, strlen(code->ptx), code->digest);
        if (!equals(j, i, code->digest)) return false;
    }
    return true;
}

/* Profiles name all candidates, but only selected kernels are deployed. */
static bool candidates(const Json *j, size_t map, const char *const *names, size_t count) {
    char hash[65];
    if (fields(j, map) != count) return false;
    for (size_t i = 0; i < count; i++)
        if (!hex_id(j, json_get(j, map, names[i]), hash, 64)) return false;
    return true;
}

static CfPackageCode *find_code(const Json *j, size_t map, const char *name, CfCudaPackage *p) {
    char hash[65];
    if (!hex_id(j, json_get(j, map, name), hash, 64)) return NULL;
    for (size_t i = 0; i < p->ncode; i++) {
        if (!strcmp(hash, p->code[i].digest)) {
            p->code[i].used = true;
            return &p->code[i];
        }
    }
    return NULL;
}

static CfCudaFormat format(const Json *j, size_t i) {
    if (equals(j, i, "FP32")) return CF_CUDA_FP32;
    if (equals(j, i, "BF16")) return CF_CUDA_BF16;
    if (equals(j, i, "FP16")) return CF_CUDA_FP16;
    return 0;
}

static bool vector(const Json *j, size_t key, size_t times, CfCudaPackage *p, CfPackagePlan *plan) {
    static const char *const names[] = {"thread", "warp"};
    CfCudaPlan *m = &plan->info;
    size_t sizes[3], map = json_get(j, key, "ptx");
    m->features = format(j, json_get(j, key, "features"));
    m->batch = 1;
    if (!m->features || fields(j, key) != 10 || !candidates(j, map, names, 2) || fields(j, times) != 6 ||
        !array(j, json_get(j, key, "threads"), sizes, 3)) return false;
    for (unsigned i = 0; i < 3; i++)
        if (number(j, sizes[i]) != (64u << i)) return false;
    /* Python breaks ties by the lexical order of the candidate names. */
    unsigned threads[] = {128, 256, 64};
    uint64_t best = UINT64_MAX;
    for (int warp = 0; warp < 2; warp++) {
        for (int b = 0; b < 3; b++) {
            char name[16];
            snprintf(name, sizeof(name), "%s-%u", warp ? "warp" : "thread", threads[b]);
            uint64_t ns = median(j, times, name);
            if (!ns) return false;
            if (ns < best) {
                best = ns;
                m->threads = threads[b];
                m->warp = warp;
            }
        }
    }
    m->blocks = cf_package_blocks((uint64_t)m->rows * (m->warp ? 32 : 1), m->threads);
    plan->project = find_code(j, map, m->warp ? "warp" : "thread", p);
    return plan->project != NULL;
}

typedef struct {
    uint64_t samples[CF_CUDA_GRAPH_TRIALS];
    bool separate;
} ActivationChoice;

static bool activation_choice(const Json *j, size_t times, const char *fused, const char *separate,
                              bool paired, ActivationChoice *choice) {
    uint64_t split[CF_CUDA_GRAPH_TRIALS];
    if (!read_samples(j, times, fused, choice->samples) || !read_samples(j, times, separate, split))
        return false;
    int wins = 0;
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) wins += split[i] < choice->samples[i];
    choice->separate = (!paired || wins >= CF_PACKAGE_REQUIRED_WINS) &&
                       cf_package_median(split) < cf_package_median(choice->samples);
    if (choice->separate) memcpy(choice->samples, split, sizeof(split));
    return true;
}

static bool residual(const Json *j, size_t key, size_t times, size_t uses, unsigned version, bool paired,
                     CfCudaPackage *p, CfPackagePlan *plan) {
    CfCudaPlan *m = &plan->info;
    size_t map = json_get(j, key, "ptx"), activation = json_get(j, key, "activation");
    m->batched = true;
    m->features = CF_CUDA_FP32;
    if (equals(j, activation, "RELU")) m->activation = CF_CUDA_RELU;
    else if (equals(j, activation, "SILU")) m->activation = CF_CUDA_SILU;
    else return false;
    m->batch = dimension(j, json_get(j, key, "batch"));
    m->threads = dimension(j, json_get(j, key, "threads"));
    if (fields(j, key) != 14 || !m->batch || m->threads != 128 || p->sm < 80 ||
        (uint64_t)m->rows * m->cols > INT32_MAX || (uint64_t)m->batch * m->rows > INT32_MAX ||
        (uint64_t)m->batch * m->cols > INT32_MAX || m->weights == CF_CUDA_FP32 ||
        !flag(j, json_get(j, key, "use_bias"), &m->bias) ||
        !flag(j, json_get(j, key, "use_residual"), &m->residual)) return false;
    m->blocks = cf_package_blocks((uint64_t)m->rows * 2, m->threads);
    if (version == 2) {
        static const char *const names[] = {"fused", "projection", "apply", "pack"};
        ActivationChoice choice;
        if (!flag(j, json_get(j, key, "packed"), &m->packed) ||
            !activation_choice(j, times, "fused", "separate", paired, &choice) ||
            fields(j, times) != 2 || !candidates(j, map, names, m->packed ? 4 : 3)) return false;
        m->separate = choice.separate;
    } else {
        static const char *const names[] = {"row_major-fused", "row_major-projection",
                                            "packed-fused", "packed-projection", "apply", "pack"};
        ActivationChoice row, packed;
        uint64_t pack[CF_CUDA_GRAPH_TRIALS], n = number(j, uses);
        if ((version != 3 && version != 4) || !n || !read_samples(j, times, "pack", pack) ||
            !activation_choice(j, times, "row_major-fused", "row_major-separate", paired, &row) ||
            !activation_choice(j, times, "packed-fused", "packed-separate", paired, &packed) ||
            !equals(j, json_get(j, key, "layout"), "auto") ||
            fields(j, times) != 5 || !candidates(j, map, names, 6)) return false;
        if (version == 3) {
            /* The old pack samples were collected before all projection trials. */
            uint64_t fee = cf_package_median(pack);
            for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) pack[i] = fee;
        }
        uint64_t threshold = cf_package_reuse_threshold(row.samples, packed.samples, pack, NULL, paired);
        m->packed = threshold && n >= threshold;
        m->separate = m->packed ? packed.separate : row.separate;
    }
    char name[32];
    const char *prefix = version == 2 ? "" : m->packed ? "packed-" : "row_major-";
    snprintf(name, sizeof(name), "%s%s", prefix, m->separate ? "projection" : "fused");
    plan->project = find_code(j, map, name, p);
    if (m->separate) plan->apply = find_code(j, map, "apply", p);
    if (m->packed) plan->pack = find_code(j, map, "pack", p);
    return plan->project && (!m->separate || plan->apply) && (!m->packed || plan->pack);
}

static bool read_plan(const Json *j, size_t record, CfCudaPackage *p, CfPackagePlan *plan) {
    size_t key = json_get(j, record, "key"), times = json_get(j, record, "samples_ns");
    size_t uses = json_get(j, record, "weight_uses");
    size_t selection = json_get(j, record, "selection");
    unsigned version = dimension(j, json_get(j, key, "version"));
    CfCudaPlan *m = &plan->info;
    m->rows = dimension(j, json_get(j, key, "rows"));
    m->cols = dimension(j, json_get(j, key, "cols"));
    m->weights = format(j, json_get(j, key, "weights"));
    if ((selection && (version == 1 || !equals(j, selection, "paired-v1"))) ||
        fields(j, record) != (selection ? 4u : 3u) || !m->rows || !m->cols || !m->weights ||
        !dimension(j, json_get(j, key, "repeats")) || !device_key(j, key, p) ||
        (version < 3 && !json_is(j, uses, 'n'))) return false;
    if (version == 1) return vector(j, key, times, p, plan);
    return residual(j, key, times, uses, version, selection != 0, p, plan);
}

static bool pointer_slot(const Json *j, size_t item, unsigned *index) {
    size_t pair[2];
    if (!array(j, item, pair, 2) || !zero(j, pair[1])) return false;
    *index = dimension(j, pair[0]);
    return *index || zero(j, pair[0]);
}

static bool graph_step(const Json *j, size_t step, size_t hashes, size_t index,
                       CfPackagePlan *plan, bool apply) {
    const CfCudaPlan *m = &plan->info;
    char name[32];
    snprintf(name, sizeof(name), "%zu", index);
    size_t parts[3], args[8];
    unsigned blocks = apply ? cf_package_blocks((uint64_t)m->batch * m->rows, 128) : m->blocks;
    if (!equals(j, json_get(j, hashes, name), (apply ? plan->apply : plan->project)->digest) ||
        !array(j, step, parts, 3) || dimension(j, parts[0]) != blocks ||
        dimension(j, parts[1]) != m->threads ||
        !array(j, parts[2], args, apply ? 2 : m->batched ? 8 : 5)) return false;
    if (apply) {
        unsigned id;
        return pointer_slot(j, args[0], &id) && id == plan->buffers[4] &&
               number(j, args[1]) == (uint64_t)m->rows * m->batch;
    }
    unsigned pointers = m->batched ? 5 : 3;
    for (unsigned i = 0; i < pointers; i++) {
        if (m->batched && ((i == 2 && !m->bias) || (i == 3 && !m->residual))) {
            if (!zero(j, args[i])) return false;
        } else if (!pointer_slot(j, args[i], &plan->buffers[i])) return false;
    }
    return dimension(j, args[pointers]) == m->rows && dimension(j, args[pointers+1]) == m->cols &&
           (!m->batched || dimension(j, args[7]) == m->batch);
}

static bool graph_times(const Json *j, size_t times, uint64_t *threshold) {
    CfCudaGraphTimings t;
    if (fields(j, times) != 4 || !read_samples(j, times, "direct", t.direct) ||
        !read_samples(j, times, "graph", t.graph) || !read_samples(j, times, "first", t.first) ||
        !read_samples(j, times, "capture", t.capture)) return false;
    *threshold = cf_package_graph_threshold(&t);
    return true;
}

static bool read_graph(const Json *j, size_t graph, CfCudaPackage *p) {
    if (json_is(j, graph, 'n')) return true;
    size_t key = json_get(j, graph, "key"), times = json_get(j, graph, "samples_ns");
    size_t native = json_get(j, graph, "native_samples_ns");
    size_t steps = json_get(j, key, "steps"), hashes = json_get(j, key, "ptx");
    p->passes = number(j, json_get(j, key, "count"));
    if (!p->passes || fields(j, graph) != (native ? 3u : 2u) ||
        fields(j, key) != 6 || !device_key(j, key, p) ||
        number(j, json_get(j, key, "version")) != 1) return false;
    /* A native measurement supersedes the Python estimate, even when it
     * shows no benefit from replay. Validate both sets before deployment. */
    if (!graph_times(j, times, &p->min_uses) ||
        (native && !graph_times(j, native, &p->min_uses))) return false;
    size_t step = json_first(j, steps), index = 0;
    for (size_t i = 0; i < p->count; i++) {
        CfPackagePlan *plan = &p->plans[i];
        for (int k = 0; k <= (int)plan->info.separate; k++) {
            if (!step || !graph_step(j, step, hashes, index++, plan, k != 0)) return false;
            step = json_next(j, steps, step);
        }
    }
    return !step && fields(j, hashes) == index;
}

static const char *decode(CfCudaPackage *p, const Json *j) {
    size_t package = json_get(j, 1, "package");
    if (fields(j, 1) != 2 || fields(j, package) != 4 ||
        !equals(j, json_get(j, package, "format"), "cfabric-chapel-cuda-v1"))
        return "unsupported CUDA package format";
    if (!checksum(j, package)) return "CUDA package checksum mismatch";
    if (!read_code(j, json_get(j, package, "ptx"), p)) return "invalid packaged PTX or digest";
    size_t plans = json_get(j, package, "plans");
    for (size_t i = json_first(j, plans); i; i = json_next(j, plans, i)) p->count++;
    if (!p->count) return "expected at least one plan";
    p->plans = calloc(p->count, sizeof(*p->plans));
    if (!p->plans) return "cannot allocate CUDA plans";
    size_t n = 0;
    for (size_t i = json_first(j, plans); i; i = json_next(j, plans, i))
        if (!read_plan(j, i, p, &p->plans[n++])) return "invalid plan, timings or missing selected PTX";
    for (size_t i = 0; i < p->ncode; i++)
        if (!p->code[i].used) return "unreferenced PTX in package";
    if (!read_graph(j, json_get(j, package, "graph"), p)) return "invalid graph profile or launch sequence";
    return NULL;
}

CfCudaPackage *cf_cuda_package_load(const char *path, char *error, size_t capacity) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    const char *failure = "cannot read CUDA package";
    CfCudaPackage *p = NULL;
    char *data = NULL;
    Json j = {0};
    if (!f || fseek(f, 0, SEEK_END)) goto done;
    long length = ftell(f);
    if (length <= 0 || fseek(f, 0, SEEK_SET)) goto done;
    data = malloc((size_t)length + 1);
    if (!data || fread(data, 1, length, f) != (size_t)length || ferror(f)) goto done;
    data[length] = 0;
    failure = "invalid CUDA package JSON";
    if (memchr(data, 0, length) || !json_parse(&j, data)) goto done;
    p = calloc(1, sizeof(*p));
    failure = p ? decode(p, &j) : "cannot allocate CUDA package";
done:
    if (f) fclose(f);
    json_free(&j);
    free(data);
    if (failure) {
        if (error && capacity) snprintf(error, capacity, "%s", failure);
        cf_cuda_package_free(p);
        return NULL;
    }
    return p;
}

void cf_cuda_package_free(CfCudaPackage *p) {
    if (!p) return;
    if (p->code) for (size_t i = 0; i < p->ncode; i++) free(p->code[i].ptx);
    free(p->code);
    free(p->plans);
    free(p);
}

size_t cf_cuda_package_count(const CfCudaPackage *p) { return p ? p->count : 0; }
const CfCudaPlan *cf_cuda_package_plan(const CfCudaPackage *p, size_t i) {
    return p && i < p->count ? &p->plans[i].info : NULL;
}
uint64_t cf_cuda_package_passes(const CfCudaPackage *p) { return p ? p->passes : 0; }
uint64_t cf_cuda_package_min_uses(const CfCudaPackage *p) { return p ? p->min_uses : 0; }
