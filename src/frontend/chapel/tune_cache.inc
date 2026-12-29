/* Cache native timings separately from Python launcher timings. Profiles
 * exported explicitly use the same schema and checksum as offline replay. */
static const char *tune_directory(const char *requested, char path[PATH_MAX]) {
    const char *root = cf_safe_getenv("XDG_CACHE_HOME"), *suffix = "";
    if (!root || *root != '/') { root = cf_safe_getenv("HOME"); suffix = "/.cache"; }
    int length = requested ? snprintf(path, PATH_MAX, "%s", requested) :
                 root && *root == '/' ? snprintf(path, PATH_MAX, "%s%s/cfabric/chapel/native", root, suffix) : -1;
    struct stat st;
    if (length <= 0 || length >= PATH_MAX) goto unavailable;
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        int rc = mkdir(path, 0700);
        *p = '/';
        if (rc && errno != EEXIST) goto unavailable;
    }
    if ((mkdir(path, 0700) && errno != EEXIST) || lstat(path, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022)) goto unavailable;
    return path;
unavailable:
    fprintf(stderr, "Chapel CUDA tuning cache unavailable, continuing without cache\n");
    return NULL;
}

static char *tune_key(const TuneRun *run) {
    char *data = NULL;
    size_t size;
    FILE *f = open_memstream(&data, &size);
    if (!f) cf_die(0, "cannot create tuning key");
    const ChapelProfile *p = &run->profile;
    const ChapelTuneOptions *t = run->options;
    fputc('{', f);
    if (p->mma) fprintf(f, "\"packedMma\":\"%s\",", p->inline_args ? "inline" : "buffer");
    if (p->batch) fprintf(f, "\"batch\":%u,\"blockMode\":\"%s\",", p->batch,
                          p->required[0] ? "required" : "search");
    fprintf(f, "\"cols\":%u,\"features\":\"%s\",\"gpu\":{\"driver\":%u,\"name\":",
            p->cols, p->features, p->driver);
    json_quote(f, run->gpu);
    fprintf(f, ",\"sm\":%u,\"uuid\":\"%s\"}", p->sm, p->uuid);
    if (t->naxes) {
        fputs(",\"params\":[", f);
        for (int k = 0; k < run->count; k++) {
            fputs(k ? ",[" : "[", f);
            for (unsigned i = 0; i < t->naxes; i++) {
                if (i) fputc(',', f);
                json_quote(f, run->kernels[k].params[i]);
            }
            fputc(']', f);
        }
        fputc(']', f);
        fprintf(f, ",\"schedule\":\"%s\"", run->kernels[0].warp ? "warp" : "thread");
    }
    fputs(",\"ptx\":{", f);
    for (int k = 0; k < run->count; k++)
        fprintf(f, "%s\"%s\":\"%s\"", k ? "," : "", run->kernels[k].name, run->kernels[k].hash);
    fprintf(f, "},\"repeats\":%u,\"rows\":%u,\"threads\":[", t->repeats, p->rows);
    if (p->required[0]) {
        for (int k = 0; k < run->count; k++) fprintf(f, "%s%u", k ? "," : "", p->required[k]);
    } else fputs("64,128,256", f);
    fprintf(f, "],\"trials\":%d,\"version\":%d,\"weights\":\"%s\"}", CF_TUNE_TRIALS,
            p->mma ? 9 : p->batch ? 8 : p->required[0] ? 7 : t->naxes ? 6 : 5, p->weights);
    if (fclose(f)) cf_die(0, "cannot write tuning key");
    return data;
}

static char *tune_record(const TuneRun *run, const char *key, ChCudaVectorChoice *choice) {
    *choice = profile_choose(run->times, run->count, &run->profile, run->options->naxes, run->kernels[0].warp);
    char *data = NULL;
    size_t size;
    FILE *f = open_memstream(&data, &size);
    if (!f) cf_die(0, "cannot create tuning profile");
    fprintf(f, "{\"key\":%s,\"samples_ns\":{", key);
    for (int k = 0; k < run->count; k++) {
        unsigned required = run->profile.required[k];
        for (int b = 0; b < (required ? 1 : 3); b++) {
            fprintf(f, "%s\"%s-%u\":[", k || b ? "," : "", run->kernels[k].name, required ? required : ch_cuda_threads[b]);
            for (int i = 0; i < CF_TUNE_TRIALS; i++)
                fprintf(f, "%s%llu", i ? "," : "", (unsigned long long)run->times[k][b][i]);
            fputc(']', f);
        }
    }
    fprintf(f, "},\"selected\":\"%s-%u\",\"checksum\":\"%064d\"}\n", run->kernels[choice->kernel].name,
            choice->threads, 0);
    if (fclose(f) || size >= 16384) cf_die(0, "cannot write tuning profile under 16 KiB");
    Json j;
    if (!json_parse(&j, data)) cf_die(0, "cannot encode tuning profile");
    char digest[65];
    profile_digest(&j, json_get(&j, 1, "key"), json_get(&j, 1, "samples_ns"), json_get(&j, 1, "selected"), digest);
    memcpy(data + j.tokens[json_get(&j, 1, "checksum")].start + 1, digest, 64);
    json_free(&j);
    return data;
}

/* Rebuild the entire expected record from the samples and the current
 * key. A stale key, bad checksum, or mismatched winner is a cache miss. */
static char *tune_cached(TuneRun *run, const char *path, const char *key, ChCudaVectorChoice *choice) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    char data[16384];
    ssize_t n = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                !(st.st_mode & 0022) && st.st_size < (off_t)sizeof(data)
                ? read(fd, data, sizeof(data)) : -1;
    close(fd);
    if (n <= 0 || n != st.st_size || (size_t)n == sizeof(data)) return NULL;
    data[n] = 0;
    Json j;
    if (!json_parse(&j, data)) return NULL;
    size_t samples = json_get(&j, 1, "samples_ns");
    bool valid = true;
    for (int k = 0; k < run->count && valid; k++)
        valid = profile_samples(&j, samples, run->kernels[k].name, run->times[k], run->profile.required[k]);
    char *expected = valid ? tune_record(run, key, choice) : NULL;
    json_free(&j);
    if (expected && strlen(expected) == (size_t)n && !memcmp(data, expected, n)) return expected;
    free(expected);
    return NULL;
}

static bool tune_publish(const char *path, const char *record) {
    char temp[PATH_MAX + 96];
    if (snprintf(temp, sizeof(temp), "%s.XXXXXX", path) >= (int)sizeof(temp)) return false;
    int fd = mkstemp(temp);
    if (fd < 0) return false;
    size_t size = strlen(record);
    bool ok = write(fd, record, size) == (ssize_t)size;
    if (close(fd) || !ok || rename(temp, path)) {
        unlink(temp);
        return false;
    }
    return true;
}

static ChCudaVectorChoice tune_select(TuneRun *run, const char *directory) {
    const ChapelTuneOptions *t = run->options;
    char *key = tune_key(run), *record = NULL;
    char path[PATH_MAX + 80], hash[65];
    ChCudaVectorChoice choice;
    if (directory) {
        profile_hash(key, strlen(key), hash);
        snprintf(path, sizeof(path), "%s/tune-%s.json", directory, hash);
        if (!t->retune) record = tune_cached(run, path, key, &choice);
    }
    bool hit = record != NULL;
    if (!hit) {
        tune_benchmark(run);
        record = tune_record(run, key, &choice);
        if (directory && !tune_publish(path, record)) fprintf(stderr, "cannot cache timings at %s\n", path);
    }
    if (t->profile_out && !tune_publish(t->profile_out, record))
        cf_die(0, "cannot write --gpu-profile-out '%s'", t->profile_out);
    TuneKernel *k = &run->kernels[choice.kernel];
    int b = 0;
    while (!run->profile.required[0] && ch_cuda_threads[b] != choice.threads) b++;
    fprintf(stderr, "Chapel CUDA tune: %s gpu=%s candidates=%d selected=%s-%u median=%.3f us",
            hit ? "cache hit" : "measured", run->gpu, (run->profile.required[0] ? 1 : 3) * run->count, k->name, choice.threads,
            cf_tune_median(run->times[choice.kernel][b]) / (1000.0 * t->repeats));
    for (unsigned i = 0; i < t->naxes; i++) fprintf(stderr, " -s%s", k->params[i]);
    fputc('\n', stderr);
    free(record);
    free(key);
    return choice;
}
