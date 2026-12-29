/* Compile independent Chapel variants before initializing CUDA. Only the
 * selected PTX reaches the normal compiler output path. */
/* Compare parent directories too, since neither output need exist yet. */
static bool tune_same_output(const char *a, const char *b) {
    if (!strcmp(a, b) || same_file(a, b)) return true;
    const char *na = strrchr(a, '/'), *nb = strrchr(b, '/');
    na = na ? na + 1 : a;
    nb = nb ? nb + 1 : b;
    if (strcmp(na, nb)) return false;
    char da[PATH_MAX], db[PATH_MAX];
    if (na - a >= PATH_MAX || nb - b >= PATH_MAX) return false;
    snprintf(da, sizeof(da), "%.*s", na == a ? 1 : (int)(na - a), na == a ? "." : a);
    snprintf(db, sizeof(db), "%.*s", nb == b ? 1 : (int)(nb - b), nb == b ? "." : b);
    return same_file(da, db);
}

static void chapel_tune_validate(const ChapelTuneOptions *t, const ChapelOptions *options,
                                 const char *input, const char *output) {
    if (!t->rows || !t->cols) cf_die(0, "--gpu-tune requires --gpu-rows=N and --gpu-cols=N");
    if (!profile_shape_fits(t->rows, t->cols, t->batch, g_cf.gpu_packed_mma))
        cf_die(0, "--gpu-tune shape exceeds projection indexing limits");
    if (g_cf.gpu_tensor_cores && (!g_cf.gpu_packed_mma || !t->batch || (t->cols & 15) || options->schedule))
        cf_die(0, "tensor-core tuning requires --gpu-tensor-cores=packed, --gpu-batch, a multiple of 16 columns and no explicit schedule");
    if (t->batch && options->schedule && options->schedule != CH_SCHEDULE_THREAD)
        cf_die(0, "--gpu-batch requires a thread schedule");
    if (options->schedule == CH_SCHEDULE_AUTO)
        cf_die(0, "--gpu-tune selects the schedule, use thread or warp only with --gpu-tune-param");
    if (input && output && same_file(input, output)) cf_die(0, "PTX output is the input source file");
    if (t->profile_out && ((output && tune_same_output(output, t->profile_out)) ||
        (input && same_file(input, t->profile_out))))
        cf_die(0, "--gpu-profile-out must be separate from input and PTX output");
}

#if defined(__linux__)
#include "gpu/cuda_driver.h"

typedef struct {
    char name[16], params[CH_TUNE_AXES][CH_TUNE_SETTING], hash[65];
    char *ptx;
    bool warp;
    void *module, *function;
} TuneKernel;

typedef struct {
    const ChapelTuneOptions *options;
    ChapelProfile profile;
    TuneKernel kernels[CH_TUNE_VARIANTS];
    ChCudaBlocks times[CH_TUNE_VARIANTS];
    int count, device;
    CfCudaDriver cu;
    char gpu[256];
    CfCudaPtr args, output;
    uint64_t slots[6];
    float *result, expected[7][17];
} TuneRun;

static const char *tune_format(const ChapelOptions *options, const char *name, const char *fallback) {
    for (int i = 0; i < options->count; i++) {
        const char *s = options->settings[i];
        if (CF_CSTR_PREFIX(s, "ProjectionConfig.")) s += 17;
        if (strcspn(s, "=") != strlen(name) || strncmp(s, name, strlen(name))) continue;
        const char *value = strchr(s, '=');
        if (value && (!strcmp(value, "=FP32") || !strcmp(value, "=FP16") || !strcmp(value, "=BF16")))
            return value + 1;
        cf_die(0, "--gpu-tune expects -s%s=FP32, FP16 or BF16", name);
    }
    return fallback;
}

static void tune_variants(TuneRun *run, const ChapelOptions *options) {
    const ChapelTuneOptions *t = run->options;
    if (t->batch && !t->naxes) {
        /* No width specialization for a nested batch loop. Compare
         * block sizes for the original kernel without adding settings. */
        /* Compare paired and scalar feature loads on the same MMA layout. */
        run->count = run->profile.mma ? 2 : 1;
        for (int i = 0; i < run->count; i++) profile_kernel(true, i, run->kernels[i].name);
        return;
    }
    char width[16];
    snprintf(width, sizeof(width), "%u", t->cols);
    const char *widths[] = {"0", width}, *unroll[] = {"false", "true"}, *mapping[] = {"thread", "warp"};
    CfTuneAxis axes[CH_TUNE_AXES] = {
        {"fixedCols", widths, 2}, {"unroll", unroll, t->cols <= 32 ? 2 : 1}, {"schedule", mapping, 2}
    };
    const char *lists[CH_TUNE_AXES][CH_TUNE_VARIANTS], *values[CH_TUNE_AXES];
    char *copies[CH_TUNE_AXES];
    unsigned n = t->naxes ? t->naxes : 3, settings = t->naxes ? n : 2;
    if (options->count + settings > CH_MAX_SETTINGS) cf_die(0, "too many Chapel settings");
    for (int i = 0; i < options->count; i++) {
        const char *s = options->settings[i];
        if (CF_CSTR_PREFIX(s, "fixedCols=") && strcmp(s + 10, "0") && strcmp(s + 10, width))
            cf_die(0, "fixedCols must be 0 or the requested --gpu-cols");
    }
    for (unsigned i = 0; i < t->naxes; i++) {
        char *name = copies[i] = strdup(t->axes[i]);
        if (!name) cf_die(0, "cannot allocate tuning axis");
        char *value = strchr(name, '=');
        if (!value || value == name) cf_die(0, "expected --gpu-tune-param=NAME=v1,v2");
        *value++ = 0;
        const char *base = strrchr(name, '.');
        base = base ? base + 1 : name;
        if (!strcmp(base, "inputFormat") || !strcmp(base, "weightFormat"))
            cf_die(0, "set storage formats with -s, all tuning candidates must use the same ABI");
        axes[i] = (CfTuneAxis){name, lists[i], 0};
        while (value) {
            char *next = strchr(value, ',');
            if (next) *next++ = 0;
            if (!*value || strchr(value, '=') || axes[i].count == CH_TUNE_VARIANTS)
                cf_die(0, "invalid --gpu-tune-param values for %s", name);
            if (!strcmp(base, "fixedCols") && strcmp(value, "0") && strcmp(value, width))
                cf_die(0, "fixedCols must be 0 or the requested --gpu-cols");
            lists[i][axes[i].count++] = value;
            value = next;
        }
    }
    for (unsigned i = 0; i < settings; i++) {
        const char *name = axes[i].name;
        for (unsigned j = 0; j < i; j++)
            if (!strcmp(name, axes[j].name)) cf_die(0, "duplicate tuning axis %s", name);
        for (int j = 0; j < options->count; j++) {
            const char *s = options->settings[j];
            if (strcspn(s, "=") == strlen(name) && !strncmp(name, s, strlen(name)))
                cf_die(0, "--gpu-tune controls -s%s", name);
        }
    }
    size_t count = cf_tune_count(axes, n, CH_TUNE_VARIANTS);
    if (!count) cf_die(0, "--gpu-tune supports at most %d parameter combinations", CH_TUNE_VARIANTS);
    for (size_t i = 0; i < count; i++) {
        cf_tune_point(axes, n, i, values);
        bool warp = t->naxes ? options->schedule == CH_SCHEDULE_WARP : !strcmp(values[2], "warp");
        if (!t->naxes && !strcmp(values[1], "true") && (warp || !strcmp(values[0], "0"))) continue;
        TuneKernel *k = &run->kernels[run->count];
        k->warp = warp;
        profile_kernel(t->naxes != 0, run->count, k->name);
        for (unsigned j = 0; j < settings; j++) {
            if (snprintf(k->params[j], CH_TUNE_SETTING, "%s=%s", axes[j].name, values[j]) >= CH_TUNE_SETTING)
                cf_die(0, "tuning setting too long");
        }
        run->count++;
    }
    for (unsigned i = 0; i < t->naxes; i++) free(copies[i]);
}

static unsigned tune_compile(TuneKernel *k, const ChapelOptions *options, const char *source, const char *path) {
    /* The compiler's IR arenas and target state are process-global. A fork
     * gives each compile the same pristine state without invoking a shell. */
    FILE *file = tmpfile();
    if (!file) cf_die(0, "cannot create PTX staging file");
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) cf_die(0, "cannot start tuning compile");
    if (!pid) {
        chapel_options = *options;
        if (!g_cf.gpu_tensor_cores)
            chapel_options.schedule = k->warp ? CH_SCHEDULE_WARP : CH_SCHEDULE_THREAD;
        for (int i = 0; i < CH_TUNE_AXES && k->params[i][0]; i++)
            chapel_options.settings[chapel_options.count++] = k->params[i];
        cf_frontend_compile(CF_LANG_CHAPEL, source, path);
        size_t n = cf_gpu_source_len();
        _exit(n && fwrite(cf_gpu_source(), 1, n, file) == n && !fflush(file) ? 0 : 1);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) cf_die(0, "cannot wait for tuning compile");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) cf_die(0, "--gpu-tune failed to compile %s", k->name);
    if (fseek(file, 0, SEEK_END)) cf_die(0, "cannot size tuning PTX");
    long n = ftell(file);
    if (n <= 0 || n >= GPU_SRC_CAPACITY) cf_die(0, "invalid tuning PTX size");
    rewind(file);
    k->ptx = malloc(n + 1);
    if (!k->ptx || fread(k->ptx, 1, n, file) != (size_t)n) cf_die(0, "cannot read tuning PTX");
    fclose(file);
    k->ptx[n] = 0;
    profile_hash(k->ptx, n, k->hash);
    const char *directive = strstr(k->ptx, " .reqntid ");
    return directive ? (unsigned)strtoul(directive + strlen(" .reqntid "), NULL, 10) : 0;
}

#include "tune_cuda.inc"
#include "tune_cache.inc"

static void chapel_tune(const ChapelTuneOptions *t, const ChapelOptions *options,
                        const char *source, const char *path) {
    ChapelTuneSpace space = {0};
    ChapelTuneOptions search = *t;
    if (!t->naxes) {
        chapel_tune_space(source, path, options, &space);
        for (unsigned i = 0; i < space.count; i++) search.axes[search.naxes++] = space.axes[i];
    }
    t = &search;
    if (!t->naxes && !t->batch && options->schedule)
        cf_die(0, "--gpu-tune selects the schedule unless @tune or --gpu-tune-param supplies the search");
    TuneRun run = {.options = t};
    ChapelProfile *p = &run.profile;
    p->rows = t->rows;
    p->cols = t->cols;
    p->batch = t->batch;
    p->features = tune_format(options, "inputFormat", "FP32");
    p->weights = tune_format(options, "weightFormat", t->batch ? "BF16" : "FP32");
    p->mma = g_cf.gpu_tensor_cores;
    p->inline_args = g_cf.gpu_inline_args;
    if (p->mma && (strcmp(p->features, "FP32") || strcmp(p->weights, "BF16")))
        cf_die(0, "tensor-core tuning requires FP32 activations and packed BF16 weights");
    tune_variants(&run, options);
    char directory[PATH_MAX];
    ChapelOptions candidate = *options;
    candidate.cache_dir = tune_directory(options->cache_dir, directory);
    candidate.tuning = true;
    candidate.tuning_batch = t->batch != 0;
    candidate.packed_features = strcmp(p->features, "FP32") != 0;
    candidate.packed_weights = strcmp(p->weights, "FP32") != 0;
    for (int i = 0; i < run.count; i++) {
        candidate.mma_scalar_loads = p->mma && !t->naxes && i == 1;
        p->required[i] = tune_compile(&run.kernels[i], &candidate, source, path);
        if (p->mma && p->required[i] % 32)
            cf_die(0, "tensor-core tuning requires a whole number of warps per block");
        if (!!p->required[i] != !!p->required[0])
            cf_die(0, "use @gpu.blockSize consistently across tuning candidates");
    }
    void *library = NULL;
    const char *error = cf_cuda_driver_open(&run.cu, &library);
    if (error) cf_die(0, "--gpu-tune: %s", error);
    tune_device(&run);
    ChCudaVectorChoice choice = tune_select(&run, candidate.cache_dir);
    dlclose(library);
    TuneKernel *winner = &run.kernels[choice.kernel];
    if (!cf_gpu_restore_source(winner->ptx, strlen(winner->ptx))) cf_die(0, "cannot emit tuned PTX");
    p->scalar_loads = p->mma && !t->naxes && choice.kernel == 1;
    p->threads = choice.threads;
    p->specialization = p->batch ? "batch" : profile_specialization(t->naxes != 0, choice.kernel);
    chapel_report_profile(p, choice.warp ? CH_SCHEDULE_WARP : CH_SCHEDULE_THREAD);
    for (int i = 0; i < run.count; i++) free(run.kernels[i].ptx);
}
#else
static void chapel_tune(const ChapelTuneOptions *t, const ChapelOptions *options,
                        const char *source, const char *path) {
    (void)t; (void)options; (void)source; (void)path;
    cf_die(0, "--gpu-tune requires a Linux CUDA host");
}
#endif
