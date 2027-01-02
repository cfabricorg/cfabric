#ifndef CF_RE_DFA_H
#define CF_RE_DFA_H

/* Compile a constant byte pattern for boolean search. Frontends own delimiters,
 * subject selection and the final-newline policy for $. No runtime parser.
 * Position automaton: each atom is a bit, plus one bit for acceptance.
 * A DFA state is the set of possible next positions. */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Coarse frequency weights for text and source code. This is only
 * a filter cost estimate. A match always needs full verification. */
static inline unsigned cf_re_byte_weight(unsigned char c) {
    if (c == ' ') return 64;
    if (!c || c >= 128) return 1;
    if (strchr("et_ni", c)) return 16;
    if (strchr("raso", c)) return 12;
    if (strchr("lcdpuf(),;=", c)) return 8;
    if (strchr("mbghy.->", c)) return 4;
    if (c >= 'a' && c <= 'z') return 2;
    return 1;
}

/* Probe two distinct positions. Break ties in favor of distant bytes
 * to reduce correlations between adjacent letters. */
static inline void cf_re_probe(const unsigned char *text, size_t len, unsigned *a, unsigned *b) {
    *a = *b = 0;
    if (len < 2 || len > 64) return;
    unsigned first = 0, second = 1;
    unsigned x = cf_re_byte_weight(text[0]), y = cf_re_byte_weight(text[1]);
    if (y < x) {
        first = 1;
        second = 0;
        unsigned t = x;
        x = y;
        y = t;
    }
    for (unsigned i = 2; i < len; i++) {
        unsigned w = cf_re_byte_weight(text[i]);
        if (w < x) { second = first; y = x; first = i; x = w; }
        else if (w < y || (w == y && i-first > (first > second ? first-second : second-first))) {
            second = i;
            y = w;
        }
    }
    *a = first < second ? first : second;
    *b = first < second ? second : first;
}

/* Classify plain literals before building a DFA. Callers can substitute
 * native string operations and apply their own end-anchor convention. */
typedef struct {
    const char *text;
    size_t len;
    bool anchored, end;
    unsigned probe_a, probe_b;
} CfReLiteral;

/* Optional scratch space (len bytes) allows decoding escaped literals.
 * Leave explicit newlines to the DFA, which knows whether to consume LF
 * or accept immediately before it. */
static inline bool cf_re_literal_bytes(CfReLiteral *out, const char *p, size_t len, char *scratch) {
    bool anchored = len && p[0] == '^';
    if (anchored) { p++; len--; }
    size_t n = 0;
    bool end = false, decoded = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = p[i];
        if (c == '$' && i + 1 == len) { end = true; break; }
        if (c == '\\') {
            if (!scratch || ++i == len) return false;
            c = p[i];
            if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
            else if (!c || c == '\n' || (c >= '0' && c <= '9') ||
                     (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return false;
            if (!decoded) memcpy(scratch, p, n);
            decoded = true;
        } else if (c && strchr("\n.^$*+?()[]{}|", c)) return false;
        if (decoded) scratch[n] = c;
        n++;
    }
    *out = (CfReLiteral){decoded ? scratch : p, n, anchored, end, 0, 0};
    if (!anchored && !end)
        cf_re_probe((const unsigned char *)out->text, n, &out->probe_a, &out->probe_b);
    return true;
}

static inline bool cf_re_literal(CfReLiteral *out, const char *p, size_t len) {
    return cf_re_literal_bytes(out, p, len, NULL);
}

typedef struct {
    unsigned width, count, initial, min_len;
    bool anchored, end;
    uint8_t first_byte; /* Nonzero only when every match must start with it. */
    uint8_t classes[256], next[128 * 256];
} CfReDfa;

/* Counted subjects include NUL in their alphabet. JS and Swift also
 * exclude CR from dot, and Swift treats VT and FF as newlines too.
 * CF_RE_BYTES accepts embedded NUL in the pattern as well. */
enum {
    CF_RE_JS = 1, CF_RE_SWIFT = 2,
    CF_RE_START = 4, CF_RE_END = 8, CF_RE_BYTES = 16, CF_RE_KEEP = 32
};

typedef struct {
    const unsigned char *p, *end;
    const char *error;
    bool fold;
    unsigned atoms, options;
    uint64_t bytes[256], follow[63];
} CfReParser;

typedef struct {
    uint64_t first, last, required;
    unsigned min_len;
} CfReSequence;

static inline void cf_re_link(CfReParser *r, uint64_t from, uint64_t to) {
    for (unsigned i = 0; from; i++, from >>= 1)
        if (from & 1) r->follow[i] |= to;
}

static inline bool cf_re_ascii_letter(unsigned c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* A negative result denotes a set-valued escape, never a range endpoint. */
static inline int cf_re_byte(CfReParser *r, bool set[256]) {
    int c = *r->p++;
    if (c != '\\') return c;
    if (r->p == r->end) {
        r->error = "trailing backslash";
        return -1;
    }
    c = *r->p++;
    if (c == 'n') return '\n';
    if (c == 't') return '\t';
    if (c == 'r') return '\r';
    if (c && strchr("dDwWsS", c)) {
        for (int i = !(r->options & (CF_RE_JS | CF_RE_SWIFT | CF_RE_BYTES)); i < 256; i++) {
            bool digit = i >= '0' && i <= '9';
            bool hit = (c | 32) == 'd' ? digit :
                       (c | 32) == 'w' ? digit || cf_re_ascii_letter(i) || i == '_' :
                       i == ' ' || (i >= 9 && i <= 13);
            if (hit != (c < 'a')) set[i] = true;
        }
        return -1;
    }
    if (cf_re_ascii_letter(c) || (c >= '0' && c <= '9')) r->error = "unsupported escape";
    return c;
}

static inline CfReSequence cf_re_position(CfReParser *r) {
    if (r->atoms == 63) {
        r->error = "more than 63 regex atoms";
        return (CfReSequence){0};
    }
    uint64_t bit = UINT64_C(1) << r->atoms++;
    bool set[256] = {0}, invert = false;
    if (*r->p == '.') {
        r->p++;
        invert = true;
        set['\n'] = true;
        if (r->options & (CF_RE_JS | CF_RE_SWIFT)) set['\r'] = true;
        if (r->options & CF_RE_SWIFT) set[11] = set[12] = true;
    } else if (*r->p == '[') {
        r->p++;
        if (r->p < r->end && *r->p == '^') invert = true, r->p++;
        bool first = true;
        while (r->p < r->end && (first || *r->p != ']') && !r->error) {
            if ((r->options & (CF_RE_JS | CF_RE_SWIFT)) &&
                (*r->p == ']' || *r->p == '[' ||
                 (r->end - r->p >= 2 && r->p[0] == r->p[1] && strchr("&-~", *r->p)))) {
                r->error = "unsupported character class syntax";
                break;
            }
            first = false;
            if (r->end - r->p >= 2 && r->p[0] == '[' && r->p[1] == ':') {
                r->error = "unsupported POSIX character class";
                break;
            }
            int lo = cf_re_byte(r, set);
            if (r->end - r->p >= 2 && *r->p == '-' && r->p[1] != ']') {
                r->p++;
                int hi = cf_re_byte(r, set);
                if (lo < 0 || hi < lo) r->error = "invalid character range";
                else for (int i = lo; i <= hi; i++) set[i] = true;
            } else if (lo >= 0) set[lo] = true;
        }
        if (!r->error && (r->p == r->end || *r->p++ != ']')) r->error = "unclosed character class";
    } else {
        int c = cf_re_byte(r, set);
        if (c >= 0) set[c] = true;
    }
    for (unsigned i = !(r->options & (CF_RE_JS | CF_RE_SWIFT | CF_RE_BYTES)); i < 256; i++) {
        bool hit = set[i] || (r->fold && cf_re_ascii_letter(i) && set[i ^ 32]);
        if (hit != invert) r->bytes[i] |= bit;
    }
    return (CfReSequence){bit, bit, bit, 1};
}

static inline CfReSequence cf_re_choices(CfReParser *r, unsigned depth, bool anchored) {
    CfReSequence choices = {.required = UINT64_MAX, .min_len = 64}; /* At most 63 consuming atoms. */
    for (;;) {
        CfReSequence seq = {0};
        while (!r->error && r->p < r->end && *r->p != ')' && *r->p != '|') {
            CfReSequence a;
            if (*r->p == '(') {
                if (depth >= 32) { r->error = "regex nesting too deep"; break; }
                r->p++;
                if (r->end - r->p >= 2 && memcmp(r->p, "?:", 2) == 0) r->p += 2;
                a = cf_re_choices(r, depth + 1, anchored);
                if (r->error) break;
                if (r->p == r->end) { r->error = "unclosed group"; break; }
                r->p++;
            } else {
                if (*r->p && strchr("^$*+?{}", *r->p)) { r->error = "unexpected anchor or quantifier"; break; }
                a = cf_re_position(r);
            }
            if (r->p < r->end && *r->p && strchr("*+?", *r->p)) {
                int q = *r->p++;
                if (q != '?') cf_re_link(r, a.last, a.first);
                if (q != '+') {
                    a.min_len = 0;
                    a.required = 0;
                }
            }
            cf_re_link(r, seq.last, a.first);
            if (!seq.min_len) seq.first |= a.first;
            seq.last = a.last | (a.min_len ? 0 : seq.last);
            seq.required |= a.required;
            seq.min_len += a.min_len;
        }
        choices.first |= seq.first;
        choices.last |= seq.last;
        choices.required &= seq.required;
        if (seq.min_len < choices.min_len) choices.min_len = seq.min_len;
        if (r->error || r->p == r->end || *r->p != '|') break;
        if (!depth && anchored) { r->error = "group alternatives inside anchors"; break; }
        r->p++;
    }
    return choices;
}

typedef struct {
    unsigned char head[4], tail[4], count, distance, offset;
} CfReFilter;

/* Pack independent fixed alternatives into one Shift-And word. Duplicate
 * shared tails such as the class in (a|b)[xy]. Leave starts zero if a
 * branch, loop, optional suffix or the word limit requires the DFA. */
typedef struct {
    uint32_t mask[256], starts, ends;
    unsigned key_len, probe_a, probe_b;
    bool key_prefix, pair_tail;
    uint8_t key_back, key_after, gap_len, gap_after, gap_key[8], span_width;
    unsigned gap_a, gap_b;
    unsigned char pair_offset, pair_byte;
    unsigned char key[8];
    unsigned pairs;
    uint64_t first[2], second[2];
    unsigned distance, branches, offset;
    unsigned char head[4], tail[4];
    uint64_t word[4], word_mask[4];
    uint8_t word_len[4], word_id[256], selector;
    bool words, exact_pairs;
    bool skip_middle, line_pairs, local, interval, byte_set, repeat_class;
    uint8_t nibbles[64], run_len, filter_count;
    CfReFilter filters[48];
    uint8_t loop[128], last[256];
    unsigned char flanks, low, high;
} CfReShift;

/* Each high nibble selects a row of 16 membership bits. Assign
 * equal nonempty rows the same bit. A low nibble selects all rows
 * accepting it. At most eight distinct nonempty rows fit in a byte. */
static inline bool cf_re_byte_set(uint8_t table[32], const CfReParser *r, uint64_t atom) {
    unsigned rows[8], used = 0;
    memset(table, 0, 32);
    for (unsigned hi = 0; hi < 16; hi++) {
        unsigned row = 0;
        for (unsigned lo = 0; lo < 16; lo++)
            if (r->bytes[hi*16+lo] & atom) row |= 1u << lo;
        if (!row) continue;
        unsigned id = 0;
        while (id < used && rows[id] != row) id++;
        if (id == 8) return false;
        if (id == used) {
            rows[used++] = row;
            for (unsigned lo = 0; lo < 16; lo++)
                if (row & (1u << lo)) table[lo] |= 1u << id;
        }
        table[16+hi] = 1u << id;
    }
    return true;
}

/* Recognize one or two consecutive runs of identical byte classes.
 * A repeat on an unanchored outer edge can be shortened to one byte.
 * Other loops, optional atoms and alternatives require the full DFA. */
static inline void cf_re_class_runs(CfReShift *out, const CfReParser *r, const CfReDfa *d) {
    unsigned n = r->atoms;
    if (n < 2 || n > 16 || d->min_len != n || r->bytes[10]) return;
    for (unsigned i = 0; i < n; i++) {
        uint64_t next = r->follow[i];
        if ((!i && !d->anchored) || (i+1 == n && !d->end))
            next &= ~(UINT64_C(1) << i);
        if (next != (i+1 < n ? UINT64_C(2) << i : 0)) return;
    }
    /* A differing membership bit marks the start of a new run. */
    uint64_t changes = 0;
    for (unsigned c = 0; c < 256; c++)
        changes |= r->bytes[c] ^ (r->bytes[c] << 1);
    changes &= (UINT64_C(1) << n)-2;
    if (changes & (changes-1)) return;
    if (!cf_re_byte_set(out->nibbles, r, 1)) return;
    if (changes && !cf_re_byte_set(out->nibbles+32, r, changes)) return;
    out->run_len = changes ? __builtin_ctzll(changes) : n;
}

/* A filter must cover every possible continuation, including an
 * optional group or a branch. Collapse equal pairs such as the " 4"
 * shared by the alternatives in " (401|403|429)". */
static inline void cf_re_add_filter(CfReFilter *f, const CfReParser *r, uint64_t front,
                                    uint64_t last, uint64_t literal, const unsigned char *value,
                                    unsigned distance) {
    unsigned n = 0;
    f->count = 0;
    for (; front; front &= front-1) {
        unsigned pos = __builtin_ctzll(front);
        uint64_t next = r->follow[pos];
        if (distance == 2) {
            if (next & last) return;
            uint64_t after = 0;
            for (; next; next &= next-1) after |= r->follow[__builtin_ctzll(next)];
            next = after;
        }
        /* Every successor must have exactly one possible byte. */
        if (!next || (next & literal) != next) return;
        for (; next; next &= next-1) {
            unsigned char a = value[pos], b = value[__builtin_ctzll(next)];
            unsigned k = 0;
            while (k < n && (f->head[k] != a || f->tail[k] != b)) k++;
            if (k < n) continue;
            if (n == 4) return;
            f->head[n] = a;
            f->tail[n++] = b;
        }
    }
    f->distance = distance;
    f->count = n;
}

/* Every accepting path must cross each boundary before the first
 * possible final atom. Keep the destinations of all edges crossing
 * that boundary, including starts and jumps over optional groups.
 * Only the full record matcher can confirm a candidate. */
static inline void cf_re_filters(CfReShift *out, const CfReParser *r, CfReSequence seq) {
    unsigned char value[63];
    uint64_t seen = 0, multi = 0;
    for (unsigned c = 0; c < 256; c++) {
        multi |= seen & r->bytes[c];
        seen |= r->bytes[c];
        for (uint64_t bits = r->bytes[c]; bits; bits &= bits-1)
            value[__builtin_ctzll(bits)] = c;
    }
    uint64_t literal = seen & ~multi & ~r->bytes[10];
    uint64_t front = seq.first;
    /* Before a branch or loop every crossing occurs at the same
     * distance from the match start. Include the first alternatives
     * themselves, then fall back to whole-record verification. */
    bool fixed = true;
    for (unsigned i = 0; i < r->atoms; i++) {
        if (front && !(front & ~literal) && !(front & seq.last)) {
            for (unsigned distance = 1; distance <= 2; distance++) {
                if (out->filter_count == sizeof(out->filters)/sizeof(out->filters[0])) return;
                CfReFilter *f = &out->filters[out->filter_count];
                cf_re_add_filter(f, r, front, seq.last, literal, value, distance);
                if (f->count) {
                    f->offset = fixed ? i : 255;
                    out->filter_count++;
                }
            }
        }
        if (seq.last & (UINT64_C(1) << i)) break;
        uint64_t bit = UINT64_C(1) << i;
        if (front != bit || (r->follow[i] & (bit | (bit-1)))) fixed = false;
        front = (front | r->follow[i]) & (UINT64_MAX << (i+1));
    }
}

/* Find two byte pairs covering every possible start. Walk only the
 * deterministic prefix of each branch, stopping at an optional tail.
 * For example malloc|calloc|realloc|free shares "oc" on three paths. */
static inline void cf_re_prefix_pairs(CfReShift *out, const CfReParser *r, CfReSequence seq) {
    unsigned branches = __builtin_popcountll(seq.first);
    if (seq.min_len < 2 || branches < 2 || branches > 4) return;
    /* Examine up to eight pairs per path for shared substrings and
     * selective vector probes, even for two alternatives. */
    unsigned limit = 8;
    unsigned char prefix[4][9];
    uint64_t suffix[4] = {0};
    bool words = !out->flanks;
    unsigned common = limit+1, branch = 0;
    unsigned pair[32], paths[32], n = 0, path = 1;
    for (uint64_t left = seq.first; left; left &= left-1, path <<= 1) {
        uint64_t bit = left & -left;
        unsigned prev = 0, len = 0;
        for (unsigned i = 0; i <= limit && bit && !(bit & (bit-1)); i++) {
            unsigned c = 0;
            while (c < 256 && !(r->bytes[c] & bit)) c++;
            if (c == 256 || c == 10) { words = false; break; }
            unsigned other = c+1;
            while (other < 256 && !(r->bytes[other] & bit)) other++;
            if (other != 256) {
                suffix[branch] = bit;
                break;
            }
            prefix[branch][len++] = c;
            if (i) {
                unsigned key = (prev << 8) | c, k = 0;
                while (k < n && pair[k] != key) k++;
                if (k == n) { pair[n] = key; paths[n++] = 0; }
                paths[k] |= path;
            }
            if (seq.last & bit) break;
            prev = c;
            bit = r->follow[__builtin_ctzll(bit)];
        }
        /* A complete word can end at its last literal or at one
         * following byte class. Never accept a prefix that still
         * requires a branch, a loop iteration or a record boundary. */
        if (!len || len > 8 || !bit || (bit & (bit-1)) || !(seq.last & bit) || (r->bytes[10] & bit))
            words = false;
        out->word_len[branch] = len;
        if (len < common) common = len;
        branch++;
    }
    /* Filter candidate starts using the same two offsets in every
     * mandatory prefix. Keep the two-pair plan for scalar targets. */
    if (common >= 3 || (common == 2 && words)) {
        /* Minimize the estimated number of false positives across all
         * paths. Both positions must precede every optional suffix. */
        unsigned best = ~0u;
        for (unsigned a = 0; a+1 < common; a++) {
            for (unsigned b = a+(common == 2 ? 1 : 2); b < common; b++) {
                unsigned cost = 0;
                for (unsigned i = 0; i < branches; i++)
                    cost += cf_re_byte_weight(prefix[i][a]) * cf_re_byte_weight(prefix[i][b]);
                if (cost < best || (cost == best && b-a > out->distance)) {
                    best = cost;
                    out->offset = a;
                    out->distance = b-a;
                }
            }
        }
        out->branches = branches;
        /* If the probes cover every byte of every alternative, even
         * overlapping pairs need no distinguishing column or lookup. */
        out->exact_pairs = words && common == 2;
        for (unsigned i = 0; i < branches; i++) {
            if (out->word_len[i] != 2 || suffix[i]) out->exact_pairs = false;
            out->head[i] = prefix[i][out->offset];
            out->tail[i] = prefix[i][out->offset+out->distance];
        }
    }
    /* Use a distinguishing column to select a word in one lookup.
     * The final comparison still checks all bytes, including the
     * selector. Unknown columns may therefore map to word zero. */
    if (words && out->distance) {
        for (unsigned pos = 0; pos < common; pos++) {
            bool unique = true;
            for (unsigned i = 0; i < branches; i++)
                for (unsigned j = 0; j < i; j++)
                    if (prefix[i][pos] == prefix[j][pos]) unique = false;
            if (!unique) continue;
            out->words = true;
            out->selector = pos;
            memset(out->word_id, 0, sizeof(out->word_id));
            memset(out->last, 0, sizeof(out->last));
            for (unsigned i = 0; i < branches; i++) {
                out->word_id[prefix[i][pos]] = i;
                unsigned len = out->word_len[i];
                out->word[i] = 0;
                memcpy(&out->word[i], prefix[i], len);
                out->word_mask[i] = UINT64_MAX >> (64-8*len);
                for (unsigned c = 0; c < 256; c++)
                    if (!suffix[i] || (r->bytes[c] & suffix[i])) out->last[c] |= 1u << i;
            }
            break;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = n; j-- > 0;) {
            if ((paths[i] | paths[j]) != path-1) continue;
            uint64_t ones = 0x0101010101010101ULL;
            out->first[0] = ones * (pair[i] >> 8);
            out->second[0] = ones * (pair[i] & 255);
            out->first[1] = ones * (pair[j] >> 8);
            out->second[1] = ones * (pair[j] & 255);
            out->pairs = 1;
            return;
        }
    }
}

/* Find a literal present in every match. Adjacent positions in the
 * source need not be adjacent in the input, e.g. a+b or a(x)?b.
 * Extend the key only through a single mandatory successor. */
static inline void cf_re_required_key(CfReShift *out, const CfReParser *r, CfReSequence seq, bool unanchored) {
    uint64_t seen = 0, multi = 0;
    for (unsigned c = 0; c < 256; c++) {
        multi |= seen & r->bytes[c];
        seen |= r->bytes[c];
    }
    uint64_t fixed = seq.required & seen & ~multi & ~r->bytes['\n'];
    uint64_t literals = fixed;
    unsigned char run[8];
    bool prefix = false;
    /* A leading class (even X+) needs only its final byte before
     * the literal in an unanchored search. */
    bool leading = unanchored && seq.first == 1 && (seq.required & 1) &&
                   (r->follow[0] & ~UINT64_C(1)) == 2 && !(r->bytes[10] & 1);
    unsigned len = 0, start = 0;
    uint64_t next = 0;
    for (; fixed; fixed &= fixed-1) {
        uint64_t bit = fixed & -fixed;
        if (next != bit) {
            len = 0;
            prefix = unanchored && bit == 1 && seq.first == 1;
            start = __builtin_ctzll(bit);
        }
        unsigned c = 0;
        while (!(r->bytes[c] & bit)) c++;
        if (len < sizeof(run)) run[len++] = c;
        /* Prefer a substantial start probe to a longer interior
         * key that would require recovering the whole record. */
        bool keep = start > 1 && out->key_back;
        if (out->key_prefix && start == out->key_len+1 && start > 1) {
            /* In prefix[class]+literal the prefix can enter the DFA
             * directly. An interior probe must recover the line first. */
            uint64_t run_bit = UINT64_C(1) << (start-1);
            if ((seq.required & run_bit) && r->follow[start-1] == (run_bit | (run_bit << 1)))
                keep = true;
        }
        if (len > out->key_len && !(keep && out->key_len >= 4)) {
            memcpy(out->key, run, len);
            out->key_len = len;
            out->key_prefix = prefix;
            out->key_back = leading && start == 1;
        }
        next = r->follow[__builtin_ctzll(bit)];
        /* A field label can be common while its value is selective.
         * A required two-member class after '=' in 'ms=[89]' gives
         * exactly two pairs to test, '=8' and '=9'. */
        if (next > bit && !(bit & seq.last) && !(next & (next-1)) &&
            (next & seq.required & multi) && !(next & r->bytes['\n'])) {
            unsigned n = 0;
            uint64_t ones = 0x0101010101010101ULL;
            for (unsigned j = 0; j < 256; j++) {
                if (!(r->bytes[j] & next)) continue;
                if (n == 2) { n++; break; }
                out->first[n] = ones * c;
                out->second[n++] = ones * j;
            }
            if (n == 2) {
                out->pairs = 1;
                /* This pair replaces the longest literal as the probe.
                 * It can be in a later field after a variable gap. */
                out->key_prefix = prefix;
                /* For interior keys choose a selective byte of the
                 * same literal instead of a common delimiter. */
                unsigned probe = 0;
                if (!prefix) {
                    for (unsigned j = 1; j < len; j++)
                        if (cf_re_byte_weight(run[j]) < cf_re_byte_weight(run[probe])) probe = j;
                }
                out->key_back = leading && start == 1 ? probe+1 : 0;
                out->pair_offset = __builtin_ctzll(bit) - start - probe;
                out->pair_byte = run[probe];
                /* Two more required positions can rule out short
                 * values such as 89 when the pattern needs 8xx. */
                uint64_t a = r->follow[__builtin_ctzll(next)];
                if (unanchored && a > next && !((next | a) & seq.last) &&
                    (a & seq.required) && !(a & (a-1))) {
                    uint64_t b = r->follow[__builtin_ctzll(a)];
                    if (b > a && (b & seq.required) && !(b & (b-1)) && !((a | b) & r->bytes[10])) {
                        out->pair_tail = true;
                        for (unsigned j = 0; j < 256; j++)
                            out->last[j] = (r->bytes[j] & a ? 1 : 0) | (r->bytes[j] & b ? 2 : 0);
                    }
                }
                break;
            }
        }
    }

    /* For unanchored searches the first and last atoms need only
     * occur once. Require every atom, a linear interior, no loops
     * except at the ends, and no record separators. */
    len = out->key_len;
    if (!unanchored || !len || r->atoms <= len || r->atoms > len+2 || r->bytes[10]) return;
    uint64_t last = UINT64_C(1) << (r->atoms-1);
    if (seq.required != (last << 1)-1 || (r->follow[0] & ~UINT64_C(1)) != 2 ||
        (r->follow[r->atoms-1] & ~last)) return;
    for (unsigned i = 1; i+1 < r->atoms; i++)
        if (r->follow[i] != (UINT64_C(1) << (i+1))) return;
    /* Only the outside atoms may be classes. The literal must
     * account for every other atom in the sequence. */
    unsigned left = !(literals & 1), right = !(literals & last);
    if (r->atoms != len+left+right || literals != (((UINT64_C(1) << len)-1) << left)) return;
    out->flanks = left | (right << 1);
    for (unsigned c = 0; c < 256; c++)
        out->last[c] = (left && (r->bytes[c] & 1) ? 1 : 0) |
                       (right && (r->bytes[c] & last) ? 2 : 0);
    /* One ASCII interval can test either or both sides at once. */
    out->high = 0;
    if (len != 1) return;
    unsigned lo = 0;
    while (lo < 128 && !out->last[lo]) lo++;
    unsigned end = lo;
    while (end < 128 && out->last[end] == out->flanks) end++;
    if (end == lo) return;
    for (unsigned c = end; c < 256; c++)
        if (out->last[c]) return;
    out->low = lo;
    out->high = end-1;
}

static inline void cf_re_pack_shift(CfReShift *out, const CfReParser *r, CfReSequence seq) {
    if (!(seq.first & (seq.first-1))) return;
    uint32_t starts = 0, ends = 0, bit = 1;
    memset(out->mask, 0, sizeof(out->mask));
    for (uint64_t left = seq.first; left; left &= left-1) {
        starts |= bit;
        uint64_t atom = left & -left;
        while (atom) {
            if (!bit) return;
            uint64_t next = r->follow[__builtin_ctzll(atom)];
            if (next && (next <= atom || (next & (next-1)) || (seq.last & atom))) return;
            for (unsigned c = 0; c < 256; c++)
                if (r->bytes[c] & atom) out->mask[c] |= bit;
            if (!next) ends |= bit;
            atom = next;
            bit <<= 1;
        }
    }
    out->starts = starts;
    out->ends = ends;
}

/* A self-loop matching every non-LF byte stays active to the end of a
 * record. Once reached, skip the middle if every state with such a loop
 * agrees on acceptance after the last byte. For example, in ^a.*[;}] *$
 * a final semicolon decides the match, but a space needs the full DFA. */
static inline void cf_re_plan_last(CfReShift *out, const CfReDfa *d,
                                   const CfReParser *r, const uint64_t *states) {
    uint64_t loops = 0;
    for (unsigned i = 0; i < r->atoms; i++)
        loops |= r->follow[i] & (UINT64_C(1) << i);
    for (unsigned c = 0; c < 256 && loops; c++)
        if (c != 10) loops &= r->bytes[c];
    if (!loops) return;
    for (unsigned s = 0; s < d->count; s++)
        out->loop[s] = (states[s] & loops) != 0;
    uint8_t decision[256];
    for (unsigned k = 0; k < d->width; k++) {
        unsigned results = 0; /* 1 rejects, 2 accepts, 3 needs more context. */
        for (unsigned s = 1; s < d->count; s++)
            if (out->loop[s])
                results |= (d->next[s*d->width+k] & 128) ? 2 : 1;
        decision[k] = results == 3 ? 0 : results;
        if (results == 2) out->skip_middle = true;
    }
    for (unsigned c = 0; c < 256; c++) out->last[c] = decision[d->classes[c]];
    /* Walk back over the acyclic suffix. Once the only live paths
     * are an all-byte loop and positions after it, a match ending at
     * EOF cannot use an already started suffix longer than this bound.
     * Keep one byte to re-enter every exit from the loop (also for .+).
     * Values above one encode the retained width plus one. */
    for (unsigned i = r->atoms; i > 0; i--) {
        uint64_t bit = UINT64_C(1) << (i-1);
        uint64_t back = r->follow[i-1] & (bit | (bit-1));
        if (!back) continue;
        if (back != bit || !(loops & bit)) break;
        unsigned keep = r->atoms-i+1;
        for (unsigned s = 1; s < d->count; s++) {
            if ((states[s] & (bit | (bit-1))) != bit) continue;
            out->loop[s] = keep+1;
            out->skip_middle = true;
            if (s == (d->initial & 127)) out->span_width = keep+1;
        }
        break;
    }
}

/* At a dot-star followed by a mandatory literal, an active loop
 * can consume any intervening non-LF bytes. Require a single entry
 * into the suffix and no earlier accepting position. Once the loop
 * is live and no suffix is in progress, all earlier paths are
 * redundant: every possible finish can start from the loop. */
static inline void cf_re_gap(CfReShift *out, const CfReParser *r, CfReSequence seq,
                             const uint64_t *states, const CfReDfa *d) {
    uint64_t any = ~r->bytes[10];
    for (unsigned c = 0; any && c < 256; c++)
        if (c != 10) any &= r->bytes[c];
    for (; any; any &= any-1) {
        uint64_t dot = any & -any, first = dot << 1;
        if (!(first & seq.required) || r->follow[__builtin_ctzll(dot)] != (dot | first)) continue;
        uint64_t early = first-1, exits = seq.first;
        if (seq.last & early) continue;
        for (uint64_t b = early; b; b &= b-1) exits |= r->follow[__builtin_ctzll(b)];
        if (exits & ~(early | first)) continue;
        unsigned n = 0;
        for (uint64_t b = first; n < sizeof(out->gap_key) && (b & seq.required); b <<= 1) {
            unsigned c = 0;
            while (c < 256 && !(r->bytes[c] & b)) c++;
            if (c == 256 || c == 10) break;
            unsigned j = c+1;
            while (j < 256 && !(r->bytes[j] & b)) j++;
            if (j != 256) break;
            out->gap_key[n++] = c;
            if ((seq.last & b) || r->follow[__builtin_ctzll(b)] != (b << 1)) break;
        }
        if (n < 2) continue;
        unsigned state = 0;
        for (unsigned i = 0; i < d->count; i++) {
            out->loop[i] = (states[i] & (dot | first)) == (dot | first) &&
                           !(states[i] & ~(early | first));
            if (out->loop[i]) state = i;
        }
        if (!state) continue;
        /* All marked states recognize the same remaining language.
         * Precompute the transition across the verified bytes once. */
        for (unsigned i = 0; i < n && state < 128; i++)
            state = d->next[state*d->width + d->classes[out->gap_key[i]]];
        out->gap_after = state;
        out->gap_len = n;
        cf_re_probe(out->gap_key, n, &out->gap_a, &out->gap_b);
        return;
    }
}

/* State zero is dead. Bit 7 marks accepting states. Each column represents
 * bytes that match precisely the same set of positions. Pass NULL for d to
 * check syntax before the caller knows the search mode. */
static inline const char *cf_re_compile_plan(CfReDfa *d, const char *pattern, size_t len,
                                             bool fold, unsigned options, CfReShift *shift) {
    const unsigned char *p = (const unsigned char *)pattern;
    CfReParser r = {.p = p, .end = p + len, .fold = fold, .options = options};
    if (!(options & CF_RE_BYTES) && memchr(p, 0, len)) return "embedded NUL";
    bool anchored = len && *p == '^', end = false;
    if (anchored) r.p++;
    if (r.p < r.end && r.end[-1] == '$') {
        const unsigned char *q = r.end - 1;
        while (q > r.p && q[-1] == '\\') q--;
        if ((r.end - q) & 1) end = true, r.end--;
    }
    CfReSequence seq = cf_re_choices(&r, 0, anchored || end);
    if (r.error) return r.error;
    if (r.p != r.end) return "unexpected closing parenthesis";
    if (!d) return NULL;
    /* A caller's prefix/whole-match constraint applies to every alternative. */
    d->anchored = anchored || (options & CF_RE_START);
    d->end = end || (options & CF_RE_END);
    /* With no end anchor, acceptance is final. No successor of an
     * accepting state can be observed by a boolean search. */
    d->min_len = seq.min_len;
    d->first_byte = 0;
    if (shift) {
        /* Without a backward edge, a match can consume each atom
         * at most once. Allow one more byte for Perl's final LF. */
        shift->span_width = 0;
        if (!d->anchored && (options & CF_RE_BYTES) && (d->end || (seq.min_len && !r.bytes[10]))) {
            shift->span_width = r.atoms+1;
            for (unsigned i = 0; i < r.atoms; i++)
                if (r.follow[i] & ((UINT64_C(1) << (i+1))-1)) {
                    shift->span_width = 0;
                    break;
                }
        }
        shift->skip_middle = false;
        shift->line_pairs = false;
        shift->filter_count = 0;
        shift->run_len = 0;
        shift->interval = false;
        shift->byte_set = false;
        shift->repeat_class = false;
        shift->local = false;
        shift->flanks = 0;
        shift->starts = 0;
        shift->key_len = 0;
        shift->key_prefix = false;
        shift->key_after = shift->key_back = shift->gap_len = 0;
        shift->pair_tail = false;
        shift->pair_offset = 0;
        shift->pairs = 0;
        shift->distance = 0;
        shift->words = false;
        shift->exact_pairs = false;
        if (!d->anchored && !d->end && seq.min_len && memchr(pattern, '|', len))
            cf_re_pack_shift(shift, &r, seq);
        if ((options & CF_RE_BYTES) && seq.required)
            cf_re_required_key(shift, &r, seq, !d->anchored && !d->end);
        if ((options & CF_RE_BYTES) && shift->key_len < 2 && (!shift->flanks || !shift->high))
            cf_re_class_runs(shift, &r, d);
        cf_re_probe(shift->key, shift->key_len, &shift->probe_a, &shift->probe_b);
        if ((options & CF_RE_BYTES) && !d->anchored && shift->key_len < 2 && !shift->pairs)
            cf_re_prefix_pairs(shift, &r, seq);
        if ((options & CF_RE_BYTES) && r.atoms >= 6 && seq.min_len >= 4 &&
            !shift->distance && !shift->flanks && !shift->run_len)
            cf_re_filters(shift, &r, seq);
    }
    if (!seq.min_len && !d->end) {
        d->initial = 128;
        d->count = d->width = 1;
        d->next[0] = 0;
        memset(d->classes, 0, sizeof(d->classes));
        return NULL;
    }
    uint64_t accept = UINT64_C(1) << r.atoms;
    cf_re_link(&r, seq.last, accept);
    uint64_t start = seq.first | (seq.min_len ? 0 : accept);
    uint64_t states[128] = {0, start}, columns[256];
    d->width = 0;
    unsigned first = 0, starts = 0, low = 0;
    for (unsigned c = 0; c < 256; c++) {
        if (r.bytes[c] & seq.first) {
            if (!starts) low = c;
            first = c;
            starts++;
        }
        unsigned k = 0;
        while (k < d->width && columns[k] != r.bytes[c]) k++;
        if (k == d->width) columns[d->width++] = r.bytes[c];
        d->classes[c] = k;
    }
    if (seq.min_len && starts == 1) d->first_byte = first;
    /* LF is masked separately, so a gap consisting only of LF
     * (as in dot) is harmless. */
    if (shift) {
        unsigned gap = low < 10 && first > 10;
        /* A lone anchored class tests the first or last byte. With
         * both anchors, distinguish one byte from a repeated class. */
        bool single = (options & CF_RE_BYTES) && r.atoms == 1 &&
            (seq.min_len == 1 || (d->anchored && d->end)) && !r.bytes[10] && starts;
        shift->repeat_class = single && d->anchored && d->end && (r.follow[0] & 1);
        shift->interval = single && first-low+1 == starts+gap;
        shift->byte_set = single && !shift->interval && cf_re_byte_set(shift->nibbles, &r, 1);
        if (shift->interval) {
            shift->low = low;
            shift->high = first;
        }
    }
    /* A nonempty anchored match must start at the block boundary or
     * immediately after LF. Avoid probing common indentation bytes. */
    if (shift && (options & CF_RE_BYTES) && d->anchored && seq.min_len &&
        starts && starts <= 2 && low > 32) {
        uint64_t ones = 0x0101010101010101ULL;
        shift->line_pairs = true;
        shift->first[0] = shift->first[1] = ones * 10;
        shift->second[0] = ones * low;
        shift->second[1] = ones * first;
    }
    d->initial = seq.min_len ? 1 : 129;
    d->count = 2;
    memset(d->next, 0, d->width);
    for (unsigned s = 1; s < d->count; s++) {
        for (unsigned k = 0; k < d->width; k++) {
            uint64_t next = d->anchored ? 0 : start;
            uint64_t hits = states[s] & columns[k];
            for (unsigned i = 0; hits; i++, hits >>= 1)
                if (hits & 1) next |= r.follow[i];
            if (!d->end && !(options & CF_RE_KEEP) && (next & accept)) {
                d->next[s * d->width + k] = 128;
                continue;
            }
            unsigned t = 0;
            while (t < d->count && states[t] != next) t++;
            if (t == d->count) {
                if (t == 128) return "more than 127 live regex states";
                states[d->count++] = next;
            }
            d->next[s * d->width + k] = t | ((next & accept) ? 128 : 0);
        }
    }
    /* A verified key can start at atom zero or follow one required
     * class. In the latter case every member enters the same state:
     * only atom zero is live initially. For X+ only the last X matters.
     * Always verify the literal, even when a pair probe is available. */
    if (shift && (shift->key_prefix || shift->key_back) && shift->key_len >= 2 &&
        !d->anchored && !d->end && !r.bytes[10]) {
        unsigned state = d->initial;
        if (shift->key_back) state = d->next[state*d->width + d->classes[first]];
        for (unsigned i = 0; i < shift->key_len && state < 128; i++)
            state = d->next[state*d->width + d->classes[shift->key[i]]];
        shift->key_after = state;
    }
    if (shift && !d->end && shift->key_len >= 2 && !r.bytes[10])
        cf_re_gap(shift, &r, seq, states, d);
    if (shift && d->anchored && d->end && !r.bytes[10])
        cf_re_plan_last(shift, d, &r, states);
    if (shift && shift->key_len && !d->anchored && !d->end &&
        d->min_len <= shift->key_len + 2)
        shift->local = true;
    return NULL;
}

static inline const char *cf_re_compile_ex(CfReDfa *d, const char *pattern, size_t len,
                                           bool fold, unsigned options) {
    return cf_re_compile_plan(d, pattern, len, fold, options, NULL);
}

static inline const char *cf_re_compile(CfReDfa *d, const char *pattern, size_t len, bool fold) {
    return cf_re_compile_ex(d, pattern, len, fold, 0);
}

/* Trade unused row space for one dependent load per byte. Expand backwards
 * so a destination row never overwrites an unprocessed compact row. */
static inline void cf_re_expand(CfReDfa *d) {
    if (d->width == 256) return;
    uint8_t row[256];
    for (unsigned i = d->count; i > 0; i--) {
        unsigned base = (i-1)*d->width;
        for (unsigned c = 0; c < 256; c++) row[c] = d->next[base+d->classes[c]];
        memcpy(d->next + (i-1)*256, row, 256);
    }
    for (unsigned c = 0; c < 256; c++) d->classes[c] = c;
    d->width = 256;
}

/* Search a bounded, possibly read-only slice after cf_re_expand(). */
static inline bool cf_re_test_span(const CfReDfa *d, const unsigned char *p,
                                  const unsigned char *end, bool final_lf) {
    size_t n = end-p;
    if (n < d->min_len) return false;
    if (d->first_byte && *p != d->first_byte) {
        if (d->anchored) return false;
        p = memchr(p+1, d->first_byte, n-d->min_len);
        if (!p) return false;
    }
    unsigned state = d->initial;
    /* A failed partial match can put an unanchored DFA back in its
     * initial state. No prefix survives there. Find the next start
     * with a bounded byte search, just as at the start of the span. */
    if (!d->anchored && d->first_byte && d->min_len >= 3) {
        do {
            do {
                state = d->next[((state & 127) << 8) + *p++];
                if (state >= 128 && (!d->end || p == end ||
                    (final_lf && p+1 == end && *p == 10))) return true;
            } while (p < end && state != 1);
            if ((size_t)(end-p) < d->min_len) break;
            p = memchr(p, d->first_byte, end-p-d->min_len+1);
        } while (p);
        return false;
    }
    if (!d->end) {
        while (p < end && state && state < 128)
            state = d->next[(state << 8) + *p++];
    } else {
        while (p < end && state) {
            if (final_lf && state >= 128 && p+1 == end && *p == 10) return true;
            state = d->next[((state & 127) << 8) + *p++];
        }
    }
    return state >= 128;
}

/* One LF-delimited record, with an optional final LF, after expansion.
 * Only a skip_middle plan rules out consuming the delimiter. */
static inline bool cf_re_test_record(const CfReDfa *d, const CfReShift *plan,
                                     const unsigned char *p, const unsigned char *end) {
    if (!plan->skip_middle) return cf_re_test_span(d, p, end, true);
    if (p < end && end[-1] == 10) end--;
    if ((size_t)(end-p) < d->min_len) return false;
    unsigned state = d->initial;
    unsigned last = p < end ? plan->last[end[-1]] : 0;
    while (p < end && state) {
        unsigned loop = plan->loop[state & 127];
        if (last && loop) return last == 2;
        if (loop > 1 && (size_t)(end-p) >= loop) p = end-(loop-1);
        state = d->next[((state & 127) << 8) + *p++];
    }
    return state >= 128;
}
#endif
