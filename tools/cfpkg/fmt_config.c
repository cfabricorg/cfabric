#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700
#include "fmt.h"
#include "graph.h"
#include "provider.h"
#include "util.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef CfPkgTomlValue Value;
#define get cfpkg_toml_table_get

static char *parent(char *path) {
    char *slash = strrchr(path, '/');
    if (!slash || !strcmp(path, "/")) return NULL;
    slash[slash == path] = 0;
    return path;
}

static char *discover(const char *start, char **root) {
    char *dir = realpath(start, NULL);
    if (!dir) die("cannot resolve '%s'", start);
    if (!cfpkg_is_directory(dir)) parent(dir);
    do {
        const char *names[] = {"cfpkg-fmt.toml", "cfabric.toml", NULL};
        for (size_t i = 0; names[i]; i++) {
            char *path = fmt("%s/%s", dir, names[i]);
            if (cfpkg_is_regular_file(path)) {
                *root = dir;
                return path;
            }
            free(path);
        }
    } while (parent(dir));
    free(dir);
    return NULL;
}

static const char *string(Value *v, const char *key) {
    if (!v || v->kind != CFPKG_TOML_STRING || strlen(v->as.string.data) != v->as.string.length)
        die("fmt.%s must be a string", key);
    return v->as.string.data;
}

/* -1 preserves the language default, 0 selects tabs, positive values
 * specify the number of spaces per indentation level. */
int fmt_indent_arg(const char *arg) {
    if (!strcmp(arg, "tabs")) return 0;
    char *end;
    long width = strtol(arg, &end, 10);
    if (width < 1 || width > 16 || (*end && strcmp(end, " spaces")))
        die("indent must be 'tabs' or 1..16 spaces");
    return (int)width;
}

static int fmt_indent(Value *table, int fallback) {
    Value *v = get(table, "indent");
    Value *width = get(table, "indent-width");
    if (v && width) die("specify only one of indent and indent-width per table");
    if (!v && !width) return fallback;
    if (v && v->kind == CFPKG_TOML_STRING) return fmt_indent_arg(string(v, "indent"));
    if (!v) v = width;
    if (v->kind != CFPKG_TOML_INTEGER || v->as.integer < (width ? 0 : 1) || v->as.integer > 16)
        die("indent must be 'tabs' or 1..16 spaces");
    return (int)v->as.integer;
}

static const struct { const char *name; size_t offset; int max; } rules[] = {
#define RULE(name, member, max) {name, offsetof(CStyle, member), max}
    RULE("continuation-indent", continuation, 8),
    RULE("condition-indent", condition, 8),
    RULE("column-limit", width, 4096),
    RULE("space-before-calls", calls, 0),
    RULE("space-before-controls", controls, 0),
    RULE("space-before-definitions", signatures, 0),
    RULE("space-before-prototypes", prototypes, 0),
    RULE("space-after-casts", casts, 0),
    RULE("space-before-ternary", ternary_before, 0),
    RULE("space-after-ternary", ternary_after, 0),
    RULE("indent-cases", cases, 0),
    RULE("indent-labels", labels, 0),
    RULE("braces-on-new-line", brace_line, 0),
    RULE("spaces-in-initializers", initializer_spaces, 0),
    RULE("preserve-header-expressions", preserve_header_expressions, 0),
    RULE("preserve-macro-calls", preserve_macro_calls, 0),
    RULE("space-after-sign-before-parens", unary_parens, 0),
    RULE("space-around-member-declarators", member_pointers, 0),
    RULE("space-before-attributed-prototypes", attributed_prototypes, 0),
    RULE("format-macro-bodies", macro_bodies, 0),
    RULE("space-after-multiply-before-parens", multiply_parens, 0),
    RULE("space-before-pointer", pointer_left, 0),
    RULE("space-after-pointer", pointer_right, 0),
#undef RULE
};

FmtLanguage *fmt_language(FmtConfig *cfg, const char *name) {
    for (size_t i = 0; i < cfpkg_provider_count(); i++)
        if (!strcmp(cfg->languages[i].name, name)) return &cfg->languages[i];
    die("unknown formatter language '%s'", name);
    return NULL;
}

static char **command(Value *v) {
    if (!v) return NULL;
    if (v->kind != CFPKG_TOML_ARRAY || !v->as.array.count)
        die("formatter command must be a nonempty argument array");
    Words args = {0};
    for (size_t i = 0; i < v->as.array.count; i++) {
        Value *item = v->as.array.items[i];
        string(item, "command");
        push(&args, item->as.string.data);
    }
    if (!*args.v[0]) die("formatter command requires an executable");
    return args.v;
}

static void apply(FmtConfig *cfg, Value *table, int global) {
    if (!table) return;
    if (table->kind != CFPKG_TOML_TABLE) die("expected a formatter table");
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry e = table->as.table.entries[i];
        if (!strcmp(e.key, "indent") || !strcmp(e.key, "indent-width")) continue;
        if (!strcmp(e.key, "style") || (!global && !strcmp(e.key, "command"))) continue;
        if (global && !strcmp(e.key, "exclude")) {
            if (e.value->kind != CFPKG_TOML_ARRAY) die("fmt.exclude must be an array");
            for (size_t j = 0; j < e.value->as.array.count; j++)
                string(e.value->as.array.items[j], "exclude");
            continue;
        }
        if (global && cfpkg_language_name(e.key)) {
            if (e.value->kind != CFPKG_TOML_TABLE) die("expected [fmt.%s]", e.key);
            FmtLanguage *lang = fmt_language(cfg, cfpkg_language_name(e.key));
            if (lang->settings) die("duplicate formatter settings for '%s'", lang->name);
            lang->settings = e.value;
            continue;
        }
        size_t j = 0;
        for (; j < sizeof(rules) / sizeof(*rules); j++)
            if (!strcmp(e.key, rules[j].name)) break;
        if (j == sizeof(rules) / sizeof(*rules)) die("unknown formatter option '%s'", e.key);
        int *field = (int *)((char *)&cfg->c + rules[j].offset);
        int max = rules[j].max;
        if (max) {
            if (e.value->kind != CFPKG_TOML_INTEGER || e.value->as.integer < 0 ||
                e.value->as.integer > max) die("fmt.%s must be 0..%d", e.key, max);
            *field = (int)e.value->as.integer;
        } else {
            if (e.value->kind != CFPKG_TOML_BOOL) die("fmt.%s must be boolean", e.key);
            *field = e.value->as.boolean;
        }
    }
}

FmtConfig fmt_config(const char *file, const char *style, const char *start, int no_config) {
    FmtConfig cfg = {0};
    if (!no_config && !file) file = discover(start, &cfg.root);
    else if (file) {
        /* A shared configuration file must never redirect a directory walk
         * into its own parent directory. */
        free(discover(start, &cfg.root));
    }
    if (file) {
        char *data, error[512];
        size_t length;
        Value *doc;
        CfPkgTomlError err;
        if (cfpkg_read_file(file, &data, &length, error, sizeof(error))) die("%s", error);
        if (cfpkg_toml_parse(data, length, &doc, &err))
            die("%s:%d:%d: %s", file, err.line, err.column, err.message);
        free(data);
        cfg.settings = get(doc, "fmt");
        cfg.language = cfpkg_language_name(cfpkg_toml_table_get_string(get(doc, "package"), "language", NULL));
    }
    Value *c = get(cfg.settings, "c");
    Value *preset = get(c, "style");
    if (!preset) preset = get(cfg.settings, "style");
    if (!style) style = preset ? string(preset, "style") : "default";
    cfg.c = (CStyle){.indent = 4, .multiply_parens = 1, .controls = 1, .ternary_before = 1, .ternary_after = 1,
                     .cases = 1, .pointer_left = 1, .continuation = 1, .condition = 2};
    if (!strcmp(style, "radare2") || !strcmp(style, "r2")) {
        cfg.c.indent = cfg.c.cases = cfg.c.ternary_before = 0;
        cfg.c.calls = cfg.c.initializer_spaces = 1;
        cfg.c.width = 140;
        cfg.c.preserve_header_expressions = cfg.c.preserve_macro_calls = cfg.c.unary_parens = 1;
        cfg.c.member_pointers = cfg.c.attributed_prototypes = cfg.c.macro_bodies = 1;
        cfg.c.multiply_parens = 0;
    } else if (strcmp(style, "default")) die("unknown C style '%s'", style);
    /* Resolve and validate every table before any file can be written. */
    for (size_t i = 0; i < cfpkg_provider_count(); i++)
        cfg.languages[i].name = cfpkg_provider_at(i)->language;
    apply(&cfg, cfg.settings, 1);
    apply(&cfg, c, 0);
    int indent = fmt_indent(cfg.settings, -1);
    for (size_t i = 0; i < cfpkg_provider_count(); i++) {
        FmtLanguage *lang = &cfg.languages[i];
        lang->command = command(get(lang->settings, "command"));
        int width = fmt_indent(lang->settings, indent);
        if (!strcmp(lang->name, "c")) {
            if (width >= 0) cfg.c.indent = width;
        } else {
            lang->layout = fmt_layout(lang->name, lang->settings);
            if (width >= 0) lang->layout.indent = width;
        }
    }
    return cfg;
}
