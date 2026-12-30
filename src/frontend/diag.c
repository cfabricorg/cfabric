#include "diag.h"
#include "driver.h"
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *s_diag_lang;
static const char *s_diag_source;
static const char *s_diag_phase;
static const char *s_diag_unit;
static const char *s_diag_symbol;
static const char *s_pending_diag_message;
static int s_pending_diag_line;
static int s_pending_diag_column;
static int s_diag_error_count;

void cf_micro_diag_set_source(const char *lang, const char *path,
                              const char *source) {
    s_diag_lang = lang;
    s_diag_source = source;
    if (path) g_cf.diagnostic_file = path;
}

void cf_micro_diag_clear_source(void) {
    s_diag_lang = NULL;
    s_diag_source = NULL;
}

void cf_diag_source_get(CfDiagSourceContext *out) {
    if (!out) return;
    out->lang = s_diag_lang;
    out->path = g_cf.diagnostic_file;
    out->source = s_diag_source;
}

void cf_diag_source_restore(const CfDiagSourceContext *in) {
    if (!in) return;
    s_diag_lang = in->lang;
    s_diag_source = in->source;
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
}

int cf_diag_error_count(void) {
    return s_diag_error_count;
}

/* Append the offending source line and, when a column is known, a caret. The
 * one-line error still goes through cf_die so path:line, stderr output and
 * lib-mode failure semantics stay identical to every other compiler error. */
static size_t diag_append_excerpt(char *buf, size_t cap, size_t used,
                                  int line, int column) {
    if (!s_diag_source || line <= 0 || used + 8 >= cap) return used;
    const char *p = s_diag_source;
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

void cf_micro_diag_v_error_at(int line, int column, const char *fmt,
                              va_list ap) {
    char raw[1024];
    va_list copy;
    va_copy(copy, ap);
    int rn = vsnprintf(raw, sizeof(raw), fmt, copy);
    va_end(copy);
    if (rn < 0) raw[0] = '\0';
    if (cf_driver_json_diag()) {
        s_pending_diag_message = raw;
        s_pending_diag_line = line;
        s_pending_diag_column = column;
        cf_die(line, "%s", raw);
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
    used = diag_append_excerpt(buf, sizeof(buf), used, line, column);
    cf_die(line, "%s", buf);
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
                    message, NULL);
    s_pending_diag_message = NULL;
    s_pending_diag_line = 0;
    s_pending_diag_column = 0;
    return true;
}
