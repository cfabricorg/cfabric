#define _XOPEN_SOURCE 700
#include "render.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int usage(FILE *out) {
    fputs("Usage: cfdoc [--deps] [--outline] [--files0] [--format html|markdown|info|json] [-o DIR] [--css "
          "FILE] [PROJECT]\n"
          "       cfdoc [--deps] [--outline] [--files0] query "
          "modules|functions|classes|structs|enums|unions|methods|fields|members [TYPE] [PROJECT]\n"
          "  --files0    Read NUL-separated paths relative to the root package from stdin.\n"
          "  --outline   Extract C declarations without compiling translation units.\n"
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

int main(int argc, char **argv) {
    const char *format = "html", *dir = "doc", *root = NULL, *css = NULL, *query = NULL, *owner = NULL;
    bool deps = false, files = false, outline = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) return usage(stdout);
        if (!strcmp(a, "--deps"))
            deps = true;
        else if (!strcmp(a, "--files0"))
            files = true;
        else if (!strcmp(a, "--outline"))
            outline = true;
        else if (!strcmp(a, "--format") && i + 1 < argc)
            format = argv[++i];
        else if (!strcmp(a, "-o") && i + 1 < argc)
            dir = argv[++i];
        else if (!strcmp(a, "--css") && i + 1 < argc)
            css = argv[++i];
        else if (!strcmp(a, "query") && i + 1 < argc && !query) {
            query = argv[++i];
            if (!strcmp(query, "methods") || !strcmp(query, "fields") || !strcmp(query, "members")) {
                if (++i >= argc) return usage(stderr);
                owner = argv[i];
            } else if (strcmp(query, "modules") && strcmp(query, "classes") && strcmp(query, "structs") &&
                       strcmp(query, "enums") && strcmp(query, "unions") && strcmp(query, "functions"))
                return usage(stderr);
        } else if (*a == '-' || root)
            return usage(stderr);
        else
            root = a;
    }
    bool html = !strcmp(format, "html"), info = !strcmp(format, "info"),
         json = query || !strcmp(format, "json");
    if ((files && deps) || (!html && !info && !json && strcmp(format, "markdown")) ||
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
        fputs("cfdoc: expected cfabric.toml and cfpkg metadata\n", stderr);
        return 1;
    }
    Module *modules = cf_catalog(&project, deps, files ? stdin : NULL, outline);
    if (!modules) {
        fputs("cfdoc: no sources found\n", stderr);
        return 1;
    }
    const char *title = strrchr(project.root, '/') + 1;
    Json *j = &project.project;
    char *name = json_string(j, json_get(j, json_first(j, json_get(j, 1, "packages")), "name"));
    if (name && !json_is(j, json_get(j, json_get(j, 1, "resolve"), "root"), 'n')) title = name;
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
    free(name);
    cf_catalog_free(modules);
    cf_project_free(&project);
    return 0;
}
