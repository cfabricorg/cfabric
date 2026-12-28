/* CLI-only reader for the vector measurements in examples/chapel/project_cuda.py.
 * The build host needs neither a CUDA driver nor a Python interpreter. */
#include "cuda_tuning.h"
#include "lsp/json.h"

typedef struct {
    unsigned rows, cols, threads, sm, driver;
    char uuid[33], ptx[65], settings[4][48];
    const char *features, *weights, *specialization;
} ChapelProfile;

static void profile_invalid(const char *field) __attribute__((noreturn));
static void profile_invalid(const char *field) {
    cf_die(0, "invalid --gpu-profile: %s", field);
}

static void profile_object(const Json *j, size_t token, int expected) {
    if (!json_is(j, token, '{')) profile_invalid("missing object");
    for (size_t i = token + 1; i < j->tokens[token].next; i = j->tokens[i+1].next) expected--;
    if (expected) profile_invalid("unexpected field count");
}

static uint64_t profile_integer(const Json *j, size_t i, uint64_t limit) {
    if (!i) profile_invalid("missing integer");
    const char *start = j->text + j->tokens[i].start;
    char *end;
    errno = 0;
    unsigned long long n = strtoull(start, &end, 10);
    if (*start < '1' || *start > '9' || errno || n > limit || end != j->text + j->tokens[i].end)
        profile_invalid("expected a positive integer in range");
    return n;
}

static void profile_hex(const Json *j, size_t i, char *out, size_t length) {
    char *value = json_string(j, i);
    if (!value || strlen(value) != length || strspn(value, "0123456789abcdef") != length)
        profile_invalid("expected a hex identifier or digest");
    memcpy(out, value, length + 1);
    free(value);
}

static void profile_checksum(const Json *j, size_t key, size_t samples, size_t selected) {
    profile_object(j, 1, selected ? 4 : 3);
    profile_object(j, key, 10);
    char expected[65];
    profile_hex(j, json_get(j, 1, "checksum"), expected, 64);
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
    uint8_t digest[32];
    cf_sha256(data, size, digest);
    free(data);
    char actual[65];
    for (int i = 0; i < 32; i++) sprintf(actual + 2*i, "%02x", digest[i]);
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
    if ((version != 1 && version != 5) || (version == 5) != (selected != 0) ||
        profile_integer(&j, json_get(&j, key, "trials"), INT32_MAX) != CH_CUDA_TRIALS)
        profile_invalid("unsupported version or trial count");
    profile_integer(&j, json_get(&j, key, "repeats"), INT32_MAX);
    profile->rows = profile_integer(&j, json_get(&j, key, "rows"), INT32_MAX);
    profile->cols = profile_integer(&j, json_get(&j, key, "cols"), INT32_MAX);
    profile->features = profile_format(&j, json_get(&j, key, "features"));
    profile->weights = profile_format(&j, json_get(&j, key, "weights"));
    size_t gpu = json_get(&j, key, "gpu");
    profile_object(&j, gpu, 4);
    if (!json_is(&j, json_get(&j, gpu, "name"), '"')) profile_invalid("missing device name");
    profile->sm = profile_integer(&j, json_get(&j, gpu, "sm"), INT32_MAX);
    profile->driver = profile_integer(&j, json_get(&j, gpu, "driver"), INT32_MAX);
    profile_hex(&j, json_get(&j, gpu, "uuid"), profile->uuid, 32);
    size_t threads = json_get(&j, key, "threads"), item = json_first(&j, threads);
    for (unsigned t = 64; t <= 256; t *= 2) {
        if (profile_integer(&j, item, 256) != t) profile_invalid("unexpected block sizes");
        item = json_next(&j, threads, item);
    }
    if (item) profile_invalid("unexpected block sizes");

    ChCudaVectorTimes timings;
    int count = ch_cuda_vector_count(version, profile->cols);
    profile_object(&j, samples, count * 3);
    char hashes[CH_CUDA_KERNELS][65];
    size_t ptx = json_get(&j, key, "ptx");
    profile_object(&j, ptx, count);
    for (int k = 0; k < count; k++) {
        const char *kernel = ch_cuda_vector_names[k];
        profile_hex(&j, json_get(&j, ptx, kernel), hashes[k], 64);
        for (int b = 0; b < 3; b++) {
            char name[32];
            snprintf(name, sizeof(name), "%s-%u", kernel, ch_cuda_threads[b]);
            size_t times = json_get(&j, samples, name);
            item = json_first(&j, times);
            for (int i = 0; i < CH_CUDA_TRIALS; i++) {
                timings.ns[k][b][i] = profile_integer(&j, item, INT64_MAX);
                item = json_next(&j, times, item);
            }
            if (item) profile_invalid("expected seven samples");
        }
    }
    ChCudaVectorChoice choice = ch_cuda_choose_vector(&timings, count, profile->cols,
                                                      strcmp(profile->weights, "FP32") != 0, true);
    if (selected) {
        char name[32];
        snprintf(name, sizeof(name), "%s-%u", ch_cuda_vector_names[choice.kernel], choice.threads);
        char *stored = json_string(&j, selected);
        bool matches = stored && !strcmp(stored, name);
        free(stored);
        if (!matches) profile_invalid("selection does not match the timings");
    }
    options->schedule = choice.warp ? CH_SCHEDULE_WARP : CH_SCHEDULE_THREAD;
    profile->threads = choice.threads;
    memcpy(profile->ptx, hashes[choice.kernel], sizeof(profile->ptx));
    bool fixed = choice.kernel >= CH_CUDA_FIXED_THREAD, unrolled = choice.kernel == CH_CUDA_UNROLLED;
    profile->specialization = unrolled ? "unrolled" : fixed ? "fixed" : "dynamic";
    json_free(&j);
    options->profile_ptx = profile->ptx;
    profile_setting(options, profile->settings[0], "inputFormat", profile->features);
    profile_setting(options, profile->settings[1], "weightFormat", profile->weights);
    if (version == 5) {
        char width[16];
        snprintf(width, sizeof(width), "%u", fixed ? profile->cols : 0);
        profile_setting(options, profile->settings[2], "fixedCols", width);
        profile_setting(options, profile->settings[3], "unroll", unrolled ? "true" : "false");
    }
}

static void chapel_report_profile(const ChapelProfile *p, ChapelSchedule schedule) {
    bool warp = schedule == CH_SCHEDULE_WARP;
    unsigned blocks = ((uint64_t)p->rows * (warp ? 32 : 1) + p->threads - 1) / p->threads;
    fprintf(stderr, "Chapel CUDA profile: rows=%u cols=%u features=%s weights=%s schedule=%s "
            "blocks=%u threads=%u uuid=%s sm=%u driver=%u specialization=%s\n", p->rows, p->cols, p->features,
            p->weights, warp ? "warp" : "thread", blocks, p->threads, p->uuid, p->sm, p->driver,
            p->specialization);
}
