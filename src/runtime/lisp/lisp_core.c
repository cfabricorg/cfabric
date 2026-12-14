/* A tiny Lisp, compiled into the catalog as a CORE unit.
 *
 * No libc and no allocation: the program declares the heap and everything lives
 * there, so the whole runtime is integer arithmetic over caller-owned words.
 * That is what keeps a synthesizable evaluator possible; this slice is native.
 *
 * A value is one 32-bit tagged word:
 *
 *   low 2 bits   meaning
 *   0            fixnum: payload << 2, 30-bit two's complement
 *   1            cons: cell index << 2
 *   2            symbol: id << 2
 *   3            immediate: 3 = nil, 7 = true
 *
 * The heap is unsigned words:
 *
 *   heap[0]        capacity, in cells
 *   heap[1]        cells used
 *   heap[2]        global environment (an association list)
 *   heap[3 + 2i]   car of cell i
 *   heap[4 + 2i]   cdr of cell i
 *
 * A closure is a cons whose car is its defining environment and whose cdr is
 * (parameters . body); no new tag is needed for one. The environment is an
 * association list of (symbol . value) conses, and a symbol that is not found
 * lexically falls back to the global list -- which is what makes a recursive
 * `define` work without a mutation pass.
 */

#define LISP_NIL       3u
#define LISP_TRUE      7u
#define LISP_MAX_DEPTH 64

#define LISP_TAG(v)     ((v) & 3u)
#define LISP_PAYLOAD(v) ((v) >> 2)
#define LISP_CONS(i)    ((unsigned)(i) * 4u + 1u)
#define LISP_SYM(id)    ((unsigned)(id) * 4u + 2u)
#define LISP_INDEX(v)   ((v) >> 2)

/* Fixed ids name the special forms; anything else is a heap object holding its
 * own name, so user symbols need no table outside the caller's heap. */
#define LISP_NAME_BASE  16u

enum {
    LISP_SYM_NONE = 0,
    LISP_SYM_ADD,
    LISP_SYM_SUB,
    LISP_SYM_MUL,
    LISP_SYM_LT,
    LISP_SYM_IF,
    LISP_SYM_QUOTE,
    LISP_SYM_DEFINE,
    LISP_SYM_LAMBDA,
    LISP_SYM_LET,
    LISP_SYM_SET,
    LISP_SYM_DIV,
    LISP_SYM_MOD,
};

static unsigned lisp_num(int value) { return (unsigned)value * 4u; }
static int lisp_int(unsigned value) { return (int)value / 4; }

static unsigned lisp_alloc(unsigned *heap, unsigned car, unsigned cdr) {
    unsigned index = heap[1];
    if (index >= heap[0]) return LISP_NIL;
    heap[1] = index + 1u;
    heap[3u + 2u * index] = car;
    heap[4u + 2u * index] = cdr;
    return LISP_CONS(index);
}

static unsigned lisp_car(unsigned *heap, unsigned cell) {
    if (LISP_TAG(cell) != 1u) return LISP_NIL;
    return heap[3u + 2u * LISP_INDEX(cell)];
}

static unsigned lisp_cdr(unsigned *heap, unsigned cell) {
    if (LISP_TAG(cell) != 1u) return LISP_NIL;
    return heap[4u + 2u * LISP_INDEX(cell)];
}

static int lisp_is_digit(char c) { return c >= '0' && c <= '9'; }

/* Whitespace and `;` comments, which run to the end of the line. A comment is
 * not a form, so the reader must consume it here rather than let the symbol
 * reader turn `; note` into a name. */
static void lisp_skip_space(const char *text, int *pos) {
    for (;;) {
        while (text[*pos] == ' ' || text[*pos] == '\t' || text[*pos] == '\n' ||
               text[*pos] == '\r')
            (*pos)++;
        if (text[*pos] != ';') return;
        while (text[*pos] != 0 && text[*pos] != '\n') (*pos)++;
    }
}

/* The symbol table is a fixed enum: no interning and no names in the heap. */
static unsigned lisp_symbol(const char *text, int length) {
    if (length == 1 && text[0] == '+') return LISP_SYM(LISP_SYM_ADD);
    if (length == 1 && text[0] == '-') return LISP_SYM(LISP_SYM_SUB);
    if (length == 1 && text[0] == '*') return LISP_SYM(LISP_SYM_MUL);
    if (length == 1 && text[0] == '<') return LISP_SYM(LISP_SYM_LT);
    if (length == 2 && text[0] == 'i' && text[1] == 'f') return LISP_SYM(LISP_SYM_IF);
    if (length == 5 && text[0] == 'q' && text[1] == 'u' && text[2] == 'o' &&
        text[3] == 't' && text[4] == 'e')
        return LISP_SYM(LISP_SYM_QUOTE);
    if (length == 6 && text[0] == 'd' && text[1] == 'e' && text[2] == 'f' &&
        text[3] == 'i' && text[4] == 'n' && text[5] == 'e')
        return LISP_SYM(LISP_SYM_DEFINE);
    if (length == 6 && text[0] == 'l' && text[1] == 'a' && text[2] == 'm' &&
        text[3] == 'b' && text[4] == 'd' && text[5] == 'a')
        return LISP_SYM(LISP_SYM_LAMBDA);
    if (length == 3 && text[0] == 'l' && text[1] == 'e' && text[2] == 't')
        return LISP_SYM(LISP_SYM_LET);
    if (length == 4 && text[0] == 's' && text[1] == 'e' && text[2] == 't' &&
        text[3] == '!')
        return LISP_SYM(LISP_SYM_SET);
    if (length == 1 && text[0] == '/') return LISP_SYM(LISP_SYM_DIV);
    if (length == 1 && text[0] == '%') return LISP_SYM(LISP_SYM_MOD);
    return LISP_SYM(LISP_SYM_NONE);
}

/* Reads one form. Returns nil on a syntax error, or on a symbol the reader does
 * not know -- a small, honest subset rather than a half-interned one. */
/* A user symbol is a cell holding (length . chars), so two occurrences of the
 * same name compare equal without any interning table. */
static unsigned lisp_user_symbol(unsigned *heap, const char *text, int length) {
    unsigned chars = LISP_NIL;
    int i;
    for (i = length - 1; i >= 0; i--) {
        chars = lisp_alloc(heap, lisp_num((unsigned char)text[i]), chars);
        if (chars == LISP_NIL) return LISP_NIL;
    }
    unsigned cell = lisp_alloc(heap, lisp_num(length), chars);
    if (cell == LISP_NIL) return LISP_NIL;
    return ((LISP_INDEX(cell) + LISP_NAME_BASE) << 2) | 2u;
}

static int lisp_symbol_equal(unsigned *heap, unsigned left, unsigned right) {
    if (left == right) return 1;
    if (LISP_TAG(left) != 2u || LISP_TAG(right) != 2u) return 0;
    unsigned pl = LISP_PAYLOAD(left), pr = LISP_PAYLOAD(right);
    if (pl < LISP_NAME_BASE || pr < LISP_NAME_BASE) return 0;   /* fixed ids */
    unsigned a = LISP_CONS(pl - LISP_NAME_BASE);
    unsigned b = LISP_CONS(pr - LISP_NAME_BASE);
    int length = lisp_int(lisp_car(heap, a));
    if (length != lisp_int(lisp_car(heap, b))) return 0;
    unsigned x = lisp_cdr(heap, a), y = lisp_cdr(heap, b);
    while (length-- > 0) {
        if (lisp_car(heap, x) != lisp_car(heap, y)) return 0;
        x = lisp_cdr(heap, x);
        y = lisp_cdr(heap, y);
    }
    return 1;
}

/* `ok` separates the two ways a read can return nil: an empty list is a form
 * and a syntax error is not, which a bare return value could not say. */
static unsigned lisp_read(unsigned *heap, const char *text, int *pos, int depth,
                          int *ok) {
    if (depth > LISP_MAX_DEPTH) { *ok = 0; return LISP_NIL; }
    lisp_skip_space(text, pos);
    char c = text[*pos];
    *ok = 1;
    if (c == 0) { *ok = 0; return LISP_NIL; }

    if (c == '(') {
        unsigned head = LISP_NIL, tail = LISP_NIL;
        (*pos)++;
        for (;;) {
            lisp_skip_space(text, pos);
            if (text[*pos] == ')') { (*pos)++; break; }
            if (text[*pos] == 0) { *ok = 0; return LISP_NIL; }
            unsigned item = lisp_read(heap, text, pos, depth + 1, ok);
            if (!*ok) return LISP_NIL;
            unsigned cell = lisp_alloc(heap, item, LISP_NIL);
            if (cell == LISP_NIL) { *ok = 0; return LISP_NIL; }
            if (head == LISP_NIL) head = cell;
            else heap[4u + 2u * LISP_INDEX(tail)] = cell;
            tail = cell;
        }
        return head;        /* nil for `()`, which is a value */
    }

    /* A leading '-' is a sign only when a digit follows; otherwise it is the
     * operator symbol, which the reader must not swallow. */
    if (lisp_is_digit(c) || (c == '-' && lisp_is_digit(text[*pos + 1]))) {
        int negative = 0, value = 0, digits = 0;
        if (c == '-') {
            negative = 1;
            (*pos)++;
        }
        while (lisp_is_digit(text[*pos])) {
            value = value * 10 + (text[*pos] - '0');
            (*pos)++;
            digits++;
        }
        if (!digits) { *ok = 0; return LISP_NIL; }
        return lisp_num(negative ? -value : value);
    }

    {
        int start = *pos;
        while (text[*pos] != 0 && text[*pos] != ' ' && text[*pos] != '(' &&
               text[*pos] != ')' && text[*pos] != '\t' && text[*pos] != '\n')
            (*pos)++;
        {
            unsigned fixed = lisp_symbol(text + start, *pos - start);
            if (fixed != LISP_SYM(LISP_SYM_NONE)) return fixed;
            return lisp_user_symbol(heap, text + start, *pos - start);
        }
    }
}

static unsigned lisp_eval(unsigned *heap, unsigned form, unsigned env, int depth);

/* The cons cell that binds `symbol`, so `set!` can write through it. */
static unsigned lisp_binding(unsigned *heap, unsigned env, unsigned symbol) {
    while (LISP_TAG(env) == 1u) {
        unsigned binding = lisp_car(heap, env);
        if (LISP_TAG(binding) == 1u &&
            lisp_symbol_equal(heap, lisp_car(heap, binding), symbol))
            return binding;
        env = lisp_cdr(heap, env);
    }
    return LISP_NIL;
}

static unsigned lisp_lookup(unsigned *heap, unsigned env, unsigned symbol) {
    unsigned binding = lisp_binding(heap, env, symbol);
    return binding == LISP_NIL ? LISP_NIL : lisp_cdr(heap, binding);
}

/* A body is a sequence whose last form is the value. */
static unsigned lisp_eval_body(unsigned *heap, unsigned body, unsigned env, int depth) {
    unsigned result = LISP_NIL;
    while (LISP_TAG(body) == 1u) {
        result = lisp_eval(heap, lisp_car(heap, body), env, depth + 1);
        body = lisp_cdr(heap, body);
    }
    return result;
}

/* Folds a list of evaluated arguments. */
static int lisp_fold(unsigned *heap, unsigned args, int sym, unsigned env,
                     int *ok, int depth) {
    int acc = 0, first = 1, count = 0;
    while (LISP_TAG(args) == 1u) {
        count++;
        unsigned value = lisp_eval(heap, lisp_car(heap, args), env, depth + 1);
        if (LISP_TAG(value) != 0u) { *ok = 0; return 0; }
        int n = lisp_int(value);
        if (first) { acc = n; first = 0; }
        else if (sym == LISP_SYM_ADD) acc += n;
        else if (sym == LISP_SYM_SUB) acc -= n;
        else if (sym == LISP_SYM_MUL) acc *= n;
        /* Division by zero is defined as zero: the VM has no trap to raise, and
         * the two implementations have to answer the same thing. Written as a
         * statement rather than a ternary so the division sits inside a branch:
         * a speculative divide traps on x86. */
        else if (sym == LISP_SYM_DIV) { if (n != 0) acc = acc / n; else acc = 0; }
        else if (sym == LISP_SYM_MOD) { if (n != 0) acc = acc % n; else acc = 0; }
        else if (sym == LISP_SYM_LT) { *ok = acc < n; return 0; }
        args = lisp_cdr(heap, args);
    }
    if (first) { *ok = 0; return 0; }
    if (count == 1 && sym == LISP_SYM_SUB) return -acc;   /* unary minus */
    return acc;
}

/* A closure is a cons: car = defining environment, cdr = (params . body). */
static unsigned lisp_apply(unsigned *heap, unsigned fn, unsigned args, unsigned env,
                           int depth) {
    unsigned frame = lisp_car(heap, fn);
    unsigned spec = lisp_cdr(heap, fn);
    unsigned params = lisp_car(heap, spec);
    unsigned body = lisp_cdr(heap, spec);

    while (LISP_TAG(params) == 1u) {
        if (LISP_TAG(args) != 1u) return LISP_NIL;         /* too few arguments */
        unsigned arg = lisp_eval(heap, lisp_car(heap, args), env, depth + 1);
        unsigned binding = lisp_alloc(heap, lisp_car(heap, params), arg);
        if (binding == LISP_NIL) return LISP_NIL;
        frame = lisp_alloc(heap, binding, frame);
        if (frame == LISP_NIL) return LISP_NIL;
        params = lisp_cdr(heap, params);
        args = lisp_cdr(heap, args);
    }
    if (args != LISP_NIL) return LISP_NIL;                  /* too many arguments */

    return lisp_eval_body(heap, body, frame, depth + 1);
}

static unsigned lisp_eval(unsigned *heap, unsigned form, unsigned env, int depth) {
    if (depth > LISP_MAX_DEPTH) return LISP_NIL;
    if (LISP_TAG(form) == 2u) {
        unsigned value = lisp_lookup(heap, env, form);
        if (value == LISP_NIL) value = lisp_lookup(heap, heap[2], form);
        return value;
    }
    if (LISP_TAG(form) != 1u) return form;          /* numbers and immediates */

    unsigned op = lisp_car(heap, form);
    unsigned args = lisp_cdr(heap, form);
    if (LISP_TAG(op) == 2u && LISP_PAYLOAD(op) < LISP_NAME_BASE) {
        int sym = (int)LISP_PAYLOAD(op);
        if (sym == LISP_SYM_QUOTE) return lisp_car(heap, args);
        if (sym == LISP_SYM_IF) {
            unsigned cond = lisp_eval(heap, lisp_car(heap, args), env, depth + 1);
            if (cond != LISP_NIL)
                return lisp_eval(heap, lisp_car(heap, lisp_cdr(heap, args)), env,
                                 depth + 1);
            return lisp_eval(heap, lisp_car(heap, lisp_cdr(heap, lisp_cdr(heap, args))),
                             env, depth + 1);
        }
        if (sym == LISP_SYM_ADD || sym == LISP_SYM_SUB || sym == LISP_SYM_MUL ||
            sym == LISP_SYM_DIV || sym == LISP_SYM_MOD) {
            int ok = 1;
            int value = lisp_fold(heap, args, sym, env, &ok, depth);
            return ok ? lisp_num(value) : LISP_NIL;
        }
        if (sym == LISP_SYM_LT) {
            int ok = 1;
            (void)lisp_fold(heap, args, sym, env, &ok, depth);
            return ok ? LISP_TRUE : LISP_NIL;
        }
        if (sym == LISP_SYM_DEFINE) {
            unsigned name = lisp_car(heap, args);
            unsigned value = lisp_eval(heap, lisp_car(heap, lisp_cdr(heap, args)),
                                       env, depth + 1);
            unsigned binding = lisp_alloc(heap, name, value);
            if (binding == LISP_NIL) return LISP_NIL;
            heap[2] = lisp_alloc(heap, binding, heap[2]);
            return heap[2] == LISP_NIL ? LISP_NIL : value;
        }
        if (sym == LISP_SYM_LET) {
            /* Parallel bindings: every init is evaluated in the enclosing
             * environment, then one frame carries all of them. */
            unsigned bindings = lisp_car(heap, args);
            unsigned body = lisp_cdr(heap, args);
            unsigned frame = env;
            while (LISP_TAG(bindings) == 1u) {
                unsigned binding = lisp_car(heap, bindings);
                unsigned name = lisp_car(heap, binding);
                unsigned init = lisp_cdr(heap, binding);
                if (LISP_TAG(binding) != 1u || LISP_TAG(name) != 2u ||
                    LISP_TAG(init) != 1u)
                    return LISP_NIL;
                unsigned value = lisp_eval(heap, lisp_car(heap, init), env, depth + 1);
                unsigned cell = lisp_alloc(heap, name, value);
                if (cell == LISP_NIL) return LISP_NIL;
                frame = lisp_alloc(heap, cell, frame);
                if (frame == LISP_NIL) return LISP_NIL;
                bindings = lisp_cdr(heap, bindings);
            }
            return lisp_eval_body(heap, body, frame, depth + 1);
        }
        if (sym == LISP_SYM_SET) {
            /* Mutation, not rebinding: the cell that holds the name is written
             * through, so a caller sees the new value. */
            unsigned name = lisp_car(heap, args);
            unsigned rest = lisp_cdr(heap, args);
            if (LISP_TAG(name) != 2u || LISP_TAG(rest) != 1u) return LISP_NIL;
            unsigned value = lisp_eval(heap, lisp_car(heap, rest), env, depth + 1);
            unsigned cell = lisp_binding(heap, env, name);
            if (cell == LISP_NIL) cell = lisp_binding(heap, heap[2], name);
            if (cell == LISP_NIL) return LISP_NIL;
            heap[4u + 2u * LISP_INDEX(cell)] = value;
            return value;
        }
        if (sym == LISP_SYM_LAMBDA) {
            unsigned params = lisp_car(heap, args);
            unsigned spec = lisp_alloc(heap, params, lisp_cdr(heap, args));
            if (spec == LISP_NIL) return LISP_NIL;
            return lisp_alloc(heap, env, spec);
        }
    }

    /* Application: evaluate the operator, then the arguments, then bind. */
    unsigned fn = lisp_eval(heap, op, env, depth + 1);
    if (LISP_TAG(fn) != 1u) return LISP_NIL;
    return lisp_apply(heap, fn, args, env, depth + 1);
}

/* --- the printer --------------------------------------------------------- */

/* The printer formats into the caller's buffer rather than calling write(), so
 * the unit stays freestanding: the caller decides where characters go. */
typedef struct {
    char     *out;
    unsigned  cap;
    unsigned  used;
} LispOut;

static void lisp_put(LispOut *o, char c) {
    if (o->used + 1u < o->cap) o->out[o->used] = c;
    o->used++;
}

static void lisp_puts(LispOut *o, const char *text) {
    while (*text) lisp_put(o, *text++);
}

static void lisp_print_num(LispOut *o, int value) {
    char digits[16];
    int n = 0, negative = value < 0;
    unsigned v = negative ? (unsigned)(-value) : (unsigned)value;
    if (v == 0) digits[n++] = '0';
    while (v) { digits[n++] = (char)('0' + v % 10u); v /= 10u; }
    if (negative) lisp_put(o, '-');
    while (n) lisp_put(o, digits[--n]);
}

static void lisp_print_symbol(unsigned *heap, unsigned value, LispOut *o) {
    unsigned payload = LISP_PAYLOAD(value);
    if (payload < LISP_NAME_BASE) {
        switch (payload) {
        case LISP_SYM_ADD:    lisp_put(o, '+'); break;
        case LISP_SYM_SUB:    lisp_put(o, '-'); break;
        case LISP_SYM_MUL:    lisp_put(o, '*'); break;
        case LISP_SYM_LT:     lisp_put(o, '<'); break;
        case LISP_SYM_IF:     lisp_puts(o, "if"); break;
        case LISP_SYM_QUOTE:  lisp_puts(o, "quote"); break;
        case LISP_SYM_DEFINE: lisp_puts(o, "define"); break;
        case LISP_SYM_LAMBDA: lisp_puts(o, "lambda"); break;
        case LISP_SYM_LET:    lisp_puts(o, "let"); break;
        case LISP_SYM_SET:    lisp_puts(o, "set!"); break;
        case LISP_SYM_DIV:    lisp_put(o, '/'); break;
        case LISP_SYM_MOD:    lisp_put(o, '%'); break;
        default:              lisp_puts(o, "?"); break;
        }
        return;
    }
    {
        unsigned cell = LISP_CONS(payload - LISP_NAME_BASE);
        int length = lisp_int(lisp_car(heap, cell));
        unsigned chars = lisp_cdr(heap, cell);
        while (length-- > 0) {
            lisp_put(o, (char)lisp_int(lisp_car(heap, chars)));
            chars = lisp_cdr(heap, chars);
        }
    }
}

static void lisp_print_value(unsigned *heap, unsigned value, LispOut *o, int depth) {
    if (depth > LISP_MAX_DEPTH) { lisp_puts(o, "..."); return; }
    if (value == LISP_NIL) { lisp_puts(o, "nil"); return; }
    if (value == LISP_TRUE) { lisp_puts(o, "t"); return; }
    if (LISP_TAG(value) == 0u) { lisp_print_num(o, lisp_int(value)); return; }
    if (LISP_TAG(value) == 2u) { lisp_print_symbol(heap, value, o); return; }
    lisp_put(o, '(');
    while (LISP_TAG(value) == 1u) {
        lisp_print_value(heap, lisp_car(heap, value), o, depth + 1);
        value = lisp_cdr(heap, value);
        if (LISP_TAG(value) == 1u) {
            lisp_put(o, ' ');
        } else if (value != LISP_NIL) {
            lisp_puts(o, " . ");
            lisp_print_value(heap, value, o, depth + 1);
            break;
        }
    }
    lisp_put(o, ')');
}

/* --- the compiler: source forms -> the bytecode the lowered VM runs ------- */

/* The instruction set is src/runtime/lisp/lisp_isa.h, inlined into this unit by
 * tools/gen_core_unit.py: the same table the lowered evaluator decodes, so the
 * two halves cannot drift. The reader lives here, on the host, because reading
 * needs text and recursion; the evaluator is the part that becomes a circuit. */
#include "lisp_isa.h"

#define LISP_MAX_FORMS 16
#define LISP_MAX_FUNCS 8
#define LISP_MAX_CALLS 32

/* The last compile failure, for a host frontend that wants to name the form it
 * could not compile instead of reporting a bare zero. The runtime never reads
 * it and nothing is allocated: a form index, two offsets into the source, and a
 * reason. `lisp_failed_form` is an index plus one, so zero means "the last
 * compile worked". */
static unsigned lisp_failed_form;
static unsigned lisp_failed_start;
static unsigned lisp_failed_end;
static const char *lisp_failed_why;
static unsigned lisp_form_start[LISP_MAX_FORMS];
static unsigned lisp_form_end[LISP_MAX_FORMS];

static unsigned lisp_failed(unsigned form, unsigned start, unsigned end,
                            const char *why) {
    lisp_failed_form = form + 1u;
    lisp_failed_start = start;
    lisp_failed_end = end;
    lisp_failed_why = why;
    return 0;
}

typedef struct {
    unsigned *code;
    unsigned  capacity;
    unsigned  count;
} LispCode;

/* A lambda defined at the top level. It is called by address, so its name is a
 * compile-time binding rather than a value: that is what keeps closures out and
 * recursion in -- `fact` inside the body resolves to this same entry. */
typedef struct {
    unsigned name;
    unsigned params;
    unsigned body;
    unsigned entry;
    unsigned arity;
    unsigned form;      /* the top-level define that introduced it */
} LispFunction;

/* One name at the top level: a function, or a variable with a global slot. */
typedef struct {
    unsigned name;
    int      func;      /* index into funcs[], or -1 for a variable */
} LispGlobal;

typedef struct {
    unsigned     *heap;
    LispCode      out;
    LispFunction  funcs[LISP_MAX_FUNCS];
    unsigned      func_count;
    LispGlobal    globals[LISP_GLOBAL_SLOTS];
    unsigned      global_count;
    unsigned      slots[LISP_FRAME_SLOTS];   /* the current function's parameters */
    unsigned      slot_count;
    unsigned      call_at[LISP_MAX_CALLS];
    unsigned      call_to[LISP_MAX_CALLS];
    unsigned      call_count;
} LispCompiler;

static int lisp_compile(LispCompiler *c, unsigned form, int depth);
static int lisp_compile_body(LispCompiler *c, unsigned body);

static int lisp_emit(LispCode *out, unsigned word) {
    if (out->count >= out->capacity) return 0;
    out->code[out->count++] = word;
    return 1;
}

static void lisp_patch(LispCode *out, unsigned at, unsigned target) {
    out->code[at] = LISP_WORD(out->code[at] >> LISP_OP_SHIFT, target);
}

/* `(define name value)`, with exactly two operands and a symbol for the name. */
static int lisp_define_parts(unsigned *heap, unsigned form, unsigned *name,
                             unsigned *value) {
    unsigned op, args, rest;
    if (LISP_TAG(form) != 1u) return 0;
    op = lisp_car(heap, form);
    if (LISP_TAG(op) != 2u || LISP_PAYLOAD(op) != LISP_SYM_DEFINE) return 0;
    args = lisp_cdr(heap, form);
    if (LISP_TAG(args) != 1u) return 0;
    rest = lisp_cdr(heap, args);
    if (LISP_TAG(rest) != 1u || lisp_cdr(heap, rest) != LISP_NIL) return 0;
    *name = lisp_car(heap, args);
    *value = lisp_car(heap, rest);
    return LISP_TAG(*name) == 2u;
}

/* `(lambda (params) body...)`: the parameter list and the body forms. */
static int lisp_lambda_parts(unsigned *heap, unsigned form, unsigned *params,
                             unsigned *body) {
    unsigned op, args, rest;
    if (LISP_TAG(form) != 1u) return 0;
    op = lisp_car(heap, form);
    if (LISP_TAG(op) != 2u || LISP_PAYLOAD(op) != LISP_SYM_LAMBDA) return 0;
    args = lisp_cdr(heap, form);
    if (LISP_TAG(args) != 1u) return 0;
    rest = lisp_cdr(heap, args);
    if (LISP_TAG(rest) != 1u) return 0;              /* a lambda needs a body */
    *params = lisp_car(heap, args);
    *body = rest;
    return 1;
}

/* A parameter list of distinct symbols that fits the frame. */
static int lisp_count_params(unsigned *heap, unsigned params, unsigned *names) {
    int count = 0, i;
    while (LISP_TAG(params) == 1u) {
        unsigned name = lisp_car(heap, params);
        if (LISP_TAG(name) != 2u) return -1;
        for (i = 0; i < count; i++)
            if (names[i] == name) return -1;
        if (count >= LISP_FRAME_SLOTS) return -1;
        names[count++] = name;
        params = lisp_cdr(heap, params);
    }
    return params == LISP_NIL ? count : -1;
}

static int lisp_global_index(LispCompiler *c, unsigned name) {
    unsigned i;
    for (i = 0; i < c->global_count; i++)
        if (lisp_symbol_equal(c->heap, c->globals[i].name, name)) return (int)i;
    return -1;
}

static int lisp_frame_index(LispCompiler *c, unsigned name) {
    /* Newest first, so an inner `let` shadows a parameter of the same name. */
    unsigned i = c->slot_count;
    while (i-- > 0)
        if (lisp_symbol_equal(c->heap, c->slots[i], name)) return (int)i;
    return -1;
}

/* The function a name calls, or -1. A variable holding a lambda would need a
 * heap environment, which is exactly what this slice leaves out. */
static int lisp_function_index(LispCompiler *c, unsigned name) {
    int index = lisp_global_index(c, name);
    if (index < 0) return -1;
    return c->globals[index].func;
}

/* First pass: every top-level `(define ...)` claims a global slot, and a lambda
 * also claims a function entry. Everything else is compiled later. */
static int lisp_scan(LispCompiler *c, unsigned form, unsigned form_index) {
    unsigned name, value, params, body, scratch[LISP_FRAME_SLOTS];
    int existing, arity;
    if (!lisp_define_parts(c->heap, form, &name, &value)) return 1;

    existing = lisp_global_index(c, name);
    if (lisp_lambda_parts(c->heap, value, &params, &body)) {
        if (existing >= 0) return 0;                 /* one definition per name */
        if (c->func_count >= LISP_MAX_FUNCS) return 0;
        if (c->global_count >= LISP_GLOBAL_SLOTS) return 0;
        arity = lisp_count_params(c->heap, params, scratch);
        if (arity < 0) return 0;
        c->globals[c->global_count].name = name;
        c->globals[c->global_count].func = (int)c->func_count;
        c->global_count++;
        c->funcs[c->func_count].name = name;
        c->funcs[c->func_count].params = params;
        c->funcs[c->func_count].body = body;
        c->funcs[c->func_count].entry = 0;
        c->funcs[c->func_count].arity = (unsigned)arity;
        c->funcs[c->func_count].form = form_index;
        c->func_count++;
        return 1;
    }

    /* A variable: a second define of the same name reuses its slot. */
    if (existing >= 0) return c->globals[existing].func < 0;
    if (c->global_count >= LISP_GLOBAL_SLOTS) return 0;
    c->globals[c->global_count].name = name;
    c->globals[c->global_count].func = -1;
    c->global_count++;
    return 1;
}

#define LISP_NUM_WORD(value) \
    LISP_WORD(LISP_OP_NUM, (value) < 0 ? (unsigned)((value) + (1 << 28)) : (unsigned)(value))

static int lisp_emit_call(LispCompiler *c, unsigned func) {
    if (c->call_count >= LISP_MAX_CALLS) return 0;
    if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_CALL, 0))) return 0;
    c->call_at[c->call_count] = c->out.count - 1;
    c->call_to[c->call_count] = func;
    c->call_count++;
    return 1;
}

/* A call through a value. The machine has no indirect call and does not need
 * one: a program has at most eight functions, so the compiler tests the value
 * against each candidate of the right arity and emits a direct call in each arm.
 * The arms take the arguments from the stack, which is why they are pushed once,
 * before the tests; when nothing matches the arguments are discarded and the
 * expression is zero, which is the same answer the `CORE` evaluator gives a
 * number where a function was expected. */
static int lisp_compile_dispatch(LispCompiler *c, unsigned callee, unsigned args,
                                 int arity, int depth) {
    unsigned jz_at[LISP_MAX_FUNCS], jmp_at[LISP_MAX_FUNCS], func_id[LISP_MAX_FUNCS];
    unsigned slot, list, skip;
    int arms = 0, i;
    if (c->slot_count >= LISP_FRAME_SLOTS) return 0;   /* no room to hold it */
    slot = c->slot_count;                              /* scratch, not a binding */
    for (list = args; LISP_TAG(list) == 1u; list = lisp_cdr(c->heap, list))
        if (!lisp_compile(c, lisp_car(c->heap, list), depth + 1)) return 0;
    if (!lisp_compile(c, callee, depth + 1)) return 0;
    if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_STORE, LISP_SLOT_FRAME(slot)))) return 0;
    for (i = 0; i < (int)c->func_count; i++) {
        if (c->funcs[i].arity != (unsigned)arity) continue;
        func_id[arms] = (unsigned)i;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_LOAD, LISP_SLOT_FRAME(slot)))) return 0;
        if (!lisp_emit(&c->out, LISP_NUM_WORD(i))) return 0;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_SUB, 0))) return 0;
        jz_at[arms] = c->out.count;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_JZ, 0))) return 0;
        arms++;
    }
    if (arms == 0) return 0;                    /* nothing takes that many */
    skip = c->out.count;                        /* the value named no function */
    if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_JMP, 0))) return 0;
    for (i = 0; i < arms; i++) {
        lisp_patch(&c->out, jz_at[i], c->out.count);
        if (!lisp_emit_call(c, func_id[i])) return 0;
        jmp_at[i] = c->out.count;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_JMP, 0))) return 0;
    }
    lisp_patch(&c->out, skip, c->out.count);
    for (i = 0; i < arity; i++)
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_POP, 0))) return 0;
    if (!lisp_emit(&c->out, LISP_NUM_WORD(0))) return 0;
    for (i = 0; i < arms; i++) lisp_patch(&c->out, jmp_at[i], c->out.count);
    return 1;
}

static int lisp_compile(LispCompiler *c, unsigned form, int depth) {
    if (depth > LISP_MAX_DEPTH) return 0;

    if (LISP_TAG(form) == 0u) {
        int value = lisp_int(form);
        if (value < -(1 << 27) || value >= (1 << 27)) return 0;
        return lisp_emit(&c->out, LISP_NUM_WORD(value));
    }

    if (LISP_TAG(form) == 2u) {
        int index = lisp_frame_index(c, form);
        if (index >= 0)
            return lisp_emit(&c->out, LISP_WORD(LISP_OP_LOAD, LISP_SLOT_FRAME(index)));
        index = lisp_function_index(c, form);
        if (index >= 0) return lisp_emit(&c->out, LISP_NUM_WORD(index));
        index = lisp_global_index(c, form);
        if (index >= 0)
            return lisp_emit(&c->out, LISP_WORD(LISP_OP_LOAD, LISP_SLOT_GLOBAL(index)));
        return 0;
    }

    if (LISP_TAG(form) != 1u) return 0;    /* nil and true have no constant */

    unsigned op = lisp_car(c->heap, form);
    unsigned args = lisp_cdr(c->heap, form);
    if (LISP_TAG(op) != 2u) return 0;
    int sym = LISP_PAYLOAD(op) < LISP_NAME_BASE ? (int)LISP_PAYLOAD(op) : -1;

    if (sym == LISP_SYM_QUOTE) {
        unsigned value = lisp_car(c->heap, args);
        if (LISP_TAG(value) != 0u) return 0;        /* only numbers are data here */
        return lisp_compile(c, value, depth + 1);
    }
    if (sym == LISP_SYM_LET) {
        /* Bindings are parallel: every init is emitted in the enclosing scope,
         * and the names enter the slot table only once all of them are stored. */
        unsigned bindings = lisp_car(c->heap, args);
        unsigned body = lisp_cdr(c->heap, args);
        unsigned base = c->slot_count, count = 0, b = bindings, i;
        if (LISP_TAG(body) != 1u) return 0;
        while (LISP_TAG(b) == 1u) {
            unsigned binding = lisp_car(c->heap, b);
            unsigned name = lisp_car(c->heap, binding);
            unsigned init = lisp_cdr(c->heap, binding);
            if (LISP_TAG(binding) != 1u || LISP_TAG(name) != 2u ||
                LISP_TAG(init) != 1u || lisp_cdr(c->heap, init) != LISP_NIL)
                return 0;
            if (base + count >= LISP_FRAME_SLOTS) return 0;   /* frame is full */
            if (!lisp_compile(c, lisp_car(c->heap, init), depth + 1)) return 0;
            if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_STORE,
                                               LISP_SLOT_FRAME(base + count))))
                return 0;
            count++;
            b = lisp_cdr(c->heap, b);
        }
        if (b != LISP_NIL) return 0;
        b = bindings;
        for (i = 0; i < count; i++) {
            c->slots[base + i] = lisp_car(c->heap, lisp_car(c->heap, b));
            b = lisp_cdr(c->heap, b);
        }
        c->slot_count = base + count;
        if (!lisp_compile_body(c, body)) {
            c->slot_count = base;
            return 0;
        }
        c->slot_count = base;                  /* the binding ends with the body */
        return 1;
    }
    if (sym == LISP_SYM_SET) {
        /* The machine has no move opcode and does not need one: store, then
         * load, and the expression is worth the assigned value. */
        unsigned name = lisp_car(c->heap, args);
        unsigned rest = lisp_cdr(c->heap, args);
        int slot;
        if (LISP_TAG(name) != 2u || LISP_TAG(rest) != 1u ||
            lisp_cdr(c->heap, rest) != LISP_NIL)
            return 0;
        if (!lisp_compile(c, lisp_car(c->heap, rest), depth + 1)) return 0;
        slot = lisp_frame_index(c, name);
        if (slot >= 0) {
            if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_STORE, LISP_SLOT_FRAME(slot))) ||
                !lisp_emit(&c->out, LISP_WORD(LISP_OP_LOAD, LISP_SLOT_FRAME(slot))))
                return 0;
            return 1;
        }
        slot = lisp_global_index(c, name);
        if (slot < 0 || c->globals[slot].func >= 0) return 0;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_STORE, LISP_SLOT_GLOBAL(slot))) ||
            !lisp_emit(&c->out, LISP_WORD(LISP_OP_LOAD, LISP_SLOT_GLOBAL(slot))))
            return 0;
        return 1;
    }
    if (sym == LISP_SYM_IF) {
        unsigned tail = lisp_cdr(c->heap, args);
        unsigned rest = lisp_cdr(c->heap, tail);
        unsigned jz, jmp, target;
        if (LISP_TAG(tail) != 1u || LISP_TAG(rest) != 1u) return 0;   /* two arms */
        if (!lisp_compile(c, lisp_car(c->heap, args), depth + 1)) return 0;
        jz = c->out.count;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_JZ, 0))) return 0;
        if (!lisp_compile(c, lisp_car(c->heap, tail), depth + 1)) return 0;
        jmp = c->out.count;
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_JMP, 0))) return 0;
        target = c->out.count;
        lisp_patch(&c->out, jz, target);
        if (!lisp_compile(c, lisp_car(c->heap, rest), depth + 1)) return 0;
        lisp_patch(&c->out, jmp, c->out.count);
        return 1;
    }
    if (sym == LISP_SYM_ADD || sym == LISP_SYM_SUB || sym == LISP_SYM_MUL ||
        sym == LISP_SYM_LT ||
        sym == LISP_SYM_DIV || sym == LISP_SYM_MOD) {
        int count = 0;
        if (sym == LISP_SYM_SUB && LISP_TAG(lisp_cdr(c->heap, args)) != 1u) {
            /* Unary minus has no operand to subtract from. */
            if (!lisp_emit(&c->out, LISP_NUM_WORD(0))) return 0;
        }
        while (LISP_TAG(args) == 1u) {
            if (!lisp_compile(c, lisp_car(c->heap, args), depth + 1)) return 0;
            count++;
            if (count > 1) {
                unsigned word = LISP_WORD(sym == LISP_SYM_ADD ? LISP_OP_ADD :
                                          sym == LISP_SYM_SUB ? LISP_OP_SUB :
                                          sym == LISP_SYM_MUL ? LISP_OP_MUL :
                                          sym == LISP_SYM_DIV ? LISP_OP_DIV :
                                          sym == LISP_SYM_MOD ? LISP_OP_MOD
                                                              : LISP_OP_LT, 0);
                if (!lisp_emit(&c->out, word)) return 0;
            }
            args = lisp_cdr(c->heap, args);
        }
        return count > 0;
    }

    /* Application. A named function is a direct call with a compile-time arity
     * check; anything else is a value, and the call dispatches on it. */
    {
        int func = lisp_function_index(c, op);
        unsigned rest = args;
        int arity = 0;
        while (LISP_TAG(rest) == 1u) {
            arity++;
            rest = lisp_cdr(c->heap, rest);
        }
        if (rest != LISP_NIL) return 0;              /* not a proper argument list */
        if (func >= 0) {
            if ((unsigned)arity != c->funcs[func].arity) return 0;
            while (LISP_TAG(args) == 1u) {
                if (!lisp_compile(c, lisp_car(c->heap, args), depth + 1)) return 0;
                args = lisp_cdr(c->heap, args);
            }
            return lisp_emit_call(c, (unsigned)func);
        }
        return lisp_compile_dispatch(c, op, args, arity, depth);
    }
}

/* A body is a sequence whose last form is the value. */
static int lisp_compile_body(LispCompiler *c, unsigned body) {
    int any = 0;
    while (LISP_TAG(body) == 1u) {
        if (!lisp_compile(c, lisp_car(c->heap, body), 0)) return 0;
        any = 1;
        body = lisp_cdr(c->heap, body);
    }
    if (body != LISP_NIL) return 0;
    if (!any) return lisp_emit(&c->out, LISP_NUM_WORD(0));
    return 1;
}

/* Parameters become frame slots, popped off the stack in reverse: the caller
 * pushed them left to right, so the last is on top. */
static int lisp_compile_function(LispCompiler *c, unsigned index) {
    LispFunction *fn = &c->funcs[index];
    unsigned params = fn->params, i;
    c->slot_count = 0;
    while (LISP_TAG(params) == 1u) {
        c->slots[c->slot_count++] = lisp_car(c->heap, params);
        params = lisp_cdr(c->heap, params);
    }
    for (i = fn->arity; i > 0; i--)
        if (!lisp_emit(&c->out, LISP_WORD(LISP_OP_STORE, LISP_SLOT_FRAME(i - 1))))
            return 0;
    if (!lisp_compile_body(c, fn->body)) return 0;
    c->slot_count = 0;
    return lisp_emit(&c->out, LISP_WORD(LISP_OP_RET, 0));
}

/* Compiles a program: the top-level defines, then the forms whose values are
 * evaluated, with a jump over the function bodies. Returns the instruction
 * count, or 0 when the program is outside the bytecode subset -- the CORE
 * evaluator is then the fallback. The trailing HALT leaves one result. */
unsigned cfrt_lisp_compile(unsigned *heap, void *text, unsigned *code,
                           unsigned capacity) {
    const char *source = (const char *)text;
    LispCompiler c;
    unsigned forms[LISP_MAX_FORMS];
    unsigned count = 0, i, jump = 0;
    int pos = 0, value_on_stack = 0;

    lisp_failed_form = 0;
    lisp_failed_why = 0;
    for (;;) {
        lisp_skip_space(source, &pos);
        if (source[pos] == 0) break;
        if (count == LISP_MAX_FORMS)
            return lisp_failed(count, (unsigned)pos, (unsigned)pos,
                               "starts a program with more forms than the machine has room for");
        lisp_form_start[count] = (unsigned)pos;
        {
            int ok = 1;
            unsigned form = lisp_read(heap, source, &pos, 0, &ok);
            if (!ok || form == LISP_NIL)  /* a syntax error, not a program */
                return lisp_failed(count, lisp_form_start[count], (unsigned)pos,
                                   "cannot be read");
            lisp_form_end[count] = (unsigned)pos;
            forms[count++] = form;
        }
    }
    if (!count) return 0;

    c.heap = heap;
    c.out.code = code;
    c.out.capacity = capacity;
    c.out.count = 0;
    c.func_count = 0;
    c.global_count = 0;
    c.slot_count = 0;
    c.call_count = 0;

    for (i = 0; i < count; i++)
        if (!lisp_scan(&c, forms[i], i))
            return lisp_failed(i, lisp_form_start[i], lisp_form_end[i],
                               "is outside the bytecode subset");

    if (c.func_count) {
        jump = c.out.count;
        if (!lisp_emit(&c.out, LISP_WORD(LISP_OP_JMP, 0))) return 0;
    }
    for (i = 0; i < c.func_count; i++) {
        c.funcs[i].entry = c.out.count;
        if (!lisp_compile_function(&c, i))
            return lisp_failed(c.funcs[i].form, lisp_form_start[c.funcs[i].form],
                               lisp_form_end[c.funcs[i].form],
                               "is outside the bytecode subset");
    }
    if (c.func_count) lisp_patch(&c.out, jump, c.out.count);

    for (i = 0; i < count; i++) {
        unsigned name, value;
        if (lisp_define_parts(heap, forms[i], &name, &value)) {
            int slot = lisp_global_index(&c, name);
            if (slot < 0 || c.globals[slot].func >= 0) continue;  /* a function */
            if (!lisp_compile(&c, value, 0))
                return lisp_failed(i, lisp_form_start[i], lisp_form_end[i],
                                   "is outside the bytecode subset");
            if (!lisp_emit(&c.out, LISP_WORD(LISP_OP_STORE, LISP_SLOT_GLOBAL(slot))))
                return 0;
            value_on_stack = 0;
            continue;
        }
        if (!lisp_compile(&c, forms[i], 0))
            return lisp_failed(i, lisp_form_start[i], lisp_form_end[i],
                               "is outside the bytecode subset");
        value_on_stack = 1;
    }
    if (!value_on_stack && !lisp_emit(&c.out, LISP_NUM_WORD(0))) return 0;
    if (!lisp_emit(&c.out, LISP_WORD(LISP_OP_HALT, 0))) return 0;

    for (i = 0; i < c.call_count; i++)
        lisp_patch(&c.out, c.call_at[i], c.funcs[c.call_to[i]].entry);
    return c.out.count;
}

/* --- the capabilities ---------------------------------------------------- */

unsigned cfrt_lisp_init(unsigned *heap, unsigned cells) {
    heap[0] = cells;
    heap[1] = 0;
    heap[2] = LISP_NIL;
    return cells;
}

/* `text` is a C string; the capability signature takes it as void* so that a
 * plain char* argument needs no cast. The caller's heap holds the result. */
unsigned cfrt_lisp_eval(unsigned *heap, void *text) {
    int pos = 0, ok = 1;
    unsigned form = lisp_read(heap, (const char *)text, &pos, 0, &ok);
    if (!ok) return LISP_NIL;
    return lisp_eval(heap, form, heap[2], 0);
}

/* snprintf-like: formats into the caller's buffer, always terminates when there
 * is room, and returns the length that was needed. */
unsigned cfrt_lisp_print(unsigned *heap, unsigned value, void *out, unsigned capacity) {
    LispOut o;
    o.out = (char *)out;
    o.cap = capacity;
    o.used = 0;
    lisp_print_value(heap, value, &o, 0);
    if (capacity) {
        unsigned end = o.used < capacity - 1u ? o.used : capacity - 1u;
        o.out[end] = 0;
    }
    return o.used;
}

int cfrt_lisp_to_int(unsigned value) {
    if (LISP_TAG(value) != 0u) return 0;
    return lisp_int(value);
}
