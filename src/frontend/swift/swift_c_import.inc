/* A SwiftPM C target exports public headers in Sources/Target/include.
 * Search only explicit -I roots. Recognize integer enums, fixed-width integer aliases and
 * void callback typedefs in unconditional header text. */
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
    int index = p->module_alias_count;
    if (index == SW_MAX_MODULE_ALIASES) sw_die(line, "too many typealiases");
    char *alias = p->module_alias_names[index];
    memcpy(alias, name, len);
    alias[len] = 0;
    for (int i = 0; i < index; i++)
        if (!strcmp(alias, p->module_alias_names[i])) sw_die(line, "duplicate typealias '%s'", alias);
    p->module_alias_types[p->module_alias_count++] = type;
}

static void sw_c_typedef(SwiftParser *p, const char *s, int line) {
    if (!sw_c_take(&s, "typedef")) return;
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
    const char *s = sw_c_space(text);
    int depth = 0, guard = 0;
    while (*s) {
        if (*s == '#') {
            const char *directive = sw_c_space(s + 1);
            if (!strncmp(directive, "if", 2)) {
                if (s == sw_c_space(text) && !strncmp(directive, "ifndef ", 7)) guard = 1;
                depth++;
            } else if (!strncmp(directive, "endif", 5)) {
                if (!depth) sw_die(line, "unmatched #endif in C header '%s'", path);
                if (--depth == 0) guard = 0;
            } else if (depth == 1 && (!strncmp(directive, "else", 4) || !strncmp(directive, "elif", 4)))
                guard = 0;
        } else if (depth == guard && !strncmp(s, "typedef", 7)) {
            sw_c_typedef(p, s, line);
        } else if (depth == guard && !strncmp(s, "enum", 4) && *sw_c_space(s + 4) == '{') {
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
                if (value < INT32_MIN || value > INT32_MAX || len >= sizeof(p->c_constants[0].name) ||
                    p->c_constant_count >= SW_MAX_C_CONSTANTS)
                    sw_die(line, "C enum exceeds Swift import limits");
                int i = p->c_constant_count++;
                snprintf(p->c_constants[i].name, sizeof(p->c_constants[i].name), "%.*s", (int)len, name);
                for (int j = 0; j < i; j++)
                    if (!strcmp(p->c_constants[j].name, p->c_constants[i].name))
                        sw_die(line, "duplicate imported C enumerator '%s'", p->c_constants[i].name);
                p->c_constants[i].value = (int)value++;
                if (*s == ',') s = sw_c_space(s + 1);
            }
        }
        s = sw_c_space(s + strcspn(s, "\n"));
    }
}

static int sw_import_c_module(SwiftParser *p, const char *module, int line) {
    for (int i = 0; i < p->c_module_count; i++)
        if (!strcmp(p->c_modules[i], module)) return 1;
    if (strlen(module) >= sizeof(p->c_modules[0])) return 0;
    for (unsigned i = 0; i < g_cf.inc_dir_count; i++) {
        char dir[4096];
        if (snprintf(dir, sizeof(dir), "%s/%s/include", g_cf.inc_dirs[i], module) >= (int)sizeof(dir) ||
            !cf_safe_read_allowed(dir)) continue;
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
        int before = p->c_constant_count, aliases = p->module_alias_count;
        sw_c_header(p, header, line);
        if (before == p->c_constant_count && aliases == p->module_alias_count) return 0;
        if (p->c_module_count == SW_MAX_C_MODULES) sw_die(line, "too many C modules");
        strcpy(p->c_modules[p->c_module_count++], module);
        return 1;
    }
    return 0;
}
