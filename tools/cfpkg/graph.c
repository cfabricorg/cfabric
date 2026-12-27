#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "graph.h"
#include "sha256.h"
#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#define unlink _unlink
#define getpid _getpid
#define access(path, mode) _access(path, mode)

extern long readlink(const char *, char *, unsigned long);

static int win_symlink(const char *target, const char *path) {
    extern unsigned char CreateSymbolicLinkA(const char *, const char *, unsigned long);
    return CreateSymbolicLinkA(path, target, 0) ? 0 : -1;
}
#define symlink win_symlink
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "util.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void write_json_string(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        if ((unsigned char)*s < 32)
            fprintf(f, "\\u%04x", (unsigned char)*s);
        else
            fputc(*s, f);
    }
    fputc('"', f);
}

void die(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    fputs("cfpkg: error: ", stderr);
    vfprintf(stderr, format, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void *resize(void *old, size_t count, size_t size) {
    if (count > (size_t)-1 / size) die("allocation overflow");
    void *p = realloc(old, count * size);
    if (!p) die("out of memory");
    return p;
}

char *fmt(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (n < 0) die("invalid format");
    char *s = resize(NULL, (size_t)n + 1, 1);
    va_start(ap, format);
    vsnprintf(s, (size_t)n + 1, format, ap);
    va_end(ap);
    return s;
}

void push(Words *list, char *s) {
    if (list->n + 1 >= list->cap) {
        list->cap = list->cap ? list->cap * 2 : 8;
        list->v = resize(list->v, list->cap, sizeof(*list->v));
    }
    list->v[list->n++] = s;
    list->v[list->n] = NULL;
}

void extend(Words *list, Words other) {
    for (size_t i = 0; i < other.n; i++)
        push(list, other.v[i]);
}

int contains(Words list, const char *s) {
    for (size_t i = 0; i < list.n; i++)
        if (!strcmp(list.v[i], s)) return 1;
    return 0;
}

Action *lookup(Plan *p, const char *name) {
    for (size_t i = 0; i < p->count; i++)
        if (!strcmp(p->nodes[i]->name, name)) return p->nodes[i];
    return NULL;
}

Action *producer(Plan *p, const char *path) {
    for (size_t i = 0; i < p->count; i++)
        if (contains(p->nodes[i]->outputs, path)) return p->nodes[i];
    return NULL;
}

Action *action(Plan *p, char *name) {
    if (lookup(p, name)) die("duplicate target '%s'", name);
    if (p->count == p->capacity) {
        p->capacity = p->capacity ? p->capacity * 2 : 32;
        p->nodes = resize(p->nodes, p->capacity, sizeof(*p->nodes));
    }
    Action *a = resize(NULL, 1, sizeof(*a));
    *a = (Action){.name = name};
    p->nodes[p->count++] = a;
    return a;
}

/* Resolve forward references and reject cycles before starting any jobs. */
void select_action(Plan *p, char *name) {
    Action *a = lookup(p, name);
    if (!a) die("unknown target '%s'", name);
    if (a->visiting) die("dependency cycle involving '%s'", name);
    if (a->selected) return;
    a->visiting = 1;
    for (size_t i = 0; i < a->inputs.n; i++) {
        char *path = a->inputs.v[i];
        Action *dep = producer(p, path);
        if (dep) {
            if (!contains(a->deps, dep->name)) push(&a->deps, dep->name);
        } else if (!cfpkg_is_regular_file(path)) {
            die("missing input '%s' for '%s'", path, name);
        }
    }
    if (a->deps.n) a->edges = resize(NULL, a->deps.n, sizeof(*a->edges));
    for (size_t i = 0; i < a->deps.n; i++) {
        select_action(p, a->deps.v[i]);
        a->edges[a->count++] = lookup(p, a->deps.v[i]);
    }
    a->visiting = 0;
    a->selected = 1;
}

void parent_dir(char *path) {
    char *slash = strrchr(path, '/');
    if (!slash || slash == path) return;
    char error[256];
    char *dir = fmt("%.*s", (int)(slash - path), path);
    if (cfpkg_mkdir_p(dir, error, sizeof(error))) die("%s", error);
    free(dir);
}

/* GCC and Clang escape spaces and wrap long -MMD dependency lines. Stop
 * after the first logical line in case the user also passed -MP. */
static int headers(Action *a, Words *files) {
    char error[256], *text;
    size_t n;
    if (cfpkg_read_file(a->depfile, &text, &n, error, sizeof(error))) return 0;
    char *p = strchr(text, ':');
    if (!p) {
        free(text);
        return 0;
    }
    p++;
    while (*p && *p != '\n') {
        if (*p == ' ' || *p == '\t') {
            p++;
            continue;
        }
        if (*p == '\\' && p[1] == '\n') {
            p += 2;
            continue;
        }
        char *start = p, *dst = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n') {
            if (*p == '\\' && p[1] == '\n') break;
            if ((*p == '\\' && p[1]) || (*p == '$' && p[1] == '$')) p++;
            *dst++ = *p++;
        }
        push(files, fmt("%.*s", (int)(dst - start), start));
    }
    free(text);
    return files->n != 0;
}

static int file_key(CfPkgSha256 *hash, char *path) {
    struct stat s;
    if (stat(path, &s) || !S_ISREG(s.st_mode)) return 0;
    cfpkg_sha256_update(hash, path, strlen(path) + 1);
    cfpkg_sha256_update(hash, &s.st_size, sizeof(s.st_size));
    cfpkg_sha256_update(hash, &s.st_ino, sizeof(s.st_ino));
#ifdef __APPLE__
    cfpkg_sha256_update(hash, &s.st_mtimespec, sizeof(s.st_mtimespec));
#elif defined(_WIN32)
    cfpkg_sha256_update(hash, &s.st_mtime, sizeof(s.st_mtime));
#else
    cfpkg_sha256_update(hash, &s.st_mtim, sizeof(s.st_mtim));
#endif
    return 1;
}

/* Resolve the executable again for each invocation, including a change
 * to PATH or a compiler replaced in place. */
static void tool_key(CfPkgSha256 *hash, char *tool) {
    if (strchr(tool, '/')) {
        file_key(hash, tool);
        return;
    }
    const char *path = getenv("PATH");
    while (path) {
#ifdef _WIN32
        const char *end = strchr(path, ';');
#else
        const char *end = strchr(path, ':');
#endif
        size_t length = end ? (size_t)(end - path) : strlen(path);
        char *file = length ? fmt("%.*s/%s", (int)length, path, tool) : fmt("./%s", tool);
        int found = !access(file, X_OK) && file_key(hash, file);
        free(file);
        if (found || !end) break;
        path = end + 1;
    }
}

/* Publish relative links atomically so a staged tree is relocatable. */
int link_alias(char *target, char *path) {
    char *tmp = fmt("%s.tmp.%ld", path, (long)getpid());
    if (symlink(target, tmp) != 0) {
        free(tmp);
        return -1;
    }
    int rc = rename(tmp, path);
    if (rc) unlink(tmp);
    free(tmp);
    return rc;
}

static char *alias_target(Action *a, size_t i) {
    return strrchr(a->outputs.v[i - 1], '/') + 1;
}

static char *fingerprint(Action *a, char key[65]) {
    CfPkgSha256 hash;
    unsigned char digest[32];
    cfpkg_sha256_init(&hash);
    tool_key(&hash, a->args.v[0]);
    for (size_t i = 0; i < a->args.n; i++)
        cfpkg_sha256_update(&hash, a->args.v[i], strlen(a->args.v[i]) + 1);
    for (size_t i = 0; i < a->outputs.n; i++) {
        char *path = a->outputs.v[i];
        if (a->shared && i) {
            char link[CFPKG_PATH_MAX];
            ssize_t n = readlink(path, link, sizeof(link));
            char *expected = alias_target(a, i);
            if (n < 0 || (size_t)n != strlen(expected) || memcmp(link, expected, (size_t)n))
                return path;
        }
        if (!file_key(&hash, path)) return path;
    }
    for (size_t i = 0; i < a->inputs.n; i++)
        if (!file_key(&hash, a->inputs.v[i])) return a->inputs.v[i];
    if (a->depfile) {
        Words deps = {0};
        if (!headers(a, &deps)) return a->depfile;
        for (size_t i = 0; i < deps.n; i++)
            if (!file_key(&hash, deps.v[i])) return deps.v[i];
        for (size_t i = 0; i < deps.n; i++)
            free(deps.v[i]);
        free(deps.v);
    }
    cfpkg_sha256_final(&hash, digest);
    cfpkg_sha256_hex(digest, key);
    return NULL;
}

static char *reason(Action *a) {
    if (!a->outputs.n) return "phony task";
    for (size_t i = 0; i < a->count; i++)
        if (a->edges[i]->changed) return a->edges[i]->name;
    char key[65], error[256], *old;
    size_t length;
    char *missing = fingerprint(a, key);
    if (missing) return fmt("missing %s", missing);
    if (cfpkg_read_file(a->stamp, &old, &length, error, sizeof(error))) return "no fingerprint";
    int match = length == 64 && !memcmp(key, old, 64);
    free(old);
    return match ? NULL : "command, input, header or output changed";
}

static int finish(Action *a) {
    if (!a->outputs.n) return 0;
    for (size_t i = 1; a->shared && i < a->outputs.n; i++) {
        if (link_alias(alias_target(a, i), a->outputs.v[i])) {
            perror(a->outputs.v[i]);
            return 1;
        }
    }
    char key[65], error[256];
    char *missing = fingerprint(a, key);
    if (missing) {
        fprintf(stderr, "cfpkg: missing file after %s: %s\n", a->name, missing);
        return 1;
    }
    if (cfpkg_write_file(a->stamp, key, 64, error, sizeof(error))) {
        fprintf(stderr, "cfpkg: %s\n", error);
        return 1;
    }
    return 0;
}

static void launch(Plan *p, Action *a) {
    if (!a->args.n) {
        a->done = 1;
        return;
    }
    if (a->outputs.n) {
        CfPkgSha256 hash;
        unsigned char digest[32];
        char key[65];
        cfpkg_sha256_init(&hash);
        char *output = a->outputs.v[0];
        cfpkg_sha256_update(&hash, output, strlen(output));
        cfpkg_sha256_final(&hash, digest);
        cfpkg_sha256_hex(digest, key);
        a->stamp = fmt("%s/fingerprints/%s", p->out, key);
    }
    char *why = reason(a);
    if (!why) {
        a->done = 1;
        return;
    }
    if (p->explain) fprintf(stderr, "Rebuilding %s: %s\n", a->name, why);
    a->changed = 1;
    for (size_t i = 0; i < a->args.n; i++)
        fprintf(stderr, "%s%s", i ? " " : "", a->args.v[i]);
    fputc('\n', stderr);
    for (size_t i = 1; a->shared && i < a->outputs.n; i++)
        fprintf(stderr, "ln -sf %s %s\n", alias_target(a, i), a->outputs.v[i]);
    if (p->dry) {
        a->done = 1;
        return;
    }
    for (size_t i = 0; i < a->outputs.n; i++)
        parent_dir(a->outputs.v[i]);
    if (a->stamp) {
        parent_dir(a->stamp);
        unlink(a->stamp);
    }
    if (a->archive) unlink(a->outputs.v[0]);
    if (a->shared) {
        struct stat st;
        if (!lstat(a->outputs.v[0], &st) && S_ISLNK(st.st_mode)) unlink(a->outputs.v[0]);
    }
#ifdef _WIN32
    /* Sequential spawn: no fork pool on Windows.  execute() collects
     * the result from exit_status after launch(). */
    {
        intptr_t rc = _spawnvp(P_WAIT, a->args.v[0], a->args.v);
        if (rc < 0) {
            perror(a->args.v[0]);
            rc = 127;
        } else if (rc == 0) {
            rc = finish(a);
        }
        a->exit_status = (int)rc;
        a->pid = 0;
        a->done = 1;
        return;
    }
#else
    a->pid = fork();
    if (!a->pid) {
        execvp(a->args.v[0], a->args.v);
        perror(a->args.v[0]);
        _exit(127);
    }
#endif
}

int execute(Plan *p) {
    int running = 0, rc = 0;
    size_t remaining = 0;
    for (size_t i = 0; i < p->count; i++)
        remaining += p->nodes[i]->selected;
    while ((!rc && remaining) || running) {
        for (size_t i = 0; !rc && i < p->count && running < p->jobs; i++) {
            Action *a = p->nodes[i];
            if (!a->selected || a->done || a->pid) continue;
            size_t j = 0;
            while (j < a->count && a->edges[j]->done)
                j++;
            if (j != a->count) continue;
            launch(p, a);
#ifdef _WIN32
            if (!rc && a->exit_status) rc = a->exit_status;
#endif
            if (a->pid < 0) {
                perror("fork");
                rc = 1;
            } else if (a->pid)
                running++;
            else
                remaining--;
        }
        if (!running) continue;
#ifndef _WIN32
        int status;
        pid_t pid;
        do
            pid = wait(&status);
        while (pid < 0 && errno == EINTR);
        if (pid < 0) die("wait: %s", strerror(errno));
        for (size_t i = 0; i < p->count; i++) {
            Action *a = p->nodes[i];
            if (a->pid != pid || a->done) continue;
            a->done = 1;
            running--;
            remaining--;
            int result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            if (!result) result = finish(a);
            if (!rc) rc = result;
            break;
        }
#endif /* !_WIN32 */
    }
    return rc;
}
