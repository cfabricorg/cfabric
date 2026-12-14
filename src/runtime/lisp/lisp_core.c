/* A tiny Lisp, compiled into the catalog as a CORE unit.
 *
 * No libc and no allocation: the program declares the heap and everything lives
 * there, so the whole runtime is integer arithmetic over caller-owned words.
 * That is what makes a synthesizable evaluator possible later; this slice is
 * native only.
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
 *   heap[2 + 2i]   car of cell i
 *   heap[3 + 2i]   cdr of cell i
 *
 * The reader accepts integers, the symbols + - * < if quote, and lists. There
 * is no environment yet: a symbol evaluates to nil, which is the next slice.
 */

#define LISP_NIL      3u
#define LISP_TRUE     7u
#define LISP_MAX_DEPTH 64

#define LISP_TAG(v)    ((v) & 3u)
#define LISP_PAYLOAD(v) ((v) >> 2)
#define LISP_CONS(i)   ((unsigned)(i) * 4u + 1u)
#define LISP_SYM(id)   ((unsigned)(id) * 4u + 2u)
#define LISP_INDEX(v)  ((v) >> 2)

enum {
    LISP_SYM_NONE = 0,
    LISP_SYM_ADD,
    LISP_SYM_SUB,
    LISP_SYM_MUL,
    LISP_SYM_LT,
    LISP_SYM_IF,
    LISP_SYM_QUOTE,
};

static unsigned lisp_num(int value) {
    return (unsigned)value * 4u;
}

static int lisp_int(unsigned value) {
    return (int)value / 4;
}

static unsigned lisp_alloc(unsigned *heap, unsigned car, unsigned cdr) {
    unsigned index = heap[1];
    if (index >= heap[0]) return LISP_NIL;
    heap[1] = index + 1u;
    heap[2u + 2u * index] = car;
    heap[3u + 2u * index] = cdr;
    return LISP_CONS(index);
}

static unsigned lisp_car(unsigned *heap, unsigned cell) {
    if (LISP_TAG(cell) != 1u) return LISP_NIL;
    return heap[2u + 2u * LISP_INDEX(cell)];
}

static unsigned lisp_cdr(unsigned *heap, unsigned cell) {
    if (LISP_TAG(cell) != 1u) return LISP_NIL;
    return heap[3u + 2u * LISP_INDEX(cell)];
}

static int lisp_is_digit(char c) { return c >= '0' && c <= '9'; }

static void lisp_skip_space(const char *text, int *pos) {
    while (text[*pos] == ' ' || text[*pos] == '\t' || text[*pos] == '\n' ||
           text[*pos] == '\r')
        (*pos)++;
}

/* The symbol table is a fixed enum: no interning, no names in the heap. */
static unsigned lisp_symbol(const char *text, int length) {
    if (length == 1 && text[0] == '+') return LISP_SYM(LISP_SYM_ADD);
    if (length == 1 && text[0] == '-') return LISP_SYM(LISP_SYM_SUB);
    if (length == 1 && text[0] == '*') return LISP_SYM(LISP_SYM_MUL);
    if (length == 1 && text[0] == '<') return LISP_SYM(LISP_SYM_LT);
    if (length == 2 && text[0] == 'i' && text[1] == 'f') return LISP_SYM(LISP_SYM_IF);
    if (length == 5 && text[0] == 'q' && text[1] == 'u' && text[2] == 'o' &&
        text[3] == 't' && text[4] == 'e')
        return LISP_SYM(LISP_SYM_QUOTE);
    return LISP_SYM(LISP_SYM_NONE);
}

/* Reads one form. Returns nil on a syntax error, or on a symbol the reader does
 * not know -- a small, honest subset rather than a half-interned one. */
static unsigned lisp_read(unsigned *heap, const char *text, int *pos, int depth) {
    if (depth > LISP_MAX_DEPTH) return LISP_NIL;
    lisp_skip_space(text, pos);
    char c = text[*pos];
    if (c == 0) return LISP_NIL;

    if (c == '(') {
        unsigned head = LISP_NIL, tail = LISP_NIL;
        (*pos)++;
        for (;;) {
            lisp_skip_space(text, pos);
            if (text[*pos] == ')') { (*pos)++; break; }
            if (text[*pos] == 0) return LISP_NIL;
            unsigned item = lisp_read(heap, text, pos, depth + 1);
            if (item == LISP_NIL && text[*pos] != ')') return LISP_NIL;
            unsigned cell = lisp_alloc(heap, item, LISP_NIL);
            if (cell == LISP_NIL) return LISP_NIL;
            if (head == LISP_NIL) head = cell;
            else heap[3u + 2u * LISP_INDEX(tail)] = cell;
            tail = cell;
        }
        return head;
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
        if (!digits) return LISP_NIL;
        return lisp_num(negative ? -value : value);
    }

    {
        int start = *pos;
        while (text[*pos] != 0 && text[*pos] != ' ' && text[*pos] != '(' &&
               text[*pos] != ')' && text[*pos] != '\t' && text[*pos] != '\n')
            (*pos)++;
        return lisp_symbol(text + start, *pos - start);
    }
}

static unsigned lisp_eval(unsigned *heap, unsigned form, int depth);

/* Folds a list of evaluated arguments. */
static int lisp_fold(unsigned *heap, unsigned args, int sym, int *ok, int depth) {
    int acc = 0, first = 1, count = 0;
    while (LISP_TAG(args) == 1u) {
        count++;
        unsigned value = lisp_eval(heap, lisp_car(heap, args), depth + 1);
        if (LISP_TAG(value) != 0u) { *ok = 0; return 0; }
        int n = lisp_int(value);
        if (first) { acc = n; first = 0; }
        else if (sym == LISP_SYM_ADD) acc += n;
        else if (sym == LISP_SYM_SUB) acc -= n;
        else if (sym == LISP_SYM_MUL) acc *= n;
        else if (sym == LISP_SYM_LT) { *ok = acc < n; return 0; }
        args = lisp_cdr(heap, args);
    }
    if (first) { *ok = 0; return 0; }
    if (count == 1 && sym == LISP_SYM_SUB) return -acc;   /* unary minus */
    return acc;
}

static unsigned lisp_eval(unsigned *heap, unsigned form, int depth) {
    if (depth > LISP_MAX_DEPTH) return LISP_NIL;
    if (LISP_TAG(form) != 1u) return form;          /* number, symbol, immediates */

    unsigned op = lisp_car(heap, form);
    unsigned args = lisp_cdr(heap, form);
    if (LISP_TAG(op) != 2u) return LISP_NIL;        /* not an operator */

    int sym = (int)LISP_PAYLOAD(op);
    if (sym == LISP_SYM_QUOTE) return lisp_car(heap, args);
    if (sym == LISP_SYM_IF) {
        unsigned cond = lisp_eval(heap, lisp_car(heap, args), depth + 1);
        if (cond != LISP_NIL)
            return lisp_eval(heap, lisp_car(heap, lisp_cdr(heap, args)), depth + 1);
        return lisp_eval(heap, lisp_car(heap, lisp_cdr(heap, lisp_cdr(heap, args))),
                         depth + 1);
    }
    if (sym == LISP_SYM_ADD || sym == LISP_SYM_SUB || sym == LISP_SYM_MUL) {
        int ok = 1;
        int value = lisp_fold(heap, args, sym, &ok, depth);
        return ok ? lisp_num(value) : LISP_NIL;
    }
    if (sym == LISP_SYM_LT) {
        int ok = 1;
        (void)lisp_fold(heap, args, sym, &ok, depth);
        return ok ? LISP_TRUE : LISP_NIL;
    }
    return LISP_NIL;
}

/* --- the capabilities ---------------------------------------------------- */

unsigned cfrt_lisp_init(unsigned *heap, unsigned cells) {
    heap[0] = cells;
    heap[1] = 0;
    return cells;
}

/* `text` is a C string; the capability signature takes it as void* so that a
 * plain char* argument needs no cast. The caller's heap holds the result. */
unsigned cfrt_lisp_eval(unsigned *heap, void *text) {
    int pos = 0;
    unsigned form = lisp_read(heap, (const char *)text, &pos, 0);
    if (form == LISP_NIL) return LISP_NIL;
    return lisp_eval(heap, form, 0);
}

int cfrt_lisp_to_int(unsigned value) {
    if (LISP_TAG(value) != 0u) return 0;
    return lisp_int(value);
}
