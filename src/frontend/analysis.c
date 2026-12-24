#include "analysis.h"
#include "api_internal.h"
#include "cfabric_ir.h"

#include <stdlib.h>
#include <string.h>

bool cf_analysis_supported(CfLanguage language) {
    return (language == CF_LANG_C && CF_FRONTEND_C) ||
           (language == CF_LANG_TS && CF_FRONTEND_TS);
}

int cf_analyze_source(CfLanguage language, const char *source, const char *path,
                      CfDiagnosticHandler diagnostic, CfFunctionVisitor function, void *user) {
    if (!cf_analysis_supported(language)) return -1;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    cf_link_result->handler = diagnostic;
    cf_link_result->user = user;
    cf_diagnostic_begin(CF_DIAG_COMPILE, path);
    g_cf.diagnostic_file = path;
    (void)source;
    (void)function;
#if CF_FRONTEND_C
    if (language == CF_LANG_C) {
        const char *slash = strrchr(path, '/');
        size_t length = slash ? (size_t)(slash - path) : 0;
        if (slash == path) length = 1;
        if (length >= sizeof(g_cf.base_dir)) cf_die(0, "source path too long");
        memcpy(g_cf.base_dir, path, length);
        g_cf.base_dir[length] = 0;
        /* Synthesis can need scratch data but never an executable JIT slab. */
        g_cf.data_arena = calloc(1, DATA_ARENA_SIZE);
        if (!g_cf.data_arena) cf_die(0, "cannot allocate analysis data arena");
        if (function) cf_debug_begin(path);
        int rc = cf_analyze_c(source);
        if (!rc) cf_analyze_c_functions(function, user);
        if (function) cf_debug_end();
        free(g_cf.data_arena);
        g_cf.data_arena = NULL;
        return cf_diagnostic_finish(rc);
    }
#endif
#if CF_FRONTEND_TS
    if (language == CF_LANG_TS) ts_parse_file(source, path);
#endif
    return cf_diagnostic_finish(0);
}
