#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "fmt.h"
#include "graph.h"
#include "provider.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#define unlink _unlink
#define fchmod(fd, mode) 0
extern int _fileno(FILE *);

static int win_mkstemp(char *tmpl) {
    static unsigned int counter = 0;
    char *x = strstr(tmpl, "XXXXXX");
    if (!x) return -1;
    for (int attempt = 0; attempt < 64; attempt++) {
        snprintf(x, 7, "%06u",
                 (unsigned int)((unsigned int)_getpid() * 2654435761u +
                                (unsigned int)rand() * 40503u + (++counter) * 99991u) %
                     1000000u);
        int fd = _open(tmpl, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0600);
        if (fd >= 0) return fd;
    }
    return -1;
}
#define mkstemp win_mkstemp
#define fileno _fileno
#else
#include <unistd.h>
#endif

static const struct { const char *name, *ext; } extra_extensions[] = {
    {"c", ".h"}, {"c", ".inc"}, {"microcpp", ".hpp"}, {"microcpp", ".cc"},
    {"microcpp", ".cxx"}, {"asm", ".S"}, {"asm", ".asm"}, {"ts", ".tsx"},
    {"microjs", ".jsx"}, {"microjs", ".mjs"}, {"cfperl", ".pm"}, {NULL, NULL}
};

typedef struct {
    const char *lang;
    int check, print, changed, external, indent;
    Words files;
    FmtConfig config;
} Options;

static const char *detect(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return NULL;
    for (size_t i = 0; i < cfpkg_provider_count(); i++) {
        const CfPkgProvider *p = cfpkg_provider_at(i);
        if (!strcmp(ext, p->source_ext)) return p->language;
    }
    for (size_t i = 0; extra_extensions[i].name; i++)
        if (!strcmp(ext, extra_extensions[i].ext)) return extra_extensions[i].name;
    return NULL;
}

static int matches(Options *o, const char *key, const char *path, int fallback) {
    CfPkgTomlValue *patterns = cfpkg_toml_table_get(o->config.settings, key);
    if (!patterns) return fallback;
    const char *root = o->config.root;
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    if (root && !strncmp(path, root, strlen(root)) && path[strlen(root)] == '/')
        path += strlen(root) + 1;
    for (size_t i = 0; i < patterns->as.array.count; i++) {
        const char *pattern = patterns->as.array.items[i]->as.string.data;
        if (!fnmatch(pattern, strchr(pattern, '/') ? path : name, 0)) return 1;
    }
    return 0;
}

static int skip(Options *o, const char *path, const char *name) {
    if (matches(o, "exclude", path, 0)) return 1;
    const char *dirs[] = {"target", "build", "dist", "vendor", "third_party",
                          "node_modules", "__pycache__", "venv", NULL};
    if (*name == '.') return 1;
    for (size_t i = 0; dirs[i]; i++)
        if (!strcmp(name, dirs[i])) return 1;
    return 0;
}

static void collect(Options *o, char *path, int explicit) {
    struct stat st;
    if (lstat(path, &st)) die("%s: %s", path, strerror(errno));
    if (S_ISDIR(st.st_mode)) {
        if (explicit) {
#ifdef _WIN32
            {
                extern unsigned long GetFullPathNameA(const char *, unsigned long, char *,
                                                      char **);
                char *resolved = (char *)malloc(4096);
                if (!resolved ||
                    GetFullPathNameA(path, 4096, resolved, NULL) == 0)
                    die("cannot resolve directory");
                path = resolved;
            }
#else
            path = realpath(path, NULL);
            if (!path) die("cannot resolve directory");
#endif
        } else {
            /* A nested checkout may have its own style. A worktree or a
             * submodule can have a .git file instead of a directory. */
            char *git = fmt("%s/.git", path);
            int nested = !lstat(git, &st);
            free(git);
            if (nested) return;
        }
        DIR *dir = opendir(path);
        if (!dir) die("%s: %s", path, strerror(errno));
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            char *child = fmt("%s/%s", path, entry->d_name);
            if (!skip(o, child, entry->d_name)) collect(o, child, 0);
        }
        closedir(dir);
    } else if (S_ISREG(st.st_mode)) {
        if (!explicit && !matches(o, "include", path, 1)) return;
        const char *lang = detect(path);
        if (explicit && !lang && !o->lang) die("%s: unknown language, use --lang", path);
        if (explicit || (lang && (!o->lang || !strcmp(lang, o->lang) ||
            !strcmp(cfpkg_language_ext(o->lang), cfpkg_language_ext(lang)))))
            push(&o->files, path);
    } else if (explicit) die("%s: expected a regular file or directory", path);
}

static void replace_file(char *path, const char *data, size_t size) {
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode)) die("cannot replace %s", path);
    char *tmp = fmt("%s.cfpkg-XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) die("cannot create temporary file for %s: %s", path, strerror(errno));
    FILE *f = fdopen(fd, "wb");
    int failed = !f || fwrite(data, 1, size, f) != size || fchmod(fd, st.st_mode & 0777);
    if (f && fclose(f)) failed = 1;
    if (failed || rename(tmp, path)) {
        unlink(tmp);
        die("cannot update %s: %s", path, strerror(errno));
    }
    free(tmp);
}

static char *read_stdin(size_t *size) {
#ifdef _WIN32
    /* No open_memstream in the UCRT: buffer through a tmpfile. */
    FILE *out = tmpfile();
    if (!out) die("cannot allocate input buffer");
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)))
        if (fwrite(buf, 1, n, out) != n) die("cannot buffer stdin");
    if (ferror(stdin)) die("cannot read stdin");
    rewind(out);
    size_t cap = 8192, used = 0;
    char *data = (char *)malloc(cap);
    if (!data) die("cannot allocate input buffer");
    while ((n = fread(data + used, 1, cap - used - 1, out)) > 0) {
        used += n;
        if (used + 1 >= cap) {
            cap *= 2;
            char *grown = (char *)realloc(data, cap);
            if (!grown) die("cannot allocate input buffer");
            data = grown;
        }
    }
    data[used] = '\0';
    *size = used;
    fclose(out);
    return data;
#else
    char *data;
    FILE *out = open_memstream(&data, size);
    if (!out) die("cannot allocate input buffer");
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)))
        if (fwrite(buf, 1, n, out) != n) die("cannot buffer stdin");
    if (ferror(stdin) || fclose(out)) die("cannot read stdin");
    return data;
#endif
}

static void filter(FILE *out, char **args, const char *src, size_t length) {
    /* A seekable input avoids deadlock with filters that write before reading. */
    FILE *input = tmpfile();
    if (!input || fwrite(src, 1, length, input) != length || fseek(input, 0, SEEK_SET))
        die("cannot prepare formatter input");
    char *result = NULL;
    size_t size;
    int status = cfpkg_run_filter(args, fileno(input), &result, &size);
    fclose(input);
    if (status) die("formatter '%s' failed (status %d)", args[0], status);
    if ((length && !size) || memchr(result, 0, size)) die("invalid output from '%s'", args[0]);
    fwrite(result, 1, size, out);
    free(result);
}

static FmtLanguage *file_language(Options *o, char *path) {
    const char *name = o->lang ? o->lang : detect(path);
    const char *package = o->config.language;
    if (!o->lang && package && !strcmp(cfpkg_language_ext(package), cfpkg_language_ext(name)))
        name = package;
    FmtLanguage *lang = fmt_language(&o->config, name);
    if (lang->command) {
        if (o->indent >= 0) die("--indent cannot override an external formatter");
        if (!o->external) die("fmt.%s.command requires --external for trusted projects", name);
    }
    return lang;
}

static void format_file(Options *o, char *path, FmtLanguage *lang) {
    int stream = !strcmp(path, "-");
    char *src, *result, error[512];
    size_t length, size;
    if (stream) src = read_stdin(&length);
    else if (cfpkg_read_file(path, &src, &length, error, sizeof(error))) die("%s", error);
    if (memchr(src, 0, length)) die("%s: binary input", path);
#ifdef _WIN32
    /* No open_memstream in the UCRT: format into a tmpfile, read back. */
    FILE *out = tmpfile();
    if (!out) die("cannot allocate output buffer");
    if (lang->command) {
        filter(out, lang->command, src, length);
    } else if (!strcmp(lang->name, "c")) {
        CStyle style = o->config.c;
        if (o->indent >= 0) style.indent = o->indent;
        const char *ext = strrchr(path, '.');
        if (!ext || strcmp(ext, ".h")) style.preserve_header_expressions = 0;
        format_c(out, src, &style);
    } else {
        format_language(out, src, lang->name, lang->layout, o->indent);
    }
    if (ferror(out)) die("cannot format %s", path);
    rewind(out);
    {
        size_t cap = 8192;
        result = (char *)malloc(cap);
        if (!result) die("cannot allocate output buffer");
        size = 0;
        for (;;) {
            if (size + 4096 + 1 > cap) {
                cap *= 2;
                char *grown = (char *)realloc(result, cap);
                if (!grown) die("cannot allocate output buffer");
                result = grown;
            }
            size_t got = fread(result + size, 1, cap - size - 1, out);
            if (got == 0) break;
            size += got;
        }
        result[size] = '\0';
    }
    if (fclose(out)) die("cannot format %s", path);
#else
    FILE *out = open_memstream(&result, &size);
    if (!out) die("cannot allocate output buffer");
    if (lang->command) {
        filter(out, lang->command, src, length);
    } else if (!strcmp(lang->name, "c")) {
        CStyle style = o->config.c;
        if (o->indent >= 0) style.indent = o->indent;
        const char *ext = strrchr(path, '.');
        if (!ext || strcmp(ext, ".h")) style.preserve_header_expressions = 0;
        format_c(out, src, &style);
    } else {
        format_language(out, src, lang->name, lang->layout, o->indent);
    }
    if (ferror(out) || fclose(out)) die("cannot format %s", path);
#endif
    if (o->print || (stream && !o->check)) {
        if (fwrite(result, 1, size, stdout) != size) die("cannot write stdout");
    } else if (size != length || memcmp(src, result, length)) {
        o->changed = 1;
        if (o->check) puts(path);
        else replace_file(path, result, size);
    }
    free(result);
    free(src);
}

static int compare_paths(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int cfpkg_cmd_fmt(int argc, char **argv) {
    Options o = {.indent = -1};
    Words paths = {0};
    int positional = 0, no_config = 0;
    char *config = NULL, *style = NULL;
    for (int i = 2; i < argc; i++) {
        char *s = argv[i];
        if (positional || *s != '-' || !strcmp(s, "-")) push(&paths, s);
        else if (!strcmp(s, "--")) positional = 1;
        else if (!strcmp(s, "--help") || !strcmp(s, "-h")) {
            puts("Usage: cfpkg fmt [options] [FILE|DIR ...]\n"
                 "  --external        Allow configured formatter commands (stdin to stdout)\n"
                 "  --no-config       Ignore project settings (requires a path or stdin)\n"
                 "  --config PATH     Read [fmt] settings from TOML\n"
                 "  --indent tabs|N   Indent with tabs or N spaces (1..16)\n"
                 "  --style NAME      Select a shared or C-specific formatting preset\n"
                 "  --list-styles     List preset names, scope and formatting conventions\n"
                 "  --check           List files needing changes and exit 1\n"
                 "  --stdout          Print a single formatted file\n"
                 "  --lang LANGUAGE   Set input language or restrict directory scans\n"
                 "  --stdin, -        Read stdin and write stdout (use --lang)\n"
                 "  --list-languages  Show language IDs and extensions");
            return 0;
        } else if (!strcmp(s, "--list-styles")) {
            fmt_list_styles();
            return 0;
        } else if (!strcmp(s, "--list-languages")) {
            for (size_t j = 0; j < cfpkg_provider_count(); j++) {
                const CfPkgProvider *p = cfpkg_provider_at(j);
                printf("%s %s\n", p->language, p->source_ext);
            }
            for (size_t j = 0; extra_extensions[j].name; j++)
                printf("%s %s\n", extra_extensions[j].name, extra_extensions[j].ext);
            return 0;
        } else if (!strcmp(s, "--check")) o.check = 1;
        else if (!strcmp(s, "--external")) o.external = 1;
        else if (!strcmp(s, "--stdout")) o.print = 1;
        else if (!strcmp(s, "--stdin")) push(&paths, "-");
        else if (!strcmp(s, "--no-config")) no_config = 1;
        else if (!strcmp(s, "--config") && i + 1 < argc) config = argv[++i];
        else if (!strcmp(s, "--indent") && i + 1 < argc) o.indent = fmt_indent_arg(argv[++i]);
        else if (!strncmp(s, "--indent=", 9)) o.indent = fmt_indent_arg(s + 9);
        else if (!strcmp(s, "--style") && i + 1 < argc) style = argv[++i];
        else if (!strncmp(s, "--style=", 8)) style = s + 8;
        else if (!strcmp(s, "--lang") && i + 1 < argc) {
            o.lang = cfpkg_language_name(argv[++i]);
            if (!o.lang) die("unknown language '%s'", argv[i]);
        } else die("invalid fmt option '%s'", s);
    }
    if (o.check && o.print) die("choose --check or --stdout");
    const char *start = paths.n == 1 && strcmp(paths.v[0], "-") ? paths.v[0] : ".";
    if (config && no_config) die("choose --config or --no-config");
    if (no_config && !paths.n) die("--no-config requires an explicit path or stdin");
    o.config = fmt_config(config, style, start, no_config, o.lang);
    if (!paths.n) {
        if (!o.config.root) die("provide a file or directory outside a project");
        push(&paths, o.config.root);
    }
    for (size_t i = 0; i < paths.n; i++) {
        if (!strcmp(paths.v[i], "-")) {
            if (paths.n != 1 || !o.lang) die("stdin requires --lang and no other paths");
            push(&o.files, "-");
        } else collect(&o, paths.v[i], 1);
    }
    if (o.print && o.files.n != 1) die("--stdout requires one file");
    if (o.files.n) qsort(o.files.v, o.files.n, sizeof(char *), compare_paths);
    FmtLanguage **selected = calloc(o.files.n, sizeof(*selected));
    if (o.files.n && !selected) die("out of memory");
    for (size_t i = 0; i < o.files.n; i++) selected[i] = file_language(&o, o.files.v[i]);
    for (size_t i = 0; i < o.files.n; i++) {
        if (i && !strcmp(o.files.v[i], o.files.v[i - 1])) continue;
        format_file(&o, o.files.v[i], selected[i]);
    }
    free(selected);
    return o.check && o.changed;
}
