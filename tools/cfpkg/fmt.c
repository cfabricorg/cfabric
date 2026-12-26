#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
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
#include <unistd.h>

static const struct { const char *name, *ext; } languages[] = {
#define CFPKG_LANG(name, ext, ...) {name, ext},
#include "languages.def"
#undef CFPKG_LANG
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
    if (ext) for (size_t i = 0; languages[i].name; i++)
        if (!strcmp(ext, languages[i].ext)) return languages[i].name;
    return NULL;
}

static int skip(Options *o, const char *path, const char *name) {
    CfPkgTomlValue *patterns = cfpkg_toml_table_get(o->config.settings, "exclude");
    for (size_t i = 0; patterns && i < patterns->as.array.count; i++) {
        const char *pattern = patterns->as.array.items[i]->as.string.data;
        if (!fnmatch(pattern, strchr(pattern, '/') ? path : name, 0)) return 1;
    }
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
            path = realpath(path, NULL);
            if (!path) die("cannot resolve directory");
        }
        DIR *dir = opendir(path);
        if (!dir) die("%s: %s", path, strerror(errno));
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            char *child = fmt("%s/%s", path, entry->d_name);
            const char *relative = child;
            const char *root = o->config.root;
            if (root && !strncmp(child, root, strlen(root)) && child[strlen(root)] == '/')
                relative += strlen(root) + 1;
            if (!skip(o, relative, entry->d_name)) collect(o, child, 0);
        }
        closedir(dir);
    } else if (S_ISREG(st.st_mode)) {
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
    char *data;
    FILE *out = open_memstream(&data, size);
    if (!out) die("cannot allocate input buffer");
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)))
        if (fwrite(buf, 1, n, out) != n) die("cannot buffer stdin");
    if (ferror(stdin) || fclose(out)) die("cannot read stdin");
    return data;
}

static CfPkgTomlValue *language_settings(FmtConfig *cfg, const char *lang) {
    CfPkgTomlValue *table = cfg->settings;
    if (!table) return NULL;
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry e = table->as.table.entries[i];
        const char *name = cfpkg_language_name(e.key);
        if (name && !strcmp(name, lang)) return e.value;
    }
    return NULL;
}

static void filter(FILE *out, CfPkgTomlValue *cmd, const char *src, size_t length) {
    if (cmd->kind != CFPKG_TOML_ARRAY || !cmd->as.array.count)
        die("formatter command must be a nonempty argument array");
    Words args = {0};
    for (size_t i = 0; i < cmd->as.array.count; i++) {
        CfPkgTomlValue *v = cmd->as.array.items[i];
        if (v->kind != CFPKG_TOML_STRING || strlen(v->as.string.data) != v->as.string.length)
            die("expected a string in formatter command");
        push(&args, v->as.string.data);
    }
    /* A seekable input avoids deadlock with filters that write before reading. */
    FILE *input = tmpfile();
    if (!input || fwrite(src, 1, length, input) != length || fseek(input, 0, SEEK_SET))
        die("cannot prepare formatter input");
    char *result = NULL;
    size_t size;
    int status = cfpkg_run_filter(args.v, fileno(input), &result, &size);
    fclose(input);
    if (status) die("formatter '%s' failed (status %d)", args.v[0], status);
    if ((length && !size) || memchr(result, 0, size)) die("invalid output from '%s'", args.v[0]);
    fwrite(result, 1, size, out);
    free(result);
    free(args.v);
}

static void format_file(Options *o, char *path) {
    int stream = !strcmp(path, "-");
    char *src, *result, error[512];
    size_t length, size;
    if (stream) src = read_stdin(&length);
    else if (cfpkg_read_file(path, &src, &length, error, sizeof(error))) die("%s", error);
    if (memchr(src, 0, length)) die("%s: binary input", path);
    FILE *out = open_memstream(&result, &size);
    if (!out) die("cannot allocate output buffer");
    const char *lang = o->lang ? o->lang : detect(path);
    const char *package = o->config.language;
    if (!o->lang && package && !strcmp(cfpkg_language_ext(package), cfpkg_language_ext(lang)))
        lang = package;
    CfPkgTomlValue *settings = language_settings(&o->config, lang);
    CfPkgTomlValue *cmd = cfpkg_toml_table_get(settings, "command");
    int indent = fmt_indent(settings, fmt_indent(o->config.settings, -1));
    if (o->indent >= 0) indent = o->indent;
    if (cmd) {
        if (o->indent >= 0) die("--indent cannot override an external formatter");
        if (!o->external) die("fmt.%s.command requires --external for trusted projects", lang);
        filter(out, cmd, src, length);
    } else if (!strcmp(lang, "c")) {
        CStyle style = o->config.c;
        if (indent >= 0) style.indent = indent;
        const char *ext = strrchr(path, '.');
        if (!ext || strcmp(ext, ".h")) style.preserve_header_expressions = 0;
        format_c(out, src, &style);
    } else {
        format_language(out, src, lang, settings, indent);
    }
    if (ferror(out) || fclose(out)) die("cannot format %s", path);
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
                 "  --style NAME      C preset (default or radare2)\n"
                 "  --check           List files needing changes and exit 1\n"
                 "  --stdout          Print a single formatted file\n"
                 "  --lang LANGUAGE   Set input language or restrict directory scans\n"
                 "  --stdin, -        Read stdin and write stdout (use --lang)\n"
                 "  --list-languages  Show language IDs and extensions");
            return 0;
        } else if (!strcmp(s, "--list-languages")) {
            for (size_t j = 0; languages[j].name; j++)
                printf("%s %s\n", languages[j].name, languages[j].ext);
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
        else if (!strcmp(s, "--lang") && i + 1 < argc) {
            o.lang = cfpkg_language_name(argv[++i]);
            if (!o.lang) die("unknown language '%s'", argv[i]);
        } else die("invalid fmt option '%s'", s);
    }
    if (o.check && o.print) die("choose --check or --stdout");
    const char *start = paths.n == 1 && strcmp(paths.v[0], "-") ? paths.v[0] : ".";
    if (config && no_config) die("choose --config or --no-config");
    if (no_config && !paths.n) die("--no-config requires an explicit path or stdin");
    o.config = fmt_config(config, style, start, no_config);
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
    for (size_t i = 0; i < o.files.n; i++) {
        if (i && !strcmp(o.files.v[i], o.files.v[i - 1])) continue;
        format_file(&o, o.files.v[i]);
    }
    return o.check && o.changed;
}
