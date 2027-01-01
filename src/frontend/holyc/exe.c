/* Compile #exe at preprocessing time, before the outer unit owns any IR.
 * The temporary code occupies the next free slab range. Once it returns
 * the enclosing unit can immediately reuse that range. */
#include "holyc.h"
#include <time.h>

static const char exe_api[] =
#include "holyc_exe.inc"
;

typedef struct {
    Aholyc *cc;
    HcToken *stream;
    size_t used;
    char text[1024 * 1024];
} Stream;

/* Like the rest of the JIT, this state is serialized by the caller. Nested
 * preprocessing finishes before the corresponding entry point runs. */
static Stream stream;

static void stream_put(const char *s) {
    size_t len = s ? strlen(s) : 0;
    if (len + 2 > sizeof(stream.text) - stream.used)
        cf_die(0, "holyc: #exe output exceeds 1 MiB");
    if (len) memcpy(stream.text + stream.used, s, len);
    stream.used += len;
    stream.text[stream.used++] = '\n';
    stream.text[stream.used] = 0;
}

static HcToken *stream_get(void) { return stream.stream; }
static void stream_set(HcToken *t) { stream.stream = t; }
static int64_t change_dir(char *path) { return path && hc_lex_set_cwd(stream.cc, path); }
static int64_t now(void) { return time(NULL); }

void *hc_exe_callback(const char *name) {
    if (!strcmp(name, "__StreamPutS")) return (void *)(uintptr_t)stream_put;
    if (!strcmp(name, "ExeStream")) return (void *)(uintptr_t)stream_get;
    if (!strcmp(name, "ExeStreamSet")) return (void *)(uintptr_t)stream_set;
    if (!strcmp(name, "Cd")) return (void *)(uintptr_t)change_dir;
    if (!strcmp(name, "Now")) return (void *)(uintptr_t)now;
    return NULL;
}

static void execute(Aholyc *cc, HcProgram *program) {
    uint32_t flags = g_cf.cli_flags;
    int arch = g_cf.target_arch, os = g_cf.target_os, lib = g_cf.lib_mode;
    CfDebug *debug = g_cf.debug;
    uint8_t *unit = g_cf.jit_unit_data;
    jmp_buf saved;
    memcpy(saved, g_cf.err_jmpbuf, sizeof(saved));
    g_cf.jit_unit_data = NULL;
    g_cf.lib_mode = 1;
    g_cf.cli_flags = 0;
    g_cf.debug = NULL;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    volatile bool failed = false;
    if (setjmp(g_cf.err_jmpbuf)) failed = true;
    else {
        hc_lower(cc, program, true, cf_now_ns());
        uint32_t offset = g_cf.cores[g_cf.main_core_id].jit_offset;
        int (*entry)(int, char **) = (int (*)(int, char **))(void *)(g_cf.jit_buf + offset);
        char *argv[] = {"#exe", NULL};
        int status = entry(1, argv);
        if (status) cf_die(0, "compile-time block exited with status %d", status);
    }
    cf_discard_jit_unit_data();
    g_cf.jit_unit_data = unit;
    g_cf.jit_len = 0;
    g_cf.lib_mode = lib;
    g_cf.cli_flags = flags;
    g_cf.debug = debug;
    g_cf.target_arch = arch;
    g_cf.target_os = os;
    memcpy(g_cf.err_jmpbuf, saved, sizeof(saved));
    if (failed) {
        char msg[sizeof(g_cf.last_err)];
        memcpy(msg, g_cf.last_err, sizeof(msg));
        cf_die(0, "holyc: #exe: %s", msg);
    }
}

/* AUDIT[ORANGE] HOLYC-18 (source): fixed 1MiB #exe stream, hardcoded exe.hc HcToken offsets */
char *hc_exe_run(Aholyc *cc, HcToken *block, HcToken **rest) {
    if (cf_link_active() || cf_function_gc_discovering())
        hc_error_tok(cc, block, "#exe requires a single compilation unit");
    /* Keep aholyc's prefix rule. An unfinished enclosing function is not
     * visible. Existing declarations are usable without replaying startup. */
    HcTokens api = hc_lex_preprocess(cc, hc_tokenize(cc, exe_api, "<exe-api>").head);
    HcTokens body = hc_lex_preprocess(cc, block);
    char *label = hc_xasprintf(cc, "__hc_exe_begin_%d:", cc->exe_serial);
    HcToken *marker = hc_token_join(hc_tokenize(cc, label, "<exe-marker>"), body.head);
    HcToken *tail = cc->prelude.tail;
    HcToken *end = tail->next;
    HcToken *last = cc->exe_prefix_visible_tail;
    HcToken *after = last ? last->next : NULL;
    if (last) last->next = marker;
    tail->next = hc_token_join(api, last ? cc->exe_prefix : marker);
    size_t mark = cc->used;
    bool target_asm = cc->use_asm;
    cc->use_asm = true; /* Every supported JIT host has a native assembler. */
    HcProgram *program = hc_parse(cc, cc->prelude.head);
    cc->use_asm = target_asm;
    tail->next = end;
    if (last) last->next = after;
    HcNode *s = program->startup->body->as.body;
    while (s && s->tok != marker) s = s->next;
    if (!s) hc_error_tok(cc, block, "missing #exe startup marker");
    program->startup->body->as.body = s->next;
    stream.cc = cc;
    stream.stream = *rest;
    stream.used = 0;
    stream.text[0] = 0;
    char *cwd = cc->cwd;
    execute(cc, program);
    *rest = stream.stream;
    /* The AST and lowering scratch no longer escape. Cd may have saved a
     * directory in the same arena, so keep that allocation when it did. */
    if (cc->cwd == cwd) cc->used = mark;
    return stream.text;
}
