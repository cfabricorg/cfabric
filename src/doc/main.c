#define _XOPEN_SOURCE 700
#include "render.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int usage(FILE *out) {
    fputs("Usage: cfdoc [-drO0] [-f html|markdown|info|man|json] [-o DIR] [-c FILE] [PROJECT]\n"
          "       cfdoc [-drO0] query "
          "modules|functions|classes|structs|enums|unions|methods|fields|members [TYPE] [PROJECT]\n"
          "  -r, --recursive   Scan beyond root files, src, include and targets.\n"
          "  -d, --deps        Include dependency packages.\n"
          "  -0, --files0      Read NUL-separated paths from stdin instead of scanning.\n"
          "  -O, --outline     Extract C declarations without compiling translation units.\n"
          "  -f, --format FMT  Select the output format (default html).\n"
          "                    man writes a .1 or .3 page per documented Perl file.\n"
          "  -o, --output DIR  Write documentation to DIR.\n"
          "  -c, --css FILE    Add a custom HTML stylesheet.\n"
          "  -q, query         Query symbols or modules as JSON.\n"
          "  -h, --help        Show this help.\n"
          "Default output: doc/index.html. JSON and queries go to stdout.\n",
          out);
    return out == stderr ? 2 : 0;
}

static FILE *output(const char *dir, const char *name, char path[PATH_MAX]) {
    if (snprintf(path, PATH_MAX, "%s/%s.XXXXXX", dir, name) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    int fd = mkstemp(path);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(path);
    }
    return f;
}

static bool finish(FILE *out, char *path) {
    bool ok = !ferror(out);
    if (fclose(out)) ok = false;
    char dest[PATH_MAX];
    strcpy(dest, path);
    *strrchr(dest, '.') = 0;
    if (ok && !rename(path, dest)) return true;
    unlink(path);
    return false;
}

/* Prefer the installed command name over the entry script's filename. */
static char *command_name(Json *j, const Module *m) {
    size_t packages = json_get(j, 1, "packages");
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        char *name = json_string(j, json_get(j, p, "name"));
        bool match = name && !strcmp(name, m->package);
        free(name);
        if (!match) continue;
        size_t targets = json_get(j, p, "targets");
        for (size_t t = json_first(j, targets); t; t = json_next(j, targets, t)) {
            char *path = json_string(j, json_get(j, t, "src_path"));
            size_t len = path ? strlen(path) : 0, n = strlen(m->path);
            match = len > n && path[len - n - 1] == '/' && !strcmp(path + len - n, m->path);
            free(path);
            if (match) return json_string(j, json_get(j, t, "name"));
        }
    }
    return NULL;
}

static bool manuals(Json *j, Module *modules, const char *dir) {
    bool found = false;
    for (Module *m = modules; m; m = m->next) {
        Symbol *s = m->symbols;
        while (s && !s->pod) s = s->next;
        if (!s) continue;
        const char *ext = strrchr(m->path, '.');
        int section = ext && !strcmp(ext, ".pm") ? 3 : 1;
        char *name = section == 1 ? command_name(j, m) : NULL;
        if (!name) {
            /* Preserve namespaces so lib/A/Util.pm and lib/B/Util.pm stay distinct. */
            const char *base = m->path;
            if (section == 3 && !strncmp(base, "lib/", 4)) base += 4;
            size_t len = ext && ext > base ? (size_t)(ext - base) : strlen(base);
            name = malloc(2 * len + 1);
            if (!name) return false;
            char *dst = name;
            for (size_t i = 0; i < len; i++) {
                if (base[i] == '/') {
                    *dst++ = ':';
                    *dst++ = ':';
                } else *dst++ = base[i];
            }
            *dst = 0;
        }
        char file[PATH_MAX], path[PATH_MAX];
        if (!*name || strpbrk(name, "/\r\n") || snprintf(file, sizeof file, "%s.%d", name, section) >= PATH_MAX) {
            free(name);
            fputs("cfdoc: invalid manual name\n", stderr);
            return false;
        }
        FILE *out = output(dir, file, path);
        if (out) render_man(out, m, name, section);
        free(name);
        if (!out || !finish(out, path)) {
            perror(dir);
            return false;
        }
        printf("%s/%s\n", dir, file);
        found = true;
    }
    if (!found) fputs("cfdoc: no Perl POD found\n", stderr);
    return found;
}

int main(int argc, char **argv) {
    const char *format = "html", *dir = "doc", *root = NULL, *css = NULL, *query = NULL, *owner = NULL;
    bool deps = false, files = false, outline = false, recursive = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--help")) a = "-h";
        else if (!strcmp(a, "--deps")) a = "-d";
        else if (!strcmp(a, "--recursive")) a = "-r";
        else if (!strcmp(a, "--files0")) a = "-0";
        else if (!strcmp(a, "--outline")) a = "-O";
        else if (!strcmp(a, "--format")) a = "-f";
        else if (!strcmp(a, "--output")) a = "-o";
        else if (!strcmp(a, "--css")) a = "-c";
        else if (!strcmp(a, "query")) a = "-q";
        if (*a != '-') {
            if (root) return usage(stderr);
            root = a;
            continue;
        }
        if (!a[1]) return usage(stderr);
        for (const char *flag = a + 1; *flag; flag++) {
            if (*flag == 'h') return usage(stdout);
            if (*flag == 'd') deps = true;
            else if (*flag == 'r') recursive = true;
            else if (*flag == '0') files = true;
            else if (*flag == 'O') outline = true;
            else if (strchr("focq", *flag)) {
                const char *value = flag[1] ? flag + 1 : ++i < argc ? argv[i] : NULL;
                if (!value) return usage(stderr);
                if (*flag == 'f') format = value;
                else if (*flag == 'o') dir = value;
                else if (*flag == 'c') css = value;
                else {
                    if (query) return usage(stderr);
                    query = value;
                    if (!strcmp(query, "methods") || !strcmp(query, "fields") || !strcmp(query, "members")) {
                        if (++i >= argc) return usage(stderr);
                        owner = argv[i];
                    } else if (strcmp(query, "modules") && strcmp(query, "classes") && strcmp(query, "structs") &&
                               strcmp(query, "enums") && strcmp(query, "unions") && strcmp(query, "functions"))
                        return usage(stderr);
                }
                break;
            } else return usage(stderr);
        }
    }
    bool html = !strcmp(format, "html"), info = !strcmp(format, "info"),
         man = !strcmp(format, "man"), json = query || !strcmp(format, "json");
    if ((files && (deps || recursive)) || (!html && !info && !man && !json && strcmp(format, "markdown")) ||
        (css && (!html || json)))
        return usage(stderr);
    CfProject project;
    cf_project_init(&project, argv[0]);
    project.root = realpath(root ? root : ".", NULL);
    if (!project.root) {
        perror("cfdoc");
        return 1;
    }
    cf_project_refresh(&project);
    if (!project.metadata) {
        fputs("cfdoc: expected cfpkg.toml or cfabric.toml and cfpkg metadata\n", stderr);
        return 1;
    }
    Module *modules = cf_catalog(&project, deps, files ? stdin : NULL, outline, recursive);
    if (!modules) {
        fputs("cfdoc: no sources found\n", stderr);
        return 1;
    }
    const char *title = strrchr(project.root, '/') + 1;
    Json *j = &project.project;
    char *name = json_string(j, json_get(j, json_first(j, json_get(j, 1, "packages")), "name"));
    if (name && !json_is(j, json_get(j, json_get(j, 1, "resolve"), "root"), 'n')) title = name;
    bool ok = true;
    if (json) {
        render_json(stdout, modules, query, owner);
        if (fflush(stdout) || ferror(stdout)) return 1;
    } else {
        char path[PATH_MAX];
        char *style = css ? cf_catalog_read(css) : NULL;
        if (css && !style) {
            fprintf(stderr, "cfdoc: cannot read %s\n", css);
            return 1;
        }
        if (mkdir(dir, 0755) && errno != EEXIST) {
            perror(dir);
            return 1;
        }
        if (style) {
            FILE *f = output(dir, "custom.css", path);
            if (!f) {
                perror(dir);
                return 1;
            }
            fputs(style, f);
            free(style);
            if (!finish(f, path)) {
                perror(dir);
                return 1;
            }
        }
        if (man) {
            ok = manuals(j, modules, dir);
        } else {
            const char *file = html ? "index.html" : info ? "index.info" : "index.md";
            FILE *out = output(dir, file, path);
            if (!out) {
                perror(dir);
                return 1;
            }
            if (html)
                render_html(out, modules, title, css != NULL);
            else
                render_text(out, modules, title, info);
            if (!finish(out, path)) {
                perror(dir);
                return 1;
            }
            printf("%s/%s\n", dir, file);
        }
    }
    free(name);
    cf_catalog_free(modules);
    cf_project_free(&project);
    return ok ? 0 : 1;
}
