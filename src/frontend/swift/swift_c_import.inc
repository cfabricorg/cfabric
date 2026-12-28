/* A SwiftPM C target exports public headers in Sources/Target/include.
 * Search only explicit -I roots. Recognize integer enums, fixed-width integer aliases and
 * void callback typedefs and simple function prototypes in unconditional header text. */
#include "policy.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

static const char *sw_c_space(const char *s) {
    while (isspace((unsigned char)*s)) s++;
    return s;
}

static int sw_c_take(const char **cursor, const char *token) {
    const char *s = sw_c_space(*cursor);
    size_t n = strlen(token);
    if (strncmp(s, token, n) || (sw_is_id(token[n-1]) && sw_is_id(s[n]))) return 0;
    *cursor = s + n;
    return 1;
}

static void sw_c_alias(SwiftParser *p, const char *name, size_t len, int type, int line) {
    p->c_saw_declaration = 1;
    int index = p->module_alias_count;
    for (int i = 0; i < index; i++) {
        const char *alias = p->module_alias_names[i];
        if (strlen(alias) != len || memcmp(alias, name, len)) continue;
        if (p->module_alias_types[i] == type) return;
        sw_die(line, "conflicting typealias '%s'", alias);
    }
    if (index == SW_MAX_MODULE_ALIASES) sw_die(line, "too many typealiases");
    char *alias = p->module_alias_names[index];
    memcpy(alias, name, len);
    alias[len] = 0;
    p->module_alias_types[p->module_alias_count++] = type;
}

static int sw_c_identifier(const char **cursor, char *out, size_t cap) {
    const char *name = sw_c_space(*cursor);
    if (!sw_is_id_start(*name)) return 0;
    const char *end = name + 1;
    while (sw_is_id(*end)) end++;
    if ((size_t)(end - name) >= cap) return 0;
    memcpy(out, name, end - name);
    out[end - name] = 0;
    *cursor = end;
    return 1;
}

/* Return a Swift type for the subset with a known one-register C ABI. */
static int sw_c_prototype_type(SwiftParser *p, const char **cursor) {
    int immutable = sw_c_take(cursor, "const");
    char name[64];
    if (!sw_c_identifier(cursor, name, sizeof(name))) return -1;
    int pointer = sw_c_take(cursor, "*");
    if (!strcmp(name, "void"))
        return sw_type_intern(p, pointer ? SW_T_RAW_POINTER : SW_T_UNIT, pointer && !immutable, 0);
    if (pointer) {
        for (int i = 0; i < p->c_handle_count; i++)
            if (!strcmp(p->c_handles[i], name)) return sw_type_intern(p, SW_T_OPAQUE_POINTER, 0, 0);
        if (!strcmp(name, "char") || (!immutable && !strcmp(name, "uint32_t"))) {
            int elem = sw_type_intern(p, !strcmp(name, "char") ? SW_T_UINT8 : SW_T_UINT32, 0, 0);
            return sw_type_intern(p, SW_T_C_POINTER, !immutable, elem);
        }
        return -1;
    }
    if (!strcmp(name, "int") || !strcmp(name, "int32_t")) return sw_type_intern(p, SW_T_INT32, 0, 0);
    if (!strcmp(name, "uint32_t")) return sw_type_intern(p, SW_T_UINT32, 0, 0);
    if (!strcmp(name, "uint16_t")) return sw_type_intern(p, SW_T_UINT16, 0, 0);
    for (int i = 0; i < p->module_alias_count; i++) {
        int type = p->module_alias_types[i];
        if (!strcmp(name, p->module_alias_names[i]) && p->types[type].kind == SW_T_C_CALLBACK) return type;
    }
    return -1;
}

static void sw_c_prototype(SwiftParser *p, const char *s, int line) {
    SwCFunction f = {0};
    f.result = sw_c_prototype_type(p, &s);
    if (f.result < 0 || !sw_c_identifier(&s, f.name, sizeof(f.name)) || !sw_c_take(&s, "(")) return;
    do {
        if (f.count == 16 || f.count == MAX_CALL_ARGS) return;
        int type = sw_c_prototype_type(p, &s);
        if (type < 0) return;
        if (p->types[type].kind == SW_T_UNIT) {
            if (f.count) return;
            break;
        }
        /* C adjusts T *const argv[] to a pointer to constant pointers. */
        int fixed = sw_c_take(&s, "const");
        char param[64];
        (void)sw_c_identifier(&s, param, sizeof(param));
        if (sw_c_take(&s, "[")) {
            if (p->types[type].kind != SW_T_C_POINTER || !sw_c_take(&s, "]")) return;
            type = sw_type_intern(p, SW_T_C_POINTER, !fixed, type);
        }
        f.params[f.count++] = type;
    } while (sw_c_take(&s, ","));
    if (!sw_c_take(&s, ")") || !sw_c_take(&s, ";")) return;
    p->c_saw_declaration = 1;
    for (int i = 0; i < p->c_function_count; i++) {
        SwCFunction *prev = &p->c_functions[i];
        if (strcmp(prev->name, f.name)) continue;
        if (prev->count != f.count || prev->result != f.result ||
            memcmp(prev->params, f.params, f.count * sizeof(int)))
            sw_die(line, "conflicting C prototypes for '%s'", f.name);
        return;
    }
    if (p->c_function_count == sizeof(p->c_functions) / sizeof(p->c_functions[0])) sw_die(line, "too many C functions");
    p->c_functions[p->c_function_count++] = f;
}

static void sw_c_typedef(SwiftParser *p, const char *s, int line) {
    if (!sw_c_take(&s, "typedef")) return;
    if (sw_c_take(&s, "struct")) {
        char tag[64], alias[64];
        if (sw_c_identifier(&s, tag, sizeof(tag)) && sw_c_identifier(&s, alias, sizeof(alias)) &&
            sw_c_take(&s, ";")) {
            p->c_saw_declaration = 1;
            for (int i = 0; i < p->c_handle_count; i++)
                if (!strcmp(p->c_handles[i], alias)) return;
            if (p->c_handle_count == sizeof(p->c_handles) / sizeof(p->c_handles[0])) sw_die(line, "too many opaque C types");
            strcpy(p->c_handles[p->c_handle_count++], alias);
        }
        return;
    }
    static const struct { const char *name; SwTKind kind; } integers[] = {
        {"uint8_t", SW_T_UINT8}, {"uint16_t", SW_T_UINT16}, {"int32_t", SW_T_INT32}, {"uint32_t", SW_T_UINT32},
        {"int64_t", SW_T_INT64}, {"uint64_t", SW_T_UINT64},
    };
    for (unsigned i = 0; i < sizeof(integers) / sizeof(*integers); i++) {
        if (!sw_c_take(&s, integers[i].name)) continue;
        const char *name = s = sw_c_space(s);
        if (!sw_is_id_start(*s)) return;
        while (sw_is_id(*s)) s++;
        size_t len = (size_t)(s - name);
        if (len >= sizeof(p->module_alias_names[0]) || !sw_c_take(&s, ";")) return;
        sw_c_alias(p, name, len, sw_type_intern(p, integers[i].kind, 0, 0), line);
        return;
    }
    /* Limit callbacks to register arguments on Darwin arm64 and x86-64.
     * Unsupported declarations must not leave a partial alias behind. */
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) ||
        !sw_c_take(&s, "void") ||
        !sw_c_take(&s, "(") || !sw_c_take(&s, "*")) return;
    const char *name = s = sw_c_space(s);
    if (!sw_is_id_start(*s)) return;
    while (sw_is_id(*s)) s++;
    size_t len = s - name;
    if (len >= sizeof(p->module_alias_names[0]) || !sw_c_take(&s, ")") || !sw_c_take(&s, "(")) return;
    int args[6], count = 0;
    do {
        if (count == 6) return;
        int type;
        if (sw_c_take(&s, "int") || sw_c_take(&s, "int32_t"))
            type = sw_type_intern(p, SW_T_INT32, 0, 0);
        else if (sw_c_take(&s, "uint16_t")) type = sw_type_intern(p, SW_T_UINT16, 0, 0);
        else if (sw_c_take(&s, "uint32_t")) type = sw_type_intern(p, SW_T_UINT32, 0, 0);
        else {
            int immutable = sw_c_take(&s, "const");
            if (!sw_c_take(&s, "void") || !sw_c_take(&s, "*")) return;
            int ptr = sw_type_intern(p, SW_T_RAW_POINTER, !immutable, 0);
            type = sw_type_intern(p, SW_T_OPTIONAL, 0, ptr);
        }
        args[count++] = type;
        s = sw_c_space(s);
        if (sw_is_id_start(*s)) while (sw_is_id(*s)) s++;
    } while (sw_c_take(&s, ","));
    if (!sw_c_take(&s, ")") || !sw_c_take(&s, ";")) return;
    int params = sw_callback_parameters(p, args, count);
    int unit = sw_type_intern(p, SW_T_UNIT, 0, 0);
    sw_c_alias(p, name, len, sw_type_intern(p, SW_T_C_CALLBACK, params, unit), line);
}

static void sw_c_declarations(SwiftParser *p, const char *text, const char *path, int line) {
    const char *s = sw_c_space(text);
    int depth = 0, guard = 0, windows = -1, posix = 0;
    while (*s) {
        if (*s == '#') {
            const char *directive = sw_c_space(s + 1);
            if (CF_CSTR_PREFIX(directive, "if")) {
                if (s == sw_c_space(text) && CF_CSTR_PREFIX(directive, "ifndef ")) guard = 1;
                /* On Darwin the #else arm of #ifdef _WIN32 is active.
                 * Keep unknown nested conditions opaque. */
                if (depth == guard && cf_target_darwin() && CF_CSTR_PREFIX(directive, "ifdef")) {
                    const char *macro = sw_c_space(directive + 5);
                    if (CF_CSTR_PREFIX(macro, "_WIN32") && !sw_is_id(macro[6]) &&
                        strspn(macro + 6, " \t\r") == strcspn(macro + 6, "\n"))
                        windows = depth + 1;
                }
                depth++;
            } else if (depth == windows && CF_CSTR_PREFIX(directive, "else")) {
                posix = 1;
            } else if (depth == windows && CF_CSTR_PREFIX(directive, "elif")) {
                windows = -1;
            } else if (CF_CSTR_PREFIX(directive, "endif")) {
                if (depth == windows) { windows = -1; posix = 0; }
                if (!depth) sw_die(line, "unmatched #endif in C header '%s'", path);
                if (--depth == 0) guard = 0;
            } else if (depth == 1 && (CF_CSTR_PREFIX(directive, "else") || CF_CSTR_PREFIX(directive, "elif")))
                guard = 0;
        } else if (depth == guard + posix && CF_CSTR_PREFIX(s, "typedef")) {
            sw_c_typedef(p, s, line);
        } else if (depth == guard + posix && CF_CSTR_PREFIX(s, "enum") && *sw_c_space(s + 4) == '{') {
            s = sw_c_space(sw_c_space(s + 4) + 1);
            int64_t value = 0;
            while (*s != '}') {
                const char *name = s;
                if (!sw_is_id_start(*s)) sw_die(line, "unsupported C enumerator in '%s'", path);
                while (sw_is_id(*s)) s++;
                size_t len = (size_t)(s - name);
                s = sw_c_space(s);
                if (*s == '=') {
                    s = sw_c_space(s + 1);
                    char *end;
                    value = strtoll(s, &end, 0);
                    if (end == s) sw_die(line, "expected integer C enumerator in '%s'", path);
                    s = sw_c_space(end);
                }
                if (*s != ',' && *s != '}') sw_die(line, "unsupported C enum expression in '%s'", path);
                if (value < INT32_MIN || value > INT32_MAX || len >= sizeof(p->c_constants[0].name))
                    sw_die(line, "C enum exceeds Swift import limits");
                int i = 0;
                for (; i < p->c_constant_count; i++) {
                    const char *prior = p->c_constants[i].name;
                    if (strlen(prior) == len && !memcmp(prior, name, len)) break;
                }
                p->c_saw_declaration = 1;
                if (i == p->c_constant_count) {
                    if (i == SW_MAX_C_CONSTANTS) sw_die(line, "too many C enumerators");
                    snprintf(p->c_constants[i].name, sizeof(p->c_constants[i].name), "%.*s", (int)len, name);
                    p->c_constants[i].value = (int)value;
                    p->c_constant_count++;
                } else if (p->c_constants[i].value != value)
                    sw_die(line, "conflicting imported C enumerator '%s'", p->c_constants[i].name);
                value++;
                if (*s == ',') s = sw_c_space(s + 1);
            }
        } else if (depth == guard + posix && cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG))
            sw_c_prototype(p, s, line);
        s = sw_c_space(s + strcspn(s, "\n"));
    }
}

static void sw_c_header(SwiftParser *p, const char *path, int line) {
    FILE *file = cf_safe_fopen(path);
    if (!file) sw_die(line, "cannot read C header '%s'", path);
    char text[65536];
    size_t n = fread(text, 1, sizeof(text), file);
    int failed = ferror(file);
    fclose(file);
    if (failed || n == sizeof(text)) sw_die(line, "invalid or oversized C header '%s'", path);
    text[n] = 0;
    /* Remove comments before inspecting line-oriented directives. */
    for (char *s = text; *s;) {
        if (*s == '"' || *s == '\'') {
            char quote = *s++;
            while (*s && *s != quote) {
                if (*s == '\\' && s[1]) s++;
                s++;
            }
            if (*s) s++;
        } else if (s[0] == '/' && s[1] == '/') {
            while (*s && *s != '\n') *s++ = ' ';
        } else if (s[0] == '/' && s[1] == '*') {
            char *end = strstr(s + 2, "*/");
            if (!end) sw_die(line, "unterminated comment in C header '%s'", path);
            while (s < end + 2) *s++ = ' ';
        } else s++;
    }
    sw_c_declarations(p, text, path, line);
}

/* SwiftPM can export one umbrella header from a directory of private
 * headers. Accept only the simple single-header module map form, and let
 * the C frontend expand includes, conditionals and symbol prefixes. */
static int sw_c_mapped_module(SwiftParser *p, const char *module, const char *dir, int line) {
    char path[4096], map[4096], name[96];
    if (snprintf(path, sizeof(path), "%s/module.modulemap", dir) >= (int)sizeof(path) ||
        !cf_safe_read_allowed(path)) return 0;
    FILE *file = cf_safe_fopen(path);
    if (!file) return 0;
    size_t n = fread(map, 1, sizeof(map), file);
    int failed = ferror(file);
    fclose(file);
    if (failed || n == sizeof(map)) return 0;
    map[n] = 0;
    const char *s = map;
    if (!sw_c_take(&s, "module") || !sw_c_identifier(&s, name, sizeof(name)) || strcmp(name, module) ||
        !sw_c_take(&s, "{") || !sw_c_take(&s, "header") || !sw_c_take(&s, "\"")) return 0;
    const char *header = s;
    while (sw_is_id(*s) || *s == '.' || *s == '-') s++;
    size_t len = (size_t)(s - header);
    if (len < 3 || memcmp(s - 2, ".h", 2) || *s++ != '"') return 0;
    if (sw_c_take(&s, "export") && !sw_c_take(&s, "*")) return 0;
    if (!sw_c_take(&s, "}") || *sw_c_space(s)) return 0;
    char include[4096];
    if (snprintf(include, sizeof(include), "#include <%s/include/%.*s>\n", module, (int)len, header) >= (int)sizeof(include))
        sw_die(line, "C module header path too long");
    const char *saved_file = g_cf.diagnostic_file;
    g_cf.diagnostic_file = path;
    bool saved = g_cf.pp_only_no_tokens;
    g_cf.pp_only_no_tokens = true;
    cf_lex_and_preprocess(include, true);
    g_cf.pp_only_no_tokens = saved;
    g_cf.diagnostic_file = saved_file;
    sw_c_declarations(p, g_cf.pp_buf, path, line);
    return 1;
}

static int sw_import_c_module(SwiftParser *p, const char *module, int line) {
    for (int i = 0; i < p->c_module_count; i++)
        if (!strcmp(p->c_modules[i], module)) return 1;
    if (strlen(module) >= sizeof(p->c_modules[0])) return 0;
    for (unsigned i = 0; i < g_cf.inc_dir_count; i++) {
        char dir[4096];
        if (snprintf(dir, sizeof(dir), "%s/%s/include", g_cf.inc_dirs[i], module) >= (int)sizeof(dir) ||
            !cf_safe_read_allowed(dir)) continue;
        /* A shim can re-export declarations that another module already
         * supplied. Deduplication must not make its header appear empty. */
        p->c_saw_declaration = 0;
        if (!sw_c_mapped_module(p, module, dir, line)) {
            DIR *folder = opendir(dir);
            if (!folder) continue;
            char header[4096] = {0};
            struct dirent *entry;
            while ((entry = readdir(folder))) {
                const char *ext = strrchr(entry->d_name, '.');
                if (!ext || strcmp(ext, ".h")) continue;
                if (*header || snprintf(header, sizeof(header), "%s/%s", dir, entry->d_name) >= (int)sizeof(header)) {
                    closedir(folder);
                    sw_die(line, "C module '%s' requires one public header", module);
                }
            }
            closedir(folder);
            struct stat st;
            if (!*header || !cf_safe_read_allowed(header) || stat(header, &st) || !S_ISREG(st.st_mode)) continue;
            sw_c_header(p, header, line);
        }
        if (!p->c_saw_declaration) return 0;
        if (p->c_module_count == SW_MAX_C_MODULES) sw_die(line, "too many C modules");
        strcpy(p->c_modules[p->c_module_count++], module);
        return 1;
    }
    return 0;
}
