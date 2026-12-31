#include "frontend.h"
#include "cf_str.h"
#if CF_FRONTEND_CHAPEL
#include "chapel/chapel.h"
ChapelOptions chapel_options;
#endif
#include "cfabric_ir.h"
#include "analysis.h"
#include "diag.h"
#include "driver.h"

#if CF_FRONTEND_FAB
#include "fab/fab.h"
#endif
#if CF_FRONTEND_VALA
#include "vala/cli.h"
#endif

#if CF_FRONTEND_V
#include "v/cbridge.h"
#endif
#include <strings.h>

typedef struct {
    const char *name;
    const char *extensions[4];
    const char *aliases[4];
} Language;

static const Language languages[] = {
    [CF_LANG_OBJC]    = {"objc",       {".objc"}, {"objective-c"}},
    [CF_LANG_C]       = {"c",          {".c", ".h", ".i"}, {0}},
    [CF_LANG_FAB]     = {"fab",        {".fab"}, {0}},
    [CF_LANG_VALA]    = {"vala",       {".vala"}, {"microvala"}},
    [CF_LANG_PYTHON]  = {"python",      {".py"}, {"py"}},
    [CF_LANG_MICROPYTHON] = {"micropython", {0}, {"micropy"}},
    [CF_LANG_RUST]    = {"rust",        {".rs"}, {"rs", "microrust"}},
    [CF_LANG_GO]      = {"microgo",     {".go"}, {"go"}},
    [CF_LANG_JS]      = {"microjs",     {".js"}, {"js"}},
    [CF_LANG_JAVA]    = {"microjava",   {".java"}, {"java"}},
    [CF_LANG_PHP]     = {"microphp",    {".php"}, {"php"}},
    [CF_LANG_BASIC]   = {"microbasic",  {".bas"}, {"bas", "basic"}},
    [CF_LANG_FORTH]   = {"microforth",  {".fs", ".fth", ".4th"}, {"forth"}},
    [CF_LANG_JULIA]   = {"microjulia",  {".jl"}, {"jl", "julia"}},
    [CF_LANG_RUBY]    = {"ruby",        {".rb"}, {"rb"}},
    [CF_LANG_LUA]     = {"lua",         {".lua"}, {"luajit"}},
    [CF_LANG_MICROLUA] = {"microlua",   {0}, {0}},
    [CF_LANG_R]       = {"micror",      {".r"}, {"r"}},
    [CF_LANG_FORTRAN] = {"microfortran",{".f90", ".f"}, {"f90", "fortran"}},
    [CF_LANG_PASCAL]  = {"micropascal", {".pas"}, {"pas", "pascal"}},
    [CF_LANG_CPP]     = {"cpp",         {".cpp", ".cc", ".cxx"}, {"c++", "microcpp"}},
    [CF_LANG_CSHARP]  = {"microcsharp", {".cs"}, {"cs", "csharp"}},
    [CF_LANG_ZIG]     = {"microzig",    {".zig"}, {"zig"}},
    [CF_LANG_NIM]     = {"micronim",    {".nim"}, {"nim"}},
    [CF_LANG_MATLAB]  = {"micromatlab", {".m"}, {"m", "matlab"}},
    [CF_LANG_CHAPEL]  = {"chapel",     {".chpl"}, {"chpl", "microchapel"}},
    [CF_LANG_ODIN]    = {"microodin",   {".odin"}, {"odin"}},
    [CF_LANG_D]       = {"microd",      {".d"}, {"d", "dlang"}},
    [CF_LANG_ADA]     = {"ada",         {".adb", ".ads", ".ada"}, {0}},
    [CF_LANG_MICROADA] = {"microada",   {0}, {0}},
    [CF_LANG_MOJO]    = {"micromojo",   {".mojo"}, {"mojo"}},
    [CF_LANG_WREN]    = {"microwren",   {".wren"}, {"wren"}},
    [CF_LANG_WRENVM]  = {"wrenvm",      {0}, {"wrenvm", "wren-hosted"}},
    [CF_LANG_WRENNATIVE] = {"wren-native", {0}, {"wrennative", "wren-native"}},
    [CF_LANG_V]       = {"v",           {".v"}, {"vlang"}},
    [CF_LANG_TS]      = {"ts",         {".ts"}, {"typescript"}},
    [CF_LANG_TYPED_FORTH] = {"tforth", {".tforth", ".forth"}, {"typed-forth"}},
    [CF_LANG_LISP]    = {"lisp",       {".lisp"}, {0}},
    [CF_LANG_SWIFT]   = {"swift",      {".swift"}, {"swift"}},
    [CF_LANG_HOLYC]   = {"holyc",      {".hc", ".holyc"}, {"hc"}},
    [CF_LANG_ASM]     = {"asm",        {".s"}, {"assembly"}},
    [CF_LANG_CFPERL]  = {"cfperl",     {".pl", ".pm"}, {"perl", "perl5", "miniperl"}},
    [CF_LANG_DYNAMO]  = {"dynamo",     {".dyn", ".dynamo"}, {"dynamo", "bynamo"}},
    [CF_LANG_QASM]    = {"qasm",       {".qasm"}, {"openqasm", "openqasm2"}},
};

#define LANGUAGE_COUNT (sizeof(languages) / sizeof(*languages))

bool cf_frontend_option_has_arg(const char *arg) {
#if CF_FRONTEND_VALA
    return vala_cli_option_has_arg(arg);
#else
    (void)arg;
    return false;
#endif
}

#if !CF_FRONTEND_QASM
int qasm_runtime_groups(void) { return 0; }
#endif

CfFrontendOption cf_frontend_option(int argc, char **argv, int *index) {
#if CF_LEGACY_MICRO
    if (CF_CSTR_PREFIX(argv[*index], "--dynamo-run=")) {
        extern const char *cf_dynamo_select;
        cf_dynamo_select = argv[*index] + 13;
        return CF_FRONTEND_HANDLED;
    }
    if (CF_CSTR_PREFIX(argv[*index], "--dynamo-graph=")) {
        extern const char *cf_dynamo_graph;
        cf_dynamo_graph = argv[*index] + 15;
        return CF_FRONTEND_HANDLED;
    }
    if (CF_CSTR_PREFIX(argv[*index], "--dynamo-sector=")) {
        extern const char *cf_dynamo_sector;
        cf_dynamo_sector = argv[*index] + 16;
        return CF_FRONTEND_HANDLED;
    }
#endif
#if CF_FRONTEND_HOLYC
    if (!strcmp(argv[*index], "-std=holyc") || !strcmp(argv[*index], "-std=holyc-lang")) {
        g_cf.holyc_core = !strcmp(argv[*index], "-std=holyc");
        return CF_FRONTEND_HANDLED;
    }
#endif
#if CF_FRONTEND_QASM
    {
        CfFrontendOption qopt = qasm_cli_option(argc, argv, index);
        if (qopt != CF_FRONTEND_UNHANDLED) return qopt;
    }
#endif
#if CF_FRONTEND_V
    if (CF_CSTR_PREFIX(argv[*index], "--v-cc=")) {
        const char *driver = argv[*index] + 7;
        if (!strcmp(driver, "cc")) v_c_compiler = NULL;
#if CF_FRONTEND_C
        else if (!strcmp(driver, "cfabric")) v_c_compiler = argv[0];
#endif
        else cf_die(0, "expected --v-cc=cc or cfabric (requires the C frontend)");
        return CF_FRONTEND_HANDLED;
    }
    if (!strcmp(argv[*index], "--help-v")) {
        fprintf(stderr,
            "CFabric V options\n"
            "  cfabric [options] <file.v|directory> [program arguments]\n"
            "  --lang=v -e <source>      Run inline V source\n"
            "  -D <name>                Enable a custom V define\n"
            "  -D <name>=<value>        Override a compile-time $d default\n"
            "  -O0                      Skip IR optimizations for faster V builds\n"
            "  --exe -o <path>          Emit a native executable\n"
            "  -c -o <path>             Emit a native object (can be archived with ar)\n"
            "  -shared -o <path>        Link a native shared library\n"
            "  --v-cc=cc|cfabric        Select the compiler for V C helpers (default cc)\n"
            "  CF_V_CACHE               Private absolute C object cache directory, or 0 to disable\n"
            "\n"
            "Standard library lookup after project modules:\n"
            "  VLIBROOT                 Use this directory as vlib\n"
            "  VROOT                    Use vlib under this V checkout\n"
            "  v on PATH                Look beside the compiler, then try v env VROOT\n");
        return CF_FRONTEND_EXIT;
    }
#endif
#if CF_FRONTEND_VALA
    return vala_cli_option(argc, argv, index);
#else
    (void)argc;
    (void)argv;
    (void)index;
    return CF_FRONTEND_UNHANDLED;
#endif
}

void cf_frontend_help_topics(void) {
#if CF_FRONTEND_CHAPEL
    fprintf(stderr, "  -M DIR                 Search DIR for Chapel configuration modules\n");
    fprintf(stderr, "  -sNAME=VALUE           Override a Chapel config param or config type\n");
#endif
#if CF_FRONTEND_HOLYC
    fprintf(stderr, "  -std=holyc|holyc-lang  HolyC core or extended syntax (default: holyc-lang)\n");
#endif
#if CF_FRONTEND_QASM
    fprintf(stderr, "  --qasm-shots=N         Run the OpenQASM circuit N times and print a histogram\n");
    fprintf(stderr, "  --qasm-seed=N          Seed the OpenQASM measurement PRNG\n");
    fprintf(stderr, "  --qasm-backend=B       state (default, <=24q), stab (Clifford, <=1024q), dm (<=10q) or auto\n");
    fprintf(stderr, "  --qasm-noise=P         Apply a noise channel after each gate, probability 0..1\n");
    fprintf(stderr, "  --qasm-noise-model=M   depolarizing (default), bitflip or phaseflip\n");
#endif
#if CF_FRONTEND_VALA
    vala_cli_help_topic();
#endif
#if CF_FRONTEND_V
    fprintf(stderr, "  --help-v               Show V frontend and library options\n");
#endif
#if CF_LEGACY_MICRO
    fprintf(stderr, "  --dynamo-run=<name>    Compile only matching DYNAMO runs\n");
    fprintf(stderr, "  --dynamo-graph=<pre>   Write a dependency graph SVG per DYNAMO run\n");
    fprintf(stderr, "  --dynamo-sector=<name> Restrict the graph to one NOTE sector\n");
#endif
}

bool cf_frontend_enabled(CfLanguage language) {
    switch (language) {
    case CF_LANG_AUTO: case CF_LANG_ASM: return true;
    case CF_LANG_OBJC: return true;
    case CF_LANG_C: return CF_FRONTEND_C;
    case CF_LANG_CHAPEL: return CF_FRONTEND_CHAPEL;
    case CF_LANG_FAB: return CF_FRONTEND_FAB;
    case CF_LANG_VALA: return CF_FRONTEND_VALA;
    case CF_LANG_V: return CF_FRONTEND_V;
    case CF_LANG_RUBY: return CF_FRONTEND_RUBY;
    case CF_LANG_LUA: return CF_FRONTEND_LUA;
    case CF_LANG_TS: return CF_FRONTEND_TS;
    case CF_LANG_TYPED_FORTH: return CF_FRONTEND_TYPED_FORTH;
    case CF_LANG_LISP: return CF_FRONTEND_LISP;
    case CF_LANG_HOLYC: return CF_FRONTEND_HOLYC;
    case CF_LANG_QASM: return CF_FRONTEND_QASM;
    case CF_LANG_SWIFT: return CF_FRONTEND_SWIFT;
    case CF_LANG_CFPERL: return CF_FRONTEND_CFPERL;
    case CF_LANG_RUST: return CF_FRONTEND_RUST;
    case CF_LANG_PYTHON: return CF_FRONTEND_PYTHON || CF_LEGACY_MICRO;
    case CF_LANG_ADA: return CF_FRONTEND_ADA || CF_LEGACY_MICRO;
    case CF_LANG_CPP: return CF_FRONTEND_CPP || CF_LEGACY_MICRO;
    default: return CF_LEGACY_MICRO && (unsigned)language < LANGUAGE_COUNT;
    }
}

bool cf_frontend_supports_stage(CfLanguage language, CfStage stage) {
    if (!cf_frontend_enabled(language)) return false;
    if (stage == CF_STAGE_EMIT) return true;
    switch (language) {
#if CF_FRONTEND_RUST
    case CF_LANG_RUST:
        return true;
#endif
#if CF_FRONTEND_CPP
    case CF_LANG_CPP:
        return stage == CF_STAGE_PARSE || stage == CF_STAGE_CHECK ||
               stage == CF_STAGE_LOWER || stage == CF_STAGE_CODEGEN;
#endif
#if CF_FRONTEND_C
    case CF_LANG_C:
        return stage == CF_STAGE_CHECK || stage == CF_STAGE_LOWER ||
               stage == CF_STAGE_CODEGEN;
#endif
    default:
        return false;
    }
}

/* A link input must have a known suffix. Falling back to C here would
 * silently compile unknown or misspelled source types as C. */
CfLanguage cf_link_source_language(const char *path) {
    CfLanguage lang = cf_frontend_extension(path);
    if (lang == CF_LANG_AUTO)
        cf_die(0, "unknown link source extension ('%s')", path);
    return lang;
}

CfLanguage cf_frontend_extension(const char *path) {
    const char *suffix = path ? strrchr(path, '.') : NULL;
    if (suffix) {
        /* Preserve the case-sensitive C++ aliases before matching .c. */
        if (!strcmp(suffix, ".C") || !strcmp(suffix, ".c++") || !strcmp(suffix, ".cp"))
            return CF_LANG_CPP;
        for (size_t i = 1; i < LANGUAGE_COUNT; i++) {
            for (size_t j = 0; languages[i].extensions[j]; j++) {
                const char *ext = languages[i].extensions[j];
                /* Registered extensions are lowercase ASCII. Avoid calling
                 * into locale-aware matching for every unrelated language. */
                if (suffix[1] >= 'a' && suffix[1] <= 'z' && suffix[1] != ext[1]) continue;
                if (strcmp(suffix, ext) && strcasecmp(suffix, ext)) continue;
                if (i == CF_LANG_LUA && !CF_FRONTEND_LUA && CF_LEGACY_MICRO)
                    return CF_LANG_MICROLUA;
                if (i == CF_LANG_TS && !CF_FRONTEND_TS && CF_LEGACY_MICRO)
                    return CF_LANG_JS;
                return (CfLanguage)i;
            }
        }
    }
    return CF_LANG_AUTO;
}

CfLanguage cf_frontend_detect(const char *path) {
    CfLanguage language = cf_frontend_extension(path);
    if (language != CF_LANG_AUTO) return language;
#if CF_FRONTEND_V
    if (v_is_source_directory(path)) return CF_LANG_V;
#endif
    if (CF_FRONTEND_C) return CF_LANG_C;
    if (CF_FRONTEND_VALA) return CF_LANG_VALA;
    if (!CF_FRONTEND_TS && CF_FRONTEND_V) return CF_LANG_V;
    if (!CF_FRONTEND_TS && CF_FRONTEND_HOLYC) return CF_LANG_HOLYC;
    if (!CF_FRONTEND_TS && CF_FRONTEND_LUA) return CF_LANG_LUA;
    if (!CF_FRONTEND_TS && CF_FRONTEND_RUBY) return CF_LANG_RUBY;
    return CF_LANG_TS;
}

CfLanguage cf_frontend_parse(const char *name) {
    for (size_t i = 1; i < LANGUAGE_COUNT; i++) {
        if (!strcmp(name, languages[i].name)) return (CfLanguage)i;
        for (size_t j = 0; languages[i].aliases[j]; j++)
            if (!strcmp(name, languages[i].aliases[j])) return (CfLanguage)i;
    }
    return CF_LANG_AUTO;
}

const char *cf_frontend_name(CfLanguage language) {
    return language > CF_LANG_AUTO && (unsigned)language < LANGUAGE_COUNT ?
        languages[language].name : "auto";
}

void cf_frontend_compile(CfLanguage language, const char *source, const char *path) {
    (void)path;
    if (language == CF_LANG_AUTO) language = cf_frontend_detect(NULL);
#if CF_FRONTEND_VALA
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) && language != CF_LANG_VALA)
        cf_die(0, "--checked-views is only supported by the Vala frontend");
#endif
    if (g_cf.cli_flags & CLI_CHECKED) {
        if (!CF_FRONTEND_CHECKED_C) cf_die(0, "checked C was disabled at build time");
        if (language != CF_LANG_C) cf_die(0, "--checked is only supported by the C frontend");
    }
    if ((g_cf.cli_flags & CLI_OVERFLOW) &&
        ((language != CF_LANG_C && language != CF_LANG_CHAPEL && language != CF_LANG_TYPED_FORTH) ||
         (g_cf.cli_flags & CLI_CHECKED)))
        cf_die(0, "--overflow-checks requires the ordinary C frontend, Chapel or TForth and cannot be combined with --checked");
    if (!cf_frontend_enabled(language))
        cf_die(0, "frontend '%s' was disabled at build time", cf_frontend_name(language));
    {
        CfStage stop_stage;
        if (cf_driver_effective_stop_stage(&stop_stage) &&
            !cf_frontend_supports_stage(language, stop_stage))
            cf_die(0, "frontend '%s' does not support stopping after stage '%s'",
                   cf_frontend_name(language),
                   cf_driver_stage_name(stop_stage));
    }
    if ((language == CF_LANG_C || language == CF_LANG_CPP) && path &&
        cf_driver_filter_active() &&
        cf_driver_unit_filter_rejects(path, path))
        return;
    if (CF_DEBUG) CF_DEBUG->generated = language != CF_LANG_C;
    switch (language) {
#if CF_FRONTEND_HOLYC
    case CF_LANG_HOLYC: holyc_compile_pipeline(source, path); return;
#endif
    case CF_LANG_OBJC: cf_die(0, "Objective-C requires a hosted file build"); return;
    case CF_LANG_ASM: cf_assemble(source, path); return;
#if CF_FRONTEND_C
    case CF_LANG_C:
#ifndef CF_EMBED
        /* The check/lower-only stages run the C analysis pipeline, which the
         * embedded runtime does not carry. */
        if (cf_driver_should_stop(CF_STAGE_CHECK) ||
            cf_driver_should_stop(CF_STAGE_LOWER)) {
            cf_micro_diag_set_source("c", path, source);
            cf_diag_set_context(cf_driver_should_stop(CF_STAGE_LOWER)
                                    ? "lower" : "check",
                                path, NULL);
            cf_driver_trace_event(cf_driver_should_stop(CF_STAGE_LOWER)
                                      ? "lower-start" : "check-start",
                                  path, path, NULL);
            int rc = cf_analyze_c(source);
            cf_driver_trace_event(cf_driver_should_stop(CF_STAGE_LOWER)
                                      ? "lower-done" : "check-done",
                                  path, path, NULL);
            cf_driver_probe_event(cf_driver_should_stop(CF_STAGE_LOWER)
                                      ? "lower" : "check",
                                  path, path, NULL);
            cf_diag_clear_context();
            cf_micro_diag_clear_source();
            if (rc != 0) cf_die(0, "C frontend analysis failed");
            return;
        }
#endif
        cf_compile_pipeline(source);
        return;
#endif
#if CF_FRONTEND_CHAPEL
    case CF_LANG_CHAPEL: chapel_compile_pipeline(source, path, &chapel_options); return;
#endif
#if CF_FRONTEND_FAB
    case CF_LANG_FAB: fab_compile_pipeline(source); return;
#endif
#if CF_FRONTEND_VALA
    case CF_LANG_VALA: vala_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_V
    case CF_LANG_V: {
        /* A mixed-language link can compile several inputs in one process. */
        bool saved = g_cf.no_opt;
        g_cf.no_opt = saved || g_cf.cli_no_opt;
        v_compile_pipeline(source, path);
        g_cf.no_opt = saved;
        return;
    }
#endif
#if CF_FRONTEND_RUBY
    case CF_LANG_RUBY: ruby_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_LUA
    case CF_LANG_LUA: lua_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_TS
    case CF_LANG_TS: ts_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_TYPED_FORTH
    case CF_LANG_TYPED_FORTH: typed_forth_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_LISP
    case CF_LANG_LISP: lisp_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_SWIFT
    case CF_LANG_SWIFT: swift_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_CFPERL
    case CF_LANG_CFPERL: cfperl_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_RUST
    case CF_LANG_RUST: rust_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_PYTHON
    case CF_LANG_PYTHON:
    case CF_LANG_MICROPYTHON:
        python_compile_pipeline(source, path);
        return;
#elif CF_LEGACY_MICRO
    case CF_LANG_MICROPYTHON:
        micro_compile(CF_LANG_PYTHON, source, path);
        return;
#endif
#if CF_FRONTEND_QASM
    case CF_LANG_QASM: qasm_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_ADA
    case CF_LANG_ADA: ada_compile_pipeline(source); return;
#endif
#if CF_FRONTEND_CPP
    case CF_LANG_CPP: cpp_compile_pipeline(source, path); return;
#endif
    default:
#if CF_LEGACY_MICRO
        micro_compile(language, source, path);
#else
        cf_die(0, "no frontend for '%s'", cf_frontend_name(language));
#endif
        return;
    }
}
