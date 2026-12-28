/* Native objects used by the V frontend. Cache entries are disposable:
 * a missing, stale or incomplete entry always falls back to the compiler. */
#include "ccache.h"
#include "cf_str.h"
#include "policy.h"
#include "cfabric_ir.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef struct VCacheEntry {
    char path[PATH_MAX], temporary[PATH_MAX];
    char *object, *source;
    struct timespec start;
    bool generated;
} VCacheEntry;

static char *read_bytes(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    char *data = NULL;
    if (!fstat(fileno(f), &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 64 * 1024 * 1024) {
        *size = (size_t)st.st_size;
        data = malloc(*size + 1);
        if (data && fread(data, 1, *size, f) != *size) {
            free(data);
            data = NULL;
        }
        if (data) data[*size] = 0;
    }
    fclose(f);
    return data;
}

static bool stamp(FILE *out, const char *path, const struct timespec *start) {
    struct stat st;
    if (stat(path, &st)) return false;
#ifdef __APPLE__
    struct timespec changed = st.st_ctimespec, modified = st.st_mtimespec;
#else
    struct timespec changed = st.st_ctim, modified = st.st_mtim;
#endif
    /* Do not publish an object if a dependency changed during the build. */
    if (start && (changed.tv_sec > start->tv_sec ||
                  (changed.tv_sec == start->tv_sec && changed.tv_nsec >= start->tv_nsec))) return false;
    uint64_t fields[] = {st.st_dev, st.st_ino, st.st_size, modified.tv_sec, modified.tv_nsec,
                         changed.tv_sec, changed.tv_nsec};
    return fwrite(path, strlen(path) + 1, 1, out) == 1 && fwrite(fields, sizeof(fields), 1, out) == 1;
}

static bool cache_path(VCacheEntry *entry, char **args, size_t argc, const char *source) {
    const char *dir = cf_safe_getenv("CF_V_CACHE");
    if (dir && (!*dir || !strcmp(dir, "0"))) return false;
    char base[PATH_MAX];
    if (!dir) {
        const char *tmp = cf_safe_getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        int n = snprintf(base, sizeof(base), "%s/cfabric-v-%lu", tmp, (unsigned long)geteuid());
        if (n < 0 || (size_t)n >= sizeof(base)) return false;
        dir = base;
    }
    if (*dir != '/' || strlen(dir) + 73 > sizeof(entry->path)) return false;
    if (mkdir(dir, 0700) && errno != EEXIST) return false;
    struct stat st;
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) return false;

    char compiler[PATH_MAX], cwd[PATH_MAX];
    if (!cf_find_executable(args[0], compiler) || !getcwd(cwd, sizeof(cwd))) return false;
    size_t size;
    char *text = read_bytes(source, &size);
    if (!text) return false;
    bool dynamic = strstr(text, "__DATE__") || strstr(text, "__TIME__") || strstr(text, "__TIMESTAMP__") ||
                   (entry->generated && (strstr(text, "__FILE__") || strstr(text, "__BASE_FILE__")));
    uint8_t digest[32];
    cf_sha256(text, size, digest);
    free(text);
    if (dynamic) return false;

    char *key = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&key, &length);
    if (!out) return false;
    bool ok = stamp(out, compiler, &entry->start);
    fprintf(out, "v2/%u/%u/%u/%s%c%s%c", g_cf.target_arch, g_cf.target_os, entry->generated,
            cwd, 0, entry->generated ? "" : source, 0);
    fwrite(digest, 1, sizeof(digest), out);
    for (size_t i = 0; i < argc; i++) {
        const char *arg = args[i];
        fwrite(arg, 1, strlen(arg) + 1, out);
        /* A new header earlier in an explicit search path can shadow the
         * previous dependency without changing the old header itself. */
        const char *dir_arg = CF_CSTR_PREFIX(arg, "-I") ? arg + 2 :
                              CF_CSTR_PREFIX(arg, "-isystem") ? arg + 8 :
                              CF_CSTR_PREFIX(arg, "-iquote") ? arg + 7 : NULL;
        if (dir_arg) {
            if (!*dir_arg && i + 1 < argc) dir_arg = args[i + 1];
            errno = 0;
            if (!stamp(out, dir_arg, &entry->start)) {
                if (errno == ENOENT) fputc(0, out);
                else ok = false;
            }
        }
    }
    static const char *const env[] = {
        "PATH", "CPATH", "C_INCLUDE_PATH", "SDKROOT", "DEVELOPER_DIR", "MACOSX_DEPLOYMENT_TARGET",
        "GCC_EXEC_PREFIX", "COMPILER_PATH", "SOURCE_DATE_EPOCH", "CCC_OVERRIDE_OPTIONS"
    };
    for (size_t i = 0; i < sizeof(env) / sizeof(*env); i++) {
        const char *value = cf_safe_getenv(env[i]);
        if (value) fprintf(out, "%s=%s%c", env[i], value, 0);
    }
    if (ferror(out)) ok = false;
    if (fclose(out)) ok = false;
    if (ok) cf_sha256(key, length, digest);
    free(key);
    if (!ok) return false;
    size_t offset = strlen(dir);
    memcpy(entry->path, dir, offset);
    entry->path[offset++] = '/';
    for (size_t i = 0; i < sizeof(digest); i++) sprintf(entry->path + offset + i * 2, "%02x", digest[i]);
    return true;
}

/* Reduce a single -MT cf rule to one path per line, in place. Clang may
 * list SDKSettings.json before the source. Drop only the exact temporary
 * bridge path, whose contents are already in the key. */
static bool dependencies(VCacheEntry *entry, char *deps) {
    if (strncmp(deps, "cf:", 3)) return false;
    const char *p = deps + 3;
    char *dst = deps;
    bool saw_source = false;
    while (*p) {
        if (isspace((unsigned char)*p)) { p++; continue; }
        if (*p == '\\' && p[1] == '\n') { p += 2; continue; }
        char *path = dst;
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '\\') {
                if (!p[1] || p[1] == '\n') return false;
                p++;
            } else if (*p == '$' && p[1] == '$') p++;
            *dst++ = *p++;
        }
        *dst = 0;
        if (!strcmp(path, entry->source)) {
            saw_source = true;
            if (entry->generated) {
                dst = path;
                continue;
            }
        }
        *dst++ = '\n';
    }
    *dst = 0;
    return saw_source;
}

/* One atomic file holds a digest, the NUL-terminated dependency rule and
 * the object. Reconstruct the digest with current file identities on a hit. */
static bool fingerprint(VCacheEntry *entry, char *deps, const char *object, size_t size,
                        uint8_t digest[32]) {
    char *data = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&data, &length);
    if (!out) return false;
    bool ok = true;
    for (char *p = deps; *p && ok;) {
        char *end = strchr(p, '\n');
        if (!end) { ok = false; break; }
        *end = 0;
        ok = stamp(out, p, &entry->start);
        *end = '\n';
        p = end + 1;
    }
    if (ok) {
        cf_sha256(object, size, digest);
        fwrite(digest, 1, 32, out);
        fwrite(entry->path, 1, strlen(entry->path), out);
    }
    if (ferror(out)) ok = false;
    if (fclose(out)) ok = false;
    if (ok) cf_sha256(data, length, digest);
    free(data);
    return ok;
}

static bool restore(VCacheEntry *entry, const char *object) {
    size_t size;
    char *data = read_bytes(entry->path, &size);
    if (!data) return false;
    uint8_t digest[32];
    const char *end = size > 32 ? memchr(data + 32, 0, size - 32) : NULL;
    bool ok = false;
    if (end && end + 1 < data + size) {
        size_t bytes = (size_t)(data + size - end - 1);
        ok = fingerprint(entry, data + 32, end + 1, bytes, digest) && !memcmp(data, digest, 32) &&
             cf_write_file(object, end + 1, bytes);
    }
    free(data);
    return ok;
}

static void publish(VCacheEntry *entry) {
    size_t length, size;
    char *deps = read_bytes(entry->temporary, &length);
    if (!deps) return;
    char *object = read_bytes(entry->object, &size);
    uint8_t digest[32];
    if (object && !memchr(deps, 0, length) && dependencies(entry, deps) &&
        fingerprint(entry, deps, object, size, digest)) {
        length = strlen(deps);
        FILE *out = fopen(entry->temporary, "wb");
        if (out) {
            bool ok = fwrite(digest, 1, 32, out) == 32 && fwrite(deps, 1, length + 1, out) == length + 1 &&
                      fwrite(object, 1, size, out) == size;
            if (!fclose(out) && ok) rename(entry->temporary, entry->path);
        }
    }
    free(object);
    free(deps);
}

bool v_start_cc(VCCJob *job, char **args, size_t argc, const char *source, const char *object, bool generated) {
    cf_safe_check_exec(args[0]);
    *job = (VCCJob){0};
    /* CFabric does not emit the host driver's -MD/-MF dependency file. */
    VCacheEntry *entry = !strcmp(args[0], "cc") ? calloc(1, sizeof(*entry)) : NULL;
    if (entry) {
        entry->generated = generated;
        if (!clock_gettime(CLOCK_REALTIME, &entry->start) && cache_path(entry, args, argc, source)) {
            bool hit = restore(entry, object);
            if (cf_safe_getenv("CF_LINK_TRACE")) fprintf(stderr, "[v cache] %s %s\n", hit ? "hit" : "miss", source);
            if (hit) { free(entry); return true; }
            int n = snprintf(entry->temporary, sizeof(entry->temporary), "%s.XXXXXX", entry->path);
            entry->object = strdup(object);
            entry->source = strdup(source);
            if (n > 0 && (size_t)n < sizeof(entry->temporary) && entry->object && entry->source) {
                int fd = mkstemp(entry->temporary);
                if (fd >= 0) {
                    close(fd);
                    job->entry = entry;
                    args[argc++] = "-MD";
                    args[argc++] = "-MT";
                    args[argc++] = "cf";
                    args[argc++] = "-MF";
                    args[argc++] = entry->temporary;
                }
            }
        }
        if (!job->entry) { free(entry->object); free(entry->source); free(entry); }
    }
    args[argc++] = "-c";
    args[argc++] = (char *)source;
    args[argc++] = "-o";
    args[argc++] = (char *)object;
    args[argc] = NULL;
    if (!posix_spawnp(&job->pid, args[0], NULL, NULL, args, environ)) return true;
    job->pid = 0;
    v_finish_cc(job);
    return false;
}

bool v_finish_cc(VCCJob *job) {
    bool ok = !job->pid || cf_wait_child(job->pid);
    if (job->entry) {
        if (ok && job->pid) publish(job->entry);
        unlink(job->entry->temporary);
        free(job->entry->source);
        free(job->entry->object);
        free(job->entry);
    }
    *job = (VCCJob){0};
    return ok;
}
