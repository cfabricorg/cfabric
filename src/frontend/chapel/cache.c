/* Cache emitted GPU source after Chapel resolution. Resolving imports on
 * every invocation also catches a new module earlier on the search path. */
#include "internal.h"
#include "cf_str.h"
#include "cfabric_ir.h"
#include "policy.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static bool compiler_stamp(FILE *key, const char *program) {
    struct stat st;
#ifdef __linux__
    if (stat("/proc/self/exe", &st))
#endif
    {
        char path[PATH_MAX];
        if (!strchr(program, '/')) {
            if (!cf_find_executable(program, path)) return false;
            program = path;
        }
        if (stat(program, &st)) return false;
    }
#ifdef __APPLE__
    struct timespec modified = st.st_mtimespec, changed = st.st_ctimespec;
#else
    struct timespec modified = st.st_mtim, changed = st.st_ctim;
#endif
    uint64_t stamp[] = {st.st_dev, st.st_ino, st.st_size, modified.tv_sec, modified.tv_nsec,
                        changed.tv_sec, changed.tv_nsec};
    return fwrite(stamp, sizeof(stamp), 1, key) == 1;
}

static void input(FILE *key, const char *path, const char *source) {
    uint8_t digest[32];
    cf_sha256(source, strlen(source), digest);
    fprintf(key, "%s%c", path, 0);
    fwrite(digest, sizeof(digest), 1, key);
}

static bool cache_key(Parser *p, const char *source, uint8_t digest[32]) {
    const ChapelOptions *options = p->options;
    char *data = NULL;
    size_t size = 0;
    FILE *key = open_memstream(&data, &size);
    if (!key) return false;
    bool ok = compiler_stamp(key, options->argv[0]);
    fprintf(key, "chapel-gpu-1/%u/%u/%u%c", g_cf.target_arch, g_cf.target_os, g_cf.cli_flags, 0);
    /* Both profile replay and live searches inject settings after parsing
     * argv. Different variants can have identical command lines. */
    if (options->profile_ptx || options->tuning) {
        fprintf(key, "profile/%u/%s%c", options->schedule, options->profile_ptx ? options->profile_ptx : "tune", 0);
        if (g_cf.gpu_tensor_cores)
            fprintf(key, "mma/%u/%u/%u%c", g_cf.gpu_packed_mma, g_cf.gpu_inline_args,
                    options->mma_scalar_loads, 0);
        for (int i = 0; i < options->count; i++) fprintf(key, "%s%c", options->settings[i], 0);
    }
    /* Keep ordered options, including -M, -s, target features and the
     * kernel filter. Output names do not affect the generated program. */
    for (int i = 1; i < options->argc; i++) {
        const char *arg = options->argv[i];
        if (!strcmp(arg, "-o")) { i++; continue; }
        if (CF_CSTR_PREFIX(arg, "--gpu-dump=") || CF_CSTR_PREFIX(arg, "--gpu-cache=")) continue;
        if (options->tuning && (CF_CSTR_PREFIX(arg, "--gpu-profile-out=") ||
            CF_CSTR_PREFIX(arg, "--gpu-repeats=") || CF_CSTR_PREFIX(arg, "--gpu-device=") ||
            CF_CSTR_PREFIX(arg, "--gpu-rows=") || CF_CSTR_PREFIX(arg, "--gpu-cols=") ||
            CF_CSTR_PREFIX(arg, "--gpu-tune-param=") || !strcmp(arg, "--gpu-retune"))) continue;
        fprintf(key, "%s%c", arg, 0);
    }
    fputc(0, key);
    input(key, p->path ? p->path : "", source);
    for (Module *m = p->modules; m; m = m->next) input(key, m->path, m->source);
    if (ferror(key)) ok = false;
    if (fclose(key)) ok = false;
    if (ok) cf_sha256(data, size, digest);
    free(data);
    return ok;
}

const char *ch_cache_path(Parser *p, const char *source) {
    const char *dir = p->options->cache_dir;
    if (cf_safe_enabled() || (g_cf.cli_flags & (CLI_GPU_RUN | CLI_GPU_PERSIST |
        CLI_DUMP_NETLIST | CLI_DUMP_DISASM | CLI_DUMP_STATS | CLI_DEBUG | CLI_HEATMAP | CLI_TIMING)) ||
        g_cf_pgo_gen_path[0] || g_cf_pgo_use_path[0] || cf_safe_getenv("CF_NO_OPT") ||
        cf_safe_getenv("CF_SKIP_PASS") || cf_safe_getenv("CF_OPT_TRACE") ||
        cf_safe_getenv("CF_LINK_TRACE") || cf_safe_getenv("CF_JIT_TRACE") ||
        cf_safe_getenv("CF_PEEL_TRACE") || cf_safe_getenv("CF_INLINE_DEBUG") ||
        cf_safe_getenv("CF_SROA_DEBUG")) {
        fprintf(stderr, "Chapel GPU cache bypassed\n");
        return NULL;
    }
    struct stat st;
    uint8_t digest[32];
    if ((mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022) || !cache_key(p, source, digest)) {
        fprintf(stderr, "Chapel GPU cache unavailable at '%s', compiling directly\n", dir);
        return NULL;
    }
    char *path = ch_alloc(p, strlen(dir) + 1 + 64 + 1);
    int start = sprintf(path, "%s/", dir);
    for (int i = 0; i < 32; i++) sprintf(path + start + 2*i, "%02x", digest[i]);
    return path;
}

/* Bind the payload to its key. A truncated entry or a file copied over
 * another variant is a miss. Only restore text after checking the digest. */
static void checksum(const char *path, const char *text, size_t size, uint8_t digest[32]) {
    uint8_t data[64 + 32];
    memcpy(data, strrchr(path, '/') + 1, 64);
    cf_sha256(text, size, data + 64);
    cf_sha256(data, sizeof(data), digest);
}

bool ch_cache_load(const char *path) {
    bool hit = false;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat st;
        uint8_t stored[32], digest[32];
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
            !(st.st_mode & 0022) && st.st_size > 32 && st.st_size < 32 + GPU_SRC_CAPACITY) {
            size_t size = st.st_size - 32;
            char *text = malloc(size);
            if (text && read(fd, stored, 32) == 32 && read(fd, text, size) == (ssize_t)size) {
                checksum(path, text, size, digest);
                hit = !memcmp(stored, digest, 32) && cf_gpu_restore_source(text, size);
            }
            free(text);
        }
        close(fd);
    }
    fprintf(stderr, "Chapel GPU cache %s: %s\n", hit ? "hit" : "miss", path);
    return hit;
}

void ch_cache_store(const char *path) {
    const char *text = cf_gpu_source();
    size_t size = cf_gpu_source_len();
    if (!size) return;
    char temp[PATH_MAX];
    int n = snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(temp)) return;
    int fd = mkstemp(temp);
    if (fd >= 0) {
        uint8_t digest[32];
        checksum(path, text, size, digest);
        bool ok = write(fd, digest, 32) == 32 && write(fd, text, size) == (ssize_t)size;
        if (close(fd)) ok = false;
        if (ok && !rename(temp, path)) return;
        unlink(temp);
    }
    fprintf(stderr, "Chapel GPU cache could not store '%s'\n", path);
}
