#include "driver.h"
#include "frontend.h"
#include "diag.h"
#include "cfabric_ir.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static CfDriverOptions s_driver_opts = {
    .diag_format = CF_DIAG_FORMAT_HUMAN,
    .max_errors = 1
};
static bool s_max_errors_explicit;

CfDriverOptions *cf_driver_options(void) {
    return &s_driver_opts;
}

bool cf_driver_parse_stage(const char *name, CfStage *out) {
    if (!name || !*name || !out) return false;
    if (!strcmp(name, "parse")) { *out = CF_STAGE_PARSE; return true; }
    if (!strcmp(name, "resolve") || !strcmp(name, "mono")) {
        *out = CF_STAGE_RESOLVE;
        return true;
    }
    if (!strcmp(name, "check") || !strcmp(name, "sema") ||
        !strcmp(name, "typecheck")) {
        *out = CF_STAGE_CHECK;
        return true;
    }
    if (!strcmp(name, "lower") || !strcmp(name, "lowering")) {
        *out = CF_STAGE_LOWER;
        return true;
    }
    if (!strcmp(name, "codegen") || !strcmp(name, "backend")) {
        *out = CF_STAGE_CODEGEN;
        return true;
    }
    if (!strcmp(name, "emit") || !strcmp(name, "link")) {
        *out = CF_STAGE_EMIT;
        return true;
    }
    return false;
}

const char *cf_driver_stage_name(CfStage stage) {
    switch (stage) {
    case CF_STAGE_PARSE: return "parse";
    case CF_STAGE_RESOLVE: return "resolve";
    case CF_STAGE_CHECK: return "check";
    case CF_STAGE_LOWER: return "lower";
    case CF_STAGE_CODEGEN: return "codegen";
    case CF_STAGE_EMIT: return "emit";
    }
    return "unknown";
}

bool cf_driver_parse_diag_format(const char *name, CfDiagFormat *out) {
    if (!name || !*name || !out) return false;
    if (!strcmp(name, "human") || !strcmp(name, "text")) {
        *out = CF_DIAG_FORMAT_HUMAN;
        return true;
    }
    if (!strcmp(name, "jsonl") || !strcmp(name, "json")) {
        *out = CF_DIAG_FORMAT_JSONL;
        return true;
    }
    return false;
}

static const char *need_value(int argc, char **argv, int *index,
                              const char *arg, const char *name) {
    size_t nl = strlen(name);
    if (!strncmp(arg, name, nl) && arg[nl] == '=') {
        if (!arg[nl + 1])
            cf_die(0, "%s requires a value", name);
        return arg + nl + 1;
    }
    if (!strcmp(arg, name)) {
        if (*index + 1 >= argc)
            cf_die(0, "%s requires a value", name);
        return argv[++(*index)];
    }
    return NULL;
}

bool cf_driver_parse_option(int argc, char **argv, int *index) {
    const char *arg = argv[*index];
    if (!strcmp(arg, "--check-only")) {
        s_driver_opts.check_only = true;
        return true;
    }
    if (!strcmp(arg, "--recover-check")) {
        s_driver_opts.recover_check = true;
        return true;
    }
    if (!strcmp(arg, "--virtual-check")) {
        s_driver_opts.virtual_check = true;
        return true;
    }
    if (!strcmp(arg, "--virtual-deps=full")) {
        s_driver_opts.virtual_deps_full = true;
        return true;
    }
    if (!strcmp(arg, "--virtual-deps=auto")) {
        s_driver_opts.virtual_deps_full = false;
        return true;
    }
    if (!strcmp(arg, "--timing")) {
        s_driver_opts.timing = true;
        g_cf.cli_flags |= CLI_TIMING;
        return true;
    }
    const char *val = need_value(argc, argv, index, arg, "--probe");
    if (val) {
        if (s_driver_opts.probe_count < sizeof(s_driver_opts.probes) /
                                              sizeof(s_driver_opts.probes[0]))
            s_driver_opts.probes[s_driver_opts.probe_count++] = val;
        return true;
    }
    val = need_value(argc, argv, index, arg, "--stop-after");
    if (val) {
        CfStage stage;
        if (!cf_driver_parse_stage(val, &stage))
            cf_die(0, "invalid --stop-after stage '%s' "
                      "(expected parse, resolve, check, lower, codegen or emit)",
                   val);
        s_driver_opts.has_stop_after = true;
        s_driver_opts.stop_after = stage;
        return true;
    }
    val = need_value(argc, argv, index, arg, "--diag-format");
    if (val) {
        CfDiagFormat format;
        if (!cf_driver_parse_diag_format(val, &format))
            cf_die(0, "invalid --diag-format '%s' (expected human or jsonl)", val);
        s_driver_opts.diag_format = format;
        return true;
    }
    val = need_value(argc, argv, index, arg, "--filter-file");
    if (val) { s_driver_opts.filter_file = val; return true; }
    val = need_value(argc, argv, index, arg, "--filter-unit");
    if (val) { s_driver_opts.filter_unit = val; return true; }
    val = need_value(argc, argv, index, arg, "--filter-symbol");
    if (val) { s_driver_opts.filter_symbol = val; return true; }
    val = need_value(argc, argv, index, arg, "--max-errors");
    if (val) {
        char *end = NULL;
        errno = 0;
        long parsed = strtol(val, &end, 10);
        if (errno || !end || *end || parsed <= 0 || parsed > 100000)
            cf_die(0, "--max-errors requires a positive integer");
        s_driver_opts.max_errors = (int)parsed;
        s_max_errors_explicit = true;
        return true;
    }
    val = need_value(argc, argv, index, arg, "--trace-unit");
    if (val) { s_driver_opts.trace_unit = val; return true; }
    val = need_value(argc, argv, index, arg, "--probe-unit");
    if (val) { s_driver_opts.probe_unit = val; return true; }
    val = need_value(argc, argv, index, arg, "--probe-file");
    if (val) { s_driver_opts.probe_file = val; return true; }
    if (!strcmp(arg, "--trace-resolution")) {
        s_driver_opts.trace_resolution = true;
        return true;
    }
    return false;
}

bool cf_driver_check_only(void) {
    return s_driver_opts.check_only;
}

bool cf_driver_has_stop_after(void) {
    return s_driver_opts.has_stop_after;
}

bool cf_driver_effective_stop_stage(CfStage *out) {
    if (s_driver_opts.has_stop_after) {
        CfStage stage = s_driver_opts.stop_after;
        if (s_driver_opts.virtual_check && stage > CF_STAGE_CHECK)
            stage = CF_STAGE_CHECK;
        if (out) *out = stage;
        return true;
    }
    if (s_driver_opts.virtual_check || s_driver_opts.check_only) {
        if (out) *out = CF_STAGE_CHECK;
        return true;
    }
    return false;
}

bool cf_driver_should_stop(CfStage stage) {
    CfStage stop;
    if (!cf_driver_effective_stop_stage(&stop)) return false;
    return stop == stage;
}

bool cf_driver_json_diag(void) {
    return s_driver_opts.diag_format == CF_DIAG_FORMAT_JSONL;
}

bool cf_driver_recover_check(void) {
    return s_driver_opts.recover_check;
}

int cf_driver_max_errors(void) {
    if (s_max_errors_explicit)
        return s_driver_opts.max_errors > 0 ? s_driver_opts.max_errors : 1;
    /* --recover-check without an explicit budget is useful for a batch of
     * independent items; plain compilation keeps max-errors=1. */
    return s_driver_opts.recover_check ? 20 : 1;
}

bool cf_recovery_budget_exhausted(void) {
    return cf_driver_recover_check() &&
           cf_diag_error_count() >= cf_driver_max_errors();
}

static CfRecoveryFrame *s_recovery_top;

bool cf_recovery_begin(CfRecoveryFrame *frame) {
    if (!frame) return false;
    frame->armed = false;
    frame->prev = NULL;
    if (!cf_driver_recover_check()) return false;
    frame->prev = s_recovery_top;
    frame->armed = true;
    s_recovery_top = frame;
    return true;
}

void cf_recovery_end(CfRecoveryFrame *frame) {
    if (!frame || !frame->armed) return;
    if (s_recovery_top == frame) s_recovery_top = frame->prev;
    frame->armed = false;
    frame->prev = NULL;
}

bool cf_recovery_try_error(int line, int column, const char *fmt, va_list ap) {
    if (!s_recovery_top || !s_recovery_top->armed ||
        !cf_driver_recover_check() ||
        cf_diag_error_count() >= cf_driver_max_errors())
        return false;
    char msg[1024];
    va_list copy;
    va_copy(copy, ap);
    vsnprintf(msg, sizeof(msg), fmt, copy);
    va_end(copy);
    CfDiagSourceContext src;
    cf_diag_source_get(&src);
    CfDiagContext dctx;
    cf_diag_context_get(&dctx);
    cf_diag_emit(CF_DIAG_ERROR, dctx.phase ? dctx.phase : "check",
                 dctx.unit, dctx.symbol, NULL, src.path, line, column,
                 msg, cf_diag_current_note());
    longjmp(s_recovery_top->env, 1);
}

bool cf_driver_filter_active(void) {
    return s_driver_opts.filter_file || s_driver_opts.filter_unit ||
           s_driver_opts.filter_symbol;
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    return strstr(haystack, needle) != NULL;
}

bool cf_driver_match(const char *unit, const char *path, const char *symbol) {
    if (s_driver_opts.filter_unit &&
        !contains_ci(unit, s_driver_opts.filter_unit))
        return false;
    if (s_driver_opts.filter_file &&
        !contains_ci(path, s_driver_opts.filter_file))
        return false;
    if (s_driver_opts.filter_symbol &&
        !contains_ci(symbol, s_driver_opts.filter_symbol))
        return false;
    return true;
}

bool cf_driver_unit_filter_rejects(const char *unit, const char *path) {
    if (s_driver_opts.filter_file &&
        (!path || !contains_ci(path, s_driver_opts.filter_file)))
        return true;
    if (s_driver_opts.filter_unit &&
        !(unit && contains_ci(unit, s_driver_opts.filter_unit)) &&
        !(path && contains_ci(path, s_driver_opts.filter_unit)))
        return true;
    return false;
}

bool cf_driver_virtual_check(void) {
    return s_driver_opts.virtual_check;
}

bool cf_driver_virtual_deps_full(void) {
    return s_driver_opts.virtual_deps_full;
}

bool cf_driver_timing(void) {
    if (s_driver_opts.timing) return true;
    const char *env = getenv("CF_RUST_TIMING");
    return env && *env && strcmp(env, "0") != 0;
}

size_t cf_driver_probe_count(void) {
    return s_driver_opts.probe_count;
}

const char *cf_driver_probe_at(size_t index) {
    if (index >= s_driver_opts.probe_count) return NULL;
    return s_driver_opts.probes[index];
}

bool cf_driver_trace_active(const char *unit, const char *path) {
    if (!s_driver_opts.trace_unit) return false;
    return (unit && contains_ci(unit, s_driver_opts.trace_unit)) ||
           (path && contains_ci(path, s_driver_opts.trace_unit));
}

bool cf_driver_probe_active(const char *unit, const char *path) {
    if (s_driver_opts.probe_unit &&
        ((unit && contains_ci(unit, s_driver_opts.probe_unit)) ||
         (path && contains_ci(path, s_driver_opts.probe_unit))))
        return true;
    if (s_driver_opts.probe_file &&
        path && contains_ci(path, s_driver_opts.probe_file))
        return true;
    return false;
}

void cf_driver_trace_event(const char *stage, const char *unit,
                           const char *path, const char *symbol) {
    if (!cf_driver_trace_active(unit, path)) return;
    fprintf(stderr, "cfabric: trace stage=%s unit=%s path=%s",
            stage ? stage : "", unit ? unit : "", path ? path : "");
    if (symbol && *symbol) fprintf(stderr, " symbol=%s", symbol);
    fputc('\n', stderr);
}

void cf_driver_probe_event(const char *stage, const char *unit,
                           const char *path, const char *detail) {
    if (!cf_driver_probe_active(unit, path)) return;
    fprintf(stderr, "cfabric: probe stage=%s unit=%s path=%s",
            stage ? stage : "", unit ? unit : "", path ? path : "");
    if (detail && *detail) fprintf(stderr, " detail=%s", detail);
    fputc('\n', stderr);
}


bool cf_driver_trace_resolution_enabled(const char *symbol,
                                        const char *receiver,
                                        const char *detail) {
    static int cached = -1;
    static const char *match;
    if (cached < 0) {
        const char *env = getenv("CF_TRACE_RESOLUTION");
        bool on = s_driver_opts.trace_resolution ||
                  (env && *env && strcmp(env, "0") != 0);
        match = getenv("CF_TRACE_RESOLUTION_MATCH");
        cached = on ? 1 : 0;
    }
    if (!cached) return false;
    if (!match || !*match) return true;
    return (symbol && strstr(symbol, match)) ||
           (receiver && strstr(receiver, match)) ||
           (detail && strstr(detail, match));
}

void cf_driver_trace_resolution(const char *lang, const char *kind,
                                const char *phase, const char *symbol,
                                const char *receiver, const char *decision,
                                const char *detail) {
    if (!cf_driver_trace_resolution_enabled(symbol, receiver, detail)) return;
    fprintf(stderr, "cfabric: resolve lang=%s kind=%s phase=%s symbol=%s receiver=%s decision=%s",
            lang ? lang : "", kind ? kind : "", phase ? phase : "",
            symbol ? symbol : "", receiver ? receiver : "",
            decision ? decision : "");
    if (detail && *detail) fprintf(stderr, " detail=%s", detail);
    fputc('\n', stderr);
}

void cf_driver_print_frontend_info(FILE *out) {
    static const CfStage stages[] = {
        CF_STAGE_PARSE, CF_STAGE_RESOLVE, CF_STAGE_CHECK,
        CF_STAGE_LOWER, CF_STAGE_CODEGEN, CF_STAGE_EMIT
    };
    for (int li = 1; li <= CF_LANG_QASM; li++) {
        CfLanguage lang = (CfLanguage)li;
        if (!cf_frontend_enabled(lang)) continue;
        fprintf(out, "{\"frontend\":\"%s\",\"stages\":[",
                cf_frontend_name(lang));
        bool first = true;
        for (size_t si = 0; si < sizeof(stages) / sizeof(stages[0]); si++) {
            if (!cf_frontend_supports_stage(lang, stages[si])) continue;
            if (!first) fputc(',', out);
            first = false;
            fprintf(out, "\"%s\"", cf_driver_stage_name(stages[si]));
        }
        fputs("]}\n", out);
    }
}
