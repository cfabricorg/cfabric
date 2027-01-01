/* The Lisp frontend shares its reader and bytecode compiler with the CORE
 * runtime. Most programs lower directly to IR. For captures and the forced
 * VM path, emit C that loads the words and calls the LOWERED evaluator. */
#include "frontend/frontend.h"
#include "policy.h"
#include "cfabric_ir.h"
#include "frontend/diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void lisp_die(int line, const char *fmt, ...) __attribute__((noreturn));
void lisp_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, 0, fmt, ap);
    va_end(ap);
}

static int source_line_at(const char *source, unsigned offset);
#define LISP_DEBUG_FORM(pc, form) \
    do { if (CF_DEBUG) cf_debug_mark(pc, 1, source_line_at(source, lisp_form_start[form])); } while (0)
#define LISP_COMPILE_ONLY
#define cfrt_lisp_init    cf_lisp_host_init
#define cfrt_lisp_compile cf_lisp_host_compile
#include "../../runtime/lisp/lisp_core.c"
#undef cfrt_lisp_compile
#undef cfrt_lisp_init
#undef LISP_COMPILE_ONLY

static void text_printf(char **cursor, char *end, const char *format, ...) {
    va_list ap;
    size_t space = (size_t)(end - *cursor);
    va_start(ap, format);
    int length = vsnprintf(*cursor, space, format, ap);
    va_end(ap);
    if (length < 0 || (size_t)length >= space) lisp_die(0, "cannot format the generated program");
    *cursor += length;
}

static int source_line_at(const char *source, unsigned offset) {
    int line = 1;
    unsigned i;
    for (i = 0; i < offset && source[i]; i++)
        if (source[i] == '\n') line++;
    return line;
}

/* One line of the form that failed, so the diagnostic is readable even when the
 * failing form is a nested definition. Runs of whitespace become one space and
 * the text stops at 64 characters; the form is named, not quoted in full. */
static void form_snippet(const char *source, unsigned start, unsigned end,
                         char *out, size_t capacity) {
    size_t used = 0;
    unsigned i;
    int spaced = 0, truncated = 0;
    for (i = start; i < end; i++) {
        char c = source[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (used && !spaced && used + 1 < capacity) {
                out[used++] = ' ';
                spaced = 1;
            }
            continue;
        }
        if (used + 1 >= capacity) {
            truncated = 1;
            break;
        }
        out[used++] = c;
        spaced = 0;
    }
    while (used && out[used - 1] == ' ') used--;
    if (truncated && used + 4 < capacity) {
        memcpy(out + used, "...", 3);
        used += 3;
    }
    out[used] = '\0';
}

/* The source into bytecode, at compile time. `heap` is the same caller-owned
 * cell heap the CORE capability says a program must declare; the frontend
 * sizes it from the source, which is something only a host can do. */
static unsigned compile_source(const char *source, unsigned **code_out,
                               int *capture_out) {
    size_t length = strlen(source);
    /* Each source byte can start at most one list cell and one name cell.
     * Reserve extra instruction space for dispatch arms, bounded by the
     * call-site limit. Both arrays are filled before they are read. */
    if (length > (LISP_PAYLOAD_MASK - 512u) / 4u)
        lisp_die(0, "source too large for Lisp bytecode");
    unsigned cells = 2u * (unsigned)length;
    unsigned capacity = 4u * (unsigned)length + 512u;
    unsigned *heap = malloc((3u + 2u * cells) * sizeof(*heap));
    unsigned *code = malloc(capacity * sizeof(*code));
    unsigned count;
    if (!heap || !code) lisp_die(0, "cannot allocate the compiler's heap");
    cf_lisp_host_init(heap, cells);
    count = cf_lisp_host_compile(heap, (void *)source, code, capacity);
    free(heap);
    if (!count) {
        free(code);
        int line = lisp_failed_form ? source_line_at(source, lisp_failed_start) : 1;
        char snippet[80];
        snippet[0] = '\0';
        if (lisp_failed_form && lisp_failed_start < lisp_failed_end)
            form_snippet(source, lisp_failed_start, lisp_failed_end,
                         snippet, sizeof snippet);
        if (snippet[0])
            lisp_die(line, "form '%s' %s", snippet, lisp_failed_why);
        if (lisp_failed_form)
            lisp_die(line, "form %u %s", lisp_failed_form, lisp_failed_why);
        /* AUDIT[ORANGE] LISP-11 (verified): empty source reports misleading bytecode-subset error */
        lisp_die(0, "the program is outside the bytecode subset");
    }
    if (cf_safe_getenv("CF_LISP_DUMP")) {
        for (unsigned pc = 0; pc < count; pc++)
            fprintf(stderr, "%3u: op %2u payload %u (0x%08X)\n", pc,
                    code[pc] >> LISP_OP_SHIFT, code[pc] & LISP_PAYLOAD_MASK, code[pc]);
    }
    *code_out = code;
    *capture_out = (int)lisp_last_capture;
    return count;
}

/* The JIT and object writers can load the words as data. RTL requires
 * explicit stores to initialize memory. Keep stores for source stepping too. */
static void emit_program(const unsigned *code, unsigned count, int capture) {
    const char *vm = capture ? "cfrt_lisp_vm_capture" : "cfrt_lisp_vm";
    bool init = !CF_DEBUG && (cf_jit_preinit_scalars() || (g_cf.cli_flags & CLI_HOSTED_OBJ));
    /* One assignment plus one debug pragma, with up to ten digits per index. */
    size_t capacity = 512u + (size_t)count * (init ? 16u : 96u);
    char *text = malloc(capacity);
    if (!text) lisp_die(0, "cannot allocate the generated program");
    char *cursor = text, *end = text + capacity;
    text_printf(&cursor, end, "#include <stdio.h>\n"
                "extern unsigned %s(unsigned *, unsigned);\n"
                "static unsigned cf_lisp_code[%u]", vm, count);
    if (init) {
        text_printf(&cursor, end, " = {\n");
        for (unsigned i = 0; i < count; i++)
            text_printf(&cursor, end, "0x%08Xu,\n", code[i]);
        text_printf(&cursor, end, "}");
    }
    text_printf(&cursor, end, ";\nint main(void) {\n");
    if (!init) {
        for (unsigned i = 0; i < count; i++) {
            if (CF_DEBUG) {
                cf_debug_at(i, 1);
                text_printf(&cursor, end, CF_DEBUG_MARK, 1u, CF_DEBUG->current.line);
            }
            text_printf(&cursor, end, "cf_lisp_code[%u] = 0x%08Xu;\n", i, code[i]);
        }
    }
    text_printf(&cursor, end, "int result = (int)%s(cf_lisp_code, %uu);\n"
                "printf(\"%%d\\n\", result);\nreturn %s;\n}\n", vm, count,
                (g_cf.cli_flags & CLI_VERILOG) ? "result" : "0");
    cf_compile_pipeline(text);
    free(text);
}

int lisp_ir_compile(const unsigned *code, unsigned count, int capture,
                    const char *path, int64_t start_ns);

void lisp_compile_pipeline(const char *source, const char *path) {
    int64_t start_ns = cf_now_ns();
    unsigned *code = NULL;
    unsigned count;
    int capture = 0;
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("lisp", path, source);
    count = compile_source(source, &code, &capture);
    if (!lisp_ir_compile(code, count, capture, path, start_ns))
        emit_program(code, count, capture);
    free(code);
}
