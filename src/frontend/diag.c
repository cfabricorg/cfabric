#include "diag.h"
#include "driver.h"
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *s_diag_lang;
static const char *s_diag_source;
static const char *s_diag_original_source;
static const int *s_diag_line_map;
static int s_diag_line_map_count;
static const char *s_diag_phase;
static const char *s_diag_unit;
static const char *s_diag_symbol;
static const char *s_pending_diag_message;
static int s_pending_diag_line;
static int s_pending_diag_column;
static int s_diag_error_count;
static const char *s_pending_diag_note;
#define CF_DIAG_PROV_MAX 32
static char s_diag_prov[CF_DIAG_PROV_MAX][512];
static size_t s_diag_prov_depth;

#define CF_DIAG_MAX_SOURCE_MAPS 512
static struct {
    const char *path;
    const char *expanded_source;
    const char *original_source;
    const int *line_map;
    int line_map_count;
} s_source_maps[CF_DIAG_MAX_SOURCE_MAPS];
static size_t s_source_map_count;

void cf_diag_source_maps_reset(void) {
    memset(s_source_maps, 0, sizeof(s_source_maps));
    s_source_map_count = 0;
}

void cf_diag_register_source_map(const char *path, const char *expanded_source,
                                 const char *original_source,
                                 const int *line_map, int line_map_count) {
    if (!line_map || line_map_count <= 0) return;
    if (s_source_map_count >= CF_DIAG_MAX_SOURCE_MAPS) return;
    s_source_maps[s_source_map_count].path = path;
    s_source_maps[s_source_map_count].expanded_source = expanded_source;
    s_source_maps[s_source_map_count].original_source = original_source;
    s_source_maps[s_source_map_count].line_map = line_map;
    s_source_maps[s_source_map_count].line_map_count = line_map_count;
    s_source_map_count++;
}

static void diag_refresh_source_map(const char *path, const char *source) {
    s_diag_original_source = NULL;
    s_diag_line_map = NULL;
    s_diag_line_map_count = 0;
    for (size_t i = 0; i < s_source_map_count; i++) {
        if (source && s_source_maps[i].expanded_source == source) {
            s_diag_original_source = s_source_maps[i].original_source;
            s_diag_line_map = s_source_maps[i].line_map;
            s_diag_line_map_count = s_source_maps[i].line_map_count;
            return;
        }
    }
    if (!path) return;
    for (size_t i = 0; i < s_source_map_count; i++) {
        if (s_source_maps[i].path && !strcmp(s_source_maps[i].path, path) &&
            (!s_source_maps[i].expanded_source ||
             !source || s_source_maps[i].expanded_source == source)) {
            s_diag_original_source = s_source_maps[i].original_source;
            s_diag_line_map = s_source_maps[i].line_map;
            s_diag_line_map_count = s_source_maps[i].line_map_count;
            return;
        }
    }
}

const char *cf_diag_current_note(void) {
    return s_pending_diag_note;
}

void cf_diag_provenance_reset(void) {
    s_diag_prov_depth = 0;
}

void cf_diag_provenance_push(const char *kind, const char *detail) {
    if (s_diag_prov_depth >= CF_DIAG_PROV_MAX) return;
    char *dst = s_diag_prov[s_diag_prov_depth++];
    if (detail && *detail)
        snprintf(dst, 512, "%s: %s", kind ? kind : "frame", detail);
    else
        snprintf(dst, 512, "%s", kind ? kind : "frame");
}

void cf_diag_provenance_pop(void) {
    if (s_diag_prov_depth > 0) s_diag_prov_depth--;
}

size_t cf_diag_provenance_count(void) {
    return s_diag_prov_depth;
}

const char *cf_diag_provenance_at(size_t index) {
    if (index >= s_diag_prov_depth) return NULL;
    return s_diag_prov[index];
}

void cf_micro_diag_set_source(const char *lang, const char *path,
                              const char *source) {
    s_diag_lang = lang;
    s_diag_source = source;
    if (path) g_cf.diagnostic_file = path;
    diag_refresh_source_map(path, source);
}

void cf_micro_diag_clear_source(void) {
    s_diag_lang = NULL;
    s_diag_source = NULL;
    s_diag_original_source = NULL;
    s_diag_line_map = NULL;
    s_diag_line_map_count = 0;
}

void cf_diag_source_get(CfDiagSourceContext *out) {
    if (!out) return;
    out->lang = s_diag_lang;
    out->path = g_cf.diagnostic_file;
    out->source = s_diag_source;
    out->original_source = s_diag_original_source;
    out->line_map = s_diag_line_map;
    out->line_map_count = s_diag_line_map_count;
}

void cf_diag_source_restore(const CfDiagSourceContext *in) {
    if (!in) return;
    s_diag_lang = in->lang;
    s_diag_source = in->source;
    s_diag_original_source = in->original_source;
    s_diag_line_map = in->line_map;
    s_diag_line_map_count = in->line_map_count;
    g_cf.diagnostic_file = in->path;
}

void cf_diag_set_context(const char *phase, const char *unit,
                         const char *symbol) {
    s_diag_phase = phase;
    s_diag_unit = unit;
    s_diag_symbol = symbol;
}

void cf_diag_set_phase(const char *phase) {
    s_diag_phase = phase;
}

void cf_diag_clear_context(void) {
    s_diag_phase = NULL;
    s_diag_unit = NULL;
    s_diag_symbol = NULL;
}

void cf_diag_context_get(CfDiagContext *out) {
    if (!out) return;
    out->phase = s_diag_phase;
    out->unit = s_diag_unit;
    out->symbol = s_diag_symbol;
}

void cf_diag_context_restore(const CfDiagContext *in) {
    if (!in) return;
    s_diag_phase = in->phase;
    s_diag_unit = in->unit;
    s_diag_symbol = in->symbol;
}

void cf_diag_scope_enter(CfDiagScope *scope, const char *lang,
                         const char *path, const char *source,
                         const char *phase, const char *unit,
                         const char *symbol) {
    if (!scope) return;
    cf_diag_context_get(&scope->context);
    cf_diag_source_get(&scope->source);
    if (lang || path || source) {
        if (!lang) lang = scope->source.lang;
        if (!path) path = scope->source.path;
        if (!source) source = scope->source.source;
        cf_micro_diag_set_source(lang, path, source);
    }
    cf_diag_set_context(phase, unit, symbol);
}

void cf_diag_scope_leave(CfDiagScope *scope) {
    if (!scope) return;
    cf_diag_context_restore(&scope->context);
    cf_diag_source_restore(&scope->source);
}

static void json_string(FILE *out, const char *text) {
    if (!text) {
        fputs("null", out);
        return;
    }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"': fputs("\\\"", out); break;
        case '\\': fputs("\\\\", out); break;
        case '\b': fputs("\\b", out); break;
        case '\f': fputs("\\f", out); break;
        case '\n': fputs("\\n", out); break;
        case '\r': fputs("\\r", out); break;
        case '\t': fputs("\\t", out); break;
        default:
            if (c < 0x20)
                fprintf(out, "\\u%04x", (unsigned)c);
            else
                fputc((int)c, out);
            break;
        }
    }
    fputc('"', out);
}

static const char *severity_name(CfDiagSeverity severity) {
    switch (severity) {
    case CF_DIAG_WARNING: return "warning";
    case CF_DIAG_NOTE: return "note";
    case CF_DIAG_ERROR:
    default: return "error";
    }
}

static void diag_print_json(CfDiagSeverity severity, const char *phase,
                            const char *unit, const char *symbol,
                            const char *code, const char *path, int line,
                            int column, const char *message, const char *note) {
    FILE *out = stderr;
    fputs("{\"severity\":", out);
    json_string(out, severity_name(severity));
    fputs(",\"language\":", out);
    json_string(out, s_diag_lang);
    fputs(",\"phase\":", out);
    json_string(out, phase ? phase : s_diag_phase);
    fputs(",\"unit\":", out);
    json_string(out, unit ? unit : s_diag_unit);
    fputs(",\"symbol\":", out);
    json_string(out, symbol ? symbol : s_diag_symbol);
    fputs(",\"code\":", out);
    json_string(out, code);
    fputs(",\"path\":", out);
    json_string(out, path);
    fprintf(out, ",\"line\":%d,\"column\":%d,\"message\":", line, column);
    json_string(out, message);
    fputs(",\"note\":", out);
    json_string(out, note);
    if (s_diag_prov_depth > 0) {
        fputs(",\"provenance\":[", out);
        for (size_t pi = 0; pi < s_diag_prov_depth; pi++) {
            if (pi) fputc(',', out);
            json_string(out, s_diag_prov[pi]);
        }
        fputc(']', out);
    }
    fputs("}\n", out);
    fflush(out);
}

void cf_diag_emit(CfDiagSeverity severity, const char *phase,
                  const char *unit, const char *symbol, const char *code,
                  const char *path, int line, int column,
                  const char *message, const char *note) {
    if (severity == CF_DIAG_ERROR) s_diag_error_count++;
    if (cf_driver_json_diag()) {
        diag_print_json(severity, phase, unit, symbol, code, path, line,
                        column, message ? message : "", note);
        return;
    }
    const char *sev = severity_name(severity);
    if (path && line > 0)
        fprintf(stderr, "cfabric: %s:%d:%d: %s: %s\n", path, line, column,
                sev, message ? message : "");
    else if (path)
        fprintf(stderr, "cfabric: %s: %s: %s\n", path, sev,
                message ? message : "");
    else
        fprintf(stderr, "cfabric: %s: %s\n", sev, message ? message : "");
    if (note && *note) fprintf(stderr, "  note: %s\n", note);
    for (size_t pi = 0; pi < s_diag_prov_depth; pi++)
        fprintf(stderr, "  in %s\n", s_diag_prov[pi]);
}

int cf_diag_error_count(void) {
    return s_diag_error_count;
}

/* Append the offending source line and, when a column is known, a caret. The
 * one-line error still goes through cf_die so path:line, stderr output and
 * lib-mode failure semantics stay identical to every other compiler error. */
static size_t diag_append_excerpt(char *buf, size_t cap, size_t used,
                                  const char *source, int line, int column) {
    if (!source || line <= 0 || used + 8 >= cap) return used;
    const char *p = source;
    int cur = 1;
    while (cur < line && *p) {
        if (*p == '\n') cur++;
        p++;
    }
    if (cur != line) return used;
    const char *end = p;
    while (*end && *end != '\n' && *end != '\r') end++;
    size_t len = (size_t)(end - p);
    if (len > 160) len = 160;
    if (used + len + 8 < cap) {
        used += (size_t)snprintf(buf + used, cap - used, "\n    ");
        if (used < cap) {
            size_t room = cap - used - 1;
            size_t take = len < room ? len : room;
            memcpy(buf + used, p, take);
            used += take;
            buf[used] = '\0';
        }
    }
    if (column > 0 && used + 8 < cap) {
        size_t col = (size_t)(column - 1);
        if (col > len) col = len;
        used += (size_t)snprintf(buf + used, cap - used, "\n    ");
        while (col-- > 0 && used + 2 < cap) buf[used++] = ' ';
        if (used + 2 < cap) {
            buf[used++] = '^';
            buf[used] = '\0';
        }
    }
    return used;
}

static int diag_source_indent_column(const char *src, int line) {
    if (!src || line <= 0) return 0;
    const char *p = src;
    for (int cur = 1; cur < line && *p; p++)
        if (*p == '\n') cur++;
    if (!*p) return 0;
    int col = 1;
    while (*p == ' ' || *p == '\t') { p++; col++; }
    if (!*p || *p == '\n' || *p == '\r') return 0;
    return col;
}

static bool diag_source_lines_equal(const char *a, int aline,
                                    const char *b, int bline) {
    if (!a || !b || aline <= 0 || bline <= 0) return false;
    const char *ap = a;
    for (int cur = 1; cur < aline && *ap; ap++)
        if (*ap == '\n') cur++;
    if (!*ap) return false;
    const char *bp = b;
    for (int cur = 1; cur < bline && *bp; bp++)
        if (*bp == '\n') cur++;
    if (!*bp) return false;
    const char *ae = ap;
    while (*ae && *ae != '\n' && *ae != '\r') ae++;
    const char *be = bp;
    while (*be && *be != '\n' && *be != '\r') be++;
    size_t alen = (size_t)(ae - ap), blen = (size_t)(be - bp);
    return alen == blen && (alen == 0 || memcmp(ap, bp, alen) == 0);
}

void cf_micro_diag_v_error_at(int line, int column, const char *fmt,
                              va_list ap) {
    int mapped_line = line;
    bool remapped = false;
    if (s_diag_line_map && line > 0 && line <= s_diag_line_map_count) {
        int mapped = s_diag_line_map[line - 1];
        if (mapped > 0) mapped_line = mapped;
        if (mapped_line != line ||
            !diag_source_lines_equal(s_diag_source, line,
                                     s_diag_original_source, mapped_line))
            remapped = true;
    }
    if (remapped)
        column = diag_source_indent_column(s_diag_original_source, mapped_line);
    s_pending_diag_note = remapped ? "in macro expansion" : NULL;
    va_list recover_ap;
    va_copy(recover_ap, ap);
    (void)cf_recovery_try_error(mapped_line, column, fmt, recover_ap);
    va_end(recover_ap);
    char raw[1024];
    va_list copy;
    va_copy(copy, ap);
    int rn = vsnprintf(raw, sizeof(raw), fmt, copy);
    va_end(copy);
    if (rn < 0) raw[0] = '\0';
    if (cf_driver_json_diag()) {
        s_pending_diag_message = raw;
        s_pending_diag_line = mapped_line;
        s_pending_diag_column = column;
        cf_die(mapped_line, "%s", raw);
    }
    char buf[1024];
    size_t used = 0;
    if (s_diag_lang && *s_diag_lang) {
        int n = snprintf(buf, sizeof(buf), "%s: ", s_diag_lang);
        if (n > 0) used = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    }
    if (used < sizeof(buf) - 1) {
        int n = vsnprintf(buf + used, sizeof(buf) - used, fmt, ap);
        if (n > 0) used += (size_t)n;
        if (used >= sizeof(buf)) used = sizeof(buf) - 1;
    }
    used = diag_append_excerpt(buf, sizeof(buf), used,
                               s_diag_line_map ? s_diag_original_source
                                               : s_diag_source,
                               mapped_line, column);
    if (remapped && used + 32 < sizeof(buf))
        used += (size_t)snprintf(buf + used, sizeof(buf) - used,
                                 "\n  note: in macro expansion");
    cf_die(mapped_line, "%s", buf);
}

void cf_micro_diag_error_at(int line, int column, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, column, fmt, ap);
    va_end(ap);
}

bool cf_diag_on_die(const char *path, int line, const char *formatted) {
    if (!cf_driver_json_diag()) return false;
    s_diag_error_count++;
    const char *message = formatted ? formatted : "";
    int column = 0;
    if (s_pending_diag_message &&
        s_pending_diag_line == line) {
        message = s_pending_diag_message;
        column = s_pending_diag_column;
    } else {
        char prefix[1024];
        if (path && line > 0) {
            int pn = snprintf(prefix, sizeof(prefix), "cfabric: %s:%d: ",
                              path, line);
            if (pn > 0 && (size_t)pn < sizeof(prefix) &&
                !strncmp(message, prefix, (size_t)pn))
                message += pn;
        }
        if (!strncmp(message, "cfabric: ", 9)) message += 9;
    }
    diag_print_json(CF_DIAG_ERROR, NULL, NULL, NULL, NULL, path, line, column,
                    message, s_pending_diag_note);
    s_pending_diag_message = NULL;
    s_pending_diag_line = 0;
    s_pending_diag_column = 0;
    s_pending_diag_note = NULL;
    return true;
}
