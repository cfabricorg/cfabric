#define _POSIX_C_SOURCE 200809L
#include "graph.h"
#include "util.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    for (size_t i = 0; i < other.n; i++) push(list, other.v[i]);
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

int execute(Plan *p) {
    size_t remaining = 0;
    for (size_t i = 0; i < p->count; i++) remaining += p->nodes[i]->selected;
    while (remaining) {
        for (size_t i = 0; i < p->count; i++) {
            Action *a = p->nodes[i];
            if (!a->selected || a->done) continue;
            size_t j = 0;
            while (j < a->count && a->edges[j]->done) j++;
            if (j != a->count) continue;
            if (a->args.n) {
                for (j = 0; j < a->args.n; j++)
                    fprintf(stderr, "%s%s", j ? " " : "", a->args.v[j]);
                fputc('\n', stderr);
                if (!p->dry) {
                    for (j = 0; j < a->outputs.n; j++) parent_dir(a->outputs.v[j]);
                    int rc = cfpkg_run_process(a->args.v);
                    if (rc) return rc;
                    for (j = 0; j < a->outputs.n; j++)
                        if (!cfpkg_is_regular_file(a->outputs.v[j]))
                            die("missing output '%s'", a->outputs.v[j]);
                }
            }
            a->done = 1;
            remaining--;
        }
    }
    return 0;
}
