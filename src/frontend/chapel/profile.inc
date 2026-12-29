/* CLI-only profiles for native tuning and examples/chapel/project_cuda.py.
 * The build host needs neither a CUDA driver nor a Python interpreter. */
#include "cuda_tuning.h"
#include "lsp/json.h"

typedef struct {
    unsigned rows, cols, batch, threads, sm, driver, required[CH_TUNE_VARIANTS];
    bool mma, inline_args, scalar_loads;
    char uuid[33], ptx[65], settings[4][48];
    char params[CH_TUNE_AXES][CH_TUNE_SETTING];
    const char *features, *weights, *specialization;
} ChapelProfile;

/* A packed warp produces 16 outputs across up to eight batch rows.
 * The kernel advances to subsequent groups of eight internally. */
static unsigned profile_blocks(const ChapelProfile *p, bool warp, unsigned threads) {
    uint64_t work = p->mma ? ((p->rows + 15ull)/16)*32 : (uint64_t)p->rows * (warp ? 32 : 1);
    return (unsigned)((work + threads - 1) / threads);
}

static bool profile_shape_fits(unsigned rows, unsigned cols, unsigned batch, bool packed) {
    uint64_t limit = SIZE_MAX / sizeof(float);
    if (limit > INT32_MAX) limit = INT32_MAX;
    uint64_t stored = packed ? (rows + 15ull) & ~15ull : rows;
    return stored * cols <= limit && (uint64_t)batch * rows <= limit &&
           (uint64_t)batch * cols <= limit;
}

static void profile_invalid(const char *field) __attribute__((noreturn));
static void profile_invalid(const char *field) {
    cf_die(0, "invalid --gpu-profile: %s", field);
}

static void profile_object(const Json *j, size_t token, int expected) {
    if (!json_is(j, token, '{')) profile_invalid("missing object");
    for (size_t i = token + 1; i < j->tokens[token].next; i = j->tokens[i+1].next) expected--;
    if (expected) profile_invalid("unexpected field count");
}

static uint64_t profile_positive(const Json *j, size_t i, uint64_t limit) {
    if (!i) return 0;
    const char *start = j->text + j->tokens[i].start;
    char *end;
    errno = 0;
    unsigned long long n = strtoull(start, &end, 10);
    if (*start < '1' || *start > '9' || errno || n > limit || end != j->text + j->tokens[i].end)
        return 0;
    return n;
}

static uint64_t profile_integer(const Json *j, size_t i, uint64_t limit) {
    uint64_t n = profile_positive(j, i, limit);
    if (!n) profile_invalid("expected a positive integer in range");
    return n;
}

/* A malformed cache entry is a miss. Explicit profile inputs are strict. */
static bool profile_samples(const Json *j, size_t samples, const char *kernel, ChCudaBlocks times, unsigned required) {
    for (int b = 0; b < (required ? 1 : 3); b++) {
        char name[32];
        snprintf(name, sizeof(name), "%s-%u", kernel, required ? required : ch_cuda_threads[b]);
        size_t list = json_get(j, samples, name), item = json_first(j, list);
        for (int i = 0; i < CF_TUNE_TRIALS; i++) {
            times[b][i] = profile_positive(j, item, INT64_MAX);
            if (!times[b][i]) return false;
            item = json_next(j, list, item);
        }
        if (item) return false;
    }
    return true;
}

static void profile_hex(const Json *j, size_t i, char *out, size_t length) {
    char *value = json_string(j, i);
    if (!value || strlen(value) != length || strspn(value, "0123456789abcdef") != length)
        profile_invalid("expected a hex identifier or digest");
    memcpy(out, value, length + 1);
    free(value);
}

static void profile_hash(const char *data, size_t size, char hex[65]) {
    uint8_t digest[32];
    cf_sha256(data, size, digest);
    for (int i = 0; i < 32; i++) sprintf(hex + 2*i, "%02x", digest[i]);
}

static void profile_digest(const Json *j, size_t key, size_t samples, size_t selected, char hex[65]) {
    char *data = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&data, &size);
    if (!out) cf_die(0, "cannot verify --gpu-profile");
    fputc('[', out);
    bool ok = json_sorted(out, j, key);
    fputc(',', out);
    ok = ok && json_sorted(out, j, samples);
    if (selected) {
        fputc(',', out);
        ok = ok && json_sorted(out, j, selected);
    }
    fputc(']', out);
    if (fclose(out)) cf_die(0, "cannot verify --gpu-profile");
    if (!ok) { free(data); profile_invalid("invalid or duplicate field"); }
    profile_hash(data, size, hex);
    free(data);
}

static void profile_checksum(const Json *j, size_t key, size_t samples, size_t selected) {
    profile_object(j, 1, selected ? 4 : 3);
    char expected[65];
    profile_hex(j, json_get(j, 1, "checksum"), expected, 64);
    char actual[65];
    profile_digest(j, key, samples, selected, actual);
    if (strcmp(actual, expected)) profile_invalid("checksum mismatch");
}

static const char *profile_format(const Json *j, size_t token) {
    const char *formats[] = {"FP32", "FP16", "BF16"};
    char *value = json_string(j, token);
    for (int i = 0; value && i < 3; i++) {
        if (!strcmp(value, formats[i])) {
            free(value);
            return formats[i];
        }
    }
    profile_invalid("unsupported storage format");
}

static void profile_setting(ChapelOptions *options, char setting[48], const char *name, const char *fmt) {
    snprintf(setting, 48, "%s=%s", name, fmt);
    for (int i = 0; i < options->count; i++) {
        const char *arg = options->settings[i];
        if (CF_CSTR_PREFIX(arg, "ProjectionConfig.")) arg += 17;
        if (strcspn(arg, "=") == strlen(name) && !strncmp(arg, name, strlen(name))) {
            if (!strcmp(arg, name) && !strcmp(fmt, "true")) return;
            if (strcmp(arg, setting)) cf_die(0, "--gpu-profile requires -s%s", setting);
            return;
        }
    }
    if (options->count == CH_MAX_SETTINGS) cf_die(0, "too many Chapel settings");
    options->settings[options->count++] = setting;
}

/* Explicit parameter searches have one schedule. Compare the tuned block
 * size of each tuple against the tuned first tuple, in command-line order. */
static ChCudaVectorChoice profile_choose(const ChCudaBlocks *times, int count,
                                          const ChapelProfile *p, bool custom, bool warp) {
    if (!custom && !p->batch) return ch_cuda_choose_vector(times, count, p->cols, strcmp(p->weights, "FP32") != 0,
                                                true, p->required[0] ? p->required : NULL);
    CfTuneSamples finalists[CH_TUNE_VARIANTS];
    unsigned threads[CH_TUNE_VARIANTS];
    for (int k = 0; k < count; k++) {
        size_t b = p->required[k] ? 0 : cf_tune_best(times[k], 3, true);
        memcpy(finalists[k], times[k][b], sizeof(finalists[k]));
        threads[k] = p->required[k] ? p->required[k] : ch_cuda_threads[b];
    }
    int best = cf_tune_best(finalists, count, true);
    return (ChCudaVectorChoice){best, threads[best], warp};
}

static const char *profile_kernel(bool custom, int k, char name[16]) {
    if (custom) snprintf(name, 16, "case%d", k);
    else strcpy(name, ch_cuda_vector_names[k]);
    return name;
}

static const char *profile_specialization(bool custom, int k) {
    if (custom) return "custom";
    if (k == CH_CUDA_UNROLLED) return "unrolled";
    return k >= CH_CUDA_FIXED_THREAD ? "fixed" : "dynamic";
}

typedef char ProfileParams[CH_TUNE_AXES][CH_TUNE_SETTING];

static int profile_params(const Json *j, size_t params, ProfileParams *rows) {
    int count = 0, axes = 0;
    for (size_t row = json_first(j, params); row; row = json_next(j, params, row)) {
        if (count == CH_TUNE_VARIANTS) profile_invalid("too many parameter sets");
        int n = 0;
        for (size_t i = json_first(j, row); i; i = json_next(j, row, i)) {
            char *setting = json_string(j, i);
            const char *eq = setting ? strchr(setting, '=') : NULL;
            if (!eq || eq == setting || !eq[1] || strlen(setting) >= CH_TUNE_SETTING || n >= CH_TUNE_AXES)
                profile_invalid("invalid parameter");
            if (count && strncmp(setting, rows[0][n], eq - setting + 1)) profile_invalid("inconsistent axes");
            strcpy(rows[count][n++], setting);
            free(setting);
        }
        if (!n || (count && n != axes)) profile_invalid("invalid parameter set");
        axes = n;
        count++;
    }
    if (!count) profile_invalid("missing parameter sets");
    return count;
}

static void chapel_read_profile(ChapelOptions *options, ChapelProfile *profile) {
    char text[16384];
    const char *path = options->profile_path;
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode))
        cf_die(0, "expected a regular --gpu-profile file at '%s'", path);
    FILE *file = cf_safe_fopen(path);
    if (!file || fstat(fileno(file), &st) || !S_ISREG(st.st_mode))
        cf_die(0, "cannot read --gpu-profile '%s'", path);
    size_t len = fread(text, 1, sizeof(text), file);
    bool ok = feof(file) && !ferror(file);
    fclose(file);
    if (!ok || len == sizeof(text) || memchr(text, 0, len)) profile_invalid("expected JSON under 16 KiB");
    text[len] = 0;
    Json j;
    if (!json_parse(&j, text)) profile_invalid("expected JSON");
    size_t key = json_get(&j, 1, "key"), samples = json_get(&j, 1, "samples_ns");
    size_t selected = json_get(&j, 1, "selected");
    profile_checksum(&j, key, samples, selected);
    unsigned version = profile_integer(&j, json_get(&j, key, "version"), INT32_MAX);
    profile->mma = version == 9;
    bool batch = version == 8 || profile->mma, constrained = version == 7, warp = false;
    bool custom = version == 6 || ((batch || constrained) && json_get(&j, key, "params"));
    profile_object(&j, key, (custom ? 12 : 10) + (batch ? 2 : 0) + profile->mma);
    if (batch) {
        profile->batch = profile_integer(&j, json_get(&j, key, "batch"), INT32_MAX);
        char *mode = json_string(&j, json_get(&j, key, "blockMode"));
        if (!mode || (strcmp(mode, "required") && strcmp(mode, "search"))) profile_invalid("invalid block mode");
        constrained = !strcmp(mode, "required");
        free(mode);
    }
    if ((version != 1 && version != 5 && !custom && !constrained && !batch) || (version != 1) != (selected != 0) ||
        profile_integer(&j, json_get(&j, key, "trials"), INT32_MAX) != CF_TUNE_TRIALS)
        profile_invalid("unsupported version or trial count");
    profile_integer(&j, json_get(&j, key, "repeats"), INT32_MAX);
    profile->rows = profile_integer(&j, json_get(&j, key, "rows"), INT32_MAX);
    profile->cols = profile_integer(&j, json_get(&j, key, "cols"), INT32_MAX);
    if (batch && !profile_shape_fits(profile->rows, profile->cols, profile->batch, profile->mma))
        profile_invalid("batch exceeds projection indexing limits");
    profile->features = profile_format(&j, json_get(&j, key, "features"));
    profile->weights = profile_format(&j, json_get(&j, key, "weights"));
    if (profile->mma) {
        char *abi = json_string(&j, json_get(&j, key, "packedMma"));
        if (!abi || (strcmp(abi, "inline") && strcmp(abi, "buffer")) ||
            (profile->cols & 15) || strcmp(profile->features, "FP32") || strcmp(profile->weights, "BF16"))
            profile_invalid("invalid packed MMA profile");
        profile->inline_args = !strcmp(abi, "inline");
        free(abi);
        g_cf.gpu_tensor_cores = g_cf.gpu_packed_mma = true;
        g_cf.gpu_inline_args = profile->inline_args;
    }
    size_t gpu = json_get(&j, key, "gpu");
    profile_object(&j, gpu, 4);
    if (!json_is(&j, json_get(&j, gpu, "name"), '"')) profile_invalid("missing device name");
    profile->sm = profile_integer(&j, json_get(&j, gpu, "sm"), INT32_MAX);
    profile->driver = profile_integer(&j, json_get(&j, gpu, "driver"), INT32_MAX);
    profile_hex(&j, json_get(&j, gpu, "uuid"), profile->uuid, 32);
    size_t threads = json_get(&j, key, "threads"), item = json_first(&j, threads);
    ChCudaBlocks timings[CH_TUNE_VARIANTS];
    int count = profile->mma ? 2 : batch ? 1 : ch_cuda_vector_count(version, profile->cols);
    ProfileParams param_rows[CH_TUNE_VARIANTS] = {0};
    if (custom) {
        char *schedule = json_string(&j, json_get(&j, key, "schedule"));
        if (!schedule || (strcmp(schedule, "thread") && strcmp(schedule, "warp"))) profile_invalid("invalid schedule");
        warp = !strcmp(schedule, "warp");
        if (batch && warp) profile_invalid("invalid batch schedule");
        free(schedule);
        count = profile_params(&j, json_get(&j, key, "params"), param_rows);
    }
    for (int i = 0; i < (constrained ? count : 3); i++) {
        unsigned n = profile_integer(&j, item, 1024);
        if (profile->mma && n % 32) profile_invalid("MMA needs full warps");
        if (constrained) profile->required[i] = n;
        else if (n != (64u << i)) profile_invalid("unexpected block sizes");
        item = json_next(&j, threads, item);
    }
    if (item) profile_invalid("unexpected block sizes");
    profile_object(&j, samples, count * (constrained ? 1 : 3));
    char hashes[CH_TUNE_VARIANTS][65], label[16];
    size_t ptx = json_get(&j, key, "ptx");
    profile_object(&j, ptx, count);
    for (int k = 0; k < count; k++) {
        const char *kernel = profile_kernel(custom || batch, k, label);
        profile_hex(&j, json_get(&j, ptx, kernel), hashes[k], 64);
        if (!profile_samples(&j, samples, kernel, timings[k], profile->required[k])) profile_invalid("expected seven positive samples");
    }
    ChCudaVectorChoice choice = profile_choose(timings, count, profile, custom, warp);
    if (selected) {
        char name[32];
        snprintf(name, sizeof(name), "%s-%u", profile_kernel(custom || batch, choice.kernel, label), choice.threads);
        char *stored = json_string(&j, selected);
        bool matches = stored && !strcmp(stored, name);
        free(stored);
        if (!matches) profile_invalid("selection does not match the timings");
    }
    options->schedule = profile->mma ? CH_SCHEDULE_DEFAULT :
                        choice.warp ? CH_SCHEDULE_WARP : CH_SCHEDULE_THREAD;
    profile->scalar_loads = options->mma_scalar_loads = profile->mma && !custom && choice.kernel == 1;
    profile->threads = choice.threads;
    memcpy(profile->ptx, hashes[choice.kernel], sizeof(profile->ptx));
    bool fixed = choice.kernel >= CH_CUDA_FIXED_THREAD, unrolled = choice.kernel == CH_CUDA_UNROLLED;
    if (custom) {
        memcpy(profile->params, param_rows[choice.kernel], sizeof(profile->params));
        for (int i = 0; i < CH_TUNE_AXES && profile->params[i][0]; i++) {
            if (options->count == CH_MAX_SETTINGS) cf_die(0, "too many Chapel settings");
            options->settings[options->count++] = profile->params[i];
        }
    }
    profile->specialization = batch ? "batch" : profile_specialization(custom, choice.kernel);
    json_free(&j);
    options->profile_threads = choice.threads;
    options->profile_ptx = profile->ptx;
    if ((!custom && !batch) || strcmp(profile->features, "FP32"))
        profile_setting(options, profile->settings[0], "inputFormat", profile->features);
    if (!profile->mma && (batch || !custom || strcmp(profile->weights, "FP32")))
        profile_setting(options, profile->settings[1], "weightFormat", profile->weights);
    if (version == 5 || (version == 7 && !custom)) {
        char width[16];
        snprintf(width, sizeof(width), "%u", fixed ? profile->cols : 0);
        profile_setting(options, profile->settings[2], "fixedCols", width);
        profile_setting(options, profile->settings[3], "unroll", unrolled ? "true" : "false");
    }
}

static void chapel_report_profile(const ChapelProfile *p, ChapelSchedule schedule) {
    bool warp = schedule == CH_SCHEDULE_WARP;
    unsigned blocks = profile_blocks(p, warp, p->threads);
    if (p->mma)
        fprintf(stderr, "Chapel packed MMA: tile=16x8x16 loads=%u abi=%s\n",
                p->scalar_loads ? 1 : 2, p->inline_args ? "inline" : "buffer");
    if (p->batch) fprintf(stderr, "Chapel CUDA batch=%u\n", p->batch);
    fprintf(stderr, "Chapel CUDA profile: rows=%u cols=%u features=%s weights=%s schedule=%s "
            "blocks=%u threads=%u uuid=%s sm=%u driver=%u specialization=%s\n", p->rows, p->cols, p->features,
            p->weights, p->mma ? "mma" : warp ? "warp" : "thread", blocks, p->threads, p->uuid, p->sm, p->driver,
            p->specialization);
}
