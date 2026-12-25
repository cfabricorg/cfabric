#include "policy.h"
#include "cfabric_ir.h"

#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <errno.h>

#define CF_SAFE_MAX_ROOTS 256
#define CF_SAFE_MAX_INPUTS 512

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) cf_die(0, "--safe: cannot allocate policy path");
    memcpy(p, s, n);
    return p;
}

/* Canonicalize `path`: resolve the longest existing prefix with
 * realpath() (following symlinks), then lexically normalize `.`/`..`
 * in the remainder. Falls back to cwd-joined lexical normalization. */
static char *canonicalize(const char *path) {
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) return xstrdup(resolved);

    char absolute[PATH_MAX];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(absolute)) cf_die(0, "--safe: path is too long");
        strcpy(absolute, path);
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) cf_die(0, "--safe: cannot read working directory");
        int n = snprintf(absolute, sizeof(absolute), "%s/%s", cwd, path);
        if (n < 0 || (size_t)n >= sizeof(absolute)) cf_die(0, "--safe: path is too long");
    }

    /* Find the longest existing prefix and resolve it for real. */
    char probe[PATH_MAX];
    strcpy(probe, absolute);
    size_t suffix_at = strlen(probe);
    char *base = NULL;
    for (;;) {
        if (realpath(probe, resolved)) { base = xstrdup(resolved); break; }
        char *slash = strrchr(probe, '/');
        if (!slash) break;
        suffix_at = (size_t)(slash - probe) + 1;
        if (slash == probe) probe[1] = '\0';
        else *slash = '\0';
    }
    char joined[PATH_MAX];
    if (base) {
        const char *rest = suffix_at <= strlen(absolute) ? absolute + suffix_at : "";
        int n = snprintf(joined, sizeof(joined), "%s/%s", base, rest);
        if (n < 0 || (size_t)n >= sizeof(joined)) cf_die(0, "--safe: path is too long");
        free(base);
    } else {
        strcpy(joined, absolute);
    }

    /* Lexically fold `.` and `..` components. */
    char *parts[512];
    uint32_t nparts = 0;
    char buf[PATH_MAX];
    strcpy(buf, joined);
    for (char *tok = strtok(buf, "/"); tok; tok = strtok(NULL, "/")) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) {
            if (nparts) nparts--;
            continue;
        }
        parts[nparts++] = tok;
        if (nparts >= 512) break;
    }
    char out[PATH_MAX];
    size_t at = 1;
    out[0] = '/';
    out[1] = '\0';
    for (uint32_t i = 0; i < nparts; i++) {
        size_t len = strlen(parts[i]);
        if (at + len + 1 >= sizeof(out)) cf_die(0, "--safe: path is too long");
        memcpy(out + at, parts[i], len);
        at += len;
        out[at++] = '/';
        out[at] = '\0';
    }
    if (at > 1) out[at - 1] = '\0';
    return xstrdup(out);
}

static void push_path(char ***list, uint32_t *count, const char *canonical, uint32_t cap) {
    for (uint32_t i = 0; i < *count; i++)
        if (!strcmp((*list)[i], canonical)) return;
    if (*count >= cap) cf_die(0, "--safe: too many registered paths (max %u)", cap);
    char **next = realloc(*list, (*count + 1) * sizeof(*next));
    if (!next) cf_die(0, "--safe: cannot allocate policy paths");
    *list = next;
    (*list)[(*count)++] = xstrdup(canonical);
}

bool cf_safe_enabled(void) { return g_cf.safe_mode; }

void cf_safe_add_root(const char *path) {
    if (!g_cf.safe_mode) return;
    char canonical[PATH_MAX];
    struct stat st;
    if (!path || !realpath(path, canonical) || stat(canonical, &st) || !S_ISDIR(st.st_mode))
        cf_die(0, "--safe: invalid root directory '%s'", path ? path : "");
    push_path(&g_cf.safe_roots, &g_cf.safe_root_count, canonical, CF_SAFE_MAX_ROOTS);
}

void cf_safe_add_input(const char *path) {
    if (!g_cf.safe_mode || !path || !path[0] || !strcmp(path, "-")) return;
    char *canonical = canonicalize(path);
    push_path(&g_cf.safe_inputs, &g_cf.safe_input_count, canonical, CF_SAFE_MAX_INPUTS);
    char parent[PATH_MAX];
    strcpy(parent, canonical);
    char *slash = strrchr(parent, '/');
    const char *root;
    if (slash == parent) { parent[1] = '\0'; root = parent; }
    else if (slash) { *slash = '\0'; root = parent; }
    else root = ".";
    push_path(&g_cf.safe_roots, &g_cf.safe_root_count, root, CF_SAFE_MAX_ROOTS);
    free(canonical);
}

static bool within_roots(const char *canonical) {
    bool allowed = false;
    for (uint32_t i = 0; i < g_cf.safe_root_count && !allowed; i++) {
        const char *root = g_cf.safe_roots[i];
        size_t rlen = strlen(root);
        if (!strcmp(canonical, root)) allowed = true;
        else if (!strcmp(root, "/")) allowed = true;
        else if (!strncmp(canonical, root, rlen) && canonical[rlen] == '/') allowed = true;
    }
    return allowed;
}

bool cf_safe_read_allowed(const char *path) {
    if (!g_cf.safe_mode) return true;
    if (!path || !path[0]) return false;
    char *canonical = canonicalize(path);
    bool allowed = within_roots(canonical);
    free(canonical);
    return allowed;
}

int cf_safe_check_read(const char *path, const char *what, int line) {
    if (!g_cf.safe_mode) return 1;
    if (cf_safe_read_allowed(path)) return 1;
    cf_die(line, "--safe: cannot read '%s' (%s): outside the allowed roots "
                 "(input directories, -I paths and --safe-root)", path ? path : "?",
           what ? what : "source");
    return 0;
}

/* Pin every component of the checked spelling without following new links. */
int cf_safe_open(const char *path) {
    if (!cf_safe_enabled()) return open(path, O_RDONLY);
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) return -1;
    if (!within_roots(resolved))
        cf_die(0, "--safe: cannot read '%s': outside the allowed roots", path);
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char *part = resolved + 1;
    while (fd >= 0 && *part) {
        char *slash = strchr(part, '/');
        if (slash) *slash = 0;
        int next = openat(fd, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC |
                         (slash ? O_DIRECTORY : 0));
        int error = errno;
        close(fd);
        errno = error;
        fd = next;
        if (!slash) break;
        part = slash + 1;
    }
    return fd;
}

FILE *cf_safe_fopen(const char *path) {
    if (!cf_safe_enabled()) return fopen(path, "rb");
    int fd = cf_safe_open(path);
    if (fd < 0) return NULL;
    FILE *stream = fdopen(fd, "rb");
    if (!stream) close(fd);
    return stream;
}

int cf_safe_check_exec(const char *tool) {
    if (!g_cf.safe_mode) return 1;
    cf_die(0, "--safe: host tool '%s' is not available in safe mode", tool ? tool : "?");
    return 0;
}

int cf_safe_check_load(const char *name) {
    if (!g_cf.safe_mode) return 1;
    cf_die(0, "--safe: cannot load library '%s' in safe mode", name ? name : "?");
    return 0;
}

int cf_safe_check_output(const char *path) {
    if (!g_cf.safe_mode || !path || !path[0]) return 1;
    char *canonical = canonicalize(path);
    struct stat out, in;
    bool exists = stat(path, &out) == 0;
    for (uint32_t i = 0; i < g_cf.safe_input_count; i++) {
        if (!strcmp(canonical, g_cf.safe_inputs[i]) ||
            (exists && !stat(g_cf.safe_inputs[i], &in) &&
             out.st_dev == in.st_dev && out.st_ino == in.st_ino)) {
            free(canonical);
            cf_die(0, "--safe: output '%s' is an input file", path);
        }
    }
    free(canonical);
    return 1;
}

static void free_paths(char ***list, uint32_t *count) {
    for (uint32_t i = 0; i < *count; i++) free((*list)[i]);
    free(*list);
    *list = NULL;
    *count = 0;
}

void cf_safe_release(void) {
    free_paths(&g_cf.safe_roots, &g_cf.safe_root_count);
    free_paths(&g_cf.safe_inputs, &g_cf.safe_input_count);
    g_cf.safe_mode = false;
}

int cf_safe_apply(const char *const *roots, int n_roots, int enabled) {
    if (!enabled) {
        cf_safe_release();
        return 0;
    }
    char **next = NULL;
    uint32_t count = 0;
    if (n_roots < 0 || n_roots > CF_SAFE_MAX_ROOTS || (n_roots && !roots))
        goto invalid;
    if (n_roots && !(next = calloc(n_roots, sizeof(*next)))) goto invalid;
    for (int i = 0; i < n_roots; i++) {
        struct stat st;
        if (!roots[i] || !(next[i] = realpath(roots[i], NULL))) goto invalid;
        count++;
        if (stat(next[i], &st) || !S_ISDIR(st.st_mode)) goto invalid;
    }
    cf_safe_release();
    g_cf.safe_mode = true;
    g_cf.safe_roots = next;
    g_cf.safe_root_count = count;
    return 0;
invalid:
    free_paths(&next, &count);
    strcpy(g_cf.last_err, "cfabric: invalid or unavailable safe policy roots");
    return -1;
}
