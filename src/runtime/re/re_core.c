/* Shared CFabric compact regex matcher core.
 *
 * Language-agnostic zero-dependency matcher supporting:
 *   .   any single byte
 *   ^   start anchor
 *   $   end anchor
 *   *   0 or more of preceding atom
 *   +   1 or more of preceding atom
 *   ?   0 or 1 of preceding atom
 *   \d  digit [0-9]
 *   \w  word [A-Za-z0-9_]
 *   \s  whitespace
 *   \x  escaped literal x
 *   [..] character class (supports ranges a-z and negation [^...])
 *
 * Entry points:
 *   cfrt_re_match(pattern, text)  -> 1 if matched at start, else 0
 *   cfrt_re_search(pattern, text) -> start index of first match, or -1 */

static int cf_re_is_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static int cf_re_is_word(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}
static int cf_re_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* Match one atom at p against byte c; returns pointer past atom or NULL. */
static const char *cf_re_atom_match(const char *p, unsigned char c, int *matched) {
    *matched = 0;
    if (*p == '.') { *matched = (c != '\0' && c != '\n'); return p + 1; }
    if (*p == '\\' && p[1]) {
        char e = p[1];
        if (e == 'd') *matched = cf_re_is_digit(c);
        else if (e == 'w') *matched = cf_re_is_word(c);
        else if (e == 's') *matched = cf_re_is_space(c);
        else *matched = (c == (unsigned char)e);
        return p + 2;
    }
    if (*p == '[') {
        p++;
        int neg = 0;
        if (*p == '^') { neg = 1; p++; }
        int hit = 0;
        while (*p && *p != ']') {
            if (p[1] == '-' && p[2] && p[2] != ']') {
                if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2]) hit = 1;
                p += 3;
            } else {
                if (c == (unsigned char)*p) hit = 1;
                p++;
            }
        }
        if (*p == ']') p++;
        *matched = neg ? !hit : hit;
        return p;
    }
    *matched = (c == (unsigned char)*p);
    return p + 1;
}

static const char *cf_re_atom_skip(const char *p) {
    if (*p == '\\' && p[1]) return p + 2;
    if (*p == '[') {
        p++;
        while (*p && *p != ']') p++;
        if (*p == ']') p++;
        return p;
    }
    return p + 1;
}

static int cf_re_here(const char *p, const char *s) {
    if (*p == '\0') return 1;
    if (*p == '$' && p[1] == '\0') return *s == '\0';

    const char *next = cf_re_atom_skip(p);
    if (*next == '*' || *next == '+' || *next == '?') {
        char q = *next;
        const char *rest = next + 1;
        if (q == '?') {
            int m = 0;
            if (*s) {
                (void)cf_re_atom_match(p, (unsigned char)*s, &m);
                if (m && cf_re_here(rest, s + 1)) return 1;
            }
            return cf_re_here(rest, s);
        }
        if (q == '*') {
            const char *t = s;
            while (*t) {
                int m = 0;
                (void)cf_re_atom_match(p, (unsigned char)*t, &m);
                if (!m) break;
                t++;
            }
            while (t >= s) {
                if (cf_re_here(rest, t)) return 1;
                t--;
            }
            return 0;
        }
        /* '+' */
        const char *t = s;
        while (*t) {
            int m = 0;
            (void)cf_re_atom_match(p, (unsigned char)*t, &m);
            if (!m) break;
            t++;
        }
        while (t > s) {
            if (cf_re_here(rest, t)) return 1;
            t--;
        }
        return 0;
    }

    if (*s == '\0') return 0;
    int m = 0;
    const char *after = cf_re_atom_match(p, (unsigned char)*s, &m);
    if (m) return cf_re_here(after, s + 1);
    return 0;
}

uint64_t cfrt_re_match(const char *pattern, const char *text) {
    if (!pattern || !text) return 0u;
    if (*pattern == '^') pattern++;
    return cf_re_here(pattern, text) ? 1u : 0u;
}

long long cfrt_re_search(const char *pattern, const char *text) {
    if (!pattern || !text) return -1;
    if (*pattern == '^') return cf_re_here(pattern + 1, text) ? 0 : -1;
    for (long long i = 0; ; i++) {
        if (cf_re_here(pattern, text + i)) return i;
        if (text[i] == '\0') break;
    }
    return -1;
}
