#include "internal.h"
#include "diag.h"
#include "driver.h"
#include "cfabric_ir.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/wait.h>
#endif

/* First-class Rust frontend entry point (CF_FRONTEND_RUST).
 * Lowers the typed, borrow-checked, folded AST directly to netlist IR
 * via rs_lower_module().
 */
void rust_set_crate_graph_path(const char *path) {
    rs_set_crate_graph_path(path);
}

void rust_set_cfg(const char *const *specs, size_t count) {
    rs_set_cfg_specs(specs, count);
}

void rust_set_test_mode(int enabled) {
    rs_set_test_mode(enabled);
}

void rust_set_part(int index, int count) {
    rs_set_part(index, count);
}

static const char *s_rust_batch_outs[64];
static int s_rust_batch_count;
static int s_rust_batch_rc;
#define RS_CRATE_BATCH_MAX 256
static const char *s_rust_crate_batch_names[RS_CRATE_BATCH_MAX];
static const char *s_rust_crate_batch_outs[RS_CRATE_BATCH_MAX];
static int s_rust_crate_batch_count;
static int s_rust_crate_batch_jobs;
static int (*s_rust_write_object)(const char *);

void rust_set_batch_outputs(const char *const *parts, int part_count,
                            const char *const *crates, const char *const *paths,
                            int count, int jobs, int (*write_object)(const char *)) {
    if (part_count < 0) part_count = 0;
    if (part_count > 64) part_count = 64;
    s_rust_write_object = write_object;
    s_rust_batch_count = part_count;
    for (int i = 0; i < part_count; i++) s_rust_batch_outs[i] = parts[i];
    if (count < 0) count = 0;
    if (count > RS_CRATE_BATCH_MAX) count = RS_CRATE_BATCH_MAX;
    s_rust_crate_batch_count = count;
    s_rust_crate_batch_jobs = jobs;
    for (int i = 0; i < count; i++) {
        s_rust_crate_batch_names[i] = crates[i];
        s_rust_crate_batch_outs[i] = paths[i];
    }
    s_rust_batch_rc = 0;
}
int rust_batch_requested(void) {
    return s_rust_batch_count > 1 || s_rust_crate_batch_count > 0;
}
int rust_batch_result(void) { return s_rust_batch_rc; }

static char **s_env_dep_names;
static size_t s_env_dep_count;
static size_t s_env_dep_cap;

void rs_env_dep_reset(void) {
    for (size_t i = 0; i < s_env_dep_count; i++) free(s_env_dep_names[i]);
    free(s_env_dep_names);
    s_env_dep_names = NULL;
    s_env_dep_count = 0;
    s_env_dep_cap = 0;
}

void rs_env_dep_record(const char *name) {
    const char *depfile = getenv("CF_RUST_ENV_DEPFILE");
    if (!depfile || !*depfile || !name || !*name) return;
    for (size_t i = 0; i < s_env_dep_count; i++)
        if (!strcmp(s_env_dep_names[i], name)) return;
    if (s_env_dep_count == s_env_dep_cap) {
        size_t cap = s_env_dep_cap ? s_env_dep_cap * 2 : 8;
        char **grown = (char **)realloc(s_env_dep_names, cap * sizeof(*grown));
        if (!grown) return;
        s_env_dep_names = grown;
        s_env_dep_cap = cap;
    }
    size_t len = strlen(name);
    char *copy = (char *)malloc(len + 1);
    if (!copy) return;
    memcpy(copy, name, len + 1);
    s_env_dep_names[s_env_dep_count++] = copy;
}

void rs_env_dep_write(void) {
    const char *depfile = getenv("CF_RUST_ENV_DEPFILE");
    if (!depfile || !*depfile || !s_env_dep_count) return;
    FILE *f = fopen(depfile, "a");
    if (!f) return;
    for (size_t i = 0; i < s_env_dep_count; i++)
        fprintf(f, "%s\n", s_env_dep_names[i]);
    fclose(f);
}

static void rust_check_cleanup(RsModule *mod) {
    rs_module_free(mod);
    cf_micro_diag_clear_source();
    cf_diag_clear_context();
}

static void rust_timing_line(const char *phase, int64_t t0, const char *path) {
    if (!cf_driver_timing()) return;
    int64_t now = cf_now_ns();
    double ms = (double)(now - t0) / 1000000.0;
    fprintf(stderr, "cfabric: timing phase=%s ms=%.1f path=%s\n",
            phase ? phase : "?", ms, path ? path : "");
    fflush(stderr);
}

static void rust_virtual_provenance_probes(void);
static int rust_compile_batch(RsModule *mod, const char *path,
                              int64_t start, int64_t checked) {
#ifndef _WIN32
    int count = s_rust_batch_count;
    if (count <= 1) return 0;
    /* Metadata is independent of partitioning; write it for every object
     * once from the parent's checked module. */
    for (int i = 0; i < count; i++) {
        size_t n = strlen(s_rust_batch_outs[i]) + 12;
        char *mp = (char *)malloc(n);
        if (!mp) return 1;
        snprintf(mp, n, "%s.cfrmeta", s_rust_batch_outs[i]);
        rs_emit_crate_metadata(mod, mp);
        free(mp);
    }
    fflush(NULL);
    pid_t pids[64];
    for (int i = 0; i < count; i++) pids[i] = -1;
    int fail = 0;
    for (int i = 0; i < count; i++) {
        pid_t pid = fork();
        if (pid < 0) { fail = 1; break; }
        if (pid == 0) {
            rs_set_part(i, count);
            cf_diag_set_context("lower", path, NULL);
            rust_virtual_provenance_probes();
            cf_reset_ir();
            cf_native_batches_reset();
            g_cf.str_used = 0;
            g_cf.diagnostic_file = path;
            rs_lower_module(mod, path);
            cf_diag_set_context("codegen", path, NULL);
            cf_native_batches_emit(start, checked);
            int rc = s_rust_write_object(s_rust_batch_outs[i]);
            cf_diag_clear_context();
            fflush(NULL);
            _exit(rc == 0 ? 0 : 1);
        }
        pids[i] = pid;
    }
    for (int i = 0; i < count; i++) {
        if (pids[i] <= 0) continue;
        int st = 0;
        while (waitpid(pids[i], &st, 0) < 0) {
            if (errno == EINTR) continue;
            fail = 1;
            break;
        }
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail = 1;
    }
    return fail ? 1 : 0;
#else
    (void)mod; (void)path; (void)start; (void)checked;
    return 1;
#endif
}

static int rust_compile_crate_batch(RsModule *mod, const char *path,
                                    int64_t start) {
#ifndef _WIN32
    int count = s_rust_crate_batch_count;
    if (count <= 0) return 0;
    int max_jobs = s_rust_crate_batch_jobs;
    if (max_jobs <= 0) {
        const char *env = getenv("CFPKG_JOBS");
        if (env && *env) max_jobs = atoi(env);
    }
    if (max_jobs <= 0) {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        max_jobs = cpus > 0 ? (int)cpus : 4;
    }
    if (max_jobs > count) max_jobs = count;
    if (max_jobs < 1) max_jobs = 1;
    fflush(NULL);
    pid_t pids[RS_CRATE_BATCH_MAX];
    for (int i = 0; i < count; i++) pids[i] = -1;
    int running = 0;
    int fail = 0;
    /* Dispatch in reverse order so higher-layer / larger crates start first. */
    for (int step = 0; step < count; step++) {
        int i = count - 1 - step;
        while (running >= max_jobs) {
            int st = 0;
            pid_t done = waitpid(-1, &st, 0);
            if (done < 0) {
                if (errno == EINTR) continue;
                fail = 1;
                break;
            }
            running--;
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail = 1;
        }
        pid_t pid = fork();
        if (pid < 0) { fail = 1; break; }
        if (pid == 0) {
            const char *cname = s_rust_crate_batch_names[i];
            const char *outp = s_rust_crate_batch_outs[i];
            if (rs_set_lower_crate_by_name(cname) < 0) {
                fprintf(stderr, "cfabric: error: unknown crate '%s' for --rust-crate-out\n",
                        cname ? cname : "");
                _exit(1);
            }
            rs_set_crate_batch_export(true);
            rs_set_skip_consumer_check(true);
            cf_diag_set_phase("resolve");
            rs_mono_module(mod);
            cf_diag_set_context("check", path, NULL);
            rs_check_module(mod);
            rs_promote_consumed_helpers(mod);
            rs_check_promoted_helpers(mod);
            if (!cf_recovery_budget_exhausted()) {
                rs_borrow_check_module(mod);
                rs_fold_module(mod);
            }
            if (cf_diag_error_count() > 0) {
                fflush(NULL);
                _exit(1);
            }
            int64_t checked = cf_now_ns();
            size_t mlen = strlen(outp) + 12;
            char *mp = (char *)malloc(mlen);
            if (!mp) _exit(1);
            snprintf(mp, mlen, "%s.cfrmeta", outp);
            rs_emit_crate_metadata(mod, mp);
            free(mp);
            cf_diag_set_context("lower", path, NULL);
            rust_virtual_provenance_probes();
            cf_reset_ir();
            cf_native_batches_reset();
            g_cf.str_used = 0;
            g_cf.diagnostic_file = path;
            rs_lower_module(mod, path);
            cf_diag_set_context("codegen", path, NULL);
            cf_native_batches_emit(start, checked);
            int rc = s_rust_write_object(outp);
            cf_diag_clear_context();
            fflush(NULL);
            _exit(rc == 0 ? 0 : 1);
        }
        pids[i] = pid;
        running++;
    }
    while (running > 0) {
        int st = 0;
        pid_t done = waitpid(-1, &st, 0);
        if (done < 0) {
            if (errno == EINTR) continue;
            fail = 1;
            break;
        }
        running--;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail = 1;
    }
    return fail ? 1 : 0;
#else
    (void)mod; (void)path; (void)start;
    return 1;
#endif
}

static void rust_virtual_provenance_probes(void) {
    if (!cf_driver_virtual_check()) return;
    cf_diag_provenance_reset();
    for (size_t i = 0; i < cf_driver_probe_count(); i++)
        cf_diag_provenance_push("probe", cf_driver_probe_at(i));
}

void rust_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    if (cf_driver_virtual_check() && cf_driver_filter_active())
        cf_die(0, "--filter-* options cannot be combined with --virtual-check; "
                  "select roots with --probe instead");
    if (cf_driver_virtual_check() && cf_driver_probe_count() == 0)
        cf_die(0, "--virtual-check requires at least one --probe <spec>");
    if (cf_driver_virtual_check() && cf_driver_has_stop_after()) {
        CfStage vs;
        if (cf_driver_effective_stop_stage(&vs) && vs < CF_STAGE_CHECK)
            cf_die(0, "--virtual-check cannot stop before check; "
                      "remove --stop-after=%s",
                   cf_driver_stage_name(vs));
    }
    if (cf_driver_filter_active()) {
        CfStage stop_stage;
        if (!cf_driver_effective_stop_stage(&stop_stage) ||
            stop_stage != CF_STAGE_CHECK)
            cf_die(0, "--filter-* options only restrict semantic checking; "
                      "use --check-only or --stop-after=check");
    }
    if (rust_batch_requested() && !s_rust_write_object)
        cf_die(0, "Rust batch output requires an object writer");
    rs_env_dep_reset();
    cf_diag_source_maps_reset();
    cf_micro_diag_set_source("rust", path, source);
    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    cf_diag_set_context("parse", path, NULL);
    const char *tr9 = getenv("CF_RUST_TRACE");
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-start %s\n", path); fflush(stderr); }
    rs_parse_program(source, path, &mod);
    cf_micro_diag_set_source("rust", path, source);
    rs_env_dep_write();
    const char *dump_ast = getenv("CF_RUST_DUMP_AST");
    if (dump_ast && *dump_ast) {
        rs_ast_dump(&mod, stdout);
        fflush(stdout);
    }
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-done\n"); fflush(stderr); }
    cf_driver_trace_event("parse", path, path, NULL);
    cf_driver_probe_event("parse", path, path, NULL);
    int64_t phase_t0 = cf_now_ns();
    rust_timing_line("parse", start, path);
    if (cf_driver_should_stop(CF_STAGE_PARSE)) {
        rust_check_cleanup(&mod);
        return;
    }
    if (s_rust_crate_batch_count > 0) {
        s_rust_batch_rc = rust_compile_crate_batch(&mod, path, start);
        rust_check_cleanup(&mod);
        return;
    }
    cf_diag_set_phase("resolve");
    rs_mono_module(&mod);
    if (tr9 && *tr9) { fprintf(stderr, "TRACE mono-done\n"); fflush(stderr); }
    rust_timing_line("resolve", phase_t0, path);
    phase_t0 = cf_now_ns();
    if (cf_driver_should_stop(CF_STAGE_RESOLVE)) {
        rust_check_cleanup(&mod);
        return;
    }
    cf_diag_set_context("check", path, NULL);
    bool virtual_check = cf_driver_virtual_check();
    rust_virtual_provenance_probes();
    bool stop_check = cf_driver_should_stop(CF_STAGE_CHECK) && !virtual_check;
    if (rs_check_cache_active() && !mod.test_mode && stop_check) {
        /* cfpkg check mode: run per-crate frontend analysis so completed
         * dependency crates can be cached as trusted. No machine-code lowering
         * is needed for a check-only invocation. */
        rs_check_module_begin(&mod);
        int crate_count = rs_module_crate_count();
        for (int ci = 0; ci < crate_count; ci++) {
            if (cf_recovery_budget_exhausted()) break;
            int crate = rs_module_crate_order(ci);
            if (crate < 0 || rs_crate_trusted(crate)) continue;
            size_t cnlen = 0;
            const char *cn = rs_module_crate_name(crate, &cnlen);
            char cname[128];
            if (cn) snprintf(cname, sizeof(cname), "%.*s",
                             (int)(cnlen < 127 ? cnlen : 127), cn);
            else cname[0] = '\0';
            cf_driver_trace_event("check-start", cname[0] ? cname : path, path, NULL);
            rs_check_crate(&mod, crate);
            cf_driver_trace_event("check-done", cname[0] ? cname : path, path, NULL);
            if (!cf_recovery_budget_exhausted()) {
                cf_driver_trace_event("borrow-start", cname[0] ? cname : path, path, NULL);
                rs_borrow_check_crate(&mod, crate);
                cf_driver_trace_event("borrow-done", cname[0] ? cname : path, path, NULL);
                cf_driver_trace_event("fold-start", cname[0] ? cname : path, path, NULL);
                rs_fold_crate(&mod, crate);
                cf_driver_trace_event("fold-done", cname[0] ? cname : path, path, NULL);
            }
            cf_driver_probe_event("check", cname[0] ? cname : path, path, NULL);
            if (!cf_driver_filter_active())
                rs_report_crate_done(crate);
        }
        if (cf_diag_error_count() > 0) {
            rust_check_cleanup(&mod);
            exit(1);
        }
        rust_timing_line("check", phase_t0, path);
        if (stop_check) {
            rust_check_cleanup(&mod);
            return;
        }
        int64_t checked = cf_now_ns();
        cf_reset_ir();
        g_cf.str_used = 0;
        g_cf.diagnostic_file = path;
        rs_module_free(&mod);
        cf_micro_diag_clear_source();
        cf_diag_clear_context();
        cf_diag_set_context("codegen", path, NULL);
        cf_codegen(start, checked, cf_now_ns());
        return;
    }
    char root_unit[128];
    root_unit[0] = '\0';
    {
        int rci = rs_module_crate_index(0);
        if (rci >= 0) {
            size_t rcl = 0;
            const char *rcn = rs_module_crate_name(rci, &rcl);
            if (rcn) snprintf(root_unit, sizeof(root_unit), "%.*s",
                              (int)(rcl < 127 ? rcl : 127), rcn);
        }
    }
    const char *trace_unit = root_unit[0] ? root_unit : path;
    cf_driver_trace_event("check-start", trace_unit, path, NULL);
    rs_check_module(&mod);
    rs_promote_consumed_helpers(&mod);
    rs_check_promoted_helpers(&mod);
    if (virtual_check) {
        for (int vs_it = 0; vs_it < 4; vs_it++) {
            int sym_found = rs_virtual_resolve_deferred_probes(&mod, false);
            rs_check_virtual_unchecked(&mod);
            if (!sym_found) break;
        }
        rs_virtual_resolve_deferred_probes(&mod, true);
        rs_check_virtual_unchecked(&mod);
    }
    cf_driver_trace_event("check-done", trace_unit, path, NULL);
    cf_driver_probe_event("check", trace_unit, path, NULL);
    rust_timing_line("check", phase_t0, path);
    int64_t borrow_t0 = cf_now_ns();
    if (!cf_recovery_budget_exhausted()) {
        cf_driver_trace_event("borrow-start", trace_unit, path, NULL);
        rs_borrow_check_module(&mod);
        cf_driver_trace_event("borrow-done", trace_unit, path, NULL);
        cf_driver_trace_event("fold-start", trace_unit, path, NULL);
        rs_fold_module(&mod);
        cf_driver_trace_event("fold-done", trace_unit, path, NULL);
    }
    rust_timing_line("borrow+fold", borrow_t0, path);
    if (cf_diag_error_count() > 0) {
        rust_check_cleanup(&mod);
        exit(1);
    }
    if (stop_check) {
        rust_check_cleanup(&mod);
        return;
    }
    int64_t checked = cf_now_ns();
    if (rust_batch_requested()) {
        s_rust_batch_rc = rust_compile_batch(&mod, path, start, checked);
        rust_check_cleanup(&mod);
        return;
    }

    cf_diag_set_context("lower", path, NULL);
    rust_virtual_provenance_probes();
    cf_reset_ir();
    cf_native_batches_reset();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    const char *meta_out = getenv("CF_RUST_META_OUT");
    if (meta_out && *meta_out) rs_emit_crate_metadata(&mod, meta_out);
    cf_driver_trace_event("lower-start", path, path, NULL);
    int64_t lower_t0 = cf_now_ns();
    rs_lower_module(&mod, path);
    rust_timing_line("lower", lower_t0, path);
    cf_driver_trace_event("lower-done", path, path, NULL);
    rs_module_free(&mod);
    cf_micro_diag_clear_source();
    if (virtual_check || cf_driver_should_stop(CF_STAGE_LOWER)) {
        if (virtual_check) {
            fprintf(stderr, "cfabric: virtual-check passed (%zu probe%s)\n",
                    cf_driver_probe_count(),
                    cf_driver_probe_count() == 1 ? "" : "s");
            fflush(stderr);
        }
        cf_diag_clear_context();
        return;
    }
    cf_diag_set_context("codegen", path, NULL);
    cf_native_batches_emit(start, checked);
    cf_diag_clear_context();
}
