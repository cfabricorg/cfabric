#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700
#include "fmt.h"
#include "graph.h"
#include "provider.h"
#include "util.h"
#include <ctype.h>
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
#ifdef _WIN32
    char *dir = (char *)malloc(CFPKG_PATH_MAX);
    if (dir) {
        extern unsigned long GetFullPathNameA(const char *, unsigned long, char *, char **);
        if (GetFullPathNameA(start, CFPKG_PATH_MAX, dir, NULL) == 0) {
            free(dir);
            dir = NULL;
        }
    }
#else
    char *dir = realpath(start, NULL);
#endif
    if (!dir) die("cannot resolve '%s'", start);
    if (!cfpkg_is_directory(dir)) parent(dir);
    do {
        const char *names[] = {"cfpkg-fmt.toml", cfpkg_manifest_name(dir), NULL};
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

typedef enum {
    BASE, COMPACT, READABLE, IDIOMATIC, ALLMAN, LINUX, LLVM, GOOGLE, RADARE2
} Profile;

typedef struct {
    const char *name, *description;
    Profile profile;
    int indent, c_only;
} Preset;

/* Named conventions describe the subset supported by the native formatter. */
static const Preset presets[] = {
    {"default",   "Preserve each frontend's defaults", BASE, -1, 0},
    {"tabs",      "One tab per level", BASE, 0, 0},
    {"spaces2",   "Two spaces per level", BASE, 2, 0},
    {"spaces4",   "Four spaces per level", BASE, 4, 0},
    {"compact",   "Two spaces, compact C ternaries, preserve other comma and assignment gaps", COMPACT, 2, 0},
    {"readable",  "Four spaces, language-aware spacing, padded C initializers", READABLE, 4, 0},
    {"idiomatic", "Go and V tabs, JS/TS/Ruby/Lua two spaces, otherwise four", IDIOMATIC, -1, 0},
    {"knr",       "K&R-inspired attached braces and four spaces", BASE, 4, 1},
    {"allman",    "Separate opening braces and four spaces", ALLMAN, 4, 1},
    {"linux",     "Tabs, switch-aligned cases and 80 columns", LINUX, 0, 1},
    {"llvm",      "Two spaces, right-bound pointers and 80 columns", LLVM, 2, 1},
    {"google",    "Two spaces, left-bound pointers and 80 columns", GOOGLE, 2, 1},
    {"radare2",   "Tabs, spaced calls, tight signatures and no column limit (alias r2)", RADARE2, 0, 1},
};

void fmt_list_styles(void) {
    for (size_t i = 0; i < sizeof(presets) / sizeof(*presets); i++)
        printf("%-12s %-7s %s\n", presets[i].name, presets[i].c_only ? "C" : "shared",
               presets[i].description);
}

static const Preset *preset(const char *name, const char *lang) {
    if (!strcmp(name, "r2")) name = "radare2";
    for (size_t i = 0; i < sizeof(presets) / sizeof(*presets); i++) {
        const Preset *p = &presets[i];
        if (strcmp(name, p->name)) continue;
        if (p->c_only && lang && strcmp(lang, "c"))
            die("style '%s' applies only to C (requested for %s)", name, lang);
        return p;
    }
    die("unknown formatter style '%s' (see --list-styles)", name);
    return NULL;
}

static const Preset *table_preset(Value *table, const char *lang, const Preset *fallback) {
    Value *v = get(table, "style");
    return v ? preset(string(v, "style"), lang) : fallback;
}

static CStyle c_style(const Preset *p) {
    CStyle s = {.indent = p->indent < 0 ? 4 : p->indent,
                .indent_extern = 1, .indent_unbraced = 1,
                .multiply_parens = 1, .controls = 1, .ternary_before = 1, .ternary_after = 1,
                .cases = 1, .pointer_left = 1, .continuation = 1, .condition = 2};
    switch (p->profile) {
    case COMPACT: s.ternary_before = s.ternary_after = 0; break;
    case READABLE: s.initializer_spaces = 1; break;
    case ALLMAN: s.brace_line = 1; break;
    case LINUX: s.cases = 0; s.width = 80; break;
    case LLVM: s.width = 80; break;
    case GOOGLE:
        s.pointer_left = 0;
        s.pointer_right = 1;
        s.width = 80;
        break;
    case RADARE2:
        s.cases = s.ternary_before = 0;
        s.calls = s.initializer_spaces = 1;
        s.indent_extern = 0;
        s.negation_parens = 1;
        s.condition = 1;
        s.preserve_header_expressions = s.preserve_macro_calls = s.unary_parens = 1;
        s.member_pointers = s.attributed_prototypes = s.macro_bodies = 1;
        s.multiply_parens = 0;
        break;
    case BASE:
    case IDIOMATIC:
        break;
    }
    return s;
}

static void apply_layout(FmtLanguage *lang) {
    Value *settings = lang->settings;
    if (!settings) return;
    for (size_t i = 0; i < settings->as.table.count; i++) {
        CfPkgTomlEntry e = settings->as.table.entries[i];
        if (!strcmp(e.key, "indent") || !strcmp(e.key, "indent-width") ||
            !strcmp(e.key, "style") || !strcmp(e.key, "command")) continue;
        if (e.value->kind != CFPKG_TOML_BOOL) die("fmt.%s.%s must be boolean", lang->name, e.key);
        if (!strcmp(e.key, "space-after-comma")) lang->layout.commas = e.value->as.boolean;
        else if (!strcmp(e.key, "space-around-assignment")) lang->layout.assignment = e.value->as.boolean;
        else if (!strcmp(e.key, "trim-trailing-whitespace")) lang->layout.trim = e.value->as.boolean;
        else die("unknown fmt.%s option '%s'", lang->name, e.key);
    }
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
    RULE("indent-extern-blocks", indent_extern, 0),
    RULE("indent-unbraced", indent_unbraced, 0),
    RULE("space-after-negation-before-parens", negation_parens, 0),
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

static const char **identifiers(Value *v, const char *key) {
    if (v->kind != CFPKG_TOML_ARRAY) die("fmt.%s must be an array", key);
    const char **names = calloc(v->as.array.count + 1, sizeof(*names));
    if (!names) die("out of memory");
    for (size_t j = 0; j < v->as.array.count; j++) {
        names[j] = string(v->as.array.items[j], key);
        const unsigned char *p = (const unsigned char *)names[j];
        if (!isalpha(*p) && *p != '_') die("fmt.%s expects C identifiers", key);
        while (isalnum(*p) || *p == '_') p++;
        if (*p) die("fmt.%s expects C identifiers", key);
    }
    return names;
}

static void apply(FmtConfig *cfg, Value *table, int global) {
    if (!table) return;
    if (table->kind != CFPKG_TOML_TABLE) die("expected a formatter table");
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry e = table->as.table.entries[i];
        if (!strcmp(e.key, "indent") || !strcmp(e.key, "indent-width")) continue;
        if (!strcmp(e.key, "style") || (!global && !strcmp(e.key, "command"))) continue;
        if (global && (!strcmp(e.key, "exclude") || !strcmp(e.key, "include"))) {
            if (e.value->kind != CFPKG_TOML_ARRAY) die("fmt.%s must be an array", e.key);
            for (size_t j = 0; j < e.value->as.array.count; j++)
                string(e.value->as.array.items[j], e.key);
            continue;
        }
        const char ***names = NULL;
        if (!strcmp(e.key, "foreach-macros")) names = &cfg->c.foreach_macros;
        if (!strcmp(e.key, "tight-calls")) names = &cfg->c.tight_calls;
        if (!strcmp(e.key, "type-names")) names = &cfg->c.type_names;
        if (names) {
            free(*names);
            *names = identifiers(e.value, e.key);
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

FmtConfig fmt_config(const char *file, const char *style, const char *start,
                     int no_config, const char *language) {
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
    const Preset *base = preset("default", NULL);
    const Preset *global = table_preset(cfg.settings, NULL, base);
    const Preset *cli = style ? preset(style, language) : NULL;
    Value *c = get(cfg.settings, "c");
    const Preset *local = table_preset(c, "c", global);
    cfg.c = c_style(cli ? cli : local);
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
            /* A C-only preset in a mixed tree leaves other frontends alone. */
            const Preset *p = table_preset(lang->settings, lang->name,
                                           global->c_only ? base : global);
            if (cli && !cli->c_only) p = cli;
            lang->layout = fmt_layout(lang->name, p->profile == COMPACT, p->profile == IDIOMATIC);
            if (p->indent >= 0) lang->layout.indent = p->indent;
            if (width >= 0) lang->layout.indent = width;
            apply_layout(lang);
        }
    }
    return cfg;
}
