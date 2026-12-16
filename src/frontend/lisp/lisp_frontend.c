/* The Lisp frontend: read and compile at compile time, evaluate on the target.
 *
 * The reader and the bytecode compiler are the ordinary host C in
 * src/runtime/lisp/lisp_core.c -- the same file the catalog carries as a CORE
 * capability. Including it under renamed entry points makes those functions
 * part of the compiler: Lisp source is compiled to words while cfabric is
 * running, and the words are emitted as a C program whose only runtime
 * dependency is cfrt_lisp_vm.
 *
 * That choice is the whole point of the frontend. cfrt_lisp_vm is a LOWERED
 * capability, so the generated program is ordinary C: native JIT and Verilog
 * HLS both see the same text, and the program on the circuit is the program the
 * host ran. Nothing about the machine changes -- the frontend spends no LUTs.
 *
 * The renamed entry points keep the compiler's own copy from colliding with the
 * catalog's CORE unit, which is compiled separately into the program that needs
 * it. Nothing here is called by a program. */
#include "frontend/frontend.h"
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
#define cfrt_lisp_init    cf_lisp_host_init
#define cfrt_lisp_eval    cf_lisp_host_eval
#define cfrt_lisp_compile cf_lisp_host_compile
#define cfrt_lisp_print   cf_lisp_host_print
#define cfrt_lisp_to_int  cf_lisp_host_to_int
#include "../../runtime/lisp/lisp_core.c"
#undef cfrt_lisp_init
#undef cfrt_lisp_eval
#undef cfrt_lisp_compile
#undef cfrt_lisp_print
#undef cfrt_lisp_to_int

/* A growable text buffer for the generated C. printf is only ever used with a
 * constant format string, so the size can be asked for before it is written. */
typedef struct {
    char  *text;
    size_t length;
    size_t capacity;
} LispText;

static void text_reserve(LispText *t, size_t extra) {
    size_t needed = t->length + extra + 1, capacity = t->capacity;
    char *grown;
    if (needed <= capacity) return;
    if (!capacity) capacity = 256;
    while (capacity < needed) capacity *= 2;
    grown = realloc(t->text, capacity);
    if (!grown) lisp_die(0, "cannot allocate the generated program");
    t->text = grown;
    t->capacity = capacity;
}

static void text_append(LispText *t, const char *text, size_t length) {
    text_reserve(t, length);
    memcpy(t->text + t->length, text, length);
    t->length += length;
    t->text[t->length] = '\0';
}

static void text_puts(LispText *t, const char *text) {
    text_append(t, text, strlen(text));
}

static void text_printf(LispText *t, const char *format, ...) {
    va_list ap;
    int length;
    va_start(ap, format);
    length = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (length < 0) lisp_die(0, "cannot format the generated program");
    text_reserve(t, (size_t)length);
    va_start(ap, format);
    vsnprintf(t->text + t->length, t->capacity - t->length, format, ap);
    va_end(ap);
    t->length += (size_t)length;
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
    unsigned cells = (unsigned)(length * 3u) + 1024u;
    unsigned capacity = (unsigned)(length * 24u) + 512u;
    unsigned *heap = calloc(3u + 2u * (size_t)cells, sizeof(unsigned));
    unsigned *code = calloc(capacity, sizeof(unsigned));
    unsigned count;
    if (!heap || !code) lisp_die(0, "cannot allocate the compiler's heap");
    cf_lisp_host_init(heap, cells);
    count = cf_lisp_host_compile(heap, (void *)source, code, capacity);
    free(heap);
    if (!count) {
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
        lisp_die(0, "the program is outside the bytecode subset");
    }
    if (getenv("CF_LISP_DUMP")) {
        for (unsigned pc = 0; pc < count; pc++)
            fprintf(stderr, "%3u: op %2u payload %u (0x%08X)\n", pc,
                    code[pc] >> 27, code[pc] & 0x07FFFFFFu, code[pc]);
    }
    *code_out = code;
    *capture_out = (int)lisp_last_capture;
    return count;
}

/* The program the target runs: the words assigned one at a time, because a
 * static array initializer does not become an initialized memory in the
 * netlist -- the VM then reads zeros, whose answer looks plausible and is
 * wrong. The value is printed for a host and returned so the generated
 * testbench reports it as RESULT, which makes the two sides comparable.
 *
 * A program with a capturing lambda selects the tagged dialect and names the
 * capture capability; everything else names the base one and does not pay for
 * the environments. */
static void emit_program(const unsigned *code, unsigned count, int capture) {
    const char *vm = capture ? "cfrt_lisp_vm_capture" : "cfrt_lisp_vm";
    LispText text = {0};
    unsigned i;
    text_puts(&text,
        "/* Generated by cfabric from Lisp: the words are compiled here and the\n"
        " * evaluator is a LOWERED capability. One program, host and netlist\n"
        " * alike. */\n"
        "#include <stdio.h>\n");
    text_printf(&text, "extern unsigned %s(unsigned *code, unsigned count);\n", vm);
    text_printf(&text, "static unsigned cf_lisp_code[%u];\n", count);
    text_puts(&text, "int main(void) {\n    int result;\n");
    for (i = 0; i < count; i++) {
        if (CF_DEBUG) {
            cf_debug_at(i, 1);
            text_printf(&text, CF_DEBUG_MARK, 1u, CF_DEBUG->current.line);
        }
        text_printf(&text, "    cf_lisp_code[%u] = 0x%08Xu;\n", i, code[i]);
    }
    text_printf(&text, "    result = (int)%s(cf_lisp_code, %uu);\n", vm, count);
    text_puts(&text, "    printf(\"%d\\n\", result);\n    return result;\n}\n");
    cf_compile_pipeline(text.text);
    free(text.text);
}

int lisp_ir_compile(const unsigned *code, unsigned count, int capture,
                    const char *path);

void lisp_compile_pipeline(const char *source, const char *path) {
    unsigned *code = NULL;
    unsigned count;
    int capture = 0;
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("lisp", path, source);
    count = compile_source(source, &code, &capture);
    if (!lisp_ir_compile(code, count, capture, path))
        emit_program(code, count, capture);
    free(code);
}
